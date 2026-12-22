#include "file-index/index.hpp"
#include <bit>
#include <fstream>
#include <limits>
#include <optional>
#include <system_error>
#include "file-index/text.hpp"

// Layout (little endian): preamble (magic, version, header size, header checksum), header (volume, journal
// position, options, rules, directories, placeholders, one {size, checksum} per chunk), then the chunk
// payloads.

namespace fidx {

static_assert(std::endian::native == std::endian::little, "snapshots are written in native little endian");

namespace {

constexpr std::uint64_t MAGIC = 0x3158'4449'4C49'4656ULL;
constexpr std::uint64_t VERSION = 1;

constexpr std::uint64_t mix(std::uint64_t value) {
  value ^= value >> 32;
  value *= 0xD6E8'FEB8'6659'FD93ULL;
  value ^= value >> 32;
  return value;
}

/// Four independent multiply lanes; detects corruption, not tampering.
std::uint64_t checksum(std::string_view bytes) {
  constexpr std::uint64_t PRIME = 0x9E37'79B1'85EB'CA87ULL;
  std::array<std::uint64_t, 4> lanes{1, 2, 3, 4};
  std::size_t at = 0;
  for (; at + 32 <= bytes.size(); at += 32) {
    for (std::size_t lane = 0; lane < 4; ++lane) {
      std::uint64_t word = 0;
      std::memcpy(&word, bytes.data() + at + lane * 8, 8);
      lanes[lane] = std::rotl((lanes[lane] ^ word) * PRIME, 29);
    }
  }
  std::uint64_t hash = bytes.size() * PRIME;
  for (const auto lane : lanes) {
    hash = mix(hash ^ lane) * PRIME;
  }
  for (; at < bytes.size(); ++at) {
    hash = (hash ^ static_cast<unsigned char>(bytes[at])) * PRIME;
    hash = std::rotl(hash, 23);
  }
  return mix(hash);
}

class Writer {
public:
  template <typename T> void value(const T &value) {
    static_assert(std::is_trivially_copyable_v<T>);
    m_out.append(reinterpret_cast<const char *>(&value), sizeof(T));
  }
  template <typename T> void vector(const std::vector<T> &values) {
    static_assert(std::is_trivially_copyable_v<T>);
    value(static_cast<std::uint64_t>(values.size()));
    m_out.append(reinterpret_cast<const char *>(values.data()), values.size() * sizeof(T));
  }
  void text(std::string_view text) {
    value(static_cast<std::uint64_t>(text.size()));
    m_out.append(text);
  }
  std::string &out() { return m_out; }

private:
  std::string m_out;
};

class Reader {
public:
  explicit Reader(std::string_view in) : m_in(in) {}

  template <typename T> T value() {
    T value{};
    const auto bytes = take(sizeof(T));
    if (m_ok) std::memcpy(&value, bytes.data(), sizeof(T));
    return value;
  }
  template <typename T> void vector(std::vector<T> &values) {
    const auto count = value<std::uint64_t>();
    if (count > m_in.size() / sizeof(T)) {
      m_ok = false;
      return;
    }
    const auto bytes = take(count * sizeof(T));
    values.resize(count);
    if (m_ok && count > 0) std::memcpy(values.data(), bytes.data(), bytes.size());
  }
  std::string text() { return std::string(take(value<std::uint64_t>())); }
  bool done() const { return m_ok && m_in.empty(); }
  bool ok() const { return m_ok; }

private:
  std::string_view take(std::uint64_t size) {
    if (!m_ok || size > m_in.size()) {
      m_ok = false;
      return {};
    }
    const auto bytes = m_in.substr(0, size);
    m_in.remove_prefix(size);
    return bytes;
  }

  std::string_view m_in;
  bool m_ok = true;
};

struct ChunkEntry {
  std::uint64_t size = 0;
  std::uint64_t checksum = 0;
};

} // namespace

std::expected<void, std::string> Index::save(const std::filesystem::path &file,
                                             const JournalPosition &position) const {
  const auto lock = lockShared();
  const auto temporary = std::filesystem::path(file).concat(".tmp");
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out) return std::unexpected("cannot create the snapshot file");

