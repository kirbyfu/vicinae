#include "file-index/volume.hpp"
#include <windows.h>
#include <winioctl.h>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include "file-index/text.hpp"

namespace fidx::win {

static_assert(offsetof(USN_RECORD_V2, FileName) == 60 && offsetof(USN_RECORD_V3, FileName) == 76);
static_assert(offsetof(USN_RECORD_V2, Reason) == 40 && offsetof(USN_RECORD_V3, Reason) == 56);
static_assert(usn::reason::FILE_CREATE == USN_REASON_FILE_CREATE);
static_assert(usn::reason::FILE_DELETE == USN_REASON_FILE_DELETE);
static_assert(usn::reason::RENAME_OLD_NAME == USN_REASON_RENAME_OLD_NAME);
static_assert(usn::reason::RENAME_NEW_NAME == USN_REASON_RENAME_NEW_NAME);
static_assert(usn::reason::HARD_LINK_CHANGE == USN_REASON_HARD_LINK_CHANGE);
static_assert(usn::reason::CLOSE == USN_REASON_CLOSE);
static_assert(usn::ATTRIBUTE_DIRECTORY == FILE_ATTRIBUTE_DIRECTORY);

namespace {

constexpr std::size_t BUFFER_SIZE = 1024 * 1024;

std::unexpected<Error> lastError(std::string what) {
  return std::unexpected(Error{std::move(what), GetLastError()});
}

} // namespace

std::string Error::text() const {
  if (code == 0) return what;
  std::array<wchar_t, 512> message{};
  const auto length = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                     code, 0, message.data(), static_cast<DWORD>(message.size()), nullptr);
  std::string out = what + ": error " + std::to_string(code) + " ";
  appendUtf16AsUtf8(out, {reinterpret_cast<const char16_t *>(message.data()), length});
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
    out.pop_back();
  }
  if (code == ERROR_ACCESS_DENIED) out += " (run elevated)";
  return out;
}

