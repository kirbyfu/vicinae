#include "file-index/index.hpp"
#include <algorithm>
#include <limits>
#include <optional>
#include <ranges>
#include "file-index/text.hpp"

namespace fidx {

namespace {

constexpr std::uint64_t NO_THRESHOLD = std::numeric_limits<std::uint64_t>::max();
constexpr std::uint32_t NEWEST = std::numeric_limits<std::uint32_t>::max();
constexpr std::size_t MIN_TYPO_WORD = 4;
constexpr std::size_t MAX_TYPO_WORD = 63;

constexpr unsigned TIER_SHIFT = 44;
constexpr unsigned DISTANCE_SHIFT = 52;

/// Smaller is better: tier, then shorter names, then newer files. Remaining ties go to the lower FRN.
/// QueryPlan::distance goes above the tier.
constexpr std::uint64_t rankKey(Tier tier, std::size_t length, std::uint32_t mtime) {
  const auto capped = std::min<std::size_t>(length, 0xFFF);
  return (static_cast<std::uint64_t>(tier) << TIER_SHIFT) | (static_cast<std::uint64_t>(capped) << 32) |
         static_cast<std::uint32_t>(~mtime);
}

constexpr Tier tierOf(std::uint64_t key) { return static_cast<Tier>((key >> TIER_SHIFT) & 0xFF); }

/// Optimal string alignment distance <= 1 between the word and some substring of a name, bit-parallel.
class TypoMatcher {
public:
  explicit TypoMatcher(std::string_view word) : m_accept(std::uint64_t{1} << (word.size() - 1)) {
    for (std::size_t i = 0; i < word.size(); ++i) {
      m_masks[static_cast<unsigned char>(word[i])] |= std::uint64_t{1} << i;
    }
  }

  bool matches(std::string_view name) const {
    std::uint64_t exact = 0;
    std::uint64_t oneOff = 1; // the first pattern byte may be missing
    std::uint64_t swapped = 0;
    for (const char c : name) {
      const auto mask = m_masks[static_cast<unsigned char>(c)];
      const auto previous = exact;
      exact = ((exact << 1) | 1) & mask;
      oneOff = (((oneOff << 1) | 1) & mask) // equal
               | previous                   // extra byte in the name
               | ((previous << 1) | 1)      // substituted
               | ((exact << 1) | 1)         // missing from the name
               | ((swapped & mask) << 1);   // second half of a swap
      swapped = ((previous << 1) | 1) & (mask >> 1);
      if (((exact | oneOff) & m_accept) != 0) return true;
    }
    return false;
  }

private:
  std::array<std::uint64_t, 256> m_masks{};
  std::uint64_t m_accept;
};

struct TypoWord {
  Needle exact;
  std::optional<TypoMatcher> matcher;
  std::vector<Needle> pieces; // a name within one edit contains at least one of these
};

bool isAscii(std::string_view text) {
  return std::ranges::all_of(text, [](char c) { return static_cast<unsigned char>(c) < 0x80; });
}

TypoWord makeTypoWord(const std::string &word) {
  TypoWord typo{Needle(word), std::nullopt, {}};
  if (word.size() < MIN_TYPO_WORD || word.size() > MAX_TYPO_WORD || !isAscii(word)) {
    typo.pieces.emplace_back(word);
    return typo;
  }
  typo.matcher.emplace(word);
  const auto half = word.size() / 2;
  typo.pieces.emplace_back(word.substr(0, half));
  typo.pieces.emplace_back(word.substr(half));
  auto swapped = word; // a swap across the split breaks both halves
  std::swap(swapped[half - 1], swapped[half]);
  typo.pieces.emplace_back(std::move(swapped));
  return typo;
}

std::vector<std::string> splitWords(const std::string &folded) {
  std::vector<std::string> words;
  std::string word;
  const auto flush = [&] {
    if (!word.empty()) words.push_back(std::exchange(word, {}));
  };
  for (std::size_t i = 0; i < folded.size();) {
    const auto [cp, length, valid] = decodeUtf8(folded, i);
    if (cp == ' ' || cp == '\t' || cp == 0 || (valid && cp == 0x3000)) {
      flush();
    } else {
      word.append(folded, i, length);
    }
    i += length;
  }
  flush();
  return words;
}

} // namespace

struct QueryPlan {
  std::string phrase;                  // all words, single-spaced
  std::vector<Needle> words;           // words implied by another word are dropped; most selective first
  std::vector<std::string> extensions; // folded, with the dot
  std::vector<std::string> excludedExtensions;
  std::vector<TypoWord> typoWords;
  std::optional<Needle> extensionDriver;
  bool foldersOnly = false;
  bool filesOnly = false;
  std::uint32_t limit = 0;
  std::vector<std::uint8_t> distances; // per directory, from Query::nearFolder; empty without one

