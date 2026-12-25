#include "services/explorer-search/shell-window.hpp"
#include <QDebug>
#include <array>
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>

namespace {

constexpr UINT MESSAGE_TIMEOUT_MS = 1000;
constexpr auto READY_TIMEOUT = std::chrono::seconds(3);
constexpr auto READY_POLL_INTERVAL = std::chrono::milliseconds(30);

// Control ids from dlgs.h. The modern dialog keeps the first two hidden, which tells it apart from other
// dialogs.
constexpr int LEGACY_FILE_LIST = 0x0460;     // lst1
constexpr int LEGACY_LOOK_IN_LABEL = 0x0443; // stc4
constexpr int OPEN_FILE_NAME = 0x047C;       // cmb13
constexpr int SAVE_FILE_NAME_EDIT = 0x03E9;  // an Edit in a ComboBox, Save dialogs have no cmb13
constexpr int FOLDER_NAME_EDIT = 0x0480;     // edt1, when picking a folder

// the address bar's text is "<label>: <folder>"
constexpr QStringView ADDRESS_LABEL_SEPARATOR = u": ";

bool hasClass(HWND window, std::wstring_view name) {
  std::array<wchar_t, 256> buffer{};
  int const length = GetClassNameW(window, buffer.data(), static_cast<int>(buffer.size()));
  return length > 0 && std::wstring_view(buffer.data(), static_cast<std::size_t>(length)) == name;
}

template <typename Predicate> HWND findDescendant(HWND root, const Predicate &matches) {
  struct Search {
    const Predicate &matches;
    HWND found;
  } search{matches, nullptr};

  EnumChildWindows(
      root,
      [](HWND window, LPARAM param) -> BOOL {
        auto *search = reinterpret_cast<Search *>(param); // NOLINT
        if (!search->matches(window)) { return TRUE; }
        search->found = window;
        return FALSE;
      },
      reinterpret_cast<LPARAM>(&search)); // NOLINT
  return search.found;
}

HWND findDescendantByClass(HWND root, std::wstring_view name) {
  return findDescendant(root, [&](HWND window) { return hasClass(window, name); });
}

bool send(HWND window, UINT message, WPARAM wParam, LPARAM lParam, DWORD_PTR *result = nullptr) {
  return SendMessageTimeoutW(window, message, wParam, lParam, SMTO_ABORTIFHUNG, MESSAGE_TIMEOUT_MS, result) !=
         0;
}

// GetWindowText doesn't read controls of other processes
std::optional<QString> controlText(HWND control) {
  DWORD_PTR length = 0;
  if (!control || !send(control, WM_GETTEXTLENGTH, 0, 0, &length)) { return std::nullopt; }

  std::wstring text(length + 1, L'\0');
  if (!send(control, WM_GETTEXT, text.size(), reinterpret_cast<LPARAM>(text.data()), &length)) { // NOLINT
    return std::nullopt;
  }
  text.resize(std::min<std::size_t>(length, text.size()));
  return QString::fromStdWString(text);
}

bool setControlText(HWND control, const QString &text) {
  auto const wide = text.toStdWString();
  return send(control, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(wide.c_str())); // NOLINT
}

QString addressText(HWND dialog) {
  HWND const parent = findDescendantByClass(dialog, L"Breadcrumb Parent");
  return parent ? controlText(findDescendantByClass(parent, L"ToolbarWindow32")).value_or(QString())
                : QString();
}

// Folders the address bar shows by name only, e.g. "Address: Desktop".
std::unordered_map<QString, QString> namedFolders() {
  std::unordered_map<QString, QString> folders;

  for (const auto *id : {&FOLDERID_Desktop, &FOLDERID_Documents, &FOLDERID_Pictures, &FOLDERID_Music,
                         &FOLDERID_Videos, &FOLDERID_Profile, &FOLDERID_Downloads}) {
    PWSTR path = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(*id, 0, nullptr, &path))) {
      SHFILEINFOW info{};
      if (SHGetFileInfoW(path, 0, &info, sizeof(info), SHGFI_DISPLAYNAME) != 0) {
        folders.emplace(QString::fromWCharArray(info.szDisplayName).toLower(), QString::fromWCharArray(path));
      }
    }
    CoTaskMemFree(path);
  }

  return folders;
}

// A dialog that is only just opening takes a confirmed path as the answer: it closes and hands back the
// folder it started in.
bool waitUntilReady(HWND dialog) {
  auto const deadline = std::chrono::steady_clock::now() + READY_TIMEOUT;
  while (addressText(dialog).isEmpty()) {
    if (std::chrono::steady_clock::now() >= deadline || !IsWindow(dialog)) { return false; }
    std::this_thread::sleep_for(READY_POLL_INTERVAL);
  }
  return true;
}

