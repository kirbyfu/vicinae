#include <catch2/catch_test_macros.hpp>
#include <string>
#include <vector>
#include "services/explorer-search/nearby-files.hpp"

namespace {

using Pick = VisitTracker::Pick;
using Affinity = VisitTracker::QueryAffinity;
using Paths = std::vector<std::string>;

const QString FOLDER = QStringLiteral("C:\\Work");

std::vector<NearbyFile> files(const Paths &paths) {
  std::vector<NearbyFile> result;
  for (const auto &path : paths) {
    result.emplace_back(NearbyFile{.path = QString::fromStdString(path)});
  }
  return result;
}

Paths ranked(const Paths &paths, const char *query, const std::vector<Pick> &picks = {},
             const QString &folder = FOLDER, std::size_t limit = 50) {
  Paths result;
  for (const auto &file : rankNearby(files(paths), query, folder, picks, limit)) {
    result.emplace_back(file.path.toStdString());
  }
  return result;
}

} // namespace

TEST_CASE("the folder's own items come first, then those below it", "[nearby-files]") {
  CHECK(ranked({"C:\\report", "C:\\Work\\sub\\report", "C:\\work\\old report.txt", "C:\\Workshop\\report"},
               "report") ==
        Paths{"C:\\work\\old report.txt", "C:\\Work\\sub\\report", "C:\\report", "C:\\Workshop\\report"});
}

TEST_CASE("past picks rank by how they relate to the text, then by date", "[nearby-files]") {
  std::vector<Pick> const picks{
      {.key = "C:\\Work\\d rep", .lastVisitedAt = 99},
      {.key = "C:\\Work\\C REP", .affinity = {.tier = Affinity::Prefix, .lastPickedAt = 50}},
      {.key = "C:\\Work\\b rep", .affinity = {.tier = Affinity::Exact, .lastPickedAt = 1}},
      {.key = "C:\\Work\\a rep", .affinity = {.tier = Affinity::Exact, .lastPickedAt = 2}},
      {.key = "D:\\rep", .affinity = {.tier = Affinity::Exact, .lastPickedAt = 100}},
  };
  CHECK(ranked({"D:\\rep", "C:\\Work\\rep", "C:\\Work\\d rep", "C:\\Work\\c rep", "C:\\Work\\b rep",
                "C:\\Work\\a rep"},
               "rep", picks) == Paths{"C:\\Work\\a rep", "C:\\Work\\b rep", "C:\\Work\\c rep",
                                      "C:\\Work\\d rep", "C:\\Work\\rep", "D:\\rep"});
}

TEST_CASE("better name matches, then shorter names, then the input order", "[nearby-files]") {
  CHECK(ranked({"C:\\rep\\x", "C:\\carepack", "C:\\my rep b", "C:\\my rep a", "C:\\repositories",
                "C:\\report", "C:\\rep"},
               "rep", {}, {}) == Paths{"C:\\rep", "C:\\report", "C:\\repositories", "C:\\my rep b",
                                       "C:\\my rep a", "C:\\carepack", "C:\\rep\\x"});
}

TEST_CASE("duplicates and everything over the limit are dropped", "[nearby-files]") {
  CHECK(ranked({"C:\\Work\\a1", "c:\\work\\A1", "C:\\Work\\a2", "C:\\Work\\a3"}, "a", {}, FOLDER, 2) ==
        Paths{"C:\\Work\\a1", "C:\\Work\\a2"});
}

TEST_CASE("distance from drive and network roots", "[nearby-files]") {
  using Distance = NearbyFile::Distance;
  CHECK(distanceFromFolder("C:\\a", "C:\\") == Distance::InFolder);
  CHECK(distanceFromFolder("C:\\a\\b", "C:\\") == Distance::Below);
  CHECK(distanceFromFolder("D:\\a", "C:\\") == Distance::Elsewhere);
  CHECK(distanceFromFolder("\\\\nas\\share\\a", "\\\\nas\\share") == Distance::InFolder);
  CHECK(distanceFromFolder("C:\\Work", "C:\\Work") == Distance::Elsewhere);
  CHECK(NearbyFile{.path = "C:\\a"}.parentFolder() == "C:\\");
  CHECK(NearbyFile{.path = "C:\\a\\b"}.parentFolder() == "C:\\a");
}

TEST_CASE("the filter needs every word in the name", "[nearby-files]") {
  auto const items = files({"C:\\Work\\Lord of Mysteries.mkv", "C:\\Work\\lord.txt", "C:\\Work\\work.txt"});
  CHECK(filterNearby(items, " mkv  LORD ").size() == 1);
  CHECK(filterNearby(items, "lord").size() == 2);
  CHECK(filterNearby(items, "work").size() == 1); // not through the folder
  CHECK(filterNearby(items, "  ").empty());
}