  /// The part of the rank key that comes from where an item is.
  std::uint64_t distance(std::uint32_t parentDir) const {
    return distances.empty() ? 0 : std::uint64_t{distances[parentDir]} << DISTANCE_SHIFT;
  }
};

namespace {

QueryPlan makePlan(const Query &query) {
  QueryPlan plan;
  plan.foldersOnly = query.foldersOnly;
  plan.filesOnly = query.filesOnly;
  plan.limit = query.limit;
  auto words = splitWords(foldText(query.text));
  for (const auto &word : words) {
    if (!plan.phrase.empty()) plan.phrase += ' ';
    plan.phrase += word;
  }
  std::ranges::sort(words);
  words.erase(std::ranges::unique(words).begin(), words.end());
  for (const auto &word : words) {
    const bool implied = std::ranges::any_of(words, [&](const auto &other) {
      return other.size() > word.size() && other.find(word) != std::string::npos;
    });
    if (query.typoTolerant || !implied) plan.words.emplace_back(word);
  }
  std::ranges::sort(plan.words, {}, &Needle::selectivity);
  for (const auto &extension : query.extensions) {
    if (!extension.empty()) plan.extensions.push_back("." + foldText(extension));
  }
  std::ranges::sort(plan.extensions);
  for (const auto &extension : query.excludedExtensions) {
    if (!extension.empty()) plan.excludedExtensions.push_back("." + foldText(extension));
  }
  if (plan.words.empty() && plan.extensions.size() == 1)
    plan.extensionDriver.emplace(plan.extensions.front());
  if (query.typoTolerant) {
    for (const auto &word : plan.words) {
      plan.typoWords.push_back(makeTypoWord(word.text()));
    }
    // Drive with the longest word: its halves are the most selective.
    std::ranges::sort(plan.typoWords, std::greater{}, [](const auto &w) { return w.exact.size(); });
  }
  return plan;
}

} // namespace

struct Candidate {
  std::uint64_t key;
  std::uint64_t frn;
  std::uint32_t slot;
  auto operator<=>(const Candidate &) const = default;
};

/// More words than this only match names; longer texts are pasted names anyway.
constexpr std::size_t MAX_FOLDER_WORDS = 15;

/// Per-worker top K plus a threshold shared by all workers.
struct Collector {
  std::vector<Candidate> heap;
  std::uint32_t limit = 0;
  std::uint64_t matches = 0;
  std::uint64_t threshold = NO_THRESHOLD;
  std::atomic<std::uint64_t> *shared = nullptr;

  void refreshThreshold() { threshold = std::min(threshold, shared->load(std::memory_order_relaxed)); }