HWND fileNameEdit(HWND dialog) {
  if (HWND const control = GetDlgItem(dialog, OPEN_FILE_NAME)) {
    return hasClass(control, L"Edit") ? control : findDescendantByClass(control, L"Edit");
  }
  if (HWND const folder = GetDlgItem(dialog, FOLDER_NAME_EDIT); hasClass(folder, L"Edit")) { return folder; }
  return findDescendant(dialog, [](HWND window) {
    return GetDlgCtrlID(window) == SAVE_FILE_NAME_EDIT && hasClass(window, L"Edit") &&
           hasClass(GetParent(window), L"ComboBox");
  });
}

bool submit(HWND dialog, HWND edit, const QString &text) {
  if (!setControlText(edit, text)) { return false; }
  SetForegroundWindow(dialog);
  return PostMessageW(dialog, WM_COMMAND, IDOK, 0) != 0;
}

} // namespace

bool isExplorerFrame(HWND window) {
  return hasClass(window, L"CabinetWClass") || hasClass(window, L"ExploreWClass");
}

bool isFileDialog(HWND window) {
  return hasClass(window, L"#32770") && hasClass(GetDlgItem(window, LEGACY_FILE_LIST), L"ListBox") &&
         hasClass(GetDlgItem(window, LEGACY_LOOK_IN_LABEL), L"Static");
}

bool isFolderDialog(HWND window) {
  return hasClass(window, L"#32770") &&
         findDescendantByClass(window, L"SHBrowseForFolder ShellNameSpace Control") != nullptr;
}

bool isFileList(HWND window) {
  return hasClass(window, L"DirectUIHWND") && hasClass(GetParent(window), L"SHELLDLL_DefView");
}

HWND visibleExplorerTab(HWND frame) {
  return findDescendant(
      frame, [](HWND window) { return hasClass(window, L"ShellTabWindowClass") && IsWindowVisible(window); });
}

std::optional<ShellWindow> shellWindowFor(HWND frame, HWND focus) {
  if (isFileDialog(frame)) {
    return ShellWindow{.kind = ShellWindow::Kind::FileDialog, .frame = frame, .tab = nullptr};
  }
  if (!isExplorerFrame(frame)) { return std::nullopt; }

  HWND tab = focus;
  while (tab && !hasClass(tab, L"ShellTabWindowClass")) {
    tab = GetParent(tab);
  }
  if (!tab) { tab = visibleExplorerTab(frame); }
  if (!tab) { return std::nullopt; }

  return ShellWindow{.kind = ShellWindow::Kind::Explorer, .frame = frame, .tab = tab};
}

RECT visibleFrameBounds(HWND window) {
  RECT bounds{};
  if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds)))) {
    GetWindowRect(window, &bounds);
  }
  return bounds;
}

std::optional<QString> fileDialogFolder(HWND dialog) {
  static const auto NAMED_FOLDERS = namedFolders();

  QString folder = addressText(dialog);
  if (auto const label = folder.indexOf(ADDRESS_LABEL_SEPARATOR); label >= 0) {
    folder = folder.sliced(label + ADDRESS_LABEL_SEPARATOR.size());
  }
  if (folder.startsWith(QStringLiteral("\\\\")) || (folder.size() >= 3 && folder.at(1) == u':')) {
    return folder;
  }
  auto const named = NAMED_FOLDERS.find(folder.toLower());
  return named == NAMED_FOLDERS.end() ? std::nullopt : std::optional(named->second);
}

bool navigateFileDialog(HWND dialog, const QString &folder, std::optional<FileNameRestore> &restore) {
  if (!waitUntilReady(dialog)) {
    qWarning() << "File dialog never showed a folder in its address bar";
    return false;
  }

  HWND const edit = fileNameEdit(dialog);
  if (!edit) {
    qWarning() << "File dialog has no File name box";
    return false;
  }

  // when picking a folder the box names the old folder, and the dialog fills in the new one itself
  if (GetDlgCtrlID(edit) != FOLDER_NAME_EDIT) {
    restore = FileNameRestore{.edit = edit, .text = controlText(edit).value_or(QString())};
  }
  return submit(dialog, edit, folder);
}

void restoreFileName(const FileNameRestore &restore) { setControlText(restore.edit, restore.text); }

bool submitFileDialog(HWND dialog, const QString &path) {
  HWND const edit = fileNameEdit(dialog);
  return edit && submit(dialog, edit, path);
}

bool navigateFolderDialog(HWND dialog, const QString &folder) {
  DWORD processId = 0;
  GetWindowThreadProcessId(dialog, &processId);
  HANDLE const process = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_WRITE, FALSE, processId);
  if (!process) { return false; }

  // the message takes a pointer into the dialog's own process
  auto const path = folder.toStdWString();
  auto const size = (path.size() + 1) * sizeof(wchar_t);
  void *remote = VirtualAllocEx(process, nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  bool delivered = false;
  bool mayStillRead = false;

  if (remote && WriteProcessMemory(process, remote, path.c_str(), size, nullptr)) {
    delivered = send(dialog, BFFM_SETSELECTIONW, TRUE, reinterpret_cast<LPARAM>(remote)); // NOLINT
    mayStillRead = !delivered;
  }
  if (remote && !mayStillRead) { VirtualFreeEx(process, remote, 0, MEM_RELEASE); }

  CloseHandle(process);
  return delivered;
}
