#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include "scan.hpp"
#include "thread-pool.hpp"

namespace fidx {

constexpr std::uint32_t NONE = ~std::uint32_t{0};
constexpr std::uint32_t CHUNK_BITS = 14;
constexpr std::uint32_t CHUNK_CAPACITY = 1U << CHUNK_BITS;
constexpr std::size_t CHUNK_WORDS = CHUNK_CAPACITY / 64;
constexpr std::uint32_t ROOT_DIR = 0;

/// The low 48 bits of an NTFS file reference number are the MFT record number, the high 16 a reuse counter.
constexpr std::uint64_t recordNumber(std::uint64_t frn) { return frn & 0xFFFF'FFFF'FFFFULL; }

struct Record {
  std::uint64_t frn = 0;
  std::uint64_t parentFrn = 0;
  std::string_view name{}; // UTF-8 (WTF-8 for unpaired surrogates)
  std::uint32_t mtime = 0; // seconds since the Unix epoch, 0 when unknown
  bool isDirectory = false;
};

struct Change {
  enum class Kind : std::uint8_t { Upsert, Remove };
  Kind kind = Kind::Upsert;
  Record record{};
};

struct ExclusionRules {
  std::vector<std::string> paths{};       // e.g. C:\Windows\WinSxS
  std::vector<std::string> folderNames{}; // e.g. node_modules, anywhere
};

struct Query {
  std::string text{};
  bool foldersOnly = false;
  bool filesOnly = false;
  std::vector<std::string> extensions{};         // without the dot; any of them
  std::vector<std::string> excludedExtensions{}; // without the dot; none of them
  std::uint32_t limit = 250;
  /// A folder whose own items rank before those further below it, and these before everything else,
  /// e.g. C:\repos. Ignored when it isn't in the index.
  std::string nearFolder{};
  /// Words may also match the names of the folders above, as long as one matches the item's own name.
  /// `totalMatches` then leaves out those that rank too low to be returned.
  bool matchFolders = false;
  bool typoTolerant = false; // edit distance 1 (including swaps) for ASCII words of 4+ bytes
};

/// FolderWords and FolderSubstring are matches that needed the folders above, at word starts or anywhere.
enum class Tier : std::uint8_t {
  ExactName,
  ExactStem,
  Prefix,
  WordBoundary,
  FolderWords,
  Substring,
  FolderSubstring,
  Typo
};

struct Hit {
  std::string path;
  std::uint64_t frn = 0;
  std::uint32_t mtime = 0;
  Tier tier = Tier::Substring;
  bool isDirectory = false;
};

struct QueryResult {
  std::vector<Hit> hits;
  std::uint64_t totalMatches = 0;
  bool cancelled = false;
  bool incremental = false;
};

struct JournalPosition {
  std::uint64_t volumeSerial = 0;
  std::uint64_t journalId = 0;
  std::int64_t nextUsn = 0;
};

struct IndexOptions {
  std::uint64_t rootFrn = 5;
  std::string rootName = "C:";
  bool storeMtime = true;
};

struct IndexStats {
  std::uint64_t liveRecords = 0;
  std::uint64_t deadRecords = 0;
  std::uint64_t directories = 0;
  std::uint64_t chunks = 0;
  std::uint64_t skippedChunks = 0;
  std::vector<std::pair<std::string, std::size_t>> bytes; // allocated, per structure
};

struct QueryPlan;

/// Name matches of recent queries of one search box, reused when a later query can only match a subset.
class SearchSession {
public:
  void clear() { m_history.clear(); }

private:
  friend class Index;

  struct MatchSet {
    std::vector<std::string> words;
    std::vector<std::string> extensions;
    bool foldersOnly = false;
    std::uint64_t epoch = 0;
    std::vector<std::uint64_t> bits;    // CHUNK_WORDS per chunk
    std::vector<std::uint32_t> counts;  // matches per chunk
    std::vector<std::uint32_t> scanned; // records of the chunk the bits cover
  };

  static constexpr std::size_t MAX_HISTORY = 8;
  std::deque<MatchSet> m_history;
};

/// File-name index of one volume. One thread mutates (apply, setExclusions, compactStep, partitionExcluded,
/// save); any number of threads may search meanwhile.
class Index {
public:
  explicit Index(IndexOptions options = {}, ExclusionRules rules = {});
  ~Index();
  Index(const Index &) = delete;
  Index &operator=(const Index &) = delete;

