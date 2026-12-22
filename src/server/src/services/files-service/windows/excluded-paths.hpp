#pragma once
#include <concepts>
#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <QStringView>

class WinExcludedPaths {
public:
  WinExcludedPaths() = default;
  explicit WinExcludedPaths(std::span<const std::string> paths);

  bool empty() const { return m_entries.empty(); }
  std::size_t size() const { return m_entries.size(); }

  bool contains(QStringView path) const;
  bool contains(std::wstring_view path) const;
  bool contains(std::string_view utf8Path) const;

  template <std::same_as<std::filesystem::path> Path> bool contains(const Path &path) const {
    return containsPath(path);
  }

  // Normalized paths with a trailing backslash, e.g. L"D:\\", L"D:\\foo\\", L"\\\\server\\share\\".
  std::vector<std::wstring> prefixes() const;

  // Everything search exclusion terms, e.g. L"!\"D:\\\" !\"C:\\Temp\\\"".
  std::wstring everythingExclusionTerms() const;

private:
  struct Entry {
    std::u16string folded;
    std::wstring display;
    bool isDriveRoot = false;
  };

  bool containsPath(const std::filesystem::path &path) const;
  static bool matchesEntry(QStringView path, const Entry &entry);

  std::vector<Entry> m_entries;
};
