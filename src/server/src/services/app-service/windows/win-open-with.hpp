#pragma once
#include <string>
#include <vector>

namespace vicinae::win {

// Opens files or URIs with a given handler. Either `extension` and `handler` (one of the extension's
// registered programs) or `aumid` (a packaged app) is set.
struct OpenWithRequest {
  std::string extension;
  std::string handler;
  std::string aumid;
  std::vector<std::string> files;
  std::vector<std::string> uris;
};

// Starts the program with the rights of this process.
bool handleOpenWith(const OpenWithRequest &request);

} // namespace vicinae::win
