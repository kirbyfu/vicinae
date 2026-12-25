#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string_view>
#include <vector>
#include <QThreadPool>
#include <file-index/volume-indexer.hpp>
#include "services/files-service/abstract-file-indexer.hpp"
#include "services/files-service/windows/excluded-paths.hpp"

// File names of every fixed NTFS drive, held in this process and kept current through the change journals.
// Nothing is indexed until setEnabled(true).
class NativeFileIndexer : public AbstractFileIndexer {
public:
  NativeFileIndexer();
  ~NativeFileIndexer() override;

  void start() override {}
  void rebuildIndex() override;
  void preferencesChanged(const FilePreferences &preferences) override;
  void setEnabled(bool enabled);

  // Every drive has been loaded, so results are complete.
  bool isAvailable() const override;
  std::optional<KnownFile> lookUp(const std::filesystem::path &path) const override;
  bool answersInstantly() const override { return true; }
  std::chrono::milliseconds queryDebounce() const override { return std::chrono::milliseconds{0}; }

  QFuture<std::vector<IndexerFileResult>> queryAsync(std::string_view query,
                                                     const IndexerQueryParams &params = {}) override;

private:
  std::vector<IndexerFileResult> runQuery(const std::string &query, const IndexerQueryParams &params,
                                          const std::stop_token &stop,
                                          const std::function<bool()> &isCanceled) const;
  std::vector<std::shared_ptr<const fidx::Index>> indexes() const;

  mutable fidx::ThreadPool m_pool;
  std::stop_source m_nearbyQuery; // the latest one with IndexerQueryParams::nearFolder
  QThreadPool m_queries;          // of its own: the global one can be busy with slow work
  mutable std::mutex m_mutex;
  WinExcludedPaths m_excluded;
  std::vector<std::unique_ptr<fidx::win::VolumeIndexer>> m_volumes; // after m_pool: they use it
};
