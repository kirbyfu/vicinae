#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include "everything-client.hpp"
#include "services/files-service/abstract-file-indexer.hpp"
#include "services/files-service/windows/excluded-paths.hpp"

class EverythingFileIndexer : public AbstractFileIndexer {
public:
  using ClientFactory = std::function<std::unique_ptr<EverythingClient>(const std::wstring &instanceName)>;

  explicit EverythingFileIndexer(ClientFactory connectClient = connectEverythingClient);

  void start() override {}
  void rebuildIndex() override {}
  void preferencesChanged(const FilePreferences &preferences) override;
  bool isAvailable() const override;
  std::chrono::milliseconds queryDebounce() const override { return std::chrono::milliseconds{0}; }

  QFuture<std::vector<IndexerFileResult>> queryAsync(std::string_view query,
                                                     const IndexerQueryParams &params = {}) override;

  void setInstanceName(std::wstring name);
  void setExcludedPaths(WinExcludedPaths excluded);

private:
  struct Settings {
    std::wstring instanceName;
    std::shared_ptr<const WinExcludedPaths> excludedPaths = std::make_shared<WinExcludedPaths>();
  };

  Settings settingsSnapshot() const;
  bool ensureClient(const std::wstring &instanceName) const;
  std::vector<IndexerFileResult> runQuery(const std::string &query, const IndexerQueryParams &params,
                                          const std::function<bool()> &isCanceled);

  ClientFactory m_connectClient;
  mutable std::mutex m_settingsMutex;
  Settings m_settings;
  mutable std::mutex m_mutex;
  mutable std::unique_ptr<EverythingClient> m_client;
  mutable std::wstring m_clientInstanceName;
  // last known availability, served to UI-thread callers while a query holds m_mutex
  mutable std::atomic<bool> m_available{false};
};