  void offer(const Candidate &candidate) {
    if (heap.size() < limit) {
      heap.push_back(candidate);
      std::ranges::push_heap(heap);
      if (heap.size() < limit) return;
    } else {
      if (heap.empty() || !(candidate < heap.front())) return;
      std::ranges::pop_heap(heap);
      heap.back() = candidate;
      std::ranges::push_heap(heap);
    }
    if (heap.front().key >= threshold) return;
    threshold = heap.front().key;
    auto seen = shared->load(std::memory_order_relaxed);
    while (threshold < seen && !shared->compare_exchange_weak(seen, threshold, std::memory_order_relaxed)) {}
  }
};

namespace {

enum class ByteClass : std::uint8_t { Separator, Letter, Digit, Wide };

constexpr ByteClass classify(unsigned char c) {
  if (c >= 0x80) return ByteClass::Wide;
  if (isAsciiAlpha(c)) return ByteClass::Letter;
  if (isAsciiDigit(c)) return ByteClass::Digit;
  return ByteClass::Separator;
}

template <typename Chunk>
bool passes(const QueryPlan &plan, const Chunk &chunk, std::uint32_t i, bool isDirectory) {
  if (plan.foldersOnly && !isDirectory) return false;
  if (plan.filesOnly && isDirectory) return false;
  if (plan.extensions.empty() && plan.excludedExtensions.empty()) return true;
  if (isDirectory) return plan.extensions.empty();
  const auto name = chunk.foldedName(i);
  const auto has = [&](const auto &e) { return name.ends_with(e); };
  if (std::ranges::any_of(plan.excludedExtensions, has)) return false;
  return plan.extensions.empty() || std::ranges::any_of(plan.extensions, has);
}

/// Whether the word occurs at the start of a word of the name in [begin, end).
template <typename Chunk>
bool startsWordIn(const Chunk &chunk, const Needle &word, std::size_t begin, std::size_t end) {
  const char *data = chunk.folded.data();
  const auto blobEnd = chunk.folded.size();
  const auto atBoundary = [&](std::size_t at) {
    if (at == begin) return true;
    const auto before = classify(static_cast<unsigned char>(data[at - 1]));
    const auto here = classify(static_cast<unsigned char>(data[at]));
    if (before == ByteClass::Separator) return true;
    if (before != here) return here != ByteClass::Separator;
    return chunk.isUpper(at) && !chunk.isUpper(at - 1);
  };
  for (auto at = findIn(data, begin, end, blobEnd, word); at != NPOS;
       at = findIn(data, at + 1, end, blobEnd, word)) {
    if (atBoundary(at)) return true;
  }
  return false;
}

} // namespace

void Index::searchChunk(const QueryPlan &plan, std::uint32_t index, const SearchSession::MatchSet *previous,
                        SearchSession::MatchSet *out, Collector &collector) const {
  if (index >= m_chunks.size() || !m_chunks[index]) return;
  const auto &chunk = *m_chunks[index];
  if (chunk.skip) return;

  const char *data = chunk.folded.data();
  const auto blobEnd = chunk.folded.size();
  const auto count = chunk.count();
  const auto &words = plan.words;
  std::uint64_t *outBits = out != nullptr ? out->bits.data() + std::size_t{index} * CHUNK_WORDS : nullptr;
  std::uint32_t matched = 0;
  collector.refreshThreshold();

  const auto passesFilters = [&](std::uint32_t i) {
    return !test(chunk.dead, i) && passes(plan, chunk, i, test(chunk.directory, i));
  };
  const auto hasBoundaryMatch = [&](const Needle &word, std::size_t begin, std::size_t end) {
    return startsWordIn(chunk, word, begin, end);
  };

  const auto rank = [&](std::uint32_t i) {
    if (!visible(chunk, i)) return;
    ++collector.matches;
    const auto begin = chunk.nameBegin(i);
    const auto end = chunk.nameEnd(i);
    const auto length = end - begin;
    // Most matches of a short query are rejected here, before touching any other column.
    const auto distance = plan.distance(chunk.parents[i]);
    const auto hopeless = [&](Tier best) {
      return (distance | rankKey(best, length, NEWEST)) > collector.threshold;
    };
    const auto slot = (index << CHUNK_BITS) | i;
    const auto &phrase = plan.phrase;

    auto tier = Tier::Substring;
    if (phrase.empty()) {
      // ranked by date alone
    } else if (length >= phrase.size() && std::memcmp(data + begin, phrase.data(), phrase.size()) == 0) {
      tier = Tier::Prefix;
      if (hopeless(length == phrase.size() ? Tier::ExactName : Tier::ExactStem)) return;
      if (length == phrase.size()) {
        tier = Tier::ExactName;
      } else if (data[begin + phrase.size()] == '.' && !test(chunk.directory, i) &&
                 std::memchr(data + begin + phrase.size() + 1, '.', length - phrase.size() - 1) == nullptr) {
        tier = Tier::ExactStem;
      }
    } else {
      const auto best = words.size() > 1 ? Tier::Prefix : Tier::WordBoundary;
      if (hopeless(best)) return;
      if (std::ranges::all_of(words, [&](const auto &w) { return hasBoundaryMatch(w, begin, end); })) {
        const bool leads =
            words.size() > 1 && std::ranges::any_of(words, [&](const auto &w) {
              return length >= w.size() && std::memcmp(data + begin, w.text().data(), w.size()) == 0;
            });
        tier = leads ? Tier::Prefix : Tier::WordBoundary;
      }
    }
    const auto mtime = chunk.mtimes.empty() ? 0U : chunk.mtimes[i];
    // A listing without text has nothing to rank by but the date.
    const auto key = distance | rankKey(tier, phrase.empty() ? 0 : length, mtime);
    if (key > collector.threshold) return;
    collector.offer({key, chunk.frns[i], slot});
  };

  const auto accept = [&](std::uint32_t i) {
    ++matched;
    if (outBits != nullptr) outBits[i / 64] |= std::uint64_t{1} << (i % 64);
    rank(i);
  };

  std::uint32_t from = 0;
  if (previous != nullptr && index < previous->counts.size()) {
    from = previous->scanned[index];
    // With many survivors one linear scan beats checking them one by one.
    if (previous->counts[index] > CHUNK_CAPACITY / 8) from = 0;
  }
  if (from > 0 && previous->counts[index] > 0) {
    std::vector<const Needle *> unchecked;
    for (const auto &word : words) {
      if (!std::ranges::contains(previous->words, word.text())) unchecked.push_back(&word);
    }
    const auto *bits = previous->bits.data() + std::size_t{index} * CHUNK_WORDS;
    for (std::size_t w = 0; w < CHUNK_WORDS; ++w) {
      for (auto left = bits[w]; left != 0; left &= left - 1) {
        const auto i = static_cast<std::uint32_t>(w * 64 + static_cast<unsigned>(std::countr_zero(left)));
        const auto begin = chunk.nameBegin(i);
        const auto end = chunk.nameEnd(i);
        const bool all = std::ranges::all_of(
            unchecked, [&](const auto *word) { return findIn(data, begin, end, blobEnd, *word) != NPOS; });
        if (all && passesFilters(i)) accept(i);
      }
    }
  }

  if (from < count) {
    const Needle *driver = nullptr;
    if (!words.empty()) {
      driver = &words.front();
    } else if (plan.extensionDriver) {
      driver = &*plan.extensionDriver;
    }
    if (driver != nullptr) {
      auto i = from;
      const auto *offsets = chunk.offsets.data();
      scanAll(data, offsets[from], blobEnd, *driver, [&](std::size_t at) -> std::size_t {
        // Gallop to the record that owns this position.
        std::uint32_t step = 1;
        while (i + step < count && offsets[i + step] <= at) {
          i += step;
          step *= 2;
        }
        for (; step > 0; step /= 2) {
          if (i + step < count && offsets[i + step] <= at) i += step;
        }
        const auto end = chunk.nameEnd(i);
        const bool rest =
            words.empty() || std::ranges::all_of(words.begin() + 1, words.end(), [&](const auto &word) {
              return findIn(data, offsets[i], end, blobEnd, word) != NPOS;
            });
        if (rest && passesFilters(i)) accept(i);
        return end + 1;
      });
    } else {
      for (auto i = from; i < count; ++i) {
        if (passesFilters(i)) accept(i);
      }
    }
  }

  if (out != nullptr) {
    out->counts[index] = matched;
    out->scanned[index] = count;
  }
}

void Index::searchChunkTypo(const QueryPlan &plan, std::uint32_t index, Collector &collector) const {
  if (index >= m_chunks.size() || !m_chunks[index] || m_chunks[index]->skip) return;
  const auto &chunk = *m_chunks[index];
  const char *data = chunk.folded.data();
  const auto blobEnd = chunk.folded.size();
  const auto count = chunk.count();
  const auto *offsets = chunk.offsets.data();

  Bitmap candidates{};
  for (const auto &piece : plan.typoWords.front().pieces) {
    std::uint32_t i = 0;
    scanAll(data, 0, blobEnd, piece, [&](std::size_t at) -> std::size_t {
      while (i + 1 < count && offsets[i + 1] <= at) {
        ++i;
      }
      assign(candidates, i, true);
      return offsets[i + 1];
    });
  }

  // Exact matches keep their tier through the normal path; here only the additional ones are collected.
  for (std::size_t w = 0; w < CHUNK_WORDS; ++w) {
    for (auto left = candidates[w] & ~chunk.dead[w]; left != 0; left &= left - 1) {
      const auto i = static_cast<std::uint32_t>(w * 64 + static_cast<unsigned>(std::countr_zero(left)));
      if (plan.foldersOnly && !test(chunk.directory, i)) continue;
      const auto name = chunk.foldedName(i);
      if (!plan.extensions.empty() &&
          (test(chunk.directory, i) ||
           std::ranges::none_of(plan.extensions, [&](const auto &e) { return name.ends_with(e); }))) {
        continue;
      }
      bool exact = true;
      const bool all = std::ranges::all_of(plan.typoWords, [&](const TypoWord &word) {
        if (findIn(data, chunk.nameBegin(i), chunk.nameEnd(i), blobEnd, word.exact) != NPOS) return true;
        exact = false;
        return word.matcher && word.matcher->matches(name);
      });
      if (!all || exact || !visible(chunk, i)) continue;
      ++collector.matches;
      const auto key = plan.distance(chunk.parents[i]) |
                       rankKey(Tier::Typo, name.size(), chunk.mtimes.empty() ? 0U : chunk.mtimes[i]);
      if (key <= collector.threshold) collector.offer({key, chunk.frns[i], (index << CHUNK_BITS) | i});
    }
  }
}

/// Adds what only matches with the help of the folder names above it. Matches by name alone are left to
/// searchChunk.
void Index::searchFolders(const QueryPlan &plan, ThreadPool &pool, std::span<Collector> collectors,
                          std::stop_token stop) const {
  // Per directory: which words are in its name, and once KNOWN also in the names above it. The high half says
  // which of them are at the start of a word.
  constexpr std::uint32_t KNOWN = 1U << 15;
  constexpr unsigned AT_START = 16;
  const auto &words = plan.words;
  const auto wordCount = static_cast<std::uint32_t>(words.size());
  const std::uint32_t all = (1U << wordCount) - 1;
  const auto relaxed = std::memory_order_relaxed;

  std::vector<std::uint32_t> folders(m_directories.size());
  std::vector<Bitmap> hits(m_chunks.size() * wordCount);
  const auto searched = [&](std::size_t i) {
    return m_chunks[i] != nullptr && !m_chunks[i]->skip && !stop.stop_requested();
  };

  pool.forEach(m_chunks.size(), [&](std::size_t, std::size_t index) {
    if (!searched(index)) return;
    const auto &chunk = *m_chunks[index];
    const auto *offsets = chunk.offsets.data();
    const auto count = chunk.count();
    for (std::uint32_t w = 0; w < wordCount; ++w) {
      auto &bits = hits[index * wordCount + w];
      std::uint32_t i = 0;
      scanAll(chunk.folded.data(), 0, chunk.folded.size(), words[w], [&](std::size_t at) -> std::size_t {
        while (i + 1 < count && offsets[i + 1] <= at) {
          ++i;
        }
        assign(bits, i, true);
        return offsets[i + 1];
      });
      for (std::size_t part = 0; part < CHUNK_WORDS; ++part) {
        for (auto left = bits[part] & chunk.directory[part] & ~chunk.dead[part]; left != 0;
             left &= left - 1) {
          const auto at =
              static_cast<std::uint32_t>(part * 64 + static_cast<unsigned>(std::countr_zero(left)));
          const auto dir = m_table.get(recordNumber(chunk.frns[at])) & ~RecordTable::DIRECTORY_FLAG;
          const bool starts = startsWordIn(chunk, words[w], chunk.nameBegin(at), chunk.nameEnd(at));
          folders[dir] |= (1U << w) | (starts ? 1U << (w + AT_START) : 0U);
        }
      }
    }
  });

  // Workers may resolve the same folder at once; they all arrive at the same value.
  const auto resolve = [&](std::uint32_t dir, std::vector<std::uint32_t> &chain) {
    chain.clear();
    std::uint32_t mask = KNOWN;
    for (; dir != ROOT_DIR; dir = parentOf(dir)) {
      const auto seen = std::atomic_ref(folders[dir]).load(relaxed);
      if ((seen & KNOWN) != 0) {
        mask = seen;
        break;
      }
      chain.push_back(dir);
    }
    for (const auto part : chain | std::views::reverse) {
      mask |= std::atomic_ref(folders[part]).load(relaxed);
      std::atomic_ref(folders[part]).store(mask, relaxed);
    }
    return mask;
  };

  pool.forEach(m_chunks.size(), [&](std::size_t worker, std::size_t index) {
    if (!searched(index)) return;
    const auto &chunk = *m_chunks[index];
    const auto *bits = &hits[index * wordCount];
    auto &collector = collectors[worker];
    std::vector<std::uint32_t> chain;
    collector.refreshThreshold();

    for (std::size_t part = 0; part < CHUNK_WORDS; ++part) {
      std::uint64_t any = 0;
      std::uint64_t every = ~std::uint64_t{0};
      for (std::uint32_t w = 0; w < wordCount; ++w) {
        any |= bits[w][part];
        every &= bits[w][part];
      }
      for (auto left = any & ~every & ~chunk.dead[part]; left != 0; left &= left - 1) {
        const auto i = static_cast<std::uint32_t>(part * 64 + static_cast<unsigned>(std::countr_zero(left)));
        std::uint32_t own = 0;
        for (std::uint32_t w = 0; w < wordCount; ++w) {
          own |= static_cast<std::uint32_t>(test(bits[w], i)) << w;
        }
        if (!visible(chunk, i)) continue; // also: the folders above a detached item are not all known
        const auto begin = chunk.nameBegin(i);
        const auto end = chunk.nameEnd(i);
        const auto mtime = chunk.mtimes.empty() ? 0U : chunk.mtimes[i];
        const auto distance = plan.distance(chunk.parents[i]);
        if ((distance | rankKey(Tier::FolderWords, end - begin, mtime)) > collector.threshold) continue;
        const auto above = resolve(chunk.parents[i], chain);
        if (((own | above) & all) != all) continue;
        if (!passes(plan, chunk, i, test(chunk.directory, i))) continue;
        ++collector.matches;

        bool starts = true;
        for (std::uint32_t w = 0; w < wordCount && starts; ++w) {
          starts = ((above >> (w + AT_START)) & 1) != 0 ||
                   (((own >> w) & 1) != 0 && startsWordIn(chunk, words[w], begin, end));
        }
        const auto key =
            distance | rankKey(starts ? Tier::FolderWords : Tier::FolderSubstring, end - begin, mtime);
        if (key > collector.threshold) continue;
        collector.offer({key, chunk.frns[i], (static_cast<std::uint32_t>(index) << CHUNK_BITS) | i});
      }
    }
  });
}

/// 0 for the folder itself, 1 for those below it, 2 for all others. Empty when the folder isn't indexed.
std::vector<std::uint8_t> Index::distancesFrom(const std::string &folder) const {
  constexpr std::uint8_t BELOW = 1;
  constexpr std::uint8_t ELSEWHERE = 2;
  const auto path = foldText(folder);
  const auto root = foldText(m_options.rootName);
  if (!path.starts_with(root) || (path.size() > root.size() && path[root.size()] != '\\')) return {};

  const auto childrenOf = [&](std::uint32_t dir, auto &&fn) {
    for (auto child = m_directories[dir].firstChild; child != NONE;
         child = m_directories[child].nextSibling) {
      fn(child);
    }
  };

  std::vector<std::uint32_t> folders{ROOT_DIR}; // more than one only while a rename is half applied
  for (const auto part : std::views::split(std::string_view(path).substr(root.size()), '\\')) {
    const std::string_view name(part.begin(), part.end());
    if (name.empty()) continue;
    std::vector<std::uint32_t> next;
    for (const auto dir : folders) {
      childrenOf(dir, [&](std::uint32_t child) {
        const auto slot = m_directories[child].slot;
        if (slot != NONE && chunkOf(slot).foldedName(indexOf(slot)) == name) next.push_back(child);
      });
    }
    folders = std::move(next);
  }
  if (folders.empty()) return {};

  const bool isRoot = folders.front() == ROOT_DIR;
  std::vector<std::uint8_t> distances(m_directories.size(), isRoot ? BELOW : ELSEWHERE);
  if (!isRoot) {
    auto pending = folders;
    while (!pending.empty()) {
      const auto dir = pending.back();
      pending.pop_back();
      distances[dir] = BELOW;
      childrenOf(dir, [&](std::uint32_t child) { pending.push_back(child); });
    }
  }
  for (const auto dir : folders) {
    distances[dir] = 0;
  }
  return distances;
}

std::string Index::buildPath(std::uint32_t slot) const {
  std::vector<std::uint32_t> chain{slot};
  for (auto dir = chunkOf(slot).parents[indexOf(slot)]; dir != ROOT_DIR; dir = parentOf(dir)) {
    chain.push_back(m_directories[dir].slot);
  }
  std::string path = m_options.rootName;
  for (const auto part : chain | std::views::reverse) {
    path += '\\';
    appendOriginalName(path, chunkOf(part), indexOf(part));
  }
  return path;
}

QueryResult Index::search(const Query &query, ThreadPool &pool, SearchSession *session,
                          std::stop_token stop) const {
  QueryResult result;
  auto plan = makePlan(query);

  const auto lock = lockShared();
  if (!query.nearFolder.empty()) plan.distances = distancesFrom(query.nearFolder);
  const auto chunkCount = m_chunks.size();

  const SearchSession::MatchSet *previous = nullptr;
  std::optional<SearchSession::MatchSet> current;
  if (session != nullptr && !query.typoTolerant && !query.filesOnly && query.excludedExtensions.empty()) {
    const auto implies = [&](const SearchSession::MatchSet &set) {
      if (set.epoch != m_epoch || (set.foldersOnly && !plan.foldersOnly)) return false;
      if (!set.extensions.empty() &&
          (plan.extensions.empty() || !std::ranges::includes(set.extensions, plan.extensions))) {
        return false;
      }
      return std::ranges::all_of(set.words, [&](const auto &old) {
        return std::ranges::any_of(
            plan.words, [&](const auto &word) { return word.text().find(old) != std::string::npos; });
      });
    };
    std::uint64_t fewest = NO_THRESHOLD;
    for (const auto &set : session->m_history) {
      if (!implies(set)) continue;
      const auto total = std::ranges::fold_left(set.counts, std::uint64_t{0}, std::plus{});
      if (total < fewest) {
        fewest = total;
        previous = &set;
      }
    }
    current.emplace();
    current->extensions = plan.extensions;
    current->foldersOnly = plan.foldersOnly;
    current->epoch = m_epoch;
    for (const auto &word : plan.words) {
      current->words.push_back(word.text());
    }
    current->bits.resize(chunkCount * CHUNK_WORDS);
    current->counts.resize(chunkCount);
    current->scanned.resize(chunkCount);
  }

  std::atomic<std::uint64_t> threshold = NO_THRESHOLD;
  std::vector<Collector> collectors(pool.size());
  for (auto &collector : collectors) {
    collector.limit = query.limit;
    collector.heap.reserve(query.limit);
    collector.shared = &threshold;
  }
  std::atomic<bool> cancelled = false;
  const bool typo = query.typoTolerant && !plan.words.empty();
  pool.forEach(chunkCount, [&](std::size_t worker, std::size_t i) {
    if (cancelled.load(std::memory_order_relaxed)) return;
    if (stop.stop_requested()) {
      cancelled = true;
      return;
    }
    const auto index = static_cast<std::uint32_t>(i);
    searchChunk(plan, index, previous, current ? &*current : nullptr, collectors[worker]);
    if (typo) searchChunkTypo(plan, index, collectors[worker]);
  });
  if (cancelled) {
    result.cancelled = true;
    return result;
  }

  if (query.matchFolders && !typo && plan.words.size() > 1 && plan.words.size() <= MAX_FOLDER_WORDS) {
    // Short texts tend to have enough better matches by name.
    if (threshold > rankKey(Tier::FolderWords, 0, NEWEST)) searchFolders(plan, pool, collectors, stop);
    if (stop.stop_requested()) {
      result.cancelled = true;
      return result;
    }
  }

  std::vector<Candidate> best;
  for (const auto &collector : collectors) {
    best.insert(best.end(), collector.heap.begin(), collector.heap.end());
    result.totalMatches += collector.matches;
  }
  const auto keep = std::min<std::size_t>(best.size(), query.limit);
  std::ranges::partial_sort(best, best.begin() + static_cast<std::ptrdiff_t>(keep));
  best.resize(keep);

  result.incremental = previous != nullptr;
  result.hits.reserve(keep);
  for (const auto &candidate : best) {
    const auto &chunk = chunkOf(candidate.slot);
    const auto i = indexOf(candidate.slot);
    result.hits.push_back({.path = buildPath(candidate.slot),
                           .frn = candidate.frn,
                           .mtime = chunk.mtimes.empty() ? 0U : chunk.mtimes[i],
                           .tier = tierOf(candidate.key),
                           .isDirectory = test(chunk.directory, i)});
  }
  if (current) {
    if (session->m_history.size() == SearchSession::MAX_HISTORY) session->m_history.pop_front();
    session->m_history.push_back(std::move(*current));
  }
  return result;
}

} // namespace fidx
