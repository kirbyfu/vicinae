#pragma once
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <common/file-category.hpp>
#include "services/files-service/abstract-file-indexer.hpp"

struct WinFileCandidate {
  std::filesystem::path path;
  std::optional<std::string> mimeType;
  bool isDirectory = false;
  // FILETIME, 0 when the indexer doesn't provide it
  std::uint64_t modified = 0;
};

vicinae::FileCategory winFileCategory(const WinFileCandidate &candidate);
std::vector<IndexerFileResult> orderedWinFileResults(std::vector<WinFileCandidate> candidates,
                                                     const IndexerQueryParams &params);

// Ranks candidates by how well their file name matches `query`, keeping at most `params.limit`: exact names,
// then exact names without extension, names starting with the query, names with every word at the start of a
// word, and the rest. Within a group the fuzzy score decides, then the most recently modified.
// Candidates the matcher rejects (e.g. matched on their folder or through search syntax) come last; ties keep
// the input order.
std::vector<IndexerFileResult> rankedWinFileResults(std::vector<WinFileCandidate> candidates,
                                                    std::string_view query, const IndexerQueryParams &params);