Result<Volume> Volume::open(char driveLetter) {
  constexpr DWORD SHARE = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  const std::wstring device = {L'\\', L'\\', L'.', L'\\', static_cast<wchar_t>(driveLetter), L':'};
  const auto raw = CreateFileW(device.c_str(), GENERIC_READ, SHARE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (raw != INVALID_HANDLE_VALUE) return Volume(raw, driveLetter, true);
  if (GetLastError() != ERROR_ACCESS_DENIED) return lastError("opening the volume");

  const std::wstring root = {static_cast<wchar_t>(driveLetter), L':', L'\\'};
  const auto folder = CreateFileW(root.c_str(), FILE_TRAVERSE, SHARE, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (folder == INVALID_HANDLE_VALUE) return lastError("opening the root folder");
  return Volume(folder, driveLetter, false);
}

Volume::~Volume() {
  if (m_handle != nullptr) CloseHandle(m_handle);
}

Result<std::uint64_t> Volume::serialNumber() const {
  NTFS_VOLUME_DATA_BUFFER data{};
  DWORD bytes = 0;
  if (!DeviceIoControl(m_handle, FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0, &data, sizeof(data), &bytes,
                       nullptr)) {
    return lastError("reading NTFS volume data (is this an NTFS volume?)");
  }
  return static_cast<std::uint64_t>(data.VolumeSerialNumber.QuadPart);
}

Result<std::uint64_t> Volume::rootFrn() const {
  const std::wstring root = {static_cast<wchar_t>(m_letter), L':', L'\\'};
  const auto handle = CreateFileW(root.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return lastError("opening the root folder");
  BY_HANDLE_FILE_INFORMATION info{};
  const bool ok = GetFileInformationByHandle(handle, &info) != 0;
  const auto code = GetLastError();
  CloseHandle(handle);
  if (!ok) return std::unexpected(Error{"reading the root folder's id", code});
  return (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
}

Result<usn::JournalState> Volume::queryJournal() const {
  USN_JOURNAL_DATA_V1 data{};
  DWORD bytes = 0;
  if (!DeviceIoControl(m_handle, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &data, sizeof(data), &bytes, nullptr)) {
    return lastError("querying the USN journal");
  }
  return usn::JournalState{.journalId = data.UsnJournalID,
                           .firstUsn = data.FirstUsn,
                           .nextUsn = data.NextUsn,
                           .lowestValidUsn = data.LowestValidUsn};
}

Result<void> Volume::createJournal(std::uint64_t maximumSize, std::uint64_t allocationDelta) const {
  CREATE_USN_JOURNAL_DATA data{.MaximumSize = maximumSize, .AllocationDelta = allocationDelta};
  DWORD bytes = 0;
  if (!DeviceIoControl(m_handle, FSCTL_CREATE_USN_JOURNAL, &data, sizeof(data), nullptr, 0, &bytes,
                       nullptr)) {
    return lastError("creating the USN journal");
  }
  return {};
}

Result<void>
Volume::enumerate(const std::function<Result<void>(std::span<const std::byte>)> &onRecords) const {
  // HighUsn stays at the maximum on purpose. Capping it at the journal position taken before the enumeration
  // would leave out files touched since, and the journal pass that follows only looks at name changes.
  MFT_ENUM_DATA_V1 input{.StartFileReferenceNumber = 0,
                         .LowUsn = 0,
                         .HighUsn = std::numeric_limits<USN>::max(),
                         .MinMajorVersion = 2,
                         .MaxMajorVersion = 3};
  std::vector<std::byte> buffer(BUFFER_SIZE);
  while (true) {
    DWORD bytes = 0;
    if (!DeviceIoControl(m_handle, FSCTL_ENUM_USN_DATA, &input, sizeof(input), buffer.data(),
                         static_cast<DWORD>(buffer.size()), &bytes, nullptr)) {
      if (GetLastError() == ERROR_HANDLE_EOF) return {};
      return lastError("enumerating the MFT");
    }
    if (bytes <= sizeof(DWORDLONG)) return {};
    std::memcpy(&input.StartFileReferenceNumber, buffer.data(), sizeof(DWORDLONG));
    if (auto done = onRecords(std::span(buffer).subspan(sizeof(DWORDLONG), bytes - sizeof(DWORDLONG)));
        !done) {
      return done;
    }
  }
}

namespace {

struct Folder {
  std::wstring path; // with a trailing backslash
  std::uint64_t frn = 0;
};

/// Breadth of work shared by the walking threads. Done when nothing is queued and nobody may queue more.
class FolderQueue {
public:
  explicit FolderQueue(Folder root) { m_folders.push_back(std::move(root)); }

  std::optional<Folder> take(const std::stop_token &stop) {
    std::unique_lock lock(m_mutex);
    m_wake.wait(lock, [&] { return stop.stop_requested() || !m_folders.empty() || m_busy == 0; });
    if (stop.stop_requested() || m_folders.empty()) return std::nullopt;
    auto folder = std::move(m_folders.back()); // depth first keeps the queue short
    m_folders.pop_back();
    ++m_busy;
    return folder;
  }

  void finish(std::vector<Folder> children) {
    {
      const std::scoped_lock lock(m_mutex);
      --m_busy;
      std::ranges::move(children, std::back_inserter(m_folders));
    }
    m_wake.notify_all();
  }

  void wake() { m_wake.notify_all(); }

private:
  std::mutex m_mutex;
  std::condition_variable m_wake;
  std::vector<Folder> m_folders;
  std::size_t m_busy = 0;
};

struct Listing {
  std::vector<Change> changes;
  std::deque<std::string> names; // referenced by the changes
};

/// Closes the handle. Without `children`, the folders found are only listed.
void listFolder(HANDLE handle, const Folder &folder, std::vector<std::byte> &buffer, Listing &out,
                std::vector<Folder> *children) {
  while (GetFileInformationByHandleEx(handle, FileIdBothDirectoryInfo, buffer.data(),
                                      static_cast<DWORD>(buffer.size()))) {
    for (const auto *at = buffer.data();;) {
      const auto *entry = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO *>(at);
      const std::wstring_view name(entry->FileName, entry->FileNameLength / sizeof(wchar_t));

      if (name != L"." && name != L"..") {
        const bool isDirectory = (entry->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        // EaSize holds the reparse tag. Cloud folders have one too, but only links stand for another path.
        const bool isLink = (entry->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
                            IsReparseTagNameSurrogate(entry->EaSize);
        const auto frn = static_cast<std::uint64_t>(entry->FileId.QuadPart);

        auto &utf8 = out.names.emplace_back();
        appendUtf16AsUtf8(utf8, {reinterpret_cast<const char16_t *>(name.data()), name.size()});
        out.changes.push_back({.record = {.frn = frn,
                                          .parentFrn = folder.frn,
                                          .name = utf8,
                                          .mtime = usn::unixSeconds(entry->LastWriteTime.QuadPart),
                                          .isDirectory = isDirectory}});
        if (children != nullptr && isDirectory && !isLink) {
          std::wstring path;
          path.reserve(folder.path.size() + name.size() + 1);
          path.append(folder.path).append(name).push_back(L'\\');
          children->push_back({std::move(path), frn});
        }
      }

      if (entry->NextEntryOffset == 0) break;
      at += entry->NextEntryOffset;
    }
  }
  CloseHandle(handle);
}

} // namespace

Result<void> Volume::walk(std::uint64_t rootFrn, std::size_t threads, std::stop_token stop,
                          const std::function<void(std::span<const Change>)> &onEntries) const {
  constexpr std::size_t WALK_BUFFER = 64 * 1024;
  constexpr std::size_t BATCH = 4096;
  FolderQueue queue(
      {.path = {L'\\', L'\\', L'?', L'\\', static_cast<wchar_t>(m_letter), L':', L'\\'}, .frn = rootFrn});
  const std::stop_callback wakeOnStop(stop, [&] { queue.wake(); });
  std::mutex output;
  const auto priority = GetThreadPriority(GetCurrentThread());

  {
    std::vector<std::jthread> workers;
    for (std::size_t i = 0; i < std::max<std::size_t>(threads, 1); ++i) {
      workers.emplace_back([&] {
        SetThreadPriority(GetCurrentThread(), priority);
        std::vector<std::byte> buffer(WALK_BUFFER);
        Listing listing;
        const auto flush = [&] {
          if (!listing.changes.empty()) {
            const std::scoped_lock lock(output);
            onEntries(listing.changes);
          }
          listing.changes.clear();
          listing.names.clear();
        };
        while (auto folder = queue.take(stop)) {
          std::vector<Folder> children;
          const auto handle = CreateFileW(folder->path.c_str(), FILE_LIST_DIRECTORY,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                          OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
          // otherwise the user has no access, or it is gone in the meantime
          if (handle != INVALID_HANDLE_VALUE) listFolder(handle, *folder, buffer, listing, &children);
          queue.finish(std::move(children));
          if (listing.changes.size() >= BATCH) flush();
        }
        flush();
      });
    }
  }
  if (stop.stop_requested()) return std::unexpected(Error{"interrupted"});
  return {};
}

Result<void> Volume::list(std::uint64_t frn,
                          const std::function<void(std::span<const Change>)> &onEntries) const {
  FILE_ID_DESCRIPTOR id{.dwSize = sizeof(FILE_ID_DESCRIPTOR), .Type = FileIdType};
  id.FileId.QuadPart = static_cast<LONGLONG>(frn);
  const auto handle =
      OpenFileById(m_handle, &id, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                   nullptr, FILE_FLAG_BACKUP_SEMANTICS);
  if (handle == INVALID_HANDLE_VALUE) return lastError("opening a folder");

  constexpr std::size_t LIST_BUFFER = 64 * 1024;
  std::vector<std::byte> buffer(LIST_BUFFER);
  Listing listing;
  listFolder(handle, {.path = {}, .frn = frn}, buffer, listing, nullptr);
  onEntries(listing.changes);
  return {};
}

Result<std::int64_t>
Volume::readJournal(std::uint64_t journalId, std::int64_t usn, bool wait,
                    const std::function<Result<void>(std::span<const std::byte>)> &onRecords) const {
  READ_USN_JOURNAL_DATA_V1 input{.StartUsn = usn,
                                 .ReasonMask = usn::reason::NAMES,
                                 .ReturnOnlyOnClose = FALSE,
                                 .Timeout = 0,
                                 .BytesToWaitFor = wait ? 1ULL : 0ULL,
                                 .UsnJournalID = journalId,
                                 .MinMajorVersion = 2,
                                 .MaxMajorVersion = 3};
  std::vector<std::byte> buffer(BUFFER_SIZE);
  DWORD bytes = 0;
  const DWORD code = m_elevated ? FSCTL_READ_USN_JOURNAL : FSCTL_READ_UNPRIVILEGED_USN_JOURNAL;
  if (!DeviceIoControl(m_handle, code, &input, sizeof(input), buffer.data(),
                       static_cast<DWORD>(buffer.size()), &bytes, nullptr)) {
    return lastError("reading the USN journal");
  }
  if (bytes < sizeof(USN)) return std::unexpected(Error{"the USN journal returned no position"});
  std::int64_t next = 0;
  std::memcpy(&next, buffer.data(), sizeof(next));
  if (bytes > sizeof(USN)) {
    if (auto done = onRecords(std::span(buffer).subspan(sizeof(USN), bytes - sizeof(USN))); !done) {
      return std::unexpected(done.error());
    }
  }
  return next;
}

bool Volume::journalMissing(const Error &error) { return error.code == ERROR_JOURNAL_NOT_ACTIVE; }

bool Volume::journalBusy(const Error &error) { return error.code == ERROR_JOURNAL_DELETE_IN_PROGRESS; }

bool Volume::journalLost(const Error &error) {
  switch (error.code) {
  case ERROR_JOURNAL_ENTRY_DELETED:      // our position was overwritten
  case ERROR_JOURNAL_DELETE_IN_PROGRESS: // someone is deleting the journal
  case ERROR_JOURNAL_NOT_ACTIVE:         // it is gone
  case ERROR_INVALID_PARAMETER:          // the journal id no longer matches
    return true;
  default:
    return false;
  }
}

} // namespace fidx::win
