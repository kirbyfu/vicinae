#pragma once
#include <QCoreApplication>
#include "services/app-service/abstract-app-db.hpp"
#include "win-app.hpp"
#include <QFileSystemWatcher>
#include <QString>
#include <QTimer>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct UwpPackageWatcher;

// App provider merging two tracks: Win32 shortcuts/registry and packaged apps (WinRT PackageManager).
class WindowsAppDatabase : public AbstractAppDatabase {
  Q_DECLARE_TR_FUNCTIONS(WindowsAppDatabase)

public:
  WindowsAppDatabase();
  ~WindowsAppDatabase() override;

  std::vector<std::filesystem::path> defaultSearchPaths() const override;
  std::vector<std::filesystem::path> searchPaths() const override;
  bool scan() override;
  void rescan(std::function<void()> done) override;

  bool launch(const AbstractApplication &exec, const std::vector<QString> &args = {}) const override;
  std::unique_ptr<QProcess> shellProcess(const QString &code) const override;
  bool launchTerminalCommand(const std::vector<QString> &cmdline,
                             const LaunchTerminalCommandOptions &opts = {}) const override;

  std::vector<AppPtr> findOpeners(const Target &target) const override;
  std::vector<AppPtr> findFileOpeners(const Target &path, bool isDirectory) const override;
  AppPtr findDefaultOpener(const Target &target) const override;
  std::vector<AppPtr> findOpenersForMime(const QString &mime) const override;
  AppPtr findDefaultOpenerForMime(const QString &mime) const override;
  AppPtr findById(const QString &id) const override;
  std::vector<AppPtr> list() const override;
  AppPtr findByClass(const QString &name) const override;
  void applyPreferences(const AppPreferences &preferences) override;

  AppPtr fileBrowser() const override;
  AppPtr genericTextEditor() const override;
  AppPtr webBrowser() const override;
  AppPtr terminalEmulator() const override;
  bool showInFileBrowser(const std::filesystem::path &path, bool select) const override;
  bool supportsOpenElevated() const override { return true; }
  bool canOpenElevated(const std::filesystem::path &path) const override;
  bool openElevated(const std::filesystem::path &path) const override;
  bool canOpenTerminalAt() const override;
  bool openTerminalAt(const std::filesystem::path &dir,
                      const AbstractApplication *terminal = nullptr) const override;
  bool openLocation(const AbstractApplication &app) const override;
  AppPtr locationOpener(const AbstractApplication &app) const override;

private:
  struct ScanOnly {}; // no watchers, for a scan on a worker thread
  explicit WindowsAppDatabase(ScanOnly);

  void scanAll();
  void scanWin32(const std::vector<std::filesystem::path> &paths); // recursive
  void scanDesktop();                                              // non-recursive
  void scanAppPaths();
  void scanPortable(); // user directories, non-recursive
  void scanUwp();
  void refreshUwpCache();
  void installWatches();
  void addShortcut(const std::filesystem::path &file);
  void addExecutable(const std::filesystem::path &exe, const QString &name, const QString &category = {});
  void addApp(std::shared_ptr<WindowsApplication> app);
  void indexAliases(const std::shared_ptr<WindowsApplication> &app);

  AppPtr appForExecutable(const std::filesystem::path &exe, const QString &name,
                          const QString &openerExtension = {}) const;
  AppPtr resolveExecutable(const std::filesystem::path &exe, const QString &name,
                           const QString &openerExtension = {}) const;

  AppPtr makeShellOpenApp(const QString &target, const std::wstring &assoc) const;
  std::vector<AppPtr> openersFor(const Target &target, const std::wstring &assoc, bool isExtension,
                                 bool isDirectory) const;

  std::vector<std::shared_ptr<WindowsApplication>> m_apps;
  std::unordered_map<QString, std::shared_ptr<WindowsApplication>> m_appsById;
  // lowercased exe target paths and AUMIDs, for findByClass
  std::unordered_map<QString, std::shared_ptr<WindowsApplication>> m_appsByAlias;
  std::unique_ptr<UwpPackageWatcher> m_uwpWatcher;
  std::vector<std::shared_ptr<WindowsApplication>> m_uwpCache;
  std::atomic<bool> m_uwpDirty = true; // set from WinRT event threads
  std::unordered_set<QString> m_watchDirs;
  std::vector<std::filesystem::path> m_extraSearchPaths;
  std::uint64_t m_scanGeneration = 0;
  bool m_rescanning = false;
  std::optional<std::function<void()>> m_nextRescan; // requested while one was running
  QFileSystemWatcher m_watcher;
  QTimer m_rescanTimer;
};
