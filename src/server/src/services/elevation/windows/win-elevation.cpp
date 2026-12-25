#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "win-elevation.hpp"
#include <lmcons.h>
#include <sddl.h>
#include <shellapi.h>
#include <shldisp.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <taskschd.h>
#include <wrl/client.h>

#include "utils/scoped-com.hpp"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <optional>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace vicinae::win {

namespace {

class Bstr {
public:
  explicit Bstr(const std::wstring &s) : m_value(SysAllocString(s.c_str())) {}
  ~Bstr() { SysFreeString(m_value); }
  Bstr(const Bstr &) = delete;
  Bstr &operator=(const Bstr &) = delete;
  operator BSTR() const { return m_value; }

private:
  BSTR m_value;
};

VARIANT emptyVariant() {
  VARIANT v;
  VariantInit(&v);
  return v;
}

// borrows the string
VARIANT stringVariant(const Bstr &s) {
  VARIANT v = emptyVariant();
  v.vt = VT_BSTR;
  v.bstrVal = s;
  return v;
}

std::vector<BYTE> tokenInformation(TOKEN_INFORMATION_CLASS what) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
  DWORD size = 0;
  GetTokenInformation(token, what, nullptr, 0, &size);
  std::vector<BYTE> data(size);
  if (!GetTokenInformation(token, what, data.data(), size, &size)) data.clear();
  CloseHandle(token);
  return data;
}

TOKEN_ELEVATION_TYPE elevationType() {
  static const TOKEN_ELEVATION_TYPE type = [] {
    const auto data = tokenInformation(TokenElevationType);
    return data.empty() ? TokenElevationTypeDefault
                        : *reinterpret_cast<const TOKEN_ELEVATION_TYPE *>(data.data());
  }();
  return type;
}

QString userSid() {
  const auto data = tokenInformation(TokenUser);
  if (data.empty()) return {};
  LPWSTR str = nullptr;
  if (!ConvertSidToStringSidW(reinterpret_cast<const TOKEN_USER *>(data.data())->User.Sid, &str)) return {};
  const QString sid = QString::fromWCharArray(str);
  LocalFree(str);
  return sid;
}

// Tasks are shared by all users. extra/windows/vicinae.iss removes it by this name.
QString taskName() {
  wchar_t name[UNLEN + 1] = {};
  DWORD size = UNLEN + 1;
  GetUserNameW(name, &size);
  return QStringLiteral("Vicinae as administrator (%1)").arg(QString::fromWCharArray(name));
}

// The task, if it is enabled and starts this executable and not another install.
ComPtr<IRegisteredTask> findTask() {
  ComPtr<ITaskService> service;
  if (FAILED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&service)))) {
    return nullptr;
  }
  const VARIANT none = emptyVariant();
  if (FAILED(service->Connect(none, none, none, none))) return nullptr;

  ComPtr<ITaskFolder> root;
  ComPtr<IRegisteredTask> task;
  if (FAILED(service->GetFolder(Bstr(L"\\"), &root)) ||
      FAILED(root->GetTask(Bstr(taskName().toStdWString()), &task))) {
    return nullptr;
  }

  VARIANT_BOOL enabled = VARIANT_FALSE;
  if (FAILED(task->get_Enabled(&enabled)) || enabled != VARIANT_TRUE) return nullptr;

  ComPtr<ITaskDefinition> definition;
  ComPtr<IActionCollection> actions;
  ComPtr<IAction> action;
  ComPtr<IExecAction> exec;
  if (FAILED(task->get_Definition(&definition)) || FAILED(definition->get_Actions(&actions)) ||
      FAILED(actions->get_Item(1, &action)) || FAILED(action.As(&exec))) {
    return nullptr;
  }

  BSTR raw = nullptr;
  if (FAILED(exec->get_Path(&raw)) || !raw) return nullptr;
  std::wstring path(raw);
  SysFreeString(raw);
  PathUnquoteSpacesW(path.data());
  path.resize(wcslen(path.c_str()));
  return _wcsicmp(path.c_str(), modulePath().c_str()) == 0 ? task : nullptr;
}

QString taskXml() {
  // Parallel: the previous server may still be shutting down when the next one is started.
  // Priority 4 is a normal process; the default for tasks is below normal.
  return QStringLiteral(R"(<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.2" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo>
    <Description>Starts Vicinae as administrator. Managed by Vicinae's settings.</Description>
  </RegistrationInfo>
  <Principals>
    <Principal id="Author">
      <UserId>%1</UserId>
      <LogonType>InteractiveToken</LogonType>
      <RunLevel>HighestAvailable</RunLevel>
    </Principal>
  </Principals>
  <Settings>
    <MultipleInstancesPolicy>Parallel</MultipleInstancesPolicy>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
    <AllowStartOnDemand>true</AllowStartOnDemand>
    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>
    <Priority>4</Priority>
  </Settings>
  <Actions Context="Author">
    <Exec>
      <Command>"%2"</Command>
    </Exec>
  </Actions>
</Task>
)")
      .arg(userSid(), QString::fromStdWString(modulePath()).toHtmlEscaped());
}

