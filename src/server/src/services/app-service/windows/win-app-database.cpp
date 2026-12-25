#include "win-app-database.hpp"
#include "win-terminal-launch.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <shobjidl_core.h>
#include <propsys.h>
#include <initguid.h> // defines the BHID_*/PKEY_* GUIDs below in this TU
#include <shlguid.h>
#include <propkey.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Management.Deployment.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.ApplicationModel.Core.h>

#include "services/elevation/windows/win-elevation.hpp"
#include "server.hpp"
#include "utils/scoped-com.hpp"

#include <glaze/glaze.hpp>
#include <QDebug>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>
#include <array>
#include <chrono>
#include <map>
#include <mutex>
#include <ranges>
#include <string>

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

namespace {

constexpr const wchar_t *FILE_EXPLORER_CLSID = L"::{52205FD8-5DFB-447D-801A-D0B52F2E83E1}";
constexpr const wchar_t *CONHOST_DELEGATION_CLSID = L"{B23D10C0-E52E-411E-9D5B-C09FDF709C7D}";
constexpr const wchar_t *CMD_METACHARS = L"()%!^\"<>&|"; // quotes too: cmd must never enter quote mode
constexpr auto APP_PATHS_RESCAN_INTERVAL = std::chrono::minutes(5);

std::wstring toLower(std::wstring s) {
  for (auto &c : s)
    c = static_cast<wchar_t>(::towlower(c));
  return s;
}

QString toQString(const fs::path &p) { return QString::fromStdWString(p.wstring()); }

std::optional<fs::path> envPath(const wchar_t *name) {
  if (const wchar_t *value = _wgetenv(name); value && *value) return fs::path(value);
  return std::nullopt;
}

std::wstring expandEnv(const std::wstring &s) {
  std::wstring out(ExpandEnvironmentStringsW(s.c_str(), nullptr, 0), L'\0');
  const DWORD n = ExpandEnvironmentStringsW(s.c_str(), out.data(), static_cast<DWORD>(out.size()));
  if (n == 0 || n > out.size()) return s;
  out.resize(n - 1);
  return out;
}

std::optional<fs::path> knownFolder(REFKNOWNFOLDERID id) {
  PWSTR raw = nullptr;
  const HRESULT hr = SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &raw);
  std::optional<fs::path> result;
  if (SUCCEEDED(hr) && raw) result = fs::path(raw);
  if (raw) CoTaskMemFree(raw);
  return result;
}

std::vector<fs::path> desktopRoots() {
  std::vector<fs::path> roots;
  if (auto user = knownFolder(FOLDERID_Desktop)) roots.emplace_back(std::move(*user));
  if (auto common = knownFolder(FOLDERID_PublicDesktop)) roots.emplace_back(std::move(*common));
  return roots;
}

struct ShortcutInfo {
  std::optional<fs::path> target;
  QString arguments;
  QString workingDirectory;
  QString aumid;
  bool runAsAdmin = false; // the shortcut's Advanced > "Run as administrator" checkbox
  int showCmd = SW_SHOWNORMAL;
  // starting the target with these arguments does the same as opening the .lnk, as far as the link data tells
  bool describesLaunch = false;
};

// Set on shortcuts that do more than start their target: MSI-advertised ones, which may have to install it
// first, and those with a compatibility layer or a separate VDM.
constexpr DWORD LINK_ONLY_FLAGS = SLDF_HAS_DARWINID | SLDF_RUN_WITH_SHIMLAYER | SLDF_RUN_IN_SEPARATE;

// Reads the stored link data without IShellLink::Resolve, which can block on the network.
ShortcutInfo readShortcutInfo(const fs::path &lnk) {
  ShortcutInfo info;

  ComPtr<IShellLinkW> link;
  if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
    return info;
  }

  ComPtr<IPersistFile> persist;
  if (FAILED(link.As(&persist)) || FAILED(persist->Load(lnk.wstring().c_str(), STGM_READ))) { return info; }

  wchar_t buf[MAX_PATH] = {};
  WIN32_FIND_DATAW find = {};
  if (SUCCEEDED(link->GetPath(buf, MAX_PATH, &find, 0)) && buf[0] != L'\0') { info.target = fs::path(buf); }
  const bool hasTargetPath = info.target.has_value();

  if (!info.target) {
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (SUCCEEDED(link->GetIDList(&pidl)) && pidl) {
      PWSTR name = nullptr;
      if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &name)) && name) {
        info.target = fs::path(name);
      } else if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &name)) && name) {
        if (_wcsicmp(name, FILE_EXPLORER_CLSID) == 0) {
          if (auto windir = envPath(L"WINDIR")) info.target = *windir / L"explorer.exe";
        }
      }
      if (name) CoTaskMemFree(name);
      CoTaskMemFree(pidl);
    }
  }

  wchar_t args[1024] = {};
  if (SUCCEEDED(link->GetArguments(args, 1024)) && args[0] != L'\0') {
    info.arguments = QString::fromWCharArray(args).trimmed();
  }

  wchar_t dir[MAX_PATH] = {};
  if (SUCCEEDED(link->GetWorkingDirectory(dir, MAX_PATH)) && dir[0] != L'\0') {
    info.workingDirectory = QString::fromStdWString(expandEnv(dir));
  }

  ComPtr<IPropertyStore> store;
  if (SUCCEEDED(link.As(&store))) {
    PROPVARIANT value;
    PropVariantInit(&value);
    if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &value)) && value.vt == VT_LPWSTR && value.pwszVal) {
      info.aumid = QString::fromWCharArray(value.pwszVal);
    }
    PropVariantClear(&value);
  }

  // ShellExecute's "open" verb ignores this flag; only the default verb (Explorer's double click) honors it
  ComPtr<IShellLinkDataList> dataList;
  DWORD flags = 0;
  if (SUCCEEDED(link.As(&dataList)) && SUCCEEDED(dataList->GetFlags(&flags))) {
    info.runAsAdmin = (flags & SLDF_RUNAS_USER) != 0;

    if (int show = 0; SUCCEEDED(link->GetShowCmd(&show)) && show != 0) info.showCmd = show;
    WORD hotkey = 0; // the shell hands it to the window it opens
    link->GetHotkey(&hotkey);

    // a string that fills its buffer may have been cut
    const bool complete =
        wcslen(buf) < MAX_PATH - 1 && wcslen(args) < std::size(args) - 1 && wcslen(dir) < MAX_PATH - 1;
    // windows opened through a shortcut inherit its AUMID
    info.describesLaunch = hasTargetPath && complete && info.aumid.isEmpty() && hotkey == 0 &&
                           !info.runAsAdmin && (flags & LINK_ONLY_FLAGS) == 0;
  }

  return info;
}

QString shellDisplayName(const fs::path &file) {
  ComPtr<IShellItem> item;
  if (FAILED(SHCreateItemFromParsingName(file.c_str(), nullptr, IID_PPV_ARGS(&item)))) return {};
  PWSTR name = nullptr;
  if (FAILED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &name)) || !name) return {};
  QString result = QString::fromWCharArray(name);
  CoTaskMemFree(name);
  return result;
}

QString appId(const Win32ShortcutApp &app) {
  if (!app.aumid.isEmpty()) return QStringLiteral("win32:aumid:") + app.aumid.toLower();
  if (!app.program.isEmpty()) {
    QString id = QStringLiteral("win32:") + app.program.toLower();
    if (!app.arguments.isEmpty()) id += QLatin1Char(' ') + app.arguments.toLower();
    return id;
  }
  return QStringLiteral("win32:") + toQString(app.shortcut).toLower();
}

QString appId(const UrlShortcutApp &app) {
  if (!app.url.isEmpty()) return QStringLiteral("win32:") + app.url.toLower();
  return QStringLiteral("win32:") + toQString(app.shortcut).toLower();
}

QString appId(const Win32ExeApp &app) { return QStringLiteral("win32:") + toQString(app.exe).toLower(); }

QString appId(const PackagedApp &app) { return QStringLiteral("uwp:") + app.aumid.toLower(); }