    // Chunk payloads go first at their final offset; the header needs their checksums but not their bytes.
    const auto writeChunk = [](const Chunk &chunk) {
      Writer writer;
      writer.out().reserve(chunk.folded.size() + chunk.upper.size() * 8 + std::size_t{chunk.count()} * 21 +
                           8192);
      writer.value(chunk.directory);
      writer.value(chunk.dead);
      writer.value(chunk.selfHidden);
      writer.value(chunk.deadCount);
      writer.value(static_cast<std::uint32_t>(chunk.skip));
      writer.vector(chunk.folded);
      writer.vector(chunk.upper);
      writer.vector(chunk.offsets);
      writer.vector(chunk.parents);
      writer.vector(chunk.frns);
      writer.vector(chunk.mtimes);
      writer.value(static_cast<std::uint64_t>(chunk.originals.size()));
      for (const auto &[i, name] : chunk.originals) {
        writer.value(i);
        writer.text(name);
      }
      return std::move(writer.out());
    };

    const auto header = [&](const std::vector<ChunkEntry> &entries) {
      Writer writer;
      writer.value(position);
      writer.value(m_options.rootFrn);
      writer.text(m_options.rootName);
      writer.value(static_cast<std::uint64_t>(m_options.storeMtime));
      for (const auto *list : {&m_rules.paths, &m_rules.folderNames}) {
        writer.value(static_cast<std::uint64_t>(list->size()));
        for (const auto &rule : *list) {
          writer.text(rule);
        }
      }
      writer.vector(m_directories);
      writer.vector(m_freeDirectories);
      writer.value(static_cast<std::uint64_t>(m_placeholders.size()));
      for (const auto &[frn, dir] : m_placeholders) {
        writer.value(frn);
        writer.value(dir);
      }
      writer.value(m_tail);
      writer.vector(entries);
      return std::move(writer.out());
    };

    std::vector<ChunkEntry> entries(m_chunks.size());
    const auto headerSize = header(entries).size();
    out.seekp(static_cast<std::streamoff>(32 + headerSize));
    for (std::size_t c = 0; c < m_chunks.size(); ++c) {
      if (!m_chunks[c]) continue;
      const auto payload = writeChunk(*m_chunks[c]);
      entries[c] = {payload.size(), checksum(payload)};
      out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    const auto bytes = header(entries);
    Writer preamble;
    preamble.value(MAGIC);
    preamble.value(VERSION);
    preamble.value(static_cast<std::uint64_t>(bytes.size()));
    preamble.value(checksum(bytes));
    out.seekp(0);
    out.write(preamble.out().data(), static_cast<std::streamsize>(preamble.out().size()));
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (!out) return std::unexpected("writing the snapshot failed");
  }
  std::error_code error;
  std::filesystem::rename(temporary, file, error);
  if (error) return std::unexpected("replacing the snapshot failed: " + error.message());
  return {};
}

