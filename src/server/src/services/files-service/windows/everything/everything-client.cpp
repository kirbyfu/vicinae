#include "everything-client.hpp"
#include "everything-pipe-client.hpp"
#include "everything-window-client.hpp"

std::unique_ptr<EverythingClient> connectEverythingClient(const std::wstring &instanceName) {
  if (auto pipe = EverythingPipeClient::connect(instanceName)) { return pipe; }
  return EverythingWindowClient::connect();
}