QString readUrlTarget(const fs::path &url) {
  wchar_t buf[2048] = {};
  GetPrivateProfileStringW(L"InternetShortcut", L"URL", L"", buf, 2048, url.wstring().c_str());
  return QString::fromWCharArray(buf);
}

bool isGameLauncherUrl(const QString &url) {
  static constexpr std::array schemes = {"steam:",       "com.epicgames.launcher:",
                                         "goggalaxy:",   "uplay:",
                                         "ubisoft:",     "battlenet:",
                                         "origin:",      "link2ea:",
                                         "amazon-games:"};
  const QString lower = url.toLower();
  return std::ranges::any_of(schemes, [&](const char *s) { return lower.startsWith(QLatin1String(s)); });
}

bool looksLikeUninstaller(const fs::path &target) {
  return toLower(target.filename().wstring()).find(L"unins") != std::wstring::npos;
}

bool isMsiUninstall(const std::optional<fs::path> &target, const QString &arguments) {
  if (!target) return false;
  return toLower(target->filename().wstring()) == L"msiexec.exe" &&
         arguments.contains(QLatin1String("/x"), Qt::CaseInsensitive);
}

std::wstring lowerExtension(const fs::path &p) { return toLower(p.extension().wstring()); }

bool isUnderDirectory(const fs::path &p, const fs::path &dir) {
  std::wstring prefix = toLower(dir.wstring());
  if (!prefix.empty() && prefix.back() != L'\\') prefix += L'\\';
  return toLower(p.wstring()).starts_with(prefix);
}

QString exeFileDescription(const fs::path &exe) {
  DWORD ignored = 0;
  const DWORD size = GetFileVersionInfoSizeW(exe.c_str(), &ignored);
  if (!size) return {};

  std::vector<BYTE> info(size);
  if (!GetFileVersionInfoW(exe.c_str(), 0, size, info.data())) return {};

  struct LangCp {
    WORD lang;
    WORD codepage;
  };
  std::vector<LangCp> translations;
  LangCp *table = nullptr;
  UINT cb = 0;
  if (VerQueryValueW(info.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void **>(&table), &cb) &&
      table) {
    translations.assign(table, table + cb / sizeof(LangCp));
  }
  constexpr LangCp EN_US_UNICODE{0x0409, 0x04B0};
  translations.push_back(EN_US_UNICODE);

  for (const wchar_t *field : {L"FileDescription", L"ProductName"}) {
    for (const auto &t : translations) {
      wchar_t query[64];
      swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\%s", t.lang, t.codepage, field);
      wchar_t *value = nullptr;
      UINT len = 0;
      if (VerQueryValueW(info.data(), query, reinterpret_cast<void **>(&value), &len) && value && len > 1) {
        const QString name = QString::fromWCharArray(value).trimmed();
        if (!name.isEmpty()) return name;
      }
    }
  }
  return {};
}

std::optional<fs::path> readAppPathValue(HKEY appPathsKey, const std::wstring &subName) {
  HKEY sub = nullptr;
  if (RegOpenKeyExW(appPathsKey, subName.c_str(), 0, KEY_READ, &sub) != ERROR_SUCCESS) {
    return std::nullopt;
  }

  std::optional<fs::path> result;
  wchar_t buf[1024] = {};
  DWORD cb = sizeof(buf);
  DWORD type = 0;
  if (RegQueryValueExW(sub, nullptr, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &cb) == ERROR_SUCCESS &&
      (type == REG_SZ || type == REG_EXPAND_SZ)) {
    std::wstring value(buf, cb / sizeof(wchar_t));
    while (!value.empty() && (value.back() == L'\0'))
      value.pop_back();
    if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"') {
      value = value.substr(1, value.size() - 2);
    }
    if (!value.empty()) result = fs::path(expandEnv(value));
  }

  RegCloseKey(sub);
  return result;
}

std::vector<fs::path> enumerateAppPaths() {
  std::vector<fs::path> result;
  static constexpr const wchar_t *APP_PATHS_KEY = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths";

  auto readHive = [&](HKEY root, REGSAM extraSam) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, APP_PATHS_KEY, 0, KEY_READ | extraSam, &key) != ERROR_SUCCESS) return;

    for (DWORD i = 0;; ++i) {
      wchar_t nameBuf[256];
      DWORD nameLen = 256;
      const LONG r = RegEnumKeyExW(key, i, nameBuf, &nameLen, nullptr, nullptr, nullptr, nullptr);
      if (r != ERROR_SUCCESS) break;
      if (auto exe = readAppPathValue(key, std::wstring(nameBuf, nameLen))) {
        result.emplace_back(std::move(*exe));
      }
    }

    RegCloseKey(key);
  };

  readHive(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY);
  readHive(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY);
  readHive(HKEY_CURRENT_USER, 0);
  return result;
}

bool shellExecuteOpen(const std::wstring &target, const wchar_t *params = nullptr,
                      const wchar_t *workdir = nullptr, int show = SW_SHOWNORMAL) {
  return vicinae::win::shellOpen(target, params, workdir, show);
}

// Consoles take their title, font and colors from the shortcut they were started with.
bool isWindowedProgram(const fs::path &exe) {
  const DWORD_PTR type = SHGetFileInfoW(exe.c_str(), 0, nullptr, 0, SHGFI_EXETYPE);
  return HIWORD(type) != 0;
}

// Whether the shortcut's target can be started in place of the .lnk. Opening the .lnk loads every context
// menu handler registered for shortcuts into this process, which can take hundreds of milliseconds.
bool canLaunchTarget(const ShortcutInfo &info) {
  if (!info.describesLaunch || lowerExtension(*info.target) != L".exe") return false;

  std::error_code ec;
  // checking a network path that is offline would block; a missing target is left to the shell to search for
  auto onNetwork = [](const fs::path &path) { return PathIsNetworkPathW(path.c_str()) != FALSE; };
  if (onNetwork(*info.target) || !fs::is_regular_file(*info.target, ec)) return false;
  if (const fs::path dir(info.workingDirectory.toStdWString());
      !dir.empty() && (onNetwork(dir) || !fs::is_directory(dir, ec))) {
    return false;
  }
  return isWindowedProgram(*info.target);
}

bool openShortcut(const fs::path &lnk, const ShortcutInfo &info) {
  if (!canLaunchTarget(info)) {
    qInfo() << "Launching" << toQString(lnk);
    return shellExecuteOpen(lnk.wstring());
  }

  const std::wstring args = expandEnv(info.arguments.toStdWString()); // the shell does this for a .lnk only
  const std::wstring workdir = info.workingDirectory.toStdWString();
  qInfo() << "Launching" << toQString(*info.target) << "args" << info.arguments << "from" << toQString(lnk);
  return shellExecuteOpen(info.target->wstring(), args.empty() ? nullptr : args.c_str(),
                          workdir.empty() ? nullptr : workdir.c_str(), info.showCmd);
}

bool launchElevated(const std::wstring &target, const std::wstring &params, const std::wstring &workdir,
                    int show = SW_SHOWNORMAL) {
  const HINSTANCE ret =
      ShellExecuteW(nullptr, L"runas", target.c_str(), params.empty() ? nullptr : params.c_str(),
                    workdir.empty() ? nullptr : workdir.c_str(), show);
  return reinterpret_cast<INT_PTR>(ret) > 32;
}

// exe, bat and cmd register one; shortcuts get theirs from the shell link handler instead of the registry
bool hasRunAsVerb(const std::wstring &ext) {
  if (ext.empty()) return false;
  wchar_t buf[1024];
  DWORD len = 1024;
  return SUCCEEDED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_COMMAND, ext.c_str(), L"runas", buf, &len));
}

QString fromHString(const winrt::hstring &s) {
  return QString::fromWCharArray(s.c_str(), static_cast<int>(s.size()));
}

std::wstring quoteArg(const QString &arg) { return win_terminal::quoteArg(arg.toStdWString()); }

std::wstring cmdEscape(const std::wstring &s) {
  std::wstring out;
  out.reserve(s.size());
  for (const wchar_t c : s) {
    if (wcschr(CMD_METACHARS, c)) out += L'^';
    out += c;
  }
  return out;
}

