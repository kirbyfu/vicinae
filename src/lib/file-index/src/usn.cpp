#include "file-index/usn.hpp"
#include <algorithm>
#include <cstring>
#include "file-index/text.hpp"

namespace fidx::usn {

namespace {

template <typename T> T readAt(std::span<const std::byte> bytes, std::size_t offset) {
  T value{};
  std::memcpy(&value, bytes.data() + offset, sizeof(T));
  return value;
}

} // namespace

std::expected<void, std::string> forEachRecord(std::span<const std::byte> buffer,
                                               const std::function<void(const UsnRecord &)> &fn) {
  while (!buffer.empty()) {
    if (buffer.size() < 8) return std::unexpected("truncated USN record header");
    const auto length = readAt<std::uint32_t>(buffer, 0);
    const auto major = readAt<std::uint16_t>(buffer, 4);
    if (length < 8 || length > buffer.size() || length % 8 != 0)
      return std::unexpected("bad USN record length");
    const auto bytes = buffer.first(length);
    buffer = buffer.subspan(length);
    if (major == 4) continue;
    if (major != 2 && major != 3) return std::unexpected("unsupported USN record version");

    const std::size_t idSize = major == 2 ? 8 : 16;
    const std::size_t tail = 8 + 2 * idSize; // where Usn starts
    const std::size_t fixed = tail + 36;
    if (length < fixed) return std::unexpected("USN record is too short");
    if (major == 3 && (readAt<std::uint64_t>(bytes, 16) != 0 || readAt<std::uint64_t>(bytes, 32) != 0)) {
      return std::unexpected("128-bit file ids (ReFS) are not supported");
    }
    UsnRecord record;
    record.frn = readAt<std::uint64_t>(bytes, 8);
    record.parentFrn = readAt<std::uint64_t>(bytes, 8 + idSize);
    record.usn = readAt<std::int64_t>(bytes, tail);
    record.timestamp = readAt<std::int64_t>(bytes, tail + 8);
    record.reasons = readAt<std::uint32_t>(bytes, tail + 16);
    record.attributes = readAt<std::uint32_t>(bytes, tail + 28);
    const std::size_t nameLength = readAt<std::uint16_t>(bytes, tail + 32);
    const std::size_t nameOffset = readAt<std::uint16_t>(bytes, tail + 34);
    if (nameLength % 2 != 0 || nameOffset % 2 != 0 || nameOffset + nameLength > length) {
      return std::unexpected("USN record name is out of bounds");
    }
    record.name = {reinterpret_cast<const char16_t *>(bytes.data() + nameOffset), nameLength / 2};
    fn(record);
  }
  return {};
}

std::uint32_t unixSeconds(std::int64_t fileTime) {
  constexpr std::int64_t TICKS_PER_SECOND = 10'000'000;
  constexpr std::int64_t EPOCH_OFFSET = 11'644'473'600;
  const auto seconds = fileTime / TICKS_PER_SECOND - EPOCH_OFFSET;
  return seconds > 0 && seconds <= 0xFFFF'FFFF ? static_cast<std::uint32_t>(seconds) : 0;
}

void JournalTranslator::add(const UsnRecord &record) {
  if (m_taken) {
    m_pending.clear();
    m_taken = false;
  }
  ++m_counters.records;

  if ((record.reasons & reason::FILE_DELETE) != 0) {
    m_openRenames.erase(record.frn);
    m_unnamed.erase(record.frn);
    m_pending.push_back({{.kind = Change::Kind::Remove, .record = {.frn = record.frn}}, {}});
    ++m_counters.removes;
    return;
  }
  if ((record.reasons & reason::HARD_LINK_CHANGE) != 0) {
    m_hardLinkChanges.push_back(record.frn);
    ++m_counters.hardLinkChanges;
    // Reasons accumulate, so a rename through the same handle still has to be applied.
    if ((record.reasons & reason::RENAME_NEW_NAME) == 0) return;
  }
  if ((record.reasons & reason::RENAME_NEW_NAME) != 0) {
    if (m_openRenames.erase(record.frn) > 0) ++m_counters.renames;
  } else if ((record.reasons & reason::RENAME_OLD_NAME) != 0) {
    m_openRenames[record.frn] = record.usn;
    return;
  }

  if (record.name.empty()) {
    m_unnamed[record.frn] = record.parentFrn;
    return;
  }

  std::string name;
  appendUtf16AsUtf8(name, record.name);
  m_pending.push_back({{.kind = Change::Kind::Upsert,
                        .record = {.frn = record.frn,
                                   .parentFrn = record.parentFrn,
                                   .mtime = (record.reasons & (reason::DATA | reason::FILE_CREATE)) != 0
                                                ? unixSeconds(record.timestamp)
                                                : 0,
                                   .isDirectory = (record.attributes & ATTRIBUTE_DIRECTORY) != 0}},
                       std::move(name)});
  ++m_counters.upserts;
}

std::span<const Change> JournalTranslator::take() {
  m_changes.clear();
  if (m_taken) return m_changes;
  m_changes.reserve(m_pending.size());
  for (auto &[change, name] : m_pending) {
    change.record.name = name;
    m_changes.push_back(change);
  }
  m_taken = true;
  return m_changes;
}

JournalTranslator::UnnamedChanges JournalTranslator::takeUnnamed() {
  UnnamedChanges folders;
  for (const auto &[frn, parent] : std::exchange(m_unnamed, {})) {
    folders[parent].push_back(frn);
  }
  return folders;
}

JournalTranslator::Counters JournalTranslator::counters() const {
  auto counters = m_counters;
  counters.unpairedOldNames = m_openRenames.size();
  return counters;
}

CatchUp planCatchUp(const JournalPosition &saved, const JournalState &journal) {
  if (saved.journalId != journal.journalId) return CatchUp::RebuildJournalReplaced;
  if (saved.nextUsn < std::max(journal.firstUsn, journal.lowestValidUsn)) return CatchUp::RebuildRecordsLost;
  if (saved.nextUsn > journal.nextUsn) return CatchUp::RebuildPositionInvalid;
  return CatchUp::Follow;
}

std::string_view describe(CatchUp decision) {
  switch (decision) {
  case CatchUp::Follow:
    return "the journal still covers the snapshot";
  case CatchUp::RebuildJournalReplaced:
    return "the journal was deleted and recreated";
  case CatchUp::RebuildRecordsLost:
    return "the journal wrapped past the snapshot";
  case CatchUp::RebuildPositionInvalid:
    return "the snapshot is ahead of the journal";
  }
  return "";
}

} // namespace fidx::usn
