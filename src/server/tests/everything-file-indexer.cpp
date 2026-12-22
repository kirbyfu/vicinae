#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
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
  void enter(const EverythingSearch &search) {
    std::unique_lock lock(m_mutex);
    searches.emplace_back(search);
    auto const &text = search.text;
    // the queueing tests count one query per typed text
    if (text.contains(L"startwith:")) { return; }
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

  std::vector<EverythingSearch> searches;
  std::function<std::vector<WinFileCandidate>(const EverythingSearch &)> answer;
  std::vector<std::wstring> instances() {
    std::scoped_lock lock(m_mutex);
    return m_instances;
  }

  void recordInstance(const std::wstring &name) {
    std::scoped_lock lock(m_mutex);
    m_instances.emplace_back(name);
  }

  int connections = 0;
  bool fail = false;

private:
  std::mutex m_mutex;
  std::condition_variable m_changed;
  std::vector<std::wstring> m_seen;
  std::vector<std::wstring> m_instances;
  bool m_open = false;
};

class FakeClient : public EverythingClient {
public:
  explicit FakeClient(Gate &gate) : m_gate(gate) {}

  bool isConnected() override { return true; }

  std::optional<std::vector<WinFileCandidate>> search(const EverythingSearch &search) override {
    m_gate.enter(search);
    if (m_gate.fail) { return std::nullopt; }
    if (m_gate.answer) { return m_gate.answer(search); }
    if (search.text.contains(L"startwith:")) { return std::vector<WinFileCandidate>{}; }
    return std::vector<WinFileCandidate>{{.path = search.text + L".txt"}};
  }

private:
  Gate &m_gate;
};

EverythingFileIndexer::ClientFactory fakeClients(Gate &gate) {
  return [&gate](const std::wstring &instance) {
    ++gate.connections;
    gate.recordInstance(instance);
    return std::make_unique<FakeClient>(gate);
  };
}

class RecordingClient : public EverythingClient {
public:
  struct State {
    std::mutex mutex;
    std::vector<EverythingSearch> searches;
    std::vector<WinFileCandidate> candidates;
  };

  explicit RecordingClient(std::shared_ptr<State> state) : m_state(std::move(state)) {}

  bool isConnected() override { return true; }

  std::optional<std::vector<WinFileCandidate>> search(const EverythingSearch &search) override {
    std::scoped_lock lock(m_state->mutex);
    m_state->searches.emplace_back(search);
    return m_state->candidates;
  }

private:
  std::shared_ptr<State> m_state;
};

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

TEST_CASE("names starting with the text have their own query", "[everything]") {
  Gate gate;
  EverythingFileIndexer indexer{fakeClients(gate)};
  gate.open();

  SECTION("plain text") {
    gate.answer = [](const EverythingSearch &search) {
      // the best name is outside the general query's window
      if (search.text == L"startwith:\"downloads\"") {
        return std::vector<WinFileCandidate>{{.path = "downloads", .isDirectory = true},
                                             {.path = "downloads.txt"}};
      }
      return std::vector<WinFileCandidate>{{.path = "a downloads.txt"}, {.path = "downloads.txt"}};
    };

    auto const results = chained(indexer, " downloads ").result();

    REQUIRE(gate.searches.size() == 2);
    CHECK(gate.searches[0].sort == EverythingSort::Name);
    CHECK(gate.searches[1].text == L"downloads");
    CHECK(gate.searches[1].sort == EverythingSort::Name);
    REQUIRE(results.size() == 3);
    CHECK(results[0].path == "downloads");
    CHECK(results[1].path == "downloads.txt");
    CHECK(results[2].path == "a downloads.txt");
  }

  SECTION("search syntax keeps a single query for the most recent matches") {
    chained(indexer, "ext:mkv lord").waitForFinished();
    REQUIRE(gate.searches.size() == 1);
    CHECK(gate.searches[0].text == L"ext:mkv lord");
    CHECK(gate.searches[0].sort == EverythingSort::DateModified);
  }

  SECTION("so does a regex") {
    chained(indexer, "@^lord").waitForFinished();
    REQUIRE(gate.searches.size() == 1);
    CHECK(gate.searches[0].regex);
    CHECK(gate.searches[0].sort == EverythingSort::DateModified);
  }

  SECTION("the category applies to both") {
    indexer.queryAsync("lord", {.category = vicinae::FileCategory::Directory}).waitForFinished();
    REQUIRE(gate.searches.size() == 2);
    CHECK(gate.searches[0].text == L"folder: startwith:\"lord\"");
    CHECK(gate.searches[1].text == L"folder: lord");
  }
}

