#pragma once
#include <memory>
#include <mutex>
#include "services/files-service/abstract-file-indexer.hpp"
#include "services/files-service/windows/excluded-paths.hpp"

class WinFileIndexer : public AbstractFileIndexer {
public:
  void start() override {}
  bool isAvailable() const override;
  void rebuildIndex() override {}
  void preferencesChanged(const FilePreferences &preferences) override;

  QFuture<std::vector<IndexerFileResult>> queryAsync(std::string_view query,
                                                     const IndexerQueryParams &params = {}) override;

private:
  mutable std::mutex m_settingsMutex;
  std::shared_ptr<const WinExcludedPaths> m_excludedPaths = std::make_shared<WinExcludedPaths>();
};
