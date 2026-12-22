#include "file-index/volume-indexer.hpp"
#include <windows.h>
#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace fidx::win {

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto POLL_INTERVAL = 500ms;
constexpr auto SAVE_INTERVAL = 10min;
constexpr auto RETRY_DELAY = 30s;
constexpr auto JOURNAL_BUSY_DELAY = 1s;
constexpr auto WALK_INTERVAL = 30min; // volumes without a journal
constexpr std::size_t WALK_THREADS = 4;
constexpr std::uint64_t JOURNAL_SIZE = 32ULL << 20;
constexpr std::uint64_t JOURNAL_DELTA = 8ULL << 20;

long long millisecondsSince(Clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

} // namespace

std::vector<char> indexableDrives() {
  std::vector<char> letters;
  const auto drives = GetLogicalDrives();
  for (int i = 0; i < 26; ++i) {
    if ((drives & (1U << i)) == 0) continue;
    const auto letter = static_cast<char>('A' + i);
    const std::wstring root = {static_cast<wchar_t>(letter), L':', L'\\'};
    if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED) continue;
    std::array<wchar_t, MAX_PATH + 1> fileSystem{};
    if (!GetVolumeInformationW(root.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fileSystem.data(),
                               static_cast<DWORD>(fileSystem.size()))) {
      continue;
    }
    if (std::wstring_view(fileSystem.data()) == L"NTFS") letters.push_back(letter);
  }
  return letters;
}

VolumeIndexer::VolumeIndexer(char letter, std::filesystem::path snapshot, ExclusionRules rules,
                             ThreadPool &pool, Log log)
    : m_letter(letter), m_snapshot(std::move(snapshot)), m_pool(pool), m_log(std::move(log)),
      m_rules(std::move(rules)), m_thread([this](std::stop_token stop) { run(std::move(stop)); }) {}

VolumeIndexer::~VolumeIndexer() = default;

std::shared_ptr<const Index> VolumeIndexer::index() const {
  const std::scoped_lock lock(m_mutex);
  return m_index;
}

void VolumeIndexer::publish(std::shared_ptr<Index> index) {
  const std::scoped_lock lock(m_mutex);
  m_index = std::move(index);
}

void VolumeIndexer::setExclusions(ExclusionRules rules) {
  {
    const std::scoped_lock lock(m_mutex);
    m_rules = std::move(rules);
    m_rulesChanged = true;
  }
  m_wake.notify_all();
}

void VolumeIndexer::rebuild() {
  {
    const std::scoped_lock lock(m_mutex);
    m_rebuildRequested = true;
  }
  m_wake.notify_all();
}

/// False when stopping. Wakes up early for new rules or a requested rebuild.
bool VolumeIndexer::sleep(std::stop_token stop, std::chrono::milliseconds duration) {
  std::unique_lock lock(m_mutex);
  m_wake.wait_for(lock, stop, duration, [&] { return m_rulesChanged || m_rebuildRequested; });
  return !stop.stop_requested();
}

/// True when a rebuild was requested, which ends the wait. New rules don't: the next attempt picks them up.
bool VolumeIndexer::waitForRetry(std::stop_token stop, std::chrono::milliseconds duration) {
  std::unique_lock lock(m_mutex);
  m_wake.wait_for(lock, stop, duration, [&] { return m_rebuildRequested; });
  return std::exchange(m_rebuildRequested, false);
}

void VolumeIndexer::save(const Session &session) const {
  if (!session.followsJournal) return; // nothing to catch up from
  if (const auto saved = session.index->save(m_snapshot, session.position); !saved) {
    m_log(std::format("{}: saving the index failed: {}", m_letter, saved.error()));
  }
}