  /// Applies the changes in order as one atomic step for readers. Order between parents and children is free:
  /// a record whose ancestors are not known yet stays hidden until they are.
  void apply(std::span<const Change> changes);
  void setExclusions(ExclusionRules rules);

  /// Merges one group of sparse chunks. Returns false when there is nothing worth compacting.
  bool compactStep();
  /// Moves excluded records into chunks the search skips and trims spare capacity. Meant for right after a
  /// build.
  void partitionExcluded();

  QueryResult search(const Query &query, ThreadPool &pool, SearchSession *session = nullptr,
                     std::stop_token stop = {}) const;

  std::expected<void, std::string> save(const std::filesystem::path &file,
                                        const JournalPosition &position) const;
  static std::expected<std::unique_ptr<Index>, std::string> load(const std::filesystem::path &file,
                                                                 ThreadPool &pool, JournalPosition &position);

  IndexStats stats() const;
  /// Panics (returns a description) when the internal structures disagree. For tests.
  std::string checkInvariants() const;

private:
  using Bitmap = std::array<std::uint64_t, CHUNK_WORDS>;

  struct Chunk {
    std::vector<char> folded;         // names, each followed by NUL
    std::vector<std::uint64_t> upper; // one bit per folded byte: the original was an ASCII capital
    std::vector<std::uint32_t> offsets;
    std::vector<std::uint32_t> parents; // directory ids
    std::vector<std::uint64_t> frns;
    std::vector<std::uint32_t> mtimes;
    std::vector<std::pair<std::uint16_t, std::string>> originals; // names not recoverable from folded + upper
    Bitmap directory{};
    Bitmap dead{};
    Bitmap selfHidden{}; // directories that are excluded or detached themselves
    std::uint32_t deadCount = 0;
    bool skip = false; // nothing visible inside

    std::uint32_t count() const { return static_cast<std::uint32_t>(frns.size()); }
    std::uint32_t live() const { return count() - deadCount; }
    std::size_t nameBegin(std::uint32_t i) const { return offsets[i]; }
    std::size_t nameEnd(std::uint32_t i) const { return offsets[i + 1] - 1; }
    std::string_view foldedName(std::uint32_t i) const {
      return {folded.data() + nameBegin(i), nameEnd(i) - nameBegin(i)};
    }
    bool isUpper(std::size_t at) const { return (upper[at / 64] >> (at % 64)) & 1; }
  };

  struct TrieNode {
    std::unordered_map<std::string, std::uint16_t> children;
    bool terminal = false;
  };

  struct DirState {
    static constexpr std::uint16_t OFF_TRIE = 0xFFFF;
    std::uint16_t trieNode = OFF_TRIE;
    bool excluded = false;
    bool detached = true; // some ancestor is unknown
    bool hidden() const { return excluded || detached; }
    bool operator==(const DirState &) const = default;
  };

  struct Directory {
    std::uint32_t slot = NONE; // NONE for the root and for placeholders of unknown parents
    std::uint32_t firstChild = NONE;
    std::uint32_t nextSibling = NONE;
    std::uint32_t previousSibling = NONE;
    std::uint32_t childCount = 0; // files and directories
    DirState state;
  };

  /// MFT record number -> slot, or directory id with the top bit set. Record numbers are dense, so a paged
  /// array is smaller and faster than a hash map.
  class RecordTable {
  public:
    static constexpr std::uint32_t DIRECTORY_FLAG = 0x8000'0000;
    std::uint32_t get(std::uint64_t record) const;
    void set(std::uint64_t record, std::uint32_t value);
    std::size_t bytes() const;

  private:
    static constexpr std::uint64_t PAGE_BITS = 12;
    static constexpr std::uint64_t MAX_RECORDS = std::uint64_t{1} << 32;
    using Page = std::array<std::uint32_t, std::size_t{1} << PAGE_BITS>;
    std::vector<std::unique_ptr<Page>> m_pages;
  };

