#pragma once
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>
#include "usn.hpp"

namespace fidx::win {

struct Error {
  std::string what;
  std::uint32_t code = 0;
  std::string text() const;
};

template <typename T> using Result = std::expected<T, Error>;

/// Handle to an NTFS volume. Reading the MFT needs an elevated process. Without one, `walk` lists the folders
/// instead and the journal is read through its unprivileged variant, which says which files changed in which
/// folder but never gives a name.
class Volume {
public:
  static Result<Volume> open(char driveLetter);
  /// Whether `enumerate` and `createJournal` are available.
  bool elevated() const { return m_elevated; }
  Volume(Volume &&other) noexcept
      : m_handle(std::exchange(other.m_handle, nullptr)), m_letter(other.m_letter),
        m_elevated(other.m_elevated) {}
  Volume &operator=(Volume &&) = delete;
  ~Volume();

  Result<std::uint64_t> serialNumber() const;
  Result<std::uint64_t> rootFrn() const;

  /// FSCTL_QUERY_USN_JOURNAL. Fails with journalMissing() when no journal is active.
  Result<usn::JournalState> queryJournal() const;
  /// FSCTL_CREATE_USN_JOURNAL. Changes the volume, so callers must have been asked to.
  Result<void> createJournal(std::uint64_t maximumSize, std::uint64_t allocationDelta) const;

  /// FSCTL_ENUM_USN_DATA over the whole MFT, in record order. One name per file even when it has several
  /// links.
  Result<void> enumerate(const std::function<Result<void>(std::span<const std::byte>)> &onRecords) const;

  /// Lists every folder the user can read, with a few threads. `onEntries` calls are serialized; names stay
  /// valid during the call. Links and mount points are not followed.
  Result<void> walk(std::uint64_t rootFrn, std::size_t threads, std::stop_token stop,
                    const std::function<void(std::span<const Change>)> &onEntries) const;

  /// Lists one folder by its file reference number. Fails when it is gone or the user can't read it.
  Result<void> list(std::uint64_t frn, const std::function<void(std::span<const Change>)> &onEntries) const;

  /// One FSCTL_READ_USN_JOURNAL call starting at `usn`. With `wait`, blocks until something was logged.
  /// Returns the USN to continue from.
  Result<std::int64_t>
  readJournal(std::uint64_t journalId, std::int64_t usn, bool wait,
              const std::function<Result<void>(std::span<const std::byte>)> &onRecords) const;

  static bool journalMissing(const Error &error);
  /// The journal is being deleted: it can be queried and created again in a moment.
  static bool journalBusy(const Error &error);
  /// Errors after which only a new enumeration helps.
  static bool journalLost(const Error &error);

private:
  Volume(void *handle, char letter, bool elevated)
      : m_handle(handle), m_letter(letter), m_elevated(elevated) {}
  void *m_handle;
  char m_letter;
  bool m_elevated;
};

} // namespace fidx::win