std::wstring joinArgs(const std::vector<QString> &args) {
  std::wstring out;
  for (size_t i = 0; i < args.size(); ++i) {
    if (i) out += L' ';
    out += quoteArg(args[i]);
  }
  return out;
}

enum class AssocKind { Protocol, Extension, Directory };
struct Assoc {
  AssocKind kind;
  std::wstring value; // "http" for a protocol, ".txt" for an extension, "Directory" for a folder
};

std::optional<Assoc> classifyTarget(const QString &target) {
  if (target.isEmpty()) return std::nullopt;

  const int schemeSep = target.indexOf(QStringLiteral("://"));
  const bool driveLetter = target.size() >= 2 && target[1] == QLatin1Char(':') && target[0].isLetter();

  if (schemeSep > 0) {
    QString scheme = target.left(schemeSep).toLower();
    if (scheme != QStringLiteral("file")) return Assoc{AssocKind::Protocol, scheme.toStdWString()};
  } else if (!driveLetter) {
    if (const int colon = target.indexOf(QLatin1Char(':')); colon > 1) {
      return Assoc{AssocKind::Protocol, target.left(colon).toLower().toStdWString()};
    }
  }

  const fs::path path(target.toStdWString());

  // a dead UNC host can block for seconds
  std::error_code ec;
  if (!target.startsWith(QLatin1String("\\\\")) && fs::is_directory(path, ec)) {
    return Assoc{AssocKind::Directory, L"Directory"};
  }

  std::wstring ext = lowerExtension(path);
  if (ext.empty()) return std::nullopt;
  return Assoc{AssocKind::Extension, std::move(ext)};
}

// Windows associates handlers with extensions, not MIME types
std::optional<QString> extensionTargetForMime(const QString &mime) {
  const QString suffix = QMimeDatabase().mimeTypeForName(mime).preferredSuffix();
  if (suffix.isEmpty()) return std::nullopt;
  return QStringLiteral("content.") + suffix;
}

// Openers are looked up for every selected file, on the UI thread, and listing the programs for one type
// takes the shell up to 100 ms. Answers older than a minute are still used while a worker asks again.
template <typename Key, typename Value> class AssociationCache {
public:
  using Query = Value (*)(const Key &);

  explicit AssociationCache(Query query) : m_query(query) {}

  Value get(const Key &key) {
    constexpr std::chrono::minutes LIFETIME{1};
    auto const now = std::chrono::steady_clock::now();

    {
      std::scoped_lock lock(m_mutex);
      if (auto it = m_entries.find(key); it != m_entries.end()) {
        if (now - it->second.at >= LIFETIME) {
          it->second.at = now; // one refresh at a time
          QThreadPool::globalInstance()->start([this, key] {
            ScopedCom com;
            store(key, m_query(key));
          });
        }
        return it->second.value;
      }
    }

    Value value = m_query(key);
    store(key, value);
    return value;
  }

private:
  struct Entry {
    Value value;
    std::chrono::steady_clock::time_point at;
  };

  void store(const Key &key, Value value) {
    std::scoped_lock lock(m_mutex);
    m_entries.insert_or_assign(key, Entry{std::move(value), std::chrono::steady_clock::now()});
  }

  Query m_query;
  std::mutex m_mutex;
  std::map<Key, Entry> m_entries;
};

std::optional<std::wstring> queryAssocString(ASSOCSTR type, const std::wstring &assoc) {
  wchar_t buf[1024];
  DWORD len = 1024;
  if (SUCCEEDED(AssocQueryStringW(ASSOCF_NONE, type, assoc.c_str(), nullptr, buf, &len)) && len > 1) {
    return std::wstring(buf, len - 1);
  }
  return std::nullopt;
}

std::optional<std::wstring> assocQueryString(ASSOCSTR type, const std::wstring &assoc) {
  using Key = std::pair<ASSOCSTR, std::wstring>;
  // never destroyed: a refresh may still be running at exit
  static auto &cache = *new AssociationCache<Key, std::optional<std::wstring>>(
      [](const Key &key) { return queryAssocString(key.first, key.second); });
  return cache.get({type, assoc});
}

QString friendlyAppName(const std::wstring &assoc) {
  const auto name = assocQueryString(ASSOCSTR_FRIENDLYAPPNAME, assoc);
  return name ? QString::fromStdWString(*name) : QString();
}

// Programs and scripts (.exe, .bat, .cmd...) are their own handler: their open command is `"%1" %*`.
constexpr std::wstring_view SELF_HANDLER = L"%1";

bool runsItself(const std::wstring &assoc) {
  return assocQueryString(ASSOCSTR_EXECUTABLE, assoc) == SELF_HANDLER;
}

std::optional<fs::path> defaultHandlerExe(const std::wstring &assoc) {
  const auto exe = assocQueryString(ASSOCSTR_EXECUTABLE, assoc);
  if (!exe || *exe == SELF_HANDLER) return std::nullopt;
  return *exe;
}

// A scheme is registered when HKCR\<scheme> carries a "URL Protocol" value, UWP handlers included.
bool isRegisteredProtocol(const std::wstring &scheme) {
  DWORD size = 0;
  return RegGetValueW(HKEY_CLASSES_ROOT, scheme.c_str(), L"URL Protocol", RRF_RT_ANY, nullptr, nullptr,
                      &size) == ERROR_SUCCESS;
}

using ExtensionHandlers = std::vector<std::pair<fs::path, QString>>;

ExtensionHandlers queryExtensionHandlers(const std::wstring &ext, ASSOC_FILTER filter) {
  std::vector<std::pair<fs::path, QString>> result;

  ComPtr<IEnumAssocHandlers> handlers;
  if (FAILED(SHAssocEnumHandlers(ext.c_str(), filter, &handlers)) || !handlers) { return result; }

  ComPtr<IAssocHandler> handler;
  ULONG fetched = 0;
  while (handlers->Next(1, &handler, &fetched) == S_OK && fetched == 1) {
    LPWSTR path = nullptr;
    LPWSTR ui = nullptr;
    if (SUCCEEDED(handler->GetName(&path)) && path) {
      QString display;
      if (SUCCEEDED(handler->GetUIName(&ui)) && ui) display = QString::fromWCharArray(ui);
      result.emplace_back(fs::path(path), display);
    }
    if (path) CoTaskMemFree(path);
    if (ui) CoTaskMemFree(ui);
  }

  return result;
}

ExtensionHandlers enumExtensionHandlers(const std::wstring &ext, ASSOC_FILTER filter) {
  using Key = std::pair<std::wstring, ASSOC_FILTER>;
  static auto &cache = *new AssociationCache<Key, ExtensionHandlers>(
      [](const Key &key) { return queryExtensionHandlers(key.first, key.second); });
  return cache.get({ext, filter});
}

// So that the first folder or file of a common type doesn't hold up the UI either.
void preloadAssociations() {
  QThreadPool::globalInstance()->start([] {
    ScopedCom com;
    enumExtensionHandlers(L"Directory", ASSOC_FILTER_NONE);

    for (const wchar_t *ext : {L".txt", L".pdf", L".mkv", L".mp4", L".jpg", L".png", L".mp3", L".zip",
                               L".docx", L".xlsx", L".epub", L".html", L".json", L".md", L".lnk", L".exe"}) {
      assocQueryString(ASSOCSTR_EXECUTABLE, ext);
      assocQueryString(ASSOCSTR_FRIENDLYAPPNAME, ext);
      enumExtensionHandlers(ext, ASSOC_FILTER_RECOMMENDED);
    }
  });
}

