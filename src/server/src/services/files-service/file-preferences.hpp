#pragma once
#include <string>
#include <string_view>
#include <vector>
#include <glaze/core/common.hpp>
#include <glaze/core/meta.hpp>
#include <QtGlobal>
#include "utils.hpp"

#ifdef Q_OS_WIN
inline constexpr std::string_view DEFAULT_FILE_TERMINAL = "default";

enum class FileSearchBackend { Auto, WindowsSearch, Everything, Vicinae };

template <> struct glz::meta<FileSearchBackend> {
  using enum FileSearchBackend;
  static constexpr auto value = glz::enumerate("auto", Auto, "windows-search", WindowsSearch, "everything",
                                               Everything, "vicinae", Vicinae);
};
#endif

struct FilePreferences {
#if defined(Q_OS_LINUX)
  bool autoIndexing = true;
  std::vector<std::string> indexingPaths = {homeDir().string()};
  std::vector<std::string> excludedIndexingPaths;
#elif defined(Q_OS_WIN)
  FileSearchBackend searchBackend = FileSearchBackend::Auto;
  std::string everythingInstance;
  std::vector<std::string> excludedIndexingPaths;
  std::string terminal = std::string(DEFAULT_FILE_TERMINAL);
  bool typeToSearch = true;
  bool quickSwitch = true;
#endif
};
