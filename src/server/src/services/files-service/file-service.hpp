#pragma once
#include "services/files-service/abstract-file-indexer.hpp"
#include "services/files-service/abstract-recent-files-provider.hpp"
#include "services/root-item-manager/visit-tracker.hpp"
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#ifdef Q_OS_WIN
#include <mutex>
#include "services/files-service/windows/excluded-paths.hpp"
#endif

class FileService {

public:
  bool isAvailable() const;

  AbstractFileIndexer *indexer() const;
  AbstractRecentFilesProvider *recentFiles() const;

  void rebuildIndex();

  // Drop a superseded query with QFuture::cancelChain(): cancel() stops at the returned continuation and
  // the indexer still runs the query.
  QFuture<std::vector<IndexerFileResult>> queryAsync(std::string_view query,
                                                     const IndexerQueryParams &params = {});

  QFuture<std::vector<std::filesystem::path>> recentFilesAsync(const RecentFilesParams &params = {});
  // `query` is the search text the file was opened from, used to rank it first for that text again
  void recordAccess(const std::filesystem::path &path, std::string_view query = {});

  void preferencesChanged(const FilePreferences &preferences);
  const std::optional<std::string> &preferredTerminal() const { return m_preferredTerminal; }

  FileService();

private:
  std::vector<IndexerFileResult> applyVisitHistory(std::vector<IndexerFileResult> results,
                                                   std::string_view query,
                                                   const IndexerQueryParams &params) const;

  VisitTracker m_visits;
  std::unique_ptr<AbstractFileIndexer> m_indexer;
  std::unique_ptr<AbstractRecentFilesProvider> m_recentFiles;
  std::optional<std::string> m_preferredTerminal;
#ifdef Q_OS_WIN
  mutable std::mutex m_excludedMutex;
  std::shared_ptr<const WinExcludedPaths> m_excludedPaths = std::make_shared<WinExcludedPaths>();
#endif
};