bool runSchtasksElevated(const QString &args) {
  wchar_t system[MAX_PATH] = {};
  GetSystemDirectoryW(system, MAX_PATH);
  const std::wstring exe = std::wstring(system) + L"\\schtasks.exe";
  const std::wstring params = args.toStdWString();

  ScopedCom com;
  SHELLEXECUTEINFOW info{};
  info.cbSize = sizeof(info);
  info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
  info.lpVerb = L"runas";
  info.lpFile = exe.c_str();
  info.lpParameters = params.c_str();
  info.nShow = SW_HIDE;
  if (!ShellExecuteExW(&info) || !info.hProcess) {
    qWarning() << "Could not run schtasks as administrator, error" << GetLastError();
    return false;
  }

  DWORD code = 1;
  WaitForSingleObject(info.hProcess, INFINITE);
  GetExitCodeProcess(info.hProcess, &code);
  CloseHandle(info.hProcess);
  if (code != 0) qWarning() << "schtasks failed with exit code" << code;
  return code == 0;
}

// Explorer's automation object for the desktop, whose ShellExecute runs inside Explorer.
ComPtr<IShellDispatch2> desktopShell() {
  ComPtr<IShellWindows> windows;
  if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows)))) {
    return nullptr;
  }

  VARIANT desktop = emptyVariant();
  desktop.vt = VT_I4;
  desktop.lVal = CSIDL_DESKTOP;
  VARIANT none = emptyVariant();
  long hwnd = 0;
  ComPtr<IDispatch> dispatch;
  if (windows->FindWindowSW(&desktop, &none, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &dispatch) != S_OK) {
    return nullptr;
  }

  ComPtr<IServiceProvider> provider;
  ComPtr<IShellBrowser> browser;
  ComPtr<IShellView> view;
  ComPtr<IDispatch> background;
  ComPtr<IShellFolderViewDual> folderView;
  ComPtr<IDispatch> application;
  ComPtr<IShellDispatch2> shell;
  if (FAILED(dispatch.As(&provider)) ||
      FAILED(provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) ||
      FAILED(browser->QueryActiveShellView(&view)) ||
      FAILED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&background))) ||
      FAILED(background.As(&folderView)) || FAILED(folderView->get_Application(&application)) ||
      FAILED(application.As(&shell))) {
    return nullptr;
  }
  return shell;
}

bool openThroughExplorer(const std::wstring &target, const wchar_t *params, const wchar_t *workdir,
                         int show) {
  const auto shell = desktopShell();
  if (!shell) {
    qWarning() << "Explorer isn't available, not opening" << QString::fromStdWString(target)
               << "as administrator instead";
    return false;
  }

  const Bstr file(target);
  const Bstr args(params ? params : L"");
  const Bstr dir(workdir ? workdir : L"");
  const Bstr verb(L"open");
  VARIANT showCmd = emptyVariant();
  showCmd.vt = VT_I4;
  showCmd.lVal = show;

  // Explorer, and what it starts, may take the foreground from us
  AllowSetForegroundWindow(ASFW_ANY);
  const HRESULT hr =
      shell->ShellExecute(file, params ? stringVariant(args) : emptyVariant(),
                          workdir ? stringVariant(dir) : emptyVariant(), stringVariant(verb), showCmd);
  if (FAILED(hr)) qWarning() << "Explorer failed to open" << QString::fromStdWString(target) << Qt::hex << hr;
  return SUCCEEDED(hr);
}

} // namespace

std::wstring modulePath() {
  std::wstring path(32768, L'\0');
  path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
  return path;
}

bool canSwitchElevation() { return elevationType() != TokenElevationTypeDefault; }

bool isElevatedOverDesktop() { return elevationType() == TokenElevationTypeFull; }

bool shellOpen(const std::wstring &target, const wchar_t *params, const wchar_t *workdir, int show) {
  ScopedCom com;
  if (isElevatedOverDesktop()) return openThroughExplorer(target, params, workdir, show);
  const HINSTANCE ret = ShellExecuteW(nullptr, L"open", target.c_str(), params, workdir, show);
  return reinterpret_cast<INT_PTR>(ret) > 32;
}

bool adminTaskEnabled() {
  ScopedCom com;
  return findTask() != nullptr;
}

bool runAdminTask() {
  ScopedCom com;
  const auto task = findTask();
  if (!task) return false;
  ComPtr<IRunningTask> running;
  const HRESULT hr = task->Run(emptyVariant(), &running);
  if (FAILED(hr)) qWarning() << "Failed to start the administrator task" << Qt::hex << hr;
  return SUCCEEDED(hr);
}

bool setAdminTaskEnabled(bool enabled) {
  if (!enabled) return runSchtasksElevated(QStringLiteral("/Delete /F /TN \"%1\"").arg(taskName()));

  // not a QTemporaryFile: it keeps the file open, and schtasks then can't read it
  const QTemporaryDir dir;
  QFile file(dir.filePath(QStringLiteral("task.xml")));
  if (!dir.isValid() || !file.open(QIODevice::WriteOnly)) return false;
  const QString xml = taskXml();
  file.write("\xFF\xFE", 2);
  file.write(reinterpret_cast<const char *>(xml.utf16()), xml.size() * 2);
  file.close();
  return runSchtasksElevated(QStringLiteral("/Create /F /TN \"%1\" /XML \"%2\"")
                                 .arg(taskName(), QDir::toNativeSeparators(file.fileName())));
}

} // namespace vicinae::win
