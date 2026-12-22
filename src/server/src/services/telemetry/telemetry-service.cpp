#include "telemetry-service.hpp"
#include "environment.hpp"
#include "generated/version.h"
#include "vicinae.hpp"
#include <filesystem>
#include <glaze/json/read.hpp>
#include <qlogging.h>
#include <system_error>

namespace fs = std::filesystem;

TelemetryService::TelemetryService() {
  auto const stateDir = Omnicast::stateDir();

  m_client.setBaseUrl(Environment::vicinaeApiBaseUrl());
  m_client.setUserAgent(QString("vicinae/%1").arg(VICINAE_GIT_TAG));

  m_statePath = stateDir / "telemetry.json";
  loadState();
}

QFuture<bool> TelemetryService::forget() {
  if (m_state.userId.empty()) return QtFuture::makeReadyValueFuture(true);

  return m_client.post<ForgetResponse, ForgetRequest>("/telemetry/forget", {m_state.userId})
      .then([](const http::Client::Result<ForgetResponse> &res) { return res.has_value(); });
}

void TelemetryService::loadState() {
  std::error_code ec;

  if (!fs::is_regular_file(m_statePath, ec)) return;

  if (auto const error = glz::read_file_json(m_state, m_statePath.string(), m_buf)) {
    qWarning() << "Failed to read telemetry state file at" << m_statePath.string()
               << glz::format_error(error);
  }
}
