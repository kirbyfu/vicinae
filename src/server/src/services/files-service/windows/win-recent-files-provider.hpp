#pragma once
#include <memory>
#include <mutex>
#include "services/files-service/abstract-recent-files-provider.hpp"
#include "services/files-service/windows/excluded-paths.hpp"

class WinRecentFilesProvider : public AbstractRecentFilesProvider {
public:
  bool isAvailable() const override { return true; }
  void preferencesChanged(const FilePreferences &preferences) override;
  QFuture<std::vector<std::filesystem::path>> listAsync(const RecentFilesParams &params) override;
  void recordAccess(const std::filesystem::path &path) override;

private:
  mutable std::mutex m_settingsMutex;
  std::shared_ptr<const WinExcludedPaths> m_excludedPaths = std::make_shared<WinExcludedPaths>();
};