TEST_CASE("excluded folders are left out of Everything queries and post-filtered", "[everything][excluded]") {
  auto state = std::make_shared<RecordingClient::State>();
  state->candidates = {
      {.path = "D:\\Secret", .isDirectory = true},
      {.path = "D:\\Secret\\report.txt"},
      {.path = "D:\\Secret2\\report.txt"},
      {.path = "E:\\anything\\report.txt"},
      {.path = "C:\\Work\\report.txt"},
  };

  EverythingFileIndexer indexer{
      [state](const std::wstring &) { return std::make_unique<RecordingClient>(state); }};
  indexer.setExcludedPaths(WinExcludedPaths{std::vector<std::string>{"D:/Secret/", "E:"}});

  auto const results = indexer.queryAsync("report").result();

  REQUIRE(state->searches.size() == 2);
  CHECK(state->searches[0].text == L"startwith:\"report\" !\"D:\\Secret\\\" !\"E:\\\"");
  CHECK(state->searches[1].text == L"report !\"D:\\Secret\\\" !\"E:\\\"");

  REQUIRE(results.size() == 2);
  std::vector<std::string> paths;
  paths.reserve(results.size());
  for (const auto &r : results) {
    paths.emplace_back(r.path.string());
  }
  CHECK(std::ranges::find(paths, "D:\\Secret2\\report.txt") != paths.end());
  CHECK(std::ranges::find(paths, "C:\\Work\\report.txt") != paths.end());
}

TEST_CASE("exclusion terms follow the text and its filters", "[everything][excluded]") {
  auto state = std::make_shared<RecordingClient::State>();
  EverythingFileIndexer indexer{
      [state](const std::wstring &) { return std::make_unique<RecordingClient>(state); }};
  indexer.setExcludedPaths(WinExcludedPaths{std::vector<std::string>{"D:\\", "C:\\Temp"}});

  (void)indexer.queryAsync("a | b").result();
  (void)indexer.queryAsync("notes", {.category = vicinae::FileCategory::Directory}).result();
  (void)indexer.queryAsync("", {.category = vicinae::FileCategory::Directory}).result();
  (void)indexer.queryAsync("   ").result();
  (void)indexer.queryAsync("\"open quote").result();

  REQUIRE(state->searches.size() == 5);
  CHECK(state->searches[0].text == L"a | b !\"D:\\\" !\"C:\\Temp\\\"");
  CHECK(state->searches[1].text == L"folder: startwith:\"notes\" !\"D:\\\" !\"C:\\Temp\\\"");
  CHECK(state->searches[2].text == L"folder: notes !\"D:\\\" !\"C:\\Temp\\\"");
  CHECK(state->searches[3].text == L"folder: !\"D:\\\" !\"C:\\Temp\\\"");
  CHECK(state->searches[4].text == L"\"open quote");
}

TEST_CASE("regex queries skip exclusion terms and post-filter candidates", "[everything][excluded]") {
  auto state = std::make_shared<RecordingClient::State>();
  state->candidates = {
      {.path = "D:\\Secret\\alpha.txt"},
      {.path = "C:\\Work\\alpha.txt"},
  };

  EverythingFileIndexer indexer{
      [state](const std::wstring &) { return std::make_unique<RecordingClient>(state); }};
  indexer.setExcludedPaths(WinExcludedPaths{std::vector<std::string>{"D:\\Secret"}});

  auto const results = indexer.queryAsync("@alpha.*").result();

  REQUIRE(state->searches.size() == 1);
  CHECK(state->searches[0].regex);
  CHECK(state->searches[0].text == L"alpha.*");
  REQUIRE(results.size() == 1);
  CHECK(results[0].path == "C:\\Work\\alpha.txt");
}

TEST_CASE("updating exclusions applies on the next query without restart", "[everything][excluded]") {
  auto state = std::make_shared<RecordingClient::State>();
  state->candidates = {
      {.path = "D:\\Archive\\doc.txt"},
      {.path = "C:\\Work\\doc.txt"},
  };

  EverythingFileIndexer indexer{
      [state](const std::wstring &) { return std::make_unique<RecordingClient>(state); }};

  CHECK(indexer.queryAsync("doc").result().size() == 2);

  indexer.setExcludedPaths(WinExcludedPaths{std::vector<std::string>{"D:\\Archive"}});
  auto const filtered = indexer.queryAsync("doc").result();
  REQUIRE(filtered.size() == 1);
  CHECK(filtered[0].path == "C:\\Work\\doc.txt");

  indexer.setExcludedPaths(WinExcludedPaths{});
  CHECK(indexer.queryAsync("doc").result().size() == 2);

  FilePreferences prefs;
  prefs.excludedIndexingPaths = {"C:\\Work"};
  indexer.preferencesChanged(prefs);
  auto const viaPrefs = indexer.queryAsync("doc").result();
  REQUIRE(viaPrefs.size() == 1);
  CHECK(viaPrefs[0].path == "D:\\Archive\\doc.txt");
}

TEST_CASE("updating settings does not block behind an in-flight query", "[everything][excluded]") {
  Gate gate;
  EverythingFileIndexer indexer{fakeClients(gate)};

  auto running = chained(indexer, "slow");
  REQUIRE(gate.waitForQueries(1));

  // If either call took m_mutex, it would deadlock here because gate is still closed.
  indexer.setInstanceName(L"1.5a");
  indexer.setExcludedPaths(WinExcludedPaths{std::vector<std::string>{"D:\\"}});

  gate.open();
  REQUIRE(running.result().size() == 1);

  auto const after = indexer.queryAsync("next").result();
  REQUIRE(after.size() == 1);
  CHECK(gate.connections == 2);
  CHECK(gate.instances() == std::vector<std::wstring>{L"", L"1.5a"});
  REQUIRE(gate.seen().size() == 2);
  CHECK(gate.seen()[1] == L"next !\"D:\\\"");
}
