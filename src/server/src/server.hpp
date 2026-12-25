#pragma once
#include <filesystem>
#include <string>
#ifdef _WIN32
#include <optional>
#include "services/app-service/windows/win-open-with.hpp"
#endif

struct ServerLaunchOptions {
  bool open = false;
  bool noExtensionRuntime = false;
  std::string config;
#ifdef _WIN32
  // Only make this request and exit: how an elevated server opens things with the user's rights.
  std::optional<vicinae::win::OpenWithRequest> openWith;
#endif
};

int startServer(const ServerLaunchOptions &opts);
