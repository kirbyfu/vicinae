#include "services/explorer-search/shell-worker.hpp"
#include <QDebug>
#include <QTimer>
#include <array>
#include <chrono>
#include <string_view>
#include <exdisp.h>
#include <servprov.h>
#include <shlguid.h>
#include <shlobj.h>
#include "services/elevation/windows/win-elevation.hpp"
#include "services/explorer-search/nearby-files.hpp"
#include "utils/scoped-com.hpp"

using Microsoft::WRL::ComPtr;

namespace {

constexpr auto PREPARE_DELAY = std::chrono::milliseconds(150);
constexpr auto DIALOG_RETRY_INTERVAL = std::chrono::milliseconds(30);
constexpr int DIALOG_ATTEMPTS = 30;
constexpr auto FILE_NAME_RESTORE_DELAY = std::chrono::milliseconds(300);
constexpr UINT SELECT_ONLY_AND_SHOW = SVSI_SELECT | SVSI_DESELECTOTHERS | SVSI_ENSUREVISIBLE | SVSI_FOCUSED |
                                      SVSI_SELECTIONMARK | SVSI_NOTAKEFOCUS;

struct PidlDeleter {
  void operator()(ITEMIDLIST *pidl) const { CoTaskMemFree(pidl); }
};
using Pidl = std::unique_ptr<ITEMIDLIST, PidlDeleter>;

Pidl parsePath(const QString &path) {
  PIDLIST_ABSOLUTE pidl = nullptr;
  if (FAILED(SHParseDisplayName(path.toStdWString().c_str(), nullptr, &pidl, 0, nullptr))) { return {}; }
  return Pidl(pidl);
}

} // namespace

ShellWorker *ShellWorker::s_instance = nullptr;

ShellWorker::ShellWorker(std::function<bool()> isQuickSwitchEnabled)
    : m_isQuickSwitchEnabled(std::move(isQuickSwitchEnabled)) {}

ShellWorker::~ShellWorker() {
  if (m_foregroundHook) { UnhookWinEvent(m_foregroundHook); }
  if (s_instance == this) { s_instance = nullptr; }
  m_browser.Reset(); // before m_com
}

void ShellWorker::start() {
  m_com = std::make_unique<ScopedCom>();
  s_instance = this;
  m_foregroundHook =
      SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                      &ShellWorker::foregroundChanged, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
  if (!m_foregroundHook) { qWarning() << "Explorer search: can't watch the foreground window"; }
  handleForeground(GetForegroundWindow());
}

void CALLBACK ShellWorker::foregroundChanged(HWINEVENTHOOK, DWORD, HWND window, LONG object, LONG child,
                                             DWORD, DWORD) {
  if (s_instance && window && object == OBJID_WINDOW && child == CHILDID_SELF) {
    s_instance->handleForeground(window);
  }
}

void ShellWorker::handleForeground(HWND window) {
  if (isExplorerFrame(window)) {
    m_lastExplorer = window;
    m_switchPending = true;
    // the first call into a window takes several times longer, so get it over with before anyone types
    QTimer::singleShot(PREPARE_DELAY, this, [this, window] {
      if (GetForegroundWindow() == window) { browserFor(visibleExplorerTab(window)); }
    });
    return;
  }

  if (m_switchPending && m_isQuickSwitchEnabled()) { trySwitchDialog(window, 0); }
}

// Only the first dialog after an Explorer window is moved: coming back to it later leaves it where it is.
void ShellWorker::trySwitchDialog(HWND dialog, int attempt) {
  if (!m_switchPending || GetForegroundWindow() != dialog) { return; }

  bool const isFile = isFileDialog(dialog);

  if (!isFile && !isFolderDialog(dialog)) {
    // it comes to the front before it has its controls
    std::array<wchar_t, 16> name{};
    GetClassNameW(dialog, name.data(), static_cast<int>(name.size()));
    if (std::wstring_view(name.data()) == L"#32770" && attempt < DIALOG_ATTEMPTS) {
      QTimer::singleShot(DIALOG_RETRY_INTERVAL, this,
                         [this, dialog, attempt] { trySwitchDialog(dialog, attempt + 1); });
    }
    return;
  }

  m_switchPending = false;

  if (!IsWindow(m_lastExplorer)) { return; }

  auto const folder = explorerFolder(visibleExplorerTab(m_lastExplorer));
  if (!folder) { return; }

  bool const moved = isFile ? navigateDialog(dialog, *folder) : navigateFolderDialog(dialog, *folder);
  if (!moved) { qWarning() << "Could not move the dialog to" << *folder; }
}