ComPtr<IShellItemArray> shellItemArrayFromParsingNames(const std::vector<QString> &names) {
  std::vector<PIDLIST_ABSOLUTE> pidls;
  for (const auto &name : names) {
    ComPtr<IShellItem> item;
    if (SUCCEEDED(SHCreateItemFromParsingName(name.toStdWString().c_str(), nullptr, IID_PPV_ARGS(&item))) &&
        item) {
      PIDLIST_ABSOLUTE pidl = nullptr;
      if (SUCCEEDED(SHGetIDListFromObject(item.Get(), &pidl))) pidls.push_back(pidl);
    }
  }

  ComPtr<IShellItemArray> array;
  if (!pidls.empty()) {
    SHCreateShellItemArrayFromIDLists(static_cast<UINT>(pidls.size()),
                                      const_cast<PCIDLIST_ABSOLUTE *>(pidls.data()), &array);
  }
  for (auto *pidl : pidls)
    CoTaskMemFree(pidl);
  return array;
}

// works for packaged handlers, whose exe cannot be spawned directly
bool invokeAssocHandler(const std::wstring &ext, const QString &handlerName,
                        const std::vector<QString> &files) {
  // "Directory" handlers are not in the recommended set
  ComPtr<IEnumAssocHandlers> handlers;
  if (FAILED(SHAssocEnumHandlers(ext.c_str(), ASSOC_FILTER_NONE, &handlers)) || !handlers) { return false; }

  ComPtr<IAssocHandler> handler;
  ULONG fetched = 0;
  while (handlers->Next(1, &handler, &fetched) == S_OK && fetched == 1) {
    LPWSTR name = nullptr;
    // normalized: we store normalized paths, GetName returns the raw registry value
    const bool match =
        SUCCEEDED(handler->GetName(&name)) && name &&
        handlerName.compare(toQString(fs::path(name).lexically_normal()), Qt::CaseInsensitive) == 0;
    if (name) CoTaskMemFree(name);
    if (!match) continue;

    const auto array = shellItemArrayFromParsingNames(files);
    if (!array) return false;

    ComPtr<IDataObject> dataObject;
    if (FAILED(array->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&dataObject))) || !dataObject) {
      return false;
    }

    ComPtr<IAssocHandlerInvoker> invoker;
    if (FAILED(handler->CreateInvoker(dataObject.Get(), &invoker)) || !invoker) return false;

    return SUCCEEDED(invoker->Invoke());
  }

  return false;
}

// Packaged apps never receive argv; documents and URIs are handed over through activation.
bool activatePackaged(const std::wstring &aumid, const std::vector<QString> &files,
                      const std::vector<QString> &uris) {
  ComPtr<IApplicationActivationManager> manager;
  if (FAILED(CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&manager))) ||
      !manager) {
    return false;
  }

  bool ok = true;
  DWORD pid = 0;

  if (!files.empty()) {
    const auto array = shellItemArrayFromParsingNames(files);
    ok = array && SUCCEEDED(manager->ActivateForFile(aumid.c_str(), array.Get(), L"open", &pid));
  }

  // Protocol activation takes a single URI at a time.
  for (const auto &uri : uris) {
    const auto array = shellItemArrayFromParsingNames({uri});
    ok = array && SUCCEEDED(manager->ActivateForProtocol(aumid.c_str(), array.Get(), &pid)) && ok;
  }

  return ok;
}

std::vector<std::string> toStdStrings(const std::vector<QString> &strings) {
  return strings | std::views::transform(&QString::toStdString) | std::ranges::to<std::vector>();
}

// Handlers and packaged apps started by an elevated process are elevated too. Explorer starts this
// executable with the user's rights to make the request instead.
bool openWith(const vicinae::win::OpenWithRequest &request) {
  if (!vicinae::win::isElevatedOverDesktop()) return vicinae::win::handleOpenWith(request);

  std::string json;
  if (glz::write_json(ServerLaunchOptions{.openWith = request}, json)) return false;
  const std::wstring params = win_terminal::quoteArg(QString::fromStdString(json).toStdWString());
  return vicinae::win::shellOpen(vicinae::win::modulePath(), params.c_str());
}

bool defaultTerminalIsConhost() {
  wchar_t buf[64] = {};
  DWORD cb = sizeof(buf);
  if (RegGetValueW(HKEY_CURRENT_USER, L"Console\\%%Startup", L"DelegationTerminal", RRF_RT_REG_SZ, nullptr,
                   buf, &cb) != ERROR_SUCCESS) {
    return false;
  }
  return _wcsicmp(buf, CONHOST_DELEGATION_CLSID) == 0;
}

// SearchPathW also resolves App Execution Aliases such as wt.exe.
std::optional<fs::path> searchExecutable(const wchar_t *name) {
  wchar_t buf[MAX_PATH];
  const DWORD n = SearchPathW(nullptr, name, nullptr, MAX_PATH, buf, nullptr);
  if (n > 0 && n < MAX_PATH) return fs::path(std::wstring(buf, n));
  return std::nullopt;
}

std::optional<fs::path> explorerPath() {
  if (auto windir = envPath(L"WINDIR")) return *windir / L"explorer.exe";
  return searchExecutable(L"explorer.exe");
}

bool isExplorer(const fs::path &exe) { return _wcsicmp(exe.filename().c_str(), L"explorer.exe") == 0; }

struct DirectoryHandler {
  fs::path exe;
  std::wstring assoc;
};

// Replacement file managers register themselves as the default verb of the Directory class
// (or of the broader Folder class). Windows has no dedicated "default file manager" setting.
std::optional<DirectoryHandler> defaultDirectoryHandler() {
  for (const auto *assoc : {L"Directory", L"Folder"}) {
    if (auto exe = defaultHandlerExe(assoc)) return DirectoryHandler{std::move(*exe), assoc};
  }
  return std::nullopt;
}

bool explorerIsDefault() {
  const auto handler = defaultDirectoryHandler();
  return !handler || isExplorer(handler->exe);
}

// Network locations are left out: checking or opening one that is offline would block the caller.
bool isLocalDirectory(const QString &target) {
  const fs::path path(target.toStdWString());
  std::error_code ec;
  return path.is_absolute() && !PathIsNetworkPathW(path.c_str()) && fs::is_directory(path, ec);
}

bool shellOpenDirectory(const QString &target) {
  fs::path dir(target.toStdWString());
  dir.make_preferred();
  dir /= L""; // the trailing separator keeps "C:\foo" from opening a C:\foo.exe next to it
  return shellExecuteOpen(dir.wstring());
}

} // namespace

bool vicinae::win::handleOpenWith(const OpenWithRequest &request) {
  ScopedCom com;
  auto toQStrings = [](const std::vector<std::string> &strings) {
    return strings | std::views::transform(&QString::fromStdString) | std::ranges::to<std::vector>();
  };
  if (!request.aumid.empty()) {
    return activatePackaged(QString::fromStdString(request.aumid).toStdWString(), toQStrings(request.files),
                            toQStrings(request.uris));
  }
  return invokeAssocHandler(QString::fromStdString(request.extension).toStdWString(),
                            QString::fromStdString(request.handler), toQStrings(request.files));
}

struct UwpPackageWatcher {
  winrt::Windows::ApplicationModel::PackageCatalog catalog{nullptr};
  winrt::Windows::ApplicationModel::PackageCatalog::PackageInstalling_revoker installing;
  winrt::Windows::ApplicationModel::PackageCatalog::PackageUninstalling_revoker uninstalling;
  winrt::Windows::ApplicationModel::PackageCatalog::PackageUpdating_revoker updating;
};

WindowsAppDatabase::WindowsAppDatabase() {
  connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { Q_EMIT changed(); });

  preloadAssociations();
  scan();

  m_rescanTimer.setInterval(APP_PATHS_RESCAN_INTERVAL);
  connect(&m_rescanTimer, &QTimer::timeout, this, [this] { Q_EMIT changed(); });
  m_rescanTimer.start();

  using namespace winrt::Windows::ApplicationModel;
  try {
    auto watcher = std::make_unique<UwpPackageWatcher>();
    watcher->catalog = PackageCatalog::OpenForCurrentUser();
    // progress events fire repeatedly; only rescan on completion
    auto handler = [this](const auto &, const auto &args) {
      if (args.IsComplete()) {
        m_uwpDirty.store(true);
        Q_EMIT changed();
      }
    };
    watcher->installing = watcher->catalog.PackageInstalling(winrt::auto_revoke, handler);
    watcher->uninstalling = watcher->catalog.PackageUninstalling(winrt::auto_revoke, handler);
    watcher->updating = watcher->catalog.PackageUpdating(winrt::auto_revoke, handler);
    m_uwpWatcher = std::move(watcher);
  } catch (const winrt::hresult_error &e) {
    qWarning() << "[win-app-db] package watcher unavailable:" << fromHString(e.message());
  }
}

