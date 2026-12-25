#pragma once
#include <string>
#include <QString>
#include <windows.h>

// Running the server as administrator lets it receive the keyboard while an elevated window is focused.
namespace vicinae::win {

// This executable. Works before there is a QCoreApplication.
std::wstring modulePath();

// An administrator account with UAC on, which is the only case where there are two rights levels to pick
// from.
bool canSwitchElevation();

// This process runs with administrator rights the desktop's own programs don't have.
bool isElevatedOverDesktop();

// ShellExecute with the "open" verb, always with the rights of the desktop: from an elevated server the
// request goes through Explorer. It fails rather than starting the target as administrator.
bool shellOpen(const std::wstring &target, const wchar_t *params = nullptr, const wchar_t *workdir = nullptr,
               int show = SW_SHOWNORMAL);

// The scheduled task that starts this executable elevated without an UAC prompt. It has no trigger: a server
// started normally hands over to it.
bool adminTaskEnabled();
bool runAdminTask();

// Creates or removes the task, showing an UAC prompt. Blocks until it is answered.
bool setAdminTaskEnabled(bool enabled);

} // namespace vicinae::win
