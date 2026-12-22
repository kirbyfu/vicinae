#include "file-index/index.hpp"
#include <algorithm>
#include <cassert>
#include <numeric>
#include <ranges>
#include "file-index/text.hpp"

namespace fidx {

std::uint32_t Index::RecordTable::get(std::uint64_t record) const {
  const auto page = record >> PAGE_BITS;
  if (page >= m_pages.size() || !m_pages[page]) return NONE;
  return (*m_pages[page])[record & ((1U << PAGE_BITS) - 1)];
}

void Index::RecordTable::set(std::uint64_t record, std::uint32_t value) {
  const auto page = record >> PAGE_BITS;
  if (record >= MAX_RECORDS) return;
  if (page >= m_pages.size()) m_pages.resize(page + 1);
  if (!m_pages[page]) {
    m_pages[page] = std::make_unique<Page>();
    m_pages[page]->fill(NONE);
  }
  (*m_pages[page])[record & ((1U << PAGE_BITS) - 1)] = value;
}

std::size_t Index::RecordTable::bytes() const {
  const auto used = std::ranges::count_if(m_pages, [](const auto &page) { return page != nullptr; });
  return static_cast<std::size_t>(used) * sizeof(Page) + m_pages.capacity() * sizeof(void *);
}

Index::Index(IndexOptions options, ExclusionRules rules)
    : m_options(std::move(options)), m_rules(std::move(rules)) {
  allocateDirectory();
  compileRules();
  refreshState(ROOT_DIR, true);
}

Index::~Index() = default;

std::shared_lock<std::shared_mutex> Index::lockShared() const {
  const std::scoped_lock gate(m_gate);
  return std::shared_lock(m_mutex);
}

std::unique_lock<std::shared_mutex> Index::lockExclusive() const {
  const std::scoped_lock gate(m_gate);
  return std::unique_lock(m_mutex);
}

// ---------------------------------------------------------------------------------------------------------------
// Records

void Index::appendName(Chunk &chunk, std::string_view name) {
  auto &folded = chunk.folded;
  const auto begin = folded.size();
  chunk.upper.resize((begin + name.size() + 1 + 63) / 64 + 1);

  const auto markUpper = [&](std::size_t at) {
    if (at / 64 >= chunk.upper.size()) chunk.upper.resize(at / 64 + 1);
    chunk.upper[at / 64] |= std::uint64_t{1} << (at % 64);
  };

  bool recoverable = true;
  std::string encoded;
  for (std::size_t i = 0; i < name.size();) {
    const auto c = static_cast<unsigned char>(name[i]);
    if (c < 0x80) {
      if (isAsciiUpper(c)) {
        markUpper(folded.size());
        folded.push_back(static_cast<char>(c + 0x20));
      } else {
        folded.push_back(static_cast<char>(c));
      }
      ++i;
      continue;
    }
    const auto [cp, length, valid] = decodeUtf8(name, i);
    const auto target = valid ? foldCodePoint(cp) : cp;
    if (target == cp) {
      folded.insert(folded.end(), name.begin() + static_cast<std::ptrdiff_t>(i),
                    name.begin() + static_cast<std::ptrdiff_t>(i + length));
    } else {
      recoverable = false;
      encoded.clear();
      appendUtf8(encoded, target);
      folded.insert(folded.end(), encoded.begin(), encoded.end());
    }
    i += length;
  }
  folded.push_back('\0');
  if (!recoverable) {
    const auto index = static_cast<std::uint16_t>(chunk.offsets.size() - 1);
    chunk.originals.emplace_back(index, std::string(name));
  }
  chunk.offsets.push_back(static_cast<std::uint32_t>(folded.size()));
}

void Index::appendOriginalName(std::string &out, const Chunk &chunk, std::uint32_t i) const {
  if (!chunk.originals.empty()) {
    const auto it = std::ranges::lower_bound(chunk.originals, i, {}, [](const auto &p) { return p.first; });
    if (it != chunk.originals.end() && it->first == i) {
      out += it->second;
      return;
    }
  }
  for (auto at = chunk.nameBegin(i); at < chunk.nameEnd(i); ++at) {
    out.push_back(static_cast<char>(chunk.folded[at] - (chunk.isUpper(at) ? 0x20 : 0)));
  }
}

std::string Index::originalName(std::uint32_t slot) const {
  std::string name;
  appendOriginalName(name, chunkOf(slot), indexOf(slot));
  return name;
}

std::uint32_t Index::takeChunkIndex() {
  if (!m_freeChunks.empty()) {
    const auto index = m_freeChunks.back();
    m_freeChunks.pop_back();
    return index;
  }
  m_chunks.emplace_back();
  return static_cast<std::uint32_t>(m_chunks.size() - 1);
}

std::uint32_t Index::append(const Record &record, std::uint32_t parentDir) {
  if (m_tail == NONE || m_chunks[m_tail]->count() == CHUNK_CAPACITY) {
    if (m_tail != NONE) {
      auto &full = *m_chunks[m_tail];
      full.folded.shrink_to_fit();
      full.upper.shrink_to_fit();
      full.originals.shrink_to_fit();
    }
    m_tail = takeChunkIndex();
    m_chunks[m_tail] = std::make_unique<Chunk>();
    auto &fresh = *m_chunks[m_tail];
    fresh.offsets.reserve(CHUNK_CAPACITY + 1);
    fresh.offsets.push_back(0);
    fresh.parents.reserve(CHUNK_CAPACITY);
    fresh.frns.reserve(CHUNK_CAPACITY);
    if (m_options.storeMtime) fresh.mtimes.reserve(CHUNK_CAPACITY);
  }
  auto &chunk = *m_chunks[m_tail];
  const auto i = chunk.count();
  appendName(chunk, record.name);
  chunk.parents.push_back(parentDir);
  chunk.frns.push_back(record.frn);
  if (m_options.storeMtime) chunk.mtimes.push_back(record.mtime);
  assign(chunk.directory, i, record.isDirectory);
  return (m_tail << CHUNK_BITS) | i;
}

void Index::kill(std::uint32_t slot) {
  auto &chunk = chunkOf(slot);
  assign(chunk.dead, indexOf(slot), true);
  ++chunk.deadCount;
}

void Index::upsert(const Record &record) {
  if (record.frn == m_options.rootFrn || recordNumber(record.frn) >= NONE) return;

  const auto parent = directoryFor(record.parentFrn);
  ++m_directories[parent].childCount;

  auto entry = m_table.get(recordNumber(record.frn));
  if (entry != NONE) {
    const auto slot = slotOf(entry);
    const auto &chunk = chunkOf(slot);
    if (chunk.frns[indexOf(slot)] != record.frn ||
        test(chunk.directory, indexOf(slot)) != record.isDirectory) {
      removeEntry(entry);
      entry = NONE;
    }
  }

  if (entry == NONE) {
    const auto slot = append(record, parent);
    if (!record.isDirectory) {
      m_table.set(recordNumber(record.frn), slot);
      return;
    }
    std::uint32_t dir = NONE;
    if (const auto it = m_placeholders.find(record.frn); it != m_placeholders.end()) {
      dir = it->second;
      m_placeholderFrns.erase(dir);
      m_placeholders.erase(it);
    } else {
      dir = allocateDirectory();
    }
    m_table.set(recordNumber(record.frn), dir | RecordTable::DIRECTORY_FLAG);
    m_directories[dir].slot = slot;
    assign(chunkOf(slot).selfHidden, indexOf(slot), m_directories[dir].state.hidden());
    link(dir, parent);
    refreshState(dir, m_directories[dir].childCount == 0);
    return;
  }

  auto slot = slotOf(entry);
  const auto oldParent = chunkOf(slot).parents[indexOf(slot)];
  const bool sameName = originalName(slot) == record.name;

  if (sameName) {
    auto &chunk = chunkOf(slot);
    chunk.parents[indexOf(slot)] = parent;
    if (m_options.storeMtime && record.mtime != 0) chunk.mtimes[indexOf(slot)] = record.mtime;
    if (chunk.skip && m_directoryHidden[parent] == 0) chunk.skip = false;
  } else {
    auto renamed = record;
    if (m_options.storeMtime && renamed.mtime == 0) renamed.mtime = chunkOf(slot).mtimes[indexOf(slot)];
    const auto newSlot = append(renamed, parent);
    kill(slot);
    slot = newSlot;
    if (record.isDirectory) {
      m_directories[entry & ~RecordTable::DIRECTORY_FLAG].slot = slot;
    } else {
      m_table.set(recordNumber(record.frn), slot);
    }
  }

  if (record.isDirectory) {
    const auto dir = entry & ~RecordTable::DIRECTORY_FLAG;
    if (oldParent != parent) {
      unlink(dir, oldParent);
      link(dir, parent);
    }
    assign(chunkOf(slot).selfHidden, indexOf(slot), m_directories[dir].state.hidden());
    if (oldParent != parent || !sameName) refreshState(dir, false);
  }
  releaseChild(oldParent);
}

void Index::remove(std::uint64_t frn) {
  const auto entry = m_table.get(recordNumber(frn));
  if (entry == NONE) return;
  const auto slot = slotOf(entry);
  if (chunkOf(slot).frns[indexOf(slot)] != frn) return;
  removeEntry(entry);
}

void Index::removeEntry(std::uint32_t entry) {
  const auto slot = slotOf(entry);
  const auto parent = chunkOf(slot).parents[indexOf(slot)];
  const auto frn = chunkOf(slot).frns[indexOf(slot)];
  m_table.set(recordNumber(frn), NONE);
  kill(slot);
  if ((entry & RecordTable::DIRECTORY_FLAG) != 0) {
    const auto dir = entry & ~RecordTable::DIRECTORY_FLAG;
    unlink(dir, parent);
    m_directories[dir].slot = NONE;
    // Children that outlive their directory hang off a placeholder until it, or their own removal, shows up.
    m_placeholders.emplace(frn, dir);
    m_placeholderFrns.emplace(dir, frn);
    if (m_directories[dir].childCount == 0) {
      ++m_directories[dir].childCount;
      releaseChild(dir);
    } else {
      refreshState(dir, false);
    }
  }
  releaseChild(parent);
}

void Index::apply(std::span<const Change> changes) {
  const auto lock = lockExclusive();
  for (const auto &change : changes) {
    if (change.kind == Change::Kind::Upsert) {
      upsert(change.record);
    } else {
      remove(change.record.frn);
    }
  }
  unskipVisibleChunks();
}

// ---------------------------------------------------------------------------------------------------------------
// Directories

std::uint32_t Index::allocateDirectory() {
  if (!m_freeDirectories.empty()) {
    const auto dir = m_freeDirectories.back();
    m_freeDirectories.pop_back();
    m_directories[dir] = {};
    m_directoryHidden[dir] = 1;
    return dir;
  }
  m_directories.emplace_back();
  m_directoryHidden.push_back(1);
  return static_cast<std::uint32_t>(m_directories.size() - 1);
}

std::uint32_t Index::directoryFor(std::uint64_t frn) {
  if (frn == m_options.rootFrn) return ROOT_DIR;
  const auto entry = m_table.get(recordNumber(frn));
  if (entry != NONE && (entry & RecordTable::DIRECTORY_FLAG) != 0) {
    const auto dir = entry & ~RecordTable::DIRECTORY_FLAG;
    const auto slot = m_directories[dir].slot;
    if (chunkOf(slot).frns[indexOf(slot)] == frn) return dir;
  }
  if (const auto it = m_placeholders.find(frn); it != m_placeholders.end()) return it->second;
  const auto dir = allocateDirectory();
  m_placeholders.emplace(frn, dir);
  m_placeholderFrns.emplace(dir, frn);
  return dir;
}

void Index::releaseChild(std::uint32_t dir) {
  auto &directory = m_directories[dir];
  --directory.childCount;
  if (directory.childCount != 0 || dir == ROOT_DIR || directory.slot != NONE) return;
  const auto it = m_placeholderFrns.find(dir);
  m_placeholders.erase(it->second);
  m_placeholderFrns.erase(it);
  m_freeDirectories.push_back(dir);
}

void Index::link(std::uint32_t dir, std::uint32_t parent) {
  auto &directory = m_directories[dir];
  directory.previousSibling = NONE;
  directory.nextSibling = m_directories[parent].firstChild;
  if (directory.nextSibling != NONE) m_directories[directory.nextSibling].previousSibling = dir;
  m_directories[parent].firstChild = dir;
}

void Index::unlink(std::uint32_t dir, std::uint32_t parent) {
  auto &directory = m_directories[dir];
  if (directory.previousSibling != NONE) {
    m_directories[directory.previousSibling].nextSibling = directory.nextSibling;
  } else {
    m_directories[parent].firstChild = directory.nextSibling;
  }
  if (directory.nextSibling != NONE) {
    m_directories[directory.nextSibling].previousSibling = directory.previousSibling;
  }
  directory.previousSibling = directory.nextSibling = NONE;
}

std::uint32_t Index::parentOf(std::uint32_t dir) const {
  const auto slot = m_directories[dir].slot;
  return slot == NONE ? NONE : chunkOf(slot).parents[indexOf(slot)];
}

Index::DirState Index::deriveState(std::uint32_t dir, std::uint32_t parent) const {
  if (dir == ROOT_DIR) return {.trieNode = 0, .excluded = m_trie[0].terminal, .detached = false};
  if (parent == NONE) return {};
  const auto &above = m_directories[parent].state;
  if (above.detached) return {};
  DirState state{.detached = false};
  if (above.excluded) {
    state.excluded = true;
    return state;
  }
  if (above.trieNode == DirState::OFF_TRIE && m_excludedNames.empty()) return state;
  const auto slot = m_directories[dir].slot;
  const auto name = chunkOf(slot).foldedName(indexOf(slot));
  if (above.trieNode != DirState::OFF_TRIE) {
    const auto &children = m_trie[above.trieNode].children;
    if (const auto it = children.find(std::string(name)); it != children.end()) {
      state.excluded = m_trie[it->second].terminal;
      if (!state.excluded) state.trieNode = it->second;
    }
  }
  if (m_excludedNames.contains(name)) {
    state.excluded = true;
    state.trieNode = DirState::OFF_TRIE;
  }
  return state;
}

void Index::setState(std::uint32_t dir, const DirState &state) {
  auto &directory = m_directories[dir];
  directory.state = state;
  m_directoryHidden[dir] = state.hidden() ? 1 : 0;
  if (directory.slot != NONE) {
    assign(chunkOf(directory.slot).selfHidden, indexOf(directory.slot), state.hidden());
  }
}

/// Only descends while a directory's state really changes, so an ordinary move costs nothing per descendant.
void Index::refreshState(std::uint32_t dir, bool fresh) {
  const auto parent = parentOf(dir);
  auto state = deriveState(dir, parent);
  if (parent != NONE && !state.detached) {
    // Replaying a journal over a newer snapshot can pass through a cycle; keep it hidden until it resolves.
    for (auto at = parent; at != ROOT_DIR && at != NONE; at = parentOf(at)) {
      if (at == dir) {
        state = {};
        break;
      }
    }
  }
  if (state == m_directories[dir].state) return;
  if (!fresh && !state.hidden()) m_recheckSkipped = true;
  setState(dir, state);

  std::vector<std::uint32_t> pending{dir};
  while (!pending.empty()) {
    const auto at = pending.back();
    pending.pop_back();
    for (auto child = m_directories[at].firstChild; child != NONE; child = m_directories[child].nextSibling) {
      const auto childState = deriveState(child, at);
      if (childState == m_directories[child].state) continue;
      if (!childState.hidden()) m_recheckSkipped = true;
      setState(child, childState);
      pending.push_back(child);
    }
  }
}

void Index::unskipVisibleChunks() {
  if (!m_recheckSkipped) return;
  m_recheckSkipped = false;
  for (auto &chunk : m_chunks) {
    if (!chunk || !chunk->skip) continue;
    chunk->skip = std::ranges::none_of(std::views::iota(0U, chunk->count()), [&](std::uint32_t i) {
      return !test(chunk->dead, i) && visible(*chunk, i);
    });
  }
}

void Index::compileRules() {
  m_trie.assign(1, {});
  m_excludedNames.clear();
  for (const auto &name : m_rules.folderNames) {
    m_excludedNames.insert(foldText(name));
  }
  const auto root = foldText(m_options.rootName);
  for (const auto &path : m_rules.paths) {
    auto rest = std::string_view(path);
    const auto nextPart = [&] {
      const auto cut = rest.find_first_of("\\/");
      auto part = foldText(rest.substr(0, cut));
      rest = cut == std::string_view::npos ? std::string_view{} : rest.substr(cut + 1);
      return part;
    };
    if (nextPart() != root) continue;
    std::uint16_t node = 0;
    while (!rest.empty()) {
      const auto part = nextPart();
      if (part.empty()) continue;
      const auto [it, added] =
          m_trie[node].children.try_emplace(part, static_cast<std::uint16_t>(m_trie.size()));
      node = it->second;
      if (added) m_trie.emplace_back();
    }
    m_trie[node].terminal = true;
  }
}

void Index::setExclusions(ExclusionRules rules) {
  const auto lock = lockExclusive();
  m_rules = std::move(rules);
  compileRules();
  // Trie node ids changed meaning, so derive everything again from the root.
  std::vector<std::uint32_t> pending{ROOT_DIR};
  setState(ROOT_DIR, deriveState(ROOT_DIR, NONE));
  while (!pending.empty()) {
    const auto at = pending.back();
    pending.pop_back();
    for (auto child = m_directories[at].firstChild; child != NONE; child = m_directories[child].nextSibling) {
      setState(child, deriveState(child, at));
      pending.push_back(child);
    }
  }
  m_recheckSkipped = true;
  unskipVisibleChunks();
}

// ---------------------------------------------------------------------------------------------------------------
// Compaction

std::uint32_t Index::copyRecord(const Chunk &from, std::uint32_t i, Chunk &to) {
  const auto target = to.count();
  const auto begin = from.nameBegin(i);
  const auto end = from.nameEnd(i) + 1;
  const auto newBegin = to.folded.size();
  to.folded.insert(to.folded.end(), from.folded.begin() + static_cast<std::ptrdiff_t>(begin),
                   from.folded.begin() + static_cast<std::ptrdiff_t>(end));
  to.upper.resize((to.folded.size() + 63) / 64);
  for (auto at = begin; at < end; ++at) {
    const auto bit = newBegin + (at - begin);
    to.upper[bit / 64] |= std::uint64_t{from.isUpper(at)} << (bit % 64);
  }
  if (!from.originals.empty()) {
    const auto it = std::ranges::lower_bound(from.originals, i, {}, [](const auto &p) { return p.first; });
    if (it != from.originals.end() && it->first == i) {
      to.originals.emplace_back(static_cast<std::uint16_t>(target), it->second);
    }
  }
  to.offsets.push_back(static_cast<std::uint32_t>(to.folded.size()));
  to.parents.push_back(from.parents[i]);
  to.frns.push_back(from.frns[i]);
  if (!from.mtimes.empty()) to.mtimes.push_back(from.mtimes[i]);
  assign(to.directory, target, test(from.directory, i));
  assign(to.selfHidden, target, test(from.selfHidden, i));
  return target;
}

void Index::relocate(std::uint32_t slot, std::uint32_t newSlot) {
  const auto record = recordNumber(chunkOf(slot).frns[indexOf(slot)]);
  if (test(chunkOf(slot).directory, indexOf(slot))) {
    m_directories[m_table.get(record) & ~RecordTable::DIRECTORY_FLAG].slot = newSlot;
  } else {
    m_table.set(record, newSlot);
  }
}

bool Index::compactStep() {
  const auto lock = lockExclusive();
  std::vector<std::uint32_t> group;
  std::uint32_t total = 0;
  bool skip = false;

  const auto eligible = [&](std::uint32_t i) { return i != m_tail && m_chunks[i] != nullptr; };
  const auto indexes = std::views::iota(0U, static_cast<std::uint32_t>(m_chunks.size()));
  const auto start = std::ranges::find_if(indexes, [&](std::uint32_t i) {
    return eligible(i) && m_chunks[i]->deadCount * 4 >= m_chunks[i]->count();
  });
  if (start != indexes.end()) {
    group.push_back(*start);
    total = m_chunks[*start]->live();
    skip = m_chunks[*start]->skip;
  }
  for (const auto i : indexes) {
    if (group.size() == 4) break;
    if (!eligible(i) || (start != indexes.end() && i == *start)) continue;
    const auto live = m_chunks[i]->live();
    if (live > CHUNK_CAPACITY / 2 || (!group.empty() && m_chunks[i]->skip != skip)) continue;
    if (total + live > CHUNK_CAPACITY) continue;
    if (group.empty()) skip = m_chunks[i]->skip;
    group.push_back(i);
    total += live;
  }
  if (group.empty() || (group.size() == 1 && start == indexes.end())) return false;

  auto merged = std::make_unique<Chunk>();
  merged->skip = skip;
  merged->offsets.reserve(total + 1);
  merged->offsets.push_back(0);
  merged->parents.reserve(total);
  merged->frns.reserve(total);
  if (m_options.storeMtime) merged->mtimes.reserve(total);
  const auto target = group.front();
  for (const auto source : group) {
    const auto &chunk = *m_chunks[source];
    for (std::uint32_t i = 0; i < chunk.count(); ++i) {
      if (test(chunk.dead, i)) continue;
      relocate((source << CHUNK_BITS) | i, (target << CHUNK_BITS) | copyRecord(chunk, i, *merged));
    }
  }
  merged->folded.shrink_to_fit();
  merged->upper.shrink_to_fit();
  merged->originals.shrink_to_fit();
  for (const auto source : group) {
    m_chunks[source].reset();
    if (source != target) m_freeChunks.push_back(source);
  }
  if (total == 0) {
    m_freeChunks.push_back(target);
  } else {
    m_chunks[target] = std::move(merged);
  }
  ++m_epoch;
  return true;
}

void Index::partitionExcluded() {
  const auto lock = lockExclusive();
  auto old = std::move(m_chunks);
  m_chunks.clear();
  m_freeChunks.clear();
  m_tail = NONE;

  std::array<std::uint32_t, 2> open{NONE, NONE};
  const auto close = [&](std::uint32_t index) {
    if (index == NONE) return;
    auto &chunk = *m_chunks[index];
    chunk.folded.shrink_to_fit();
    chunk.upper.shrink_to_fit();
    chunk.offsets.shrink_to_fit();
    chunk.parents.shrink_to_fit();
    chunk.frns.shrink_to_fit();
    chunk.mtimes.shrink_to_fit();
    chunk.originals.shrink_to_fit();
  };
  for (auto &source : old) {
    if (!source) continue;
    for (std::uint32_t i = 0; i < source->count(); ++i) {
      if (test(source->dead, i)) continue;
      const bool cold = !visible(*source, i);
      auto &index = open[cold ? 1 : 0];
      if (index == NONE || m_chunks[index]->count() == CHUNK_CAPACITY) {
        close(index);
        index = takeChunkIndex();
        m_chunks[index] = std::make_unique<Chunk>();
        m_chunks[index]->skip = cold;
        m_chunks[index]->offsets.reserve(CHUNK_CAPACITY + 1);
        m_chunks[index]->offsets.push_back(0);
      }
      const auto slot = (index << CHUNK_BITS) | copyRecord(*source, i, *m_chunks[index]);
      const auto record = recordNumber(source->frns[i]);
      if (test(source->directory, i)) {
        m_directories[m_table.get(record) & ~RecordTable::DIRECTORY_FLAG].slot = slot;
      } else {
        m_table.set(record, slot);
      }
    }
    source.reset();
  }
  close(open[0]);
  close(open[1]);
  m_directories.shrink_to_fit();
  m_directoryHidden.shrink_to_fit();
  ++m_epoch;
}

// ---------------------------------------------------------------------------------------------------------------
// Introspection

IndexStats Index::stats() const {
  const auto lock = lockShared();
  IndexStats stats;
  std::size_t folded = 0, upper = 0, offsets = 0, parents = 0, frns = 0, mtimes = 0, originals = 0, fixed = 0;
  const auto capacity = [](const auto &v) {
    return v.capacity() * sizeof(typename std::remove_cvref_t<decltype(v)>::value_type);
  };
  for (const auto &chunk : m_chunks) {
    if (!chunk) continue;
    ++stats.chunks;
    stats.skippedChunks += chunk->skip ? 1 : 0;
    stats.liveRecords += chunk->live();
    stats.deadRecords += chunk->deadCount;
    folded += capacity(chunk->folded);
    upper += capacity(chunk->upper);
    offsets += capacity(chunk->offsets);
    parents += capacity(chunk->parents);
    frns += capacity(chunk->frns);
    mtimes += capacity(chunk->mtimes);
    originals += capacity(chunk->originals);
    for (const auto &[i, name] : chunk->originals) {
      originals += name.capacity() > 15 ? name.capacity() + 1 : 0;
    }
    fixed += sizeof(Chunk);
  }
  stats.directories = m_directories.size() - m_freeDirectories.size() - m_placeholders.size() - 1;
  stats.bytes = {{"folded names", folded},
                 {"capital bits", upper},
                 {"non-ASCII originals", originals},
                 {"name offsets", offsets},
                 {"parent ids", parents},
                 {"FRNs", frns},
                 {"mtimes", mtimes},
                 {"chunk headers and bitmaps", fixed},
                 {"MFT record table", m_table.bytes()},
                 {"directories", capacity(m_directories) + capacity(m_directoryHidden)}};
  return stats;
}

std::string Index::checkInvariants() const {
  const auto lock = lockShared();
  std::vector<std::uint32_t> childCounts(m_directories.size());
  for (std::uint32_t c = 0; c < m_chunks.size(); ++c) {
    if (!m_chunks[c]) continue;
    const auto &chunk = *m_chunks[c];
    std::uint32_t dead = 0;
    for (std::uint32_t i = 0; i < chunk.count(); ++i) {
      if (test(chunk.dead, i)) {
        ++dead;
        continue;
      }
      const auto slot = (c << CHUNK_BITS) | i;
      const auto entry = m_table.get(recordNumber(chunk.frns[i]));
      if (entry == NONE || slotOf(entry) != slot) return "record table does not point at the live slot";
      if (test(chunk.directory, i) != ((entry & RecordTable::DIRECTORY_FLAG) != 0)) return "directory flag";
      if (chunk.skip && visible(chunk, i)) return "visible record in a skipped chunk";
      if (test(chunk.directory, i)) {
        const auto &state = m_directories[entry & ~RecordTable::DIRECTORY_FLAG].state;
        if (state.hidden() != test(chunk.selfHidden, i)) return "stale selfHidden bit";
      }
      ++childCounts[chunk.parents[i]];
    }
    if (dead != chunk.deadCount) return "dead count";
  }
  for (std::uint32_t d = 0; d < m_directories.size(); ++d) {
    if (m_directories[d].childCount != childCounts[d]) return "child count";
    if (m_directoryHidden[d] != (m_directories[d].state.hidden() ? 1 : 0)) return "hidden byte";
    for (auto child = m_directories[d].firstChild; child != NONE; child = m_directories[child].nextSibling) {
      if (parentOf(child) != d) return "child list";
    }
  }
  return {};
}

} // namespace fidx