WindowsAppDatabase::WindowsAppDatabase(ScanOnly) {}

WindowsAppDatabase::~WindowsAppDatabase() { m_uwpWatcher.reset(); }

std::vector<fs::path> WindowsAppDatabase::defaultSearchPaths() const {
  std::vector<fs::path> paths;
  // the Start Menu roots rather than their Programs subfolders: installers also drop shortcuts directly there
  if (auto common = knownFolder(FOLDERID_CommonStartMenu)) paths.emplace_back(std::move(*common));
  if (auto user = knownFolder(FOLDERID_StartMenu)) paths.emplace_back(std::move(*user));
  return paths;
}

std::vector<fs::path> WindowsAppDatabase::searchPaths() const {
  std::vector<fs::path> paths = m_extraSearchPaths;
  auto defaults = defaultSearchPaths();
  paths.insert(paths.end(), defaults.begin(), defaults.end());
  return paths;
}

void WindowsAppDatabase::addApp(std::shared_ptr<WindowsApplication> app) {
  if (!app || m_appsById.contains(app->id())) return;
  for (const auto &action : app->actions()) {
    m_appsById.emplace(action->id(), std::static_pointer_cast<WindowsApplication>(action));
  }
  m_appsById.emplace(app->id(), app);
  indexAliases(app);
  m_apps.emplace_back(std::move(app));
}

void WindowsAppDatabase::indexAliases(const std::shared_ptr<WindowsApplication> &app) {
  auto add = [&](const QString &alias) {
    if (!alias.isEmpty()) m_appsByAlias.try_emplace(alias.toLower(), app);
  };
  match(
      app->kind(),
      [&](const Win32ShortcutApp &s) {
        add(s.aumid);
        add(s.program);
        add(QFileInfo(s.program).fileName());
      },
      [&](const Win32ExeApp &e) {
        add(toQString(e.exe));
        add(toQString(e.exe.filename()));
      },
      [&](const PackagedApp &p) { add(p.aumid); }, [](const auto &) {});
}

void WindowsAppDatabase::addShortcut(const fs::path &file) {
  const std::wstring ext = lowerExtension(file);
  if (ext != L".lnk" && ext != L".url" && ext != L".appref-ms") return;
  if (looksLikeUninstaller(file)) return;

  WindowsApplication::Data data;

  if (ext == L".url") {
    UrlShortcutApp link{file, readUrlTarget(file)};
    data.id = appId(link);
    if (isGameLauncherUrl(link.url)) {
      data.category = QStringLiteral("Game");
    } else if (link.url.startsWith(QLatin1String("http://"), Qt::CaseInsensitive) ||
               link.url.startsWith(QLatin1String("https://"), Qt::CaseInsensitive)) {
      data.category = QStringLiteral("Link");
    }
    data.kind = std::move(link);
  } else {
    ShortcutInfo info;
    if (ext == L".lnk") {
      info = readShortcutInfo(file);
      if (info.target && looksLikeUninstaller(*info.target)) return;
      if (isMsiUninstall(info.target, info.arguments)) return;
      if (!info.aumid.isEmpty() && m_appsById.contains(appId(PackagedApp{info.aumid}))) return;
    }
    const QString program = info.target ? toQString(*info.target) : QString();
    Win32ShortcutApp shortcut{file, program, info.arguments, info.workingDirectory, info.aumid};
    shortcut.runAsAdmin = info.runAsAdmin;
    data.id = appId(shortcut);
    data.kind = std::move(shortcut);
  }

  const QString display = shellDisplayName(file);
  data.displayName = display.isEmpty() ? toQString(file.stem()) : display;

  addApp(std::make_shared<WindowsApplication>(std::move(data)));
}

void WindowsAppDatabase::scanWin32(const std::vector<fs::path> &paths) {
  for (const auto &root : paths) {
    std::error_code ec;
    if (!fs::is_directory(root, ec)) continue;

    m_watchDirs.insert(toQString(root));

    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    if (ec) continue;

    for (; it != end; it.increment(ec)) {
      if (ec) {
        ec.clear();
        continue;
      }
      if (it->is_directory(ec)) {
        m_watchDirs.insert(toQString(it->path()));
      } else if (it->is_regular_file(ec)) {
        addShortcut(it->path());
      }
    }
  }
}

void WindowsAppDatabase::scanDesktop() {
  for (const auto &root : desktopRoots()) {
    std::error_code ec;
    if (!fs::is_directory(root, ec)) continue;

    m_watchDirs.insert(toQString(root));

    fs::directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    const fs::directory_iterator end;
    if (ec) continue;

    for (; it != end; it.increment(ec)) {
      if (ec) {
        ec.clear();
        continue;
      }
      if (it->is_regular_file(ec)) addShortcut(it->path());
    }
  }
}

void WindowsAppDatabase::scanAppPaths() {
  const fs::path systemRoot = envPath(L"SystemRoot").value_or(fs::path());

  fs::path windowsApps; // packaged apps register execution aliases here; scanUwp already lists them
  if (auto programFiles = envPath(L"ProgramW6432")) windowsApps = *programFiles / L"WindowsApps";

  for (const auto &rawExe : enumerateAppPaths()) {
    const fs::path exe = rawExe.lexically_normal();
    std::error_code ec;
    if (!fs::exists(exe, ec) || looksLikeUninstaller(exe)) continue;
    if (!systemRoot.empty() && isUnderDirectory(exe, systemRoot)) continue;
    if (!windowsApps.empty() && isUnderDirectory(exe, windowsApps)) continue;
    // already reachable through a Start Menu or desktop shortcut
    if (m_appsByAlias.contains(toQString(exe).toLower())) continue;

    // nameless exes are almost always helper binaries
    const QString description = exeFileDescription(exe);
    if (description.isEmpty()) continue;

    addExecutable(exe, description);
  }
}

void WindowsAppDatabase::addExecutable(const fs::path &exe, const QString &name, const QString &category) {
  Win32ExeApp exeApp{exe};

  WindowsApplication::Data data;
  data.id = appId(exeApp);
  data.displayName = name;
  data.category = category;
  data.kind = std::move(exeApp);

  addApp(std::make_shared<WindowsApplication>(std::move(data)));
}

void WindowsAppDatabase::scanPortable() {
  for (const auto &root : m_extraSearchPaths) {
    std::error_code ec;
    if (!fs::is_directory(root, ec)) continue;

    m_watchDirs.insert(toQString(root));

    fs::directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    const fs::directory_iterator end;
    if (ec) continue;

    for (; it != end; it.increment(ec)) {
      if (ec) {
        ec.clear();
        continue;
      }
      if (!it->is_regular_file(ec)) continue;

      const fs::path &file = it->path();
      if (lowerExtension(file) != L".exe") {
        addShortcut(file);
        continue;
      }
      // already reachable through a shortcut or an App Paths entry
      if (looksLikeUninstaller(file) || m_appsByAlias.contains(toQString(file).toLower())) continue;

      const QString description = exeFileDescription(file);
      addExecutable(file, description.isEmpty() ? toQString(file.stem()) : description,
                    QStringLiteral("Portable"));
    }
  }
}

void WindowsAppDatabase::scanUwp() {
  if (m_uwpDirty.load()) refreshUwpCache();
  for (const auto &app : m_uwpCache)
    addApp(app);
}

