#include <catch2/catch_test_macros.hpp>
#include "services/app-service/windows/win-terminal-launch.hpp"

TEST_CASE("quoteArg handles spaces, quotes, and trailing backslashes", "[win-terminal-launch]") {
  CHECK(win_terminal::quoteArg(L"D:\\") == L"D:\\");
  CHECK(win_terminal::quoteArg(L"C:\\Users\\demo\\proj") == L"C:\\Users\\demo\\proj");
  CHECK(win_terminal::quoteArg(L"C:\\Program Files\\App") == L"\"C:\\Program Files\\App\"");
  CHECK(win_terminal::quoteArg(L"C:\\Program Files\\") == L"\"C:\\Program Files\\\\\"");
  CHECK(win_terminal::quoteArg(L"") == L"\"\"");
  CHECK(win_terminal::quoteArg(L"a\"b") == L"\"a\\\"b\"");
}

TEST_CASE("wt.exe builds -d arguments with safe drive roots and escaped semicolons",
          "[win-terminal-launch]") {
  const std::wstring wt = L"C:\\Users\\demo\\AppData\\Local\\Microsoft\\WindowsApps\\WT.EXE";

  CHECK(win_terminal::launchParamsForDir(wt, L"D:\\") == L"-d D:\\");
  CHECK(win_terminal::launchParamsForDir(wt, L"C:\\Projects\\app") == L"-d C:\\Projects\\app");
  CHECK(win_terminal::launchParamsForDir(wt, L"C:\\Program Files\\") == L"-d \"C:\\Program Files\\\\\"");
  CHECK(win_terminal::launchParamsForDir(wt, L"C:\\a;b") == L"-d C:\\a\\;b");
  CHECK(win_terminal::launchParamsForDir(wt, L"C:\\my dir\\a;b") == L"-d \"C:\\my dir\\a\\;b\"");
  CHECK(win_terminal::launchParamsForDir(wt, L"C:\\my dir\\a;b\\") == L"-d \"C:\\my dir\\a\\;b\\\\\"");
  CHECK(win_terminal::launchParamsForDir(wt, L"C:\\a\\;b") == L"-d C:\\a\\\\;b");
  CHECK(win_terminal::launchParamsForDir(wt, L"C:\\a;b;c") == L"-d C:\\a\\;b\\;c");
  CHECK(win_terminal::launchParamsForDir(wt, L"\\\\server\\share\\my dir") ==
        L"-d \"\\\\server\\share\\my dir\"");
}

TEST_CASE("known non-wt terminals pass their working directory flags", "[win-terminal-launch]") {
  CHECK(win_terminal::launchParamsForDir(L"C:\\Program Files\\WezTerm\\wezterm-gui.exe", L"D:\\") ==
        L"start --cwd D:\\");
  CHECK(win_terminal::launchParamsForDir(L"C:\\Program Files\\WezTerm\\wezterm.exe", L"C:\\My Dir\\") ==
        L"start --cwd \"C:\\My Dir\\\\\"");
  CHECK(win_terminal::launchParamsForDir(L"C:\\Program Files\\Alacritty\\alacritty.exe", L"C:\\My Dir") ==
        L"--working-directory \"C:\\My Dir\"");
  CHECK(win_terminal::launchParamsForDir(L"kitty.exe", L"C:\\My Dir") == L"--directory \"C:\\My Dir\"");
}

TEST_CASE("shells and unknown terminals rely on lpDirectory", "[win-terminal-launch]") {
  CHECK(win_terminal::launchParamsForDir(L"C:\\Windows\\System32\\cmd.exe", L"D:\\").empty());
  CHECK(win_terminal::launchParamsForDir(L"C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe",
                                         L"C:\\My Dir")
            .empty());
  CHECK(
      win_terminal::launchParamsForDir(L"C:\\Program Files\\PowerShell\\7\\pwsh.exe", L"C:\\My Dir").empty());
  CHECK(win_terminal::launchParamsForDir(L"C:\\Tools\\custom-terminal.exe", L"C:\\My Dir").empty());
}

TEST_CASE("Windows Terminal AUMID detection matches stable and preview packages", "[win-terminal-launch]") {
  CHECK(win_terminal::isWindowsTerminalAumid(L"Microsoft.WindowsTerminal_8wekyb3d8bbwe!App"));
  CHECK(win_terminal::isWindowsTerminalAumid(L"Microsoft.WindowsTerminalPreview_8wekyb3d8bbwe!App"));
  CHECK(win_terminal::isWindowsTerminalAumid(L"microsoft.windowsterminalcanary_8wekyb3d8bbwe!App"));
  CHECK_FALSE(win_terminal::isWindowsTerminalAumid(L"Microsoft.PowerShell_8wekyb3d8bbwe!App"));
  CHECK_FALSE(win_terminal::isWindowsTerminalAumid(L""));
}
