#pragma once
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "index.hpp"

// Parsing and interpreting USN records. The layouts are spelled out here instead of coming from winioctl.h so
// that this half can be tested on any platform.

namespace fidx::usn {

namespace reason {
constexpr std::uint32_t DATA_OVERWRITE = 0x0000'0001;
constexpr std::uint32_t DATA_EXTEND = 0x0000'0002;
constexpr std::uint32_t DATA_TRUNCATION = 0x0000'0004;
constexpr std::uint32_t FILE_CREATE = 0x0000'0100;
constexpr std::uint32_t FILE_DELETE = 0x0000'0200;
constexpr std::uint32_t RENAME_OLD_NAME = 0x0000'1000;
constexpr std::uint32_t RENAME_NEW_NAME = 0x0000'2000;
constexpr std::uint32_t HARD_LINK_CHANGE = 0x0001'0000;
constexpr std::uint32_t CLOSE = 0x8000'0000;

constexpr std::uint32_t DATA = DATA_OVERWRITE | DATA_EXTEND | DATA_TRUNCATION;
/// What a file-name index has to hear about.
constexpr std::uint32_t NAMES =
    FILE_CREATE | FILE_DELETE | RENAME_OLD_NAME | RENAME_NEW_NAME | HARD_LINK_CHANGE;
} // namespace reason

constexpr std::uint32_t ATTRIBUTE_DIRECTORY = 0x10;

struct UsnRecord {
  std::uint64_t frn = 0;
  std::uint64_t parentFrn = 0;
  std::int64_t usn = 0;
  std::int64_t timestamp = 0; // FILETIME; 0 in enumerated records
  std::uint32_t reasons = 0;
  std::uint32_t attributes = 0;
  std::u16string_view name; // points into the buffer
};

/// Walks packed USN_RECORD_V2/V3 records (without the leading 8-byte USN / FRN of the ioctl output). V4
/// records (range tracking) carry no name and are skipped. Fails on malformed input and on 128-bit ReFS ids.
std::expected<void, std::string> forEachRecord(std::span<const std::byte> buffer,
                                               const std::function<void(const UsnRecord &)> &fn);

std::uint32_t unixSeconds(std::int64_t fileTime);

/// Turns journal records into index changes.
///
/// Reasons accumulate until the file is closed, so one create shows up several times; upserts are idempotent.
/// A rename is a RENAME_OLD_NAME record (old parent and name) followed by a RENAME_NEW_NAME record with the
/// same FRN. The index knows the old name from the FRN, so only the second one matters.
class JournalTranslator {
public:
  struct Counters {
    std::uint64_t records = 0;
    std::uint64_t upserts = 0;
    std::uint64_t removes = 0;
    std::uint64_t renames = 0;
    std::uint64_t unpairedOldNames = 0; // old name without a new one so far
    std::uint64_t hardLinkChanges = 0;
  };

  void add(const UsnRecord &record);
  /// Changes since the last call. Names stay valid until the next `add`.
  std::span<const Change> take();

  /// Files whose set of hard links changed. The record does not say whether its name was added or removed, so
  /// the caller has to look the file up.
  std::vector<std::uint64_t> takeHardLinkChanges() { return std::exchange(m_hardLinkChanges, {}); }
  /// Folder -> files whose names changed in it, for records that came without a name: the unprivileged
  /// journal never includes any. The caller has to list those folders.
  using UnnamedChanges = std::unordered_map<std::uint64_t, std::vector<std::uint64_t>>;
  UnnamedChanges takeUnnamed();
  Counters counters() const;

private:
  struct Pending {
    Change change;
    std::string name;
  };
  std::deque<Pending> m_pending;
  std::vector<Change> m_changes;
  bool m_taken = false;
  std::unordered_map<std::uint64_t, std::int64_t> m_openRenames;
  std::vector<std::uint64_t> m_hardLinkChanges;
  std::unordered_map<std::uint64_t, std::uint64_t> m_unnamed; // file -> the last folder it was seen in
  Counters m_counters;
};

struct JournalState {
  std::uint64_t journalId = 0;
  std::int64_t firstUsn = 0;
  std::int64_t nextUsn = 0;
  std::int64_t lowestValidUsn = 0;
};

enum class CatchUp : std::uint8_t {
  Follow,
  RebuildJournalReplaced,
  RebuildRecordsLost,
  RebuildPositionInvalid
};

/// Whether a snapshot can be brought up to date by reading the journal or needs a new enumeration.
CatchUp planCatchUp(const JournalPosition &saved, const JournalState &journal);
std::string_view describe(CatchUp decision);

} // namespace fidx::usn