void WindowsAppDatabase::refreshUwpCache() {
  using namespace winrt::Windows::Management::Deployment;
  using namespace winrt::Windows::ApplicationModel;

  PackageManager manager{nullptr};
  winrt::Windows::Foundation::Collections::IIterable<Package> packages{nullptr};

  try {
    manager = PackageManager();
    packages = manager.FindPackagesForUser(winrt::hstring{}); // empty SID = current user
  } catch (const winrt::hresult_error &e) {
    qWarning() << "[win-app-db] PackageManager query failed:" << fromHString(e.message());
    return;
  }

  m_uwpCache.clear();
  m_uwpDirty.store(false);

  for (const auto &pkg : packages) {
    try {
      if (pkg.IsFramework() || pkg.IsResourcePackage()) continue;

      fs::path installPath;
      try {
        installPath = fs::path(std::wstring(pkg.InstalledLocation().Path()));
      } catch (const winrt::hresult_error &) {
        // no accessible install location; not fatal
      }

      // GetAppListEntries yields exactly the launchable, user-visible entries.
      for (const auto &entry : pkg.GetAppListEntries()) {
        const QString aumid = fromHString(entry.AppUserModelId());
        if (aumid.isEmpty()) continue;

        QString name;
        try {
          name = fromHString(entry.DisplayInfo().DisplayName());
        } catch (const winrt::hresult_error &) {}
        if (name.isEmpty()) continue;

        PackagedApp packaged{aumid, installPath};

        WindowsApplication::Data data;
        data.id = appId(packaged);
        data.displayName = name;
        data.kind = std::move(packaged);

        m_uwpCache.push_back(std::make_shared<WindowsApplication>(std::move(data)));
      }
    } catch (const winrt::hresult_error &) {
      // skip a single bad package rather than aborting the scan
    }
  }
}

void WindowsAppDatabase::scanAll() {
  m_apps.clear();
  m_appsById.clear();
  m_appsByAlias.clear();
  m_watchDirs.clear();

  ScopedCom com;
  scanUwp(); // first: addShortcut drops shortcuts whose AUMID is already listed
  scanWin32(defaultSearchPaths());
  scanDesktop();
  scanAppPaths();
  scanPortable(); // last: dedupes against everything above
}

bool WindowsAppDatabase::scan() {
  ++m_scanGeneration;
  scanAll();
  installWatches();
  return !m_apps.empty();
}

// Reading every shortcut can take seconds, during which the launcher must stay usable.
void WindowsAppDatabase::rescan(std::function<void()> done) {
  if (m_rescanning) {
    m_nextRescan = std::move(done);
    return;
  }

  struct Scanned {
    decltype(m_apps) apps;
    decltype(m_appsById) appsById;
    decltype(m_appsByAlias) appsByAlias;
    decltype(m_watchDirs) watchDirs;
    decltype(m_uwpCache) uwpCache;
    bool uwpDirty = false;
  };

  m_rescanning = true;

  QtConcurrent::run(
      [uwpCache = m_uwpCache, uwpDirty = m_uwpDirty.exchange(false), extraPaths = m_extraSearchPaths] {
        WindowsAppDatabase scanner{ScanOnly{}};
        scanner.m_uwpCache = uwpCache;
        scanner.m_uwpDirty = uwpDirty;
        scanner.m_extraSearchPaths = extraPaths;
        scanner.scanAll();

        return std::make_shared<Scanned>(Scanned{
            .apps = std::move(scanner.m_apps),
            .appsById = std::move(scanner.m_appsById),
            .appsByAlias = std::move(scanner.m_appsByAlias),
            .watchDirs = std::move(scanner.m_watchDirs),
            .uwpCache = std::move(scanner.m_uwpCache),
            .uwpDirty = scanner.m_uwpDirty,
        });
      })
      .then(this,
            [this, generation = m_scanGeneration, done = std::move(done)](std::shared_ptr<Scanned> scanned) {
              m_rescanning = false;
              m_uwpCache = std::move(scanned->uwpCache);
              if (scanned->uwpDirty) m_uwpDirty = true;

              if (generation == m_scanGeneration) {
                m_apps = std::move(scanned->apps);
                m_appsById = std::move(scanned->appsById);
                m_appsByAlias = std::move(scanned->appsByAlias);
                m_watchDirs = std::move(scanned->watchDirs);
                installWatches();
                done();
              }

              if (auto next = std::exchange(m_nextRescan, std::nullopt)) rescan(std::move(*next));
            });
}

void WindowsAppDatabase::installWatches() {
  if (const QStringList old = m_watcher.directories(); !old.isEmpty()) m_watcher.removePaths(old);
  if (!m_watchDirs.empty()) m_watcher.addPaths(QStringList(m_watchDirs.begin(), m_watchDirs.end()));
}

bool WindowsAppDatabase::launch(const AbstractApplication &app, const std::vector<QString> &args) const {
  const auto *winApp = dynamic_cast<const WindowsApplication *>(&app);
  if (!winApp) return false;

  ScopedCom com;

  // handing a folder to the running Explorer is much faster than going through a new explorer.exe
  if (const auto explorer = explorerPath();
      explorer && !args.empty() && winApp->id() == appId(Win32ExeApp{*explorer}) && explorerIsDefault() &&
      std::ranges::all_of(args, isLocalDirectory)) {
    qInfo() << "Shell-opening folders" << args;
    bool ok = true;
    for (const auto &dir : args)
      ok = shellOpenDirectory(dir) && ok;
    return ok;
  }

  return match(
      winApp->kind(),
      // only way to open a target whose default handler is a UWP app with no exe
      [&](const ShellOpenApp &) {
        if (args.empty()) return false;
        bool ok = true;
        for (const auto &target : args) {
          const fs::path path(target.toStdWString());
          if (lowerExtension(path) == L".lnk") {
            const ShortcutInfo info = readShortcutInfo(path);
            if (info.runAsAdmin) {
              qInfo() << "Shell-opening elevated (shortcut asks for it)" << target;
              ok = launchElevated(path.wstring(), {}, {}) && ok;
            } else {
              ok = openShortcut(path, info) && ok;
            }
            continue;
          }
          qInfo() << "Shell-opening" << target;
          ok = shellExecuteOpen(target.toStdWString()) && ok;
        }
        return ok;
      },
      [&](const PackagedApp &packaged) {
        if (winApp->elevated()) {
          qInfo() << "Launching elevated" << winApp->shellParsingName();
          return launchElevated(winApp->shellParsingName().toStdWString(), {}, {});
        }
        if (args.empty()) {
          qInfo() << "Launching" << winApp->shellParsingName();
          return shellExecuteOpen(winApp->shellParsingName().toStdWString());
        }
        std::vector<QString> files;
        std::vector<QString> uris;
        for (const auto &arg : args) {
          const auto assoc = classifyTarget(arg);
          (assoc && assoc->kind == AssocKind::Protocol ? uris : files).emplace_back(arg);
        }
        qInfo() << "Activating packaged app" << packaged.aumid << "files" << files << "uris" << uris;
        return openWith({.aumid = packaged.aumid.toStdString(),
                         .files = toStdStrings(files),
                         .uris = toStdStrings(uris)});
      },
      [&](const Win32ExeApp &exe) {
        const QString exeStr = toQString(exe.exe);
        if (winApp->elevated()) {
          qInfo() << "Launching elevated" << exeStr;
          return launchElevated(exe.exe.wstring(), joinArgs(args), {});
        }
        if (!args.empty() && !exe.openerExtension.isEmpty() &&
            openWith({.extension = exe.openerExtension.toStdString(),
                      .handler = exeStr.toStdString(),
                      .files = toStdStrings(args)})) {
          qInfo() << "Invoked assoc handler" << exeStr << "with" << args;
          return true;
        }
        const std::wstring params = joinArgs(args);
        qInfo() << "Launching" << exeStr << "args" << QString::fromStdWString(params);
        return shellExecuteOpen(exe.exe.wstring(), params.empty() ? nullptr : params.c_str());
      },
      [&](const UrlShortcutApp &link) {
        qInfo() << "Launching" << toQString(link.shortcut);
        return shellExecuteOpen(link.shortcut.wstring());
      },
      [&](const Win32ShortcutApp &shortcut) {
        // a shortcut marked "Run as administrator" launches through its own .lnk (working directory, window
        // state), like Explorer does, unless arguments force going through the target
        const bool elevate = winApp->elevated() || shortcut.runAsAdmin;
        // ShellExecute ignores lpParameters for .lnk targets
        if (!shortcut.program.isEmpty() && (!args.empty() || winApp->elevated())) {
          std::wstring combined = shortcut.arguments.toStdWString();
          if (const std::wstring extra = joinArgs(args); !extra.empty()) {
            if (!combined.empty()) combined += L' ';
            combined += extra;
          }
          const std::wstring workdir = shortcut.workingDirectory.toStdWString();
          qInfo() << "Launching" << shortcut.program << "args" << QString::fromStdWString(combined);
          if (elevate) { return launchElevated(shortcut.program.toStdWString(), combined, workdir); }
          return shellExecuteOpen(shortcut.program.toStdWString(), combined.c_str(),
                                  workdir.empty() ? nullptr : workdir.c_str());
        }
        if (elevate) {
          qInfo() << "Launching elevated" << toQString(shortcut.shortcut);
          return launchElevated(shortcut.shortcut.wstring(), {}, {});
        }
        if (args.empty() && lowerExtension(shortcut.shortcut) == L".lnk") {
          // read again: an update may have changed the shortcut since the last scan
          if (openShortcut(shortcut.shortcut, readShortcutInfo(shortcut.shortcut))) return true;
          qWarning() << "Failed to launch" << winApp->displayName();
          return false;
        }
        const std::wstring params = joinArgs(args);
        qInfo() << "Launching" << toQString(shortcut.shortcut) << "args" << QString::fromStdWString(params);
        if (!shellExecuteOpen(shortcut.shortcut.wstring(), params.empty() ? nullptr : params.c_str())) {
          qWarning() << "Failed to launch" << winApp->displayName();
          return false;
        }
        return true;
      });
}