Result<VolumeIndexer::Session> VolumeIndexer::build(const Volume &volume, std::stop_token stop) {
  const auto start = Clock::now();
  const auto serial = volume.serialNumber();
  if (!serial) return std::unexpected(serial.error());
  const auto root = volume.rootFrn();
  if (!root) return std::unexpected(root.error());

  Session session;
  auto journal = volume.queryJournal();
  if (!journal && Volume::journalMissing(journal.error())) {
    if (volume.elevated()) {
      if (const auto created = volume.createJournal(JOURNAL_SIZE, JOURNAL_DELTA); !created) {
        return std::unexpected(created.error());
      }
      journal = volume.queryJournal();
    } else {
      session.followsJournal = false;
    }
  }
  if (!journal && session.followsJournal) return std::unexpected(journal.error());

  ExclusionRules rules;
  {
    const std::scoped_lock lock(m_mutex);
    rules = m_rules;
    m_rulesChanged = false;
  }
  session.index = std::make_shared<Index>(
      IndexOptions{.rootFrn = *root, .rootName = std::string{m_letter, ':'}, .storeMtime = true},
      std::move(rules));
  // Taken before listing the files: whatever changes meanwhile is replayed from here.
  session.position.volumeSerial = *serial;
  if (journal) {
    session.position.journalId = journal->journalId;
    session.position.nextUsn = journal->nextUsn;
  }

  if (volume.elevated()) {
    usn::JournalTranslator translator;
    const auto done = volume.enumerate([&](std::span<const std::byte> records) -> Result<void> {
      if (stop.stop_requested()) return std::unexpected(Error{"interrupted"});
      // Enumerated records carry the reasons of their last change, which must not be interpreted here.
      const auto parsed = usn::forEachRecord(records, [&](usn::UsnRecord record) {
        record.reasons = 0;
        translator.add(record);
      });
      if (!parsed) return std::unexpected(Error{parsed.error()});
      session.index->apply(translator.take());
      return {};
    });
    if (!done) return std::unexpected(done.error());
  } else {
    const auto done = volume.walk(*root, WALK_THREADS, stop,
                                  [&](std::span<const Change> changes) { session.index->apply(changes); });
    if (!done) return std::unexpected(done.error());
  }
  session.index->partitionExcluded();

  m_log(std::format("{}: indexed {} files and folders in {} ms ({})", m_letter,
                    session.index->stats().liveRecords, millisecondsSince(start),
                    volume.elevated() ? "MFT" : "folder walk, not elevated"));
  return session;
}

Result<VolumeIndexer::Session> VolumeIndexer::open(const Volume &volume, std::stop_token stop,
                                                   bool ignoreSnapshot) {
  if (ignoreSnapshot) return build(volume, stop);

  const auto start = Clock::now();
  Session session;
  std::string why;
  std::error_code ec;
  if (!std::filesystem::exists(m_snapshot, ec)) {
    why = "no snapshot";
  } else if (auto loaded = Index::load(m_snapshot, m_pool, session.position); !loaded) {
    why = loaded.error();
  } else {
    const auto serial = volume.serialNumber();
    if (!serial) return std::unexpected(serial.error());
    const auto journal = volume.queryJournal();
    if (session.position.volumeSerial != *serial) {
      why = "the snapshot is of another volume";
    } else if (!journal) {
      why = journal.error().text();
    } else if (const auto decision = usn::planCatchUp(session.position, *journal);
               decision != usn::CatchUp::Follow) {
      why = usn::describe(decision);
    } else {
      session.index = std::move(*loaded);
      ExclusionRules rules;
      {
        const std::scoped_lock lock(m_mutex);
        rules = m_rules;
        m_rulesChanged = false;
      }
      session.index->setExclusions(std::move(rules));
      m_log(std::format("{}: loaded the index of {} files and folders in {} ms", m_letter,
                        session.index->stats().liveRecords, millisecondsSince(start)));
      return session;
    }
  }
  m_log(std::format("{}: building the index: {}", m_letter, why));
  return build(volume, stop);
}

bool VolumeIndexer::applyUnnamed(const Volume &volume, Index &index,
                                 const usn::JournalTranslator::UnnamedChanges &folders,
                                 std::stop_token stop) const {
  for (const auto &[folder, files] : folders) {
    if (stop.stop_requested()) return false;
    std::unordered_set<std::uint64_t> missing(files.begin(), files.end());
    std::vector<Change> changes;
    // a folder that can't be read is treated like an empty one: walking it would not have found anything
    // either
    (void)volume.list(folder, [&](std::span<const Change> entries) {
      std::ranges::copy_if(entries, std::back_inserter(changes),
                           [&](const Change &entry) { return missing.erase(entry.record.frn) > 0; });
      index.apply(changes);
    });
    // Moved on or deleted since. A later record says where to, so dropping it here is safe.
    changes.clear();
    for (const auto frn : missing) {
      changes.push_back({.kind = Change::Kind::Remove, .record = {.frn = frn}});
    }
    index.apply(changes);
  }
  return true;
}