void ShellWorker::findFolder(quint64 request, const ShellWindow &window) {
  emit folderFound(request, window.kind == ShellWindow::Kind::Explorer ? explorerFolder(window.tab)
                                                                       : fileDialogFolder(window.frame));
}

void ShellWorker::open(const ShellWindow &window, const QString &path, bool isDirectory) {
  bool opened = false;

  if (window.kind == ShellWindow::Kind::FileDialog) {
    opened = isDirectory ? navigateDialog(window.frame, path) : submitFileDialog(window.frame, path);
  } else {
    opened = isDirectory && navigateExplorer(window.tab, path);
    if (!opened) {
      auto const folder = NearbyFile{.path = path}.parentFolder().toStdWString();
      opened = vicinae::win::shellOpen(path.toStdWString(), nullptr, folder.c_str());
    }
  }

  if (!opened) { emit openFailed(path); }
}

bool ShellWorker::navigateDialog(HWND dialog, const QString &folder) {
  std::optional<FileNameRestore> restore;
  bool const moved = navigateFileDialog(dialog, folder, restore);

  if (moved && restore) {
    QTimer::singleShot(FILE_NAME_RESTORE_DELAY, this, [restore = *restore] { restoreFileName(restore); });
  }
  return moved;
}

void ShellWorker::requestSelection(const ShellWindow &window, const QString &path) {
  // file dialogs keep their list out of reach, in their own process
  if (window.kind != ShellWindow::Kind::Explorer) { return; }

  quint64 const request = ++m_selectionRequest;
  QMetaObject::invokeMethod(
      this,
      [this, request, window, path] {
        if (request == m_selectionRequest) { select(window, path); }
      },
      Qt::QueuedConnection);
}

void ShellWorker::select(const ShellWindow &window, const QString &path) {
  auto const view = viewFor(window.tab);
  auto const pidl = parsePath(path);
  if (view && pidl) { view->SelectItem(ILFindLastID(pidl.get()), SELECT_ONLY_AND_SHOW); }
}

std::optional<QString> ShellWorker::explorerFolder(HWND tab) {
  ComPtr<IFolderView> view;
  ComPtr<IPersistFolder2> folder;
  PIDLIST_ABSOLUTE raw = nullptr;

  if (auto const shellView = viewFor(tab); !shellView || FAILED(shellView.As(&view))) { return std::nullopt; }
  if (FAILED(view->GetFolder(IID_PPV_ARGS(&folder))) || FAILED(folder->GetCurFolder(&raw))) {
    return std::nullopt;
  }

  Pidl const pidl(raw);
  PWSTR path = nullptr;
  // fails for folders without a path, like This PC
  if (FAILED(SHGetNameFromIDList(pidl.get(), SIGDN_FILESYSPATH, &path))) { return std::nullopt; }
  auto result = QString::fromWCharArray(path);
  CoTaskMemFree(path);
  return result;
}

bool ShellWorker::navigateExplorer(HWND tab, const QString &folder) {
  auto const browser = browserFor(tab);
  auto const pidl = parsePath(folder);
  return browser && pidl && SUCCEEDED(browser->BrowseObject(pidl.get(), SBSP_SAMEBROWSER | SBSP_ABSOLUTE));
}

ComPtr<IShellView> ShellWorker::viewFor(HWND tab) {
  ComPtr<IShellView> view;
  if (auto const browser = browserFor(tab)) { browser->QueryActiveShellView(&view); }
  return view;
}

ComPtr<IShellBrowser> ShellWorker::browserFor(HWND tab) {
  HWND window = nullptr;

  if (!tab) { return nullptr; }
  if (m_browser && m_browserTab == tab && SUCCEEDED(m_browser->GetWindow(&window)) && window == tab) {
    return m_browser;
  }

  m_browser.Reset();
  m_browserTab = nullptr;

  ComPtr<IShellWindows> windows;
  long count = 0;
  if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&windows))) ||
      FAILED(windows->get_Count(&count))) {
    return nullptr;
  }

  for (long i = 0; i < count; ++i) {
    VARIANT index{};
    index.vt = VT_I4;
    index.lVal = i;
    ComPtr<IDispatch> item;
    ComPtr<IServiceProvider> services;
    ComPtr<IShellBrowser> browser;

    if (windows->Item(index, &item) != S_OK || !item || FAILED(item.As(&services))) { continue; }
    if (FAILED(services->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser)))) { continue; }
    if (FAILED(browser->GetWindow(&window)) || window != tab) { continue; }

    m_browser = browser;
    m_browserTab = tab;
    return browser;
  }

  return nullptr;
}