// -EncodedCommand sidesteps powershell's command-line quoting entirely
std::unique_ptr<QProcess> WindowsAppDatabase::shellProcess(const QString &code) const {
  const fs::path shell = searchExecutable(L"pwsh.exe").value_or(L"powershell.exe");
  const QByteArray utf16(reinterpret_cast<const char *>(code.utf16()), code.size() * 2);

  auto proc = std::make_unique<QProcess>();
  proc->setProgram(toQString(shell));
  proc->setArguments({QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"),
                      QStringLiteral("-EncodedCommand"), QString::fromLatin1(utf16.toBase64())});
  return proc;
}

bool WindowsAppDatabase::launchTerminalCommand(const std::vector<QString> &cmdline,
                                               const LaunchTerminalCommandOptions &opts) const {
  if (cmdline.empty()) return false;

  // cmd.exe is always present and gives us /k (hold) vs /c plus a working directory.
  const fs::path comspec = envPath(L"ComSpec").value_or(L"cmd.exe");

  std::wstring inner;
  if (opts.title) inner += L"title " + cmdEscape(opts.title->toStdWString()) + L" & ";
  inner += cmdEscape(joinArgs(cmdline));

  const std::wstring params = (opts.hold ? L"/k " : L"/c ") + inner;
  const std::wstring workdir = opts.workingDirectory ? opts.workingDirectory->toStdWString() : std::wstring();

  ScopedCom com;
  return shellExecuteOpen(comspec.wstring(), params.c_str(), workdir.empty() ? nullptr : workdir.c_str());
}

// prefers the scanned app for the same executable, like the XDG provider
WindowsAppDatabase::AppPtr WindowsAppDatabase::resolveExecutable(const fs::path &exe, const QString &name,
                                                                 const QString &openerExtension) const {
  // registry handler paths can contain doubled separators
  const fs::path normalized = exe.lexically_normal();
  const auto it = m_appsById.find(appId(Win32ExeApp{normalized}));
  if (it != m_appsById.end()) return it->second;
  return appForExecutable(normalized, name, openerExtension);
}

WindowsAppDatabase::AppPtr WindowsAppDatabase::appForExecutable(const fs::path &exe, const QString &name,
                                                                const QString &openerExtension) const {
  Win32ExeApp exeApp{exe, openerExtension};

  WindowsApplication::Data data;
  data.id = appId(exeApp);
  data.displayName = name.isEmpty() ? toQString(exe.stem()) : name;
  data.kind = std::move(exeApp);
  return std::make_shared<WindowsApplication>(std::move(data));
}

WindowsAppDatabase::AppPtr WindowsAppDatabase::makeShellOpenApp(const QString &target,
                                                                const std::wstring &assoc) const {
  const QString friendly = runsItself(assoc) ? QStringLiteral("Windows") : friendlyAppName(assoc);

  WindowsApplication::Data data;
  data.id = QStringLiteral("shell-open:") + QString::fromStdWString(assoc);
  data.displayName = friendly.isEmpty() ? QStringLiteral("Open") : friendly;
  data.kind = ShellOpenApp{target};
  return std::make_shared<WindowsApplication>(std::move(data));
}

std::vector<WindowsAppDatabase::AppPtr> WindowsAppDatabase::findOpeners(const Target &target) const {
  const auto assoc = classifyTarget(target);
  if (!assoc) return {};
  return openersFor(target, assoc->value, assoc->kind == AssocKind::Extension,
                    assoc->kind == AssocKind::Directory);
}

std::vector<WindowsAppDatabase::AppPtr> WindowsAppDatabase::findFileOpeners(const Target &path,
                                                                            bool isDirectory) const {
  if (isDirectory) return openersFor(path, L"Directory", false, true);

  const std::wstring ext = lowerExtension(fs::path(path.toStdWString()));
  if (ext.empty()) return {};
  return openersFor(path, ext, true, false);
}

std::vector<WindowsAppDatabase::AppPtr> WindowsAppDatabase::openersFor(const Target &target,
                                                                       const std::wstring &assoc,
                                                                       bool isExtension,
                                                                       bool isDirectory) const {
  ScopedCom com;
  std::vector<AppPtr> result;

  // the handler enumeration order does not reflect the user's default choice
  if (isExtension) {
    const QString ext = QString::fromStdWString(assoc);
    if (auto exe = defaultHandlerExe(assoc)) {
      result.emplace_back(resolveExecutable(*exe, friendlyAppName(assoc), ext));
    } else if (runsItself(assoc)) {
      result.emplace_back(makeShellOpenApp(target, assoc)); // before the editors that also handle scripts
    }
    for (auto &[exe, display] : enumExtensionHandlers(assoc, ASSOC_FILTER_RECOMMENDED)) {
      auto app = resolveExecutable(exe, display, ext);
      const bool dup = std::ranges::any_of(result, [&](const AppPtr &r) { return r->id() == app->id(); });
      if (!dup) result.emplace_back(std::move(app));
    }
  }

  if (isDirectory) {
    if (auto browser = fileBrowser()) result.emplace_back(std::move(browser));
    for (auto &[exe, display] : enumExtensionHandlers(assoc, ASSOC_FILTER_NONE)) {
      auto app = resolveExecutable(exe, display, QString::fromStdWString(assoc));
      const bool dup = std::ranges::any_of(result, [&](const AppPtr &r) { return r->id() == app->id(); });
      if (!dup) result.emplace_back(std::move(app));
    }
  }

  // Protocols have no handler enumeration, and UWP handlers expose no exe.
  if (result.empty()) {
    if (auto exe = defaultHandlerExe(assoc))
      result.emplace_back(resolveExecutable(*exe, friendlyAppName(assoc)));
    else
      result.emplace_back(makeShellOpenApp(target, assoc));
  }

  return result;
}

WindowsAppDatabase::AppPtr WindowsAppDatabase::findDefaultOpener(const Target &target) const {
  const auto assoc = classifyTarget(target);
  if (!assoc) return nullptr;
  if (assoc->kind == AssocKind::Directory) return fileBrowser();
  if (assoc->kind == AssocKind::Protocol && !isRegisteredProtocol(assoc->value)) return nullptr;

  ScopedCom com;
  if (auto exe = defaultHandlerExe(assoc->value))
    return resolveExecutable(*exe, friendlyAppName(assoc->value));
  return makeShellOpenApp(target, assoc->value); // UWP handler: defer to the shell
}

