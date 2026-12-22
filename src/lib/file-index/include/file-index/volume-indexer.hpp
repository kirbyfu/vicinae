#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>
#include "index.hpp"
#include "volume.hpp"

namespace fidx::win {

/// Drive letters of the fixed NTFS volumes.
std::vector<char> indexableDrives();

/// Keeps the index of one volume current from its own thread: loads the snapshot, catches up through the
/// journal, or builds the index again when that is impossible.
class VolumeIndexer {
public:
  using Log = std::function<void(const std::string &message)>;

  /// `pool` must outlive the indexer. `log` is called from the indexing thread.
  VolumeIndexer(char letter, std::filesystem::path snapshot, ExclusionRules rules, ThreadPool &pool, Log log);
  ~VolumeIndexer();
  VolumeIndexer(const VolumeIndexer &) = delete;
  VolumeIndexer &operator=(const VolumeIndexer &) = delete;

  char letter() const { return m_letter; }
  /// Null until the volume can be searched.
  std::shared_ptr<const Index> index() const;
  /// The first attempt is over, whether or not there is an index now.
  bool settled() const { return m_settled; }

  void setExclusions(ExclusionRules rules);
  void rebuild();

private:
  struct Session {
    std::shared_ptr<Index> index;
    JournalPosition position;
    bool followsJournal = true;
  };

  void run(std::stop_token stop);
  Result<Session> open(const Volume &volume, std::stop_token stop, bool ignoreSnapshot);
  Result<Session> build(const Volume &volume, std::stop_token stop);
  Result<std::uint64_t> applyChanges(const Volume &volume, Session &session,
                                     usn::JournalTranslator &translator, std::stop_token stop) const;
  /// Brings files the journal gave no name for up to date. False when interrupted.
  bool applyUnnamed(const Volume &volume, Index &index, const usn::JournalTranslator::UnnamedChanges &folders,
                    std::stop_token stop) const;
  /// Returns when stopped, when a rebuild is due, or with the error that ended it.
  Result<void> follow(const Volume &volume, Session &session, std::stop_token stop);
  void save(const Session &session) const;
  void publish(std::shared_ptr<Index> index);
  bool sleep(std::stop_token stop, std::chrono::milliseconds duration);
  bool waitForRetry(std::stop_token stop, std::chrono::milliseconds duration);

  char m_letter;
  std::filesystem::path m_snapshot;
  ThreadPool &m_pool;
  Log m_log;

  mutable std::mutex m_mutex;
  std::condition_variable_any m_wake;
  std::shared_ptr<Index> m_index;
  ExclusionRules m_rules;
  bool m_rulesChanged = false;
  bool m_rebuildRequested = false;
  std::atomic<bool> m_settled = false;
  std::jthread m_thread; // last: it uses everything above
};

} // namespace fidx::win
