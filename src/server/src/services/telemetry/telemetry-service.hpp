#pragma once
#include "common/types.hpp"
#include "http-client.hpp"
#include <QFuture>
#include <QObject>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

/**
 * Local fork: telemetry is never sent. Only the user-triggered request to detach data that was
 * sent by earlier builds is kept.
 */
class TelemetryService : public QObject, NonCopyable {
  struct State {
    std::string userId;
    std::optional<std::uint64_t> systemInfoLastSentAt;
  };

  struct ForgetRequest {
    std::string userId;
  };

  struct ForgetResponse {
    std::string message;
  };

public:
  TelemetryService();

  /**
   * Request that all data linked to the current vicinae user id is fully anonymized (strips userId from
   * records)
   */
  QFuture<bool> forget();

private:
  void loadState();

  State m_state;
  http::Client m_client;
  std::filesystem::path m_statePath;
  std::string m_buf;
};