std::expected<std::unique_ptr<Index>, std::string> Index::load(const std::filesystem::path &file,
                                                               ThreadPool &pool, JournalPosition &position) {
  std::error_code error;
  const auto fileSize = std::filesystem::file_size(file, error);
  std::ifstream in(file, std::ios::binary);
  if (error || !in) return std::unexpected("cannot open the snapshot");

  std::string preamble(32, '\0');
  in.read(preamble.data(), 32);
  if (!in) return std::unexpected("snapshot is too short");
  Reader start(preamble);
  if (start.value<std::uint64_t>() != MAGIC) return std::unexpected("not a snapshot");
  if (start.value<std::uint64_t>() != VERSION) return std::unexpected("unsupported snapshot version");
  const auto headerSize = start.value<std::uint64_t>();
  const auto headerChecksum = start.value<std::uint64_t>();
  if (headerSize > fileSize - 32) return std::unexpected("snapshot header is truncated");
  std::string bytes(headerSize, '\0');
  in.read(bytes.data(), static_cast<std::streamsize>(headerSize));
  if (!in || checksum(bytes) != headerChecksum) return std::unexpected("snapshot header is corrupt");

  Reader header(bytes);
  const auto savedPosition = header.value<JournalPosition>();
  IndexOptions options;
  options.rootFrn = header.value<std::uint64_t>();
  options.rootName = header.text();
  options.storeMtime = header.value<std::uint64_t>() != 0;
  ExclusionRules rules;
  for (auto *list : {&rules.paths, &rules.folderNames}) {
    const auto count = header.value<std::uint64_t>();
    for (std::uint64_t i = 0; i < count && header.ok(); ++i) {
      list->push_back(header.text());
    }
  }
  auto index = std::make_unique<Index>(options, std::move(rules));
  header.vector(index->m_directories);
  header.vector(index->m_freeDirectories);
  const auto placeholders = header.value<std::uint64_t>();
  for (std::uint64_t i = 0; i < placeholders && header.ok(); ++i) {
    const auto frn = header.value<std::uint64_t>();
    const auto dir = header.value<std::uint32_t>();
    index->m_placeholders.emplace(frn, dir);
    index->m_placeholderFrns.emplace(dir, frn);
  }
  index->m_tail = header.value<std::uint32_t>();
  std::vector<ChunkEntry> entries;
  header.vector(entries);
  if (!header.done()) return std::unexpected("snapshot header is malformed");
  bytes = {};

  index->m_directoryHidden.resize(index->m_directories.size());
  for (std::size_t d = 0; d < index->m_directories.size(); ++d) {
    index->m_directoryHidden[d] = index->m_directories[d].state.hidden() ? 1 : 0;
  }

  std::vector<std::uint64_t> offsets(entries.size());
  std::uint64_t at = 32 + headerSize;
  for (std::size_t c = 0; c < entries.size(); ++c) {
    offsets[c] = at;
    if (entries[c].size > fileSize - at) return std::unexpected("snapshot is truncated");
    at += entries[c].size;
  }

  index->m_chunks.resize(entries.size());
  std::atomic<bool> corrupt = false;
  std::vector<std::ifstream> files(pool.size());
  std::vector<std::string> buffers(pool.size());
  pool.forEach(entries.size(), [&](std::size_t worker, std::size_t c) {
    if (entries[c].size == 0 || corrupt) return;
    auto &stream = files[worker];
    if (!stream.is_open()) stream.open(file, std::ios::binary);
    auto &buffer = buffers[worker];
    buffer.resize(entries[c].size);
    stream.seekg(static_cast<std::streamoff>(offsets[c]));
    stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    if (!stream || checksum(buffer) != entries[c].checksum) {
      corrupt = true;
      return;
    }
    Reader reader(buffer);
    auto chunk = std::make_unique<Chunk>();
    chunk->directory = reader.value<Bitmap>();
    chunk->dead = reader.value<Bitmap>();
    chunk->selfHidden = reader.value<Bitmap>();
    chunk->deadCount = reader.value<std::uint32_t>();
    chunk->skip = reader.value<std::uint32_t>() != 0;
    reader.vector(chunk->folded);
    reader.vector(chunk->upper);
    reader.vector(chunk->offsets);
    reader.vector(chunk->parents);
    reader.vector(chunk->frns);
    reader.vector(chunk->mtimes);
    const auto originals = reader.value<std::uint64_t>();
    for (std::uint64_t i = 0; i < originals && reader.ok(); ++i) {
      const auto slot = reader.value<std::uint16_t>();
      chunk->originals.emplace_back(slot, reader.text());
    }
    chunk->originals.shrink_to_fit();
    if (!reader.done()) {
      corrupt = true;
      return;
    }
    index->m_chunks[c] = std::move(chunk);
  });
  if (corrupt) return std::unexpected("snapshot data is corrupt");

  for (std::uint32_t c = 0; c < index->m_chunks.size(); ++c) {
    if (!index->m_chunks[c]) {
      index->m_freeChunks.push_back(c);
      continue;
    }
    const auto &chunk = *index->m_chunks[c];
    for (std::uint32_t i = 0; i < chunk.count(); ++i) {
      if (test(chunk.dead, i) || test(chunk.directory, i)) continue;
      index->m_table.set(recordNumber(chunk.frns[i]), (c << CHUNK_BITS) | i);
    }
  }
  for (std::uint32_t d = 0; d < index->m_directories.size(); ++d) {
    const auto slot = index->m_directories[d].slot;
    if (slot == NONE) continue;
    const auto frn = index->chunkOf(slot).frns[indexOf(slot)];
    index->m_table.set(recordNumber(frn), d | RecordTable::DIRECTORY_FLAG);
  }
  position = savedPosition;
  return index;
}

} // namespace fidx