std::vector<WindowsAppDatabase::AppPtr> WindowsAppDatabase::findOpenersForMime(const QString &mime) const {
  const auto target = extensionTargetForMime(mime);
  return target ? findOpeners(*target) : std::vector<AppPtr>{};
}

WindowsAppDatabase::AppPtr WindowsAppDatabase::findDefaultOpenerForMime(const QString &mime) const {
  const auto target = extensionTargetForMime(mime);
  return target ? findDefaultOpener(*target) : nullptr;
}

WindowsAppDatabase::AppPtr WindowsAppDatabase::findById(const QString &id) const {
  if (auto it = m_appsById.find(id); it != m_appsById.end()) return it->second;
  return nullptr;
}

std::vector<WindowsAppDatabase::AppPtr> WindowsAppDatabase::list() const {
  return {m_apps.begin(), m_apps.end()};
}

WindowsAppDatabase::AppPtr WindowsAppDatabase::findByClass(const QString &name) const {
  if (auto it = m_appsByAlias.find(name.toLower()); it != m_appsByAlias.end()) return it->second;
  return nullptr;
}

void WindowsAppDatabase::applyPreferences(const AppPreferences &preferences) {
  std::vector<fs::path> extra;

  extra.reserve(preferences.paths.size());
  for (const auto &path : preferences.paths) {
    if (!path.empty()) {
      extra.emplace_back(fs::path(QString::fromStdString(path).toStdWString()).lexically_normal());
    }
  }

  if (extra == m_extraSearchPaths) return;
  m_extraSearchPaths = std::move(extra);
  emit changed();
}

WindowsAppDatabase::AppPtr WindowsAppDatabase::fileBrowser() const {
  ScopedCom com;
  if (auto handler = defaultDirectoryHandler(); handler && !isExplorer(handler->exe)) {
    return resolveExecutable(handler->exe, friendlyAppName(handler->assoc),
                             QString::fromStdWString(handler->assoc));
  }
  if (auto explorer = explorerPath()) return appForExecutable(*explorer, tr("File Explorer"));
  return nullptr;
}

WindowsAppDatabase::AppPtr WindowsAppDatabase::genericTextEditor() const {
  ScopedCom com;
  if (auto exe = defaultHandlerExe(L".txt")) return resolveExecutable(*exe, friendlyAppName(L".txt"));
  if (auto notepad = searchExecutable(L"notepad.exe")) return appForExecutable(*notepad, {});
  return nullptr;
}

WindowsAppDatabase::AppPtr WindowsAppDatabase::webBrowser() const {
  ScopedCom com;
  if (auto exe = defaultHandlerExe(L"http")) return resolveExecutable(*exe, friendlyAppName(L"http"));
  return nullptr;
}

WindowsAppDatabase::AppPtr WindowsAppDatabase::terminalEmulator() const {
  ScopedCom com;
  if (!defaultTerminalIsConhost()) {
    if (auto wt = searchExecutable(L"wt.exe")) return appForExecutable(*wt, tr("Terminal"));
  }
  return appForExecutable(envPath(L"ComSpec").value_or(L"cmd.exe"), tr("Command Prompt"));
}

bool WindowsAppDatabase::showInFileBrowser(const fs::path &path, bool select) const {
  std::error_code ec;
  fs::path target = path;
  bool reveal = select;

  if (!fs::exists(target, ec)) {
    target = target.parent_path();
    reveal = false;
    if (target.empty()) return false;
  }

  ScopedCom com;

  if (reveal) {
    if (explorerIsDefault()) {
      const std::wstring params = L"/select,\"" + target.wstring() + L"\"";
      return shellExecuteOpen(L"explorer.exe", params.c_str());
    }
    // only Explorer understands /select: a replacement file manager gets the containing folder
    if (const fs::path parent = target.parent_path(); !parent.empty()) target = parent;
  }

  // the shell resolves the Directory association itself, so the user's file manager is honored
  return shellExecuteOpen(target.wstring());
}

bool WindowsAppDatabase::canOpenElevated(const fs::path &path) const {
  std::error_code ec;
  return fs::is_regular_file(path, ec);
}

bool WindowsAppDatabase::openElevated(const fs::path &path) const {
  ScopedCom com;
  const std::wstring ext = lowerExtension(path);

  if (ext == L".lnk") {
    qInfo() << "Launching shortcut elevated" << toQString(path);
    return launchElevated(path.wstring(), {}, {}); // the shortcut sets its own working directory
  }

  // programs start in their own folder (batch files still start in System32, as they do from Explorer)
  const std::wstring dir = path.parent_path().wstring();
  if (hasRunAsVerb(ext)) {
    qInfo() << "Running elevated" << toQString(path);
    return launchElevated(path.wstring(), {}, dir);
  }

  // anything else: let an elevated, hidden cmd open it, so its default app inherits the elevation
  const fs::path comspec = envPath(L"ComSpec").value_or(L"cmd.exe");
  const std::wstring params = L"/c " + cmdEscape(L"start \"\" " + quoteArg(toQString(path)));
  qInfo() << "Opening elevated" << toQString(path);
  return launchElevated(comspec.wstring(), params, dir, SW_HIDE);
}

bool WindowsAppDatabase::canOpenTerminalAt() const { return true; }

bool WindowsAppDatabase::openTerminalAt(const fs::path &dir, const AbstractApplication *terminal) const {
  if (dir.empty()) return false;

  fs::path preferredDir = dir;
  preferredDir.make_preferred();
  const std::wstring dirStr = preferredDir.wstring();

  AppPtr fallback;
  const AbstractApplication *target = terminal;
  if (!target) {
    fallback = terminalEmulator();
    target = fallback.get();
  }
  const auto *winApp = dynamic_cast<const WindowsApplication *>(target);
  if (!winApp) return false;

  ScopedCom com;

  auto launchExe = [&](const std::wstring &exe) {
    const std::wstring params = win_terminal::launchParamsForDir(exe, dirStr);
    qInfo() << "Opening terminal" << QString::fromStdWString(exe) << "at" << toQString(preferredDir) << "args"
            << QString::fromStdWString(params);
    return shellExecuteOpen(exe, params.empty() ? nullptr : params.c_str(), dirStr.c_str());
  };

  auto launchWtIfAvailable = [&]() -> std::optional<bool> {
    if (auto wt = searchExecutable(L"wt.exe")) return launchExe(wt->wstring());
    return std::nullopt;
  };

  return match(
      winApp->kind(), [&](const Win32ExeApp &exe) { return launchExe(exe.exe.wstring()); },
      [&](const Win32ShortcutApp &shortcut) {
        if (!shortcut.program.isEmpty()) return launchExe(shortcut.program.toStdWString());
        if (win_terminal::isWindowsTerminalAumid(shortcut.aumid.toStdWString())) {
          if (auto ok = launchWtIfAvailable()) return *ok;
        }
        qInfo() << "Opening terminal shortcut" << toQString(shortcut.shortcut) << "at"
                << toQString(preferredDir);
        return shellExecuteOpen(shortcut.shortcut.wstring(), nullptr, dirStr.c_str());
      },
      [&](const PackagedApp &packaged) {
        if (win_terminal::isWindowsTerminalAumid(packaged.aumid.toStdWString())) {
          if (auto ok = launchWtIfAvailable()) return *ok;
        }
        qInfo() << "Opening packaged terminal" << winApp->shellParsingName() << "at"
                << toQString(preferredDir);
        return shellExecuteOpen(winApp->shellParsingName().toStdWString(), nullptr, dirStr.c_str());
      },
      [&](const auto &) { return false; });
}

bool WindowsAppDatabase::openLocation(const AbstractApplication &app) const {
  return showInFileBrowser(app.path(), true);
}

WindowsAppDatabase::AppPtr WindowsAppDatabase::locationOpener(const AbstractApplication &app) const {
  if (const auto *winApp = dynamic_cast<const WindowsApplication *>(&app); winApp && winApp->isPackaged()) {
    return nullptr; // packaged apps live under the ACL-locked WindowsApps folder
  }
  return fileBrowser();
}
