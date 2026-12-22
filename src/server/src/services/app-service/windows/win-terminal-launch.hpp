#pragma once
#include <cstddef>
#include <string>
#include <string_view>

namespace win_terminal {

// Quotes an argument using Windows CommandLineToArgvW rules:
// backslashes are literal except immediately before a double quote.
inline std::wstring quoteArg(std::wstring_view arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring_view::npos) return std::wstring(arg);

  std::wstring out = L"\"";
  std::size_t backslashes = 0;
  for (const wchar_t c : arg) {
    if (c == L'\\') {
      ++backslashes;
      continue;
    }
    if (c == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
    } else {
      out.append(backslashes, L'\\');
    }
    backslashes = 0;
    out += c;
  }
  out.append(backslashes * 2, L'\\');
  out += L'"';
  return out;
}

// Windows Terminal treats unescaped ';' as a command separator.
inline std::wstring escapeWtSemicolons(std::wstring_view dir) {
  std::wstring out;
  out.reserve(dir.size());
  for (const wchar_t c : dir) {
    if (c == L';') out += L'\\';
    out += c;
  }
  return out;
}

inline std::wstring exeBasenameLower(std::wstring_view exePath) {
  const auto sep = exePath.find_last_of(L"\\/");
  const std::wstring_view name = (sep == std::wstring_view::npos) ? exePath : exePath.substr(sep + 1);
  std::wstring lower;
  lower.reserve(name.size());
  for (const wchar_t c : name) {
    lower += (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
  }
  return lower;
}

inline bool isWindowsTerminalAumid(std::wstring_view aumid) {
  constexpr std::wstring_view PREFIX = L"microsoft.windowsterminal";
  if (aumid.size() < PREFIX.size()) return false;
  for (std::size_t i = 0; i < PREFIX.size(); ++i) {
    wchar_t c = aumid[i];
    if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    if (c != PREFIX[i]) return false;
  }
  return true;
}

// Builds command-line parameters for opening `exePath` at `dir`.
// Returns an empty string when the terminal relies on ShellExecute's lpDirectory alone.
inline std::wstring launchParamsForDir(std::wstring_view exePath, std::wstring_view dir) {
  const std::wstring exe = exeBasenameLower(exePath);

  if (exe == L"wt.exe") return L"-d " + quoteArg(escapeWtSemicolons(dir));
  if (exe == L"wezterm-gui.exe" || exe == L"wezterm.exe") return L"start --cwd " + quoteArg(dir);
  if (exe == L"alacritty.exe") return L"--working-directory " + quoteArg(dir);
  if (exe == L"kitty.exe") return L"--directory " + quoteArg(dir);

  return {};
}

} // namespace win_terminal
