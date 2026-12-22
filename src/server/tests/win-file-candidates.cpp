#include <catch2/catch_test_macros.hpp>
#include <string>
#include <vector>
#include "services/files-service/windows/win-file-candidates.hpp"

namespace {

std::vector<std::string> ranked(std::vector<WinFileCandidate> candidates, std::string_view query,
                                const IndexerQueryParams &params = {}) {
  std::vector<std::string> names;
  for (const auto &result : rankedWinFileResults(std::move(candidates), query, params)) {
    names.emplace_back(result.path.string());
  }
  return names;
}

} // namespace

TEST_CASE("better name matches rank first", "[win-file-candidates]") {
  auto const names = ranked({{.path = "mydownloads.txt", .modified = 9},
                             {.path = "old downloads.txt", .modified = 8},
                             {.path = "downloadsformat.ts", .modified = 7},
                             {.path = "downloads 2024.txt", .modified = 6},
                             {.path = "Downloads.cpp", .modified = 5},
                             {.path = "Downloads", .isDirectory = true, .modified = 1}},
                            "downloads");

  CHECK(names == std::vector<std::string>{"Downloads", "Downloads.cpp", "downloads 2024.txt",
                                          "downloadsformat.ts", "old downloads.txt", "mydownloads.txt"});
}

TEST_CASE("equally good names rank by date", "[win-file-candidates]") {
  auto const names = ranked({{.path = "report a.txt", .modified = 1},
                             {.path = "report b.txt", .modified = 3},
                             {.path = "report c.txt", .modified = 2}},
                            "report");

  CHECK(names == std::vector<std::string>{"report b.txt", "report c.txt", "report a.txt"});
}

TEST_CASE("words match in any order", "[win-file-candidates]") {
  auto const names = ranked({{.path = "notes.txt"}, {.path = "lord of mysteries - 1.mkv"}}, "mkv lord of");

  REQUIRE(names.size() == 2);
  CHECK(names.front() == "lord of mysteries - 1.mkv");
}

TEST_CASE("candidates without a name match keep their order at the end", "[win-file-candidates]") {
  auto const names = ranked(
      {{.path = "x.bin", .modified = 1}, {.path = "y.bin", .modified = 2}, {.path = "lord.mkv"}}, "lord");

  CHECK(names == std::vector<std::string>{"lord.mkv", "x.bin", "y.bin"});
}

TEST_CASE("words may be spread over the folders above", "[win-file-candidates]") {
  // '/' so that these are paths on every platform
  auto const names = ranked({{.path = "D:/x/async/amiscuous.txt", .modified = 9},
                             {.path = "D:/Syncthing/Misc backup", .isDirectory = true, .modified = 8},
                             {.path = "D:/Syncthing/x/old misc.txt", .modified = 7},
                             {.path = "D:/Syncthing/Misc", .isDirectory = true, .modified = 1},
                             {.path = "D:/x/sync misc.txt", .modified = 1}},
                            "sync misc");

  CHECK(names == std::vector<std::string>{"D:/x/sync misc.txt", "D:/Syncthing/Misc",
                                          "D:/Syncthing/Misc backup", "D:/Syncthing/x/old misc.txt",
                                          "D:/x/async/amiscuous.txt"});
}