  static bool test(const Bitmap &bitmap, std::uint32_t i) { return (bitmap[i / 64] >> (i % 64)) & 1; }
  static void assign(Bitmap &bitmap, std::uint32_t i, bool value) {
    const auto bit = std::uint64_t{1} << (i % 64);
    bitmap[i / 64] = value ? bitmap[i / 64] | bit : bitmap[i / 64] & ~bit;
  }

  Chunk &chunkOf(std::uint32_t slot) { return *m_chunks[slot >> CHUNK_BITS]; }
  const Chunk &chunkOf(std::uint32_t slot) const { return *m_chunks[slot >> CHUNK_BITS]; }
  static std::uint32_t indexOf(std::uint32_t slot) { return slot & (CHUNK_CAPACITY - 1); }
  std::uint32_t slotOf(std::uint32_t entry) const {
    return (entry & RecordTable::DIRECTORY_FLAG) != 0
               ? m_directories[entry & ~RecordTable::DIRECTORY_FLAG].slot
               : entry;
  }
  std::string originalName(std::uint32_t slot) const;
  void appendOriginalName(std::string &out, const Chunk &chunk, std::uint32_t i) const;
  bool visible(const Chunk &chunk, std::uint32_t i) const {
    return m_directoryHidden[chunk.parents[i]] == 0 && !test(chunk.selfHidden, i);
  }

  void upsert(const Record &record);
  void remove(std::uint64_t frn);
  void removeEntry(std::uint32_t entry);
  std::uint32_t append(const Record &record, std::uint32_t parentDir);
  static void appendName(Chunk &chunk, std::string_view name);
  static std::uint32_t copyRecord(const Chunk &from, std::uint32_t i, Chunk &to);
  std::uint32_t takeChunkIndex();
  void kill(std::uint32_t slot);
  void relocate(std::uint32_t slot, std::uint32_t newSlot);

  std::uint32_t directoryFor(std::uint64_t frn);
  std::uint32_t allocateDirectory();
  void releaseChild(std::uint32_t dir);
  void link(std::uint32_t dir, std::uint32_t parent);
  void unlink(std::uint32_t dir, std::uint32_t parent);
  std::uint32_t parentOf(std::uint32_t dir) const;
  DirState deriveState(std::uint32_t dir, std::uint32_t parent) const;
  void refreshState(std::uint32_t dir, bool fresh);
  void setState(std::uint32_t dir, const DirState &state);
  void compileRules();
  void unskipVisibleChunks();

  void searchChunk(const QueryPlan &plan, std::uint32_t index, const SearchSession::MatchSet *previous,
                   SearchSession::MatchSet *out, struct Collector &collector) const;
  void searchChunkTypo(const QueryPlan &plan, std::uint32_t index, struct Collector &collector) const;
  void searchFolders(const QueryPlan &plan, ThreadPool &pool, std::span<struct Collector> collectors,
                     std::stop_token stop) const;
  std::vector<std::uint8_t> distancesFrom(const std::string &folder) const;
  std::string buildPath(std::uint32_t slot) const;

  IndexOptions m_options;
  ExclusionRules m_rules;
  std::vector<TrieNode> m_trie;
  std::set<std::string, std::less<>> m_excludedNames;

  std::vector<std::unique_ptr<Chunk>> m_chunks;
  std::vector<std::uint32_t> m_freeChunks;
  std::uint32_t m_tail = NONE;
  RecordTable m_table;
  std::vector<Directory> m_directories;
  std::vector<std::uint8_t> m_directoryHidden; // dense copy of state.hidden() for the search loop
  std::vector<std::uint32_t> m_freeDirectories;
  std::unordered_map<std::uint64_t, std::uint32_t> m_placeholders;
  std::unordered_map<std::uint32_t, std::uint64_t> m_placeholderFrns;
  std::uint64_t m_epoch = 1; // bumped when slots are renumbered
  bool m_recheckSkipped = false;

  /// Readers pass the gate before locking so that a stream of them cannot starve the writer.
  std::shared_lock<std::shared_mutex> lockShared() const;
  std::unique_lock<std::shared_mutex> lockExclusive() const;
  mutable std::mutex m_gate;
  mutable std::shared_mutex m_mutex;
};

} // namespace fidx
