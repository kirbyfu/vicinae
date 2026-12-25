#pragma once
#include <QObject>
#include <QString>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <shobjidl_core.h>
#include <wrl/client.h>
#include "services/explorer-search/shell-window.hpp"

class ScopedCom;

// Everything that calls into Explorer or a file dialog, on a thread of its own: such a call waits for the
// other program, which may be busy. All functions but the ones marked otherwise have to run on that thread.
class ShellWorker : public QObject {
  Q_OBJECT

signals:
  void folderFound(quint64 request, const std::optional<QString> &folder);
  void openFailed(const QString &path);

public:
  explicit ShellWorker(std::function<bool()> isQuickSwitchEnabled);
  ~ShellWorker() override;

  void start();

  void findFolder(quint64 request, const ShellWindow &window);

  // Folders open in the window itself. A file is opened by its program, or handed to the dialog.
  void open(const ShellWindow &window, const QString &path, bool isDirectory);

  // Any thread. Selects the item in the window's file list, unless another call came in meanwhile.
  void requestSelection(const ShellWindow &window, const QString &path);
  void cancelSelection() { ++m_selectionRequest; }

private:
  static void CALLBACK foregroundChanged(HWINEVENTHOOK hook, DWORD event, HWND window, LONG object,
                                         LONG child, DWORD thread, DWORD time);

  void handleForeground(HWND window);
  void trySwitchDialog(HWND dialog, int attempt);

  std::optional<QString> explorerFolder(HWND tab);
  bool navigateExplorer(HWND tab, const QString &folder);
  void select(const ShellWindow &window, const QString &path);
  bool navigateDialog(HWND dialog, const QString &folder);

  Microsoft::WRL::ComPtr<IShellBrowser> browserFor(HWND tab);
  Microsoft::WRL::ComPtr<IShellView> viewFor(HWND tab);

  static ShellWorker *s_instance;

  std::function<bool()> m_isQuickSwitchEnabled;
  std::atomic<quint64> m_selectionRequest = 0;
  std::unique_ptr<ScopedCom> m_com;
  HWINEVENTHOOK m_foregroundHook = nullptr;

  // finding a tab's browser asks every Explorer window, so the last one is kept
  Microsoft::WRL::ComPtr<IShellBrowser> m_browser;
  HWND m_browserTab = nullptr;

  HWND m_lastExplorer = nullptr;
  bool m_switchPending = false;
};
