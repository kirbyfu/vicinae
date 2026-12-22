#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "services/files-service/windows/everything/everything-file-indexer.hpp"

using namespace std::chrono_literals;

// Everything itself isn't available here: the default factory is never used by these tests.
std::unique_ptr<EverythingClient> connectEverythingClient(const std::wstring &) { return nullptr; }

namespace {

using Results = std::vector<IndexerFileResult>;

// Records the queries that reach Everything and holds each one until the test lets it through.
class Gate {
public:
  void enter(const std::wstring &text) {
    std::unique_lock lock(m_mutex);
    m_seen.emplace_back(text);
    m_changed.notify_all();
    m_changed.wait(lock, [this] { return m_open; });
  }

  void open() {
    std::scoped_lock lock(m_mutex);
    m_open = true;
    m_changed.notify_all();
  }

  bool waitForQueries(size_t count) {
    std::unique_lock lock(m_mutex);
    return m_changed.wait_for(lock, 5s, [&] { return m_seen.size() >= count; });
  }

  std::vector<std::wstring> seen() {
    std::scoped_lock lock(m_mutex);
    return m_seen;
  }

  int connections = 0;
  bool fail = false;

private:
  std::mutex m_mutex;
  std::condition_variable m_changed;
  std::vector<std::wstring> m_seen;
  bool m_open = false;
};

class FakeClient : public EverythingClient {
public:
  explicit FakeClient(Gate &gate) : m_gate(gate) {}

  bool isConnected() override { return true; }

  std::optional<std::vector<WinFileCandidate>> search(const EverythingSearch &search) override {
    m_gate.enter(search.text);
    if (m_gate.fail) { return std::nullopt; }
    return std::vector<WinFileCandidate>{{.path = search.text + L".txt"}};
  }

private:
  Gate &m_gate;
};

EverythingFileIndexer::ClientFactory fakeClients(Gate &gate) {
  return [&gate](const std::wstring &) {
    ++gate.connections;
    return std::make_unique<FakeClient>(gate);
  };
}

// what FileService::queryAsync hands to its callers
QFuture<Results> chained(EverythingFileIndexer &indexer, std::string_view query) {
  return indexer.queryAsync(query).then(QtFuture::Launch::Async, [](Results results) { return results; });
}

} // namespace

TEST_CASE("superseded queries never reach Everything", "[everything]") {
  Gate gate;
  EverythingFileIndexer indexer{fakeClients(gate)};

  auto first = chained(indexer, "p");
  REQUIRE(gate.waitForQueries(1));

  auto second = chained(indexer, "pr");
  auto third = chained(indexer, "pro");
  // both must be blocked behind the first query, not merely unscheduled
  std::this_thread::sleep_for(100ms);

  first.cancelChain();
  second.cancelChain();
  third.cancelChain();
  auto last = chained(indexer, "proj");
  gate.open();

  REQUIRE(last.result().size() == 1);
  CHECK(last.result().front().path == "proj.txt");
  CHECK(gate.seen() == std::vector<std::wstring>{L"p", L"proj"});
}

TEST_CASE("superseding one caller's query keeps the other callers' queries", "[everything]") {
  Gate gate;
  EverythingFileIndexer indexer{fakeClients(gate)};

  auto running = chained(indexer, "a");
  REQUIRE(gate.waitForQueries(1));

  auto otherCaller = chained(indexer, "tool");
  auto superseded = chained(indexer, "ab");
  std::this_thread::sleep_for(100ms);
  superseded.cancelChain();
  auto newest = chained(indexer, "abc");
  gate.open();

  CHECK(running.result().size() == 1);
  CHECK(otherCaller.result().size() == 1);
  CHECK(newest.result().size() == 1);
  CHECK(gate.seen().size() == 3);
}

TEST_CASE("a discarded query is not a failed one", "[everything]") {
  Gate gate;
  EverythingFileIndexer indexer{fakeClients(gate)};

  REQUIRE(indexer.isAvailable());
  auto running = chained(indexer, "a");
  REQUIRE(gate.waitForQueries(1));

  auto superseded = chained(indexer, "ab");
  std::this_thread::sleep_for(100ms);
  superseded.cancelChain();
  gate.open();
  running.waitForFinished();
  superseded.waitForFinished();

  CHECK(superseded.isCanceled());
  CHECK(indexer.isAvailable());
  CHECK(chained(indexer, "abc").result().size() == 1);
  CHECK(gate.connections == 1);
}

TEST_CASE("a failed query reconnects on the next one", "[everything]") {
  Gate gate;
  EverythingFileIndexer indexer{fakeClients(gate)};

  gate.fail = true;
  gate.open();
  CHECK(chained(indexer, "a").result().empty());

  gate.fail = false;
  CHECK(chained(indexer, "ab").result().size() == 1);
  CHECK(gate.connections == 2);
}