Result<std::uint64_t> VolumeIndexer::applyChanges(const Volume &volume, Session &session,
                                                  usn::JournalTranslator &translator,
                                                  std::stop_token stop) const {
  constexpr std::size_t STEP = 1024; // keeps the exclusive lock short for concurrent searches
  std::uint64_t applied = 0;
  while (!stop.stop_requested()) {
    const auto next =
        volume.readJournal(session.position.journalId, session.position.nextUsn, false,
                           [&](std::span<const std::byte> records) -> Result<void> {
                             const auto parsed = usn::forEachRecord(
                                 records, [&](const usn::UsnRecord &record) { translator.add(record); });
                             if (!parsed) return std::unexpected(Error{parsed.error()});
                             const auto changes = translator.take();
                             for (std::size_t at = 0; at < changes.size(); at += STEP) {
                               session.index->apply(changes.subspan(at, std::min(STEP, changes.size() - at)));
                             }
                             applied += changes.size();
                             return {};
                           });
    if (!next) return std::unexpected(next.error());
    if (*next == session.position.nextUsn) break;
    const auto unnamed = translator.takeUnnamed();
    // the position only moves past what was applied, for the snapshot
    if (!applyUnnamed(volume, *session.index, unnamed, stop)) break;
    applied += unnamed.size();
    session.position.nextUsn = *next;
  }
  translator.takeHardLinkChanges(); // the index holds one name per file
  return applied;
}

Result<void> VolumeIndexer::follow(const Volume &volume, Session &session, std::stop_token stop) {
  usn::JournalTranslator translator;
  const auto started = Clock::now();
  auto lastSave = started;
  std::uint64_t unsaved = 0;

  while (true) {
    {
      std::unique_lock lock(m_mutex);
      if (m_rebuildRequested) return {};
      if (std::exchange(m_rulesChanged, false)) {
        auto rules = m_rules;
        lock.unlock();
        session.index->setExclusions(std::move(rules));
      }
    }
    if (session.followsJournal) {
      const auto applied = applyChanges(volume, session, translator, stop);
      if (!applied) return std::unexpected(applied.error());
      unsaved += *applied;
      if (*applied == 0) session.index->compactStep();
      if (unsaved > 0 && Clock::now() - lastSave > SAVE_INTERVAL) {
        save(session);
        lastSave = Clock::now();
        unsaved = 0;
      }
    } else if (Clock::now() - started > WALK_INTERVAL) {
      return {};
    }
    // first published once it is current
    publish(session.index);
    m_settled = true;

    if (!sleep(stop, POLL_INTERVAL)) {
      if (unsaved > 0) save(session);
      return {};
    }
  }
}

void VolumeIndexer::run(std::stop_token stop) {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  bool ignoreSnapshot = false;

  while (!stop.stop_requested()) {
    auto failure = [&]() -> std::optional<Error> {
      const auto volume = Volume::open(m_letter);
      if (!volume) return volume.error();
      auto session = open(*volume, stop, ignoreSnapshot);
      if (!session) return session.error();
      if (ignoreSnapshot || !std::filesystem::exists(m_snapshot)) save(*session);
      ignoreSnapshot = false;
      const auto done = follow(*volume, *session, stop);
      if (!done) return done.error();
      return std::nullopt;
    }();

    if (stop.stop_requested()) break;

    if (failure) {
      m_log(std::format("{}: {}", m_letter, failure->text()));
      if (Volume::journalBusy(*failure)) {
        ignoreSnapshot = true;
        waitForRetry(stop, JOURNAL_BUSY_DELAY);
        continue;
      }
      if (Volume::journalLost(*failure) && !std::exchange(ignoreSnapshot, true)) continue;
      m_settled = true;
      ignoreSnapshot |= waitForRetry(stop, RETRY_DELAY);
      continue;
    }

    // a requested rebuild, or a volume without a journal that is due for another walk
    ignoreSnapshot = true;
    const std::scoped_lock lock(m_mutex);
    m_rebuildRequested = false;
  }
}

} // namespace fidx::win
