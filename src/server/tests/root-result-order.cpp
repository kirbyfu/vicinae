#include <catch2/catch_test_macros.hpp>
#include <string>
#include "builtins/root/root-result-order.hpp"

using namespace root_search;

namespace {

constexpr Affinity picked(std::uint64_t at) { return {Affinity::Exact, at}; }

// "i0 f1 i1": items and files in order
std::string merged(const std::vector<ItemEntry> &items, const std::vector<FileEntry> &files) {
  std::string out;
  for (const auto &entry : mergeResults(items, files)) {
    if (!out.empty()) { out += ' '; }
    out += (entry.isFile ? "f" : "i") + std::to_string(entry.index);
  }
  return out;
}

} // namespace

TEST_CASE("the latest pick for the text comes first, file or not", "[root-result-order]") {
  ItemEntry const app{.title = NameMatch::Exact};
  FileEntry const folder{.name = NameMatch::Exact};

  CHECK(merged({app}, {folder}) == "i0");
  CHECK(merged({app}, {{.affinity = picked(5), .name = NameMatch::Exact}}) == "f0 i0");
  CHECK(merged({{.affinity = picked(9), .title = NameMatch::Exact}},
               {{.affinity = picked(5), .name = NameMatch::Exact}}) == "i0 f0");
  CHECK(merged({{.affinity = picked(5), .title = NameMatch::Exact}},
               {{.affinity = picked(9), .name = NameMatch::Contains}}) == "f0 i0");
}

TEST_CASE("an alias stays above picked files", "[root-result-order]") {
  CHECK(merged({{.aliased = true}, {.title = NameMatch::Exact}}, {{.affinity = picked(5)}}) == "i0 f0 i1");
}

TEST_CASE("files pass entries that match worse", "[root-result-order]") {
  ItemEntry const title{.title = NameMatch::WordStarts};
  ItemEntry const keyword{.keyword = true};
  ItemEntry const scattered{};
  FileEntry const exact{.name = NameMatch::Exact};
  FileEntry const prefix{.name = NameMatch::PrefixWord};
  FileEntry const contains{.name = NameMatch::Contains};

  CHECK(merged({title, keyword, scattered}, {exact, prefix, contains}) == "i0 f0 i1 f1 i2");
  // the order of the items never changes
  CHECK(merged({scattered, title}, {exact}) == "i0 i1");
  CHECK(merged({}, {exact, prefix}).empty());
}

TEST_CASE("only a few unpicked files are merged", "[root-result-order]") {
  std::vector<FileEntry> const files(20, FileEntry{.name = NameMatch::Exact});
  CHECK(mergeResults({ItemEntry{}}, files).size() == 1 + MAX_MERGED_FILES);
}
