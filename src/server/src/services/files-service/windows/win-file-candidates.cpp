#include "win-file-candidates.hpp"
#include <qstring.h>
#include <algorithm>
#include <ranges>
#include <tuple>
#include "fuzzy/fuzzy-searchable.hpp"
#include "utils/name-match.hpp"

vicinae::FileCategory winFileCategory(const WinFileCandidate &candidate) {
  return candidate.isDirectory ? vicinae::FileCategory::Directory
                               : vicinae::fileCategoryFor(candidate.path, false);
}

std::vector<IndexerFileResult> orderedWinFileResults(std::vector<WinFileCandidate> candidates,
                                                     const IndexerQueryParams &params) {
  std::vector<IndexerFileResult> results;

  results.reserve(candidates.size());

  for (WinFileCandidate &candidate : candidates) {
    auto const category = winFileCategory(candidate);

    if (params.category && *params.category != category) { continue; }

    results.emplace_back(IndexerFileResult{.path = std::move(candidate.path),
                                           .rank = static_cast<double>(candidates.size() - results.size()),
                                           .category = category,
                                           .mimeType = std::move(candidate.mimeType)});
  }

  return results;
}

std::vector<IndexerFileResult> rankedWinFileResults(std::vector<WinFileCandidate> candidates,
                                                    std::string_view query,
                                                    const IndexerQueryParams &params) {
  struct Scored {
    IndexerFileResult result;
    NameMatch match = NameMatch::None;
    int score = 0;
    std::uint64_t modified = 0;

    auto rank() const { return std::tuple(match, score, modified); }
  };

  fuzzy::Query const fuzzyQuery{query};
  QString const text = QString::fromUtf8(query.data(), static_cast<qsizetype>(query.size())).trimmed();
  std::vector<Scored> scored;

  scored.reserve(candidates.size());

  for (WinFileCandidate &candidate : candidates) {
    auto const category = winFileCategory(candidate);

    if (params.category && *params.category != category) { continue; }

    // via QString: path::string() throws for names outside the ANSI code page
    QString const name = QString::fromStdWString(candidate.path.filename().wstring());
    std::string const utf8Name = name.toStdString();
    auto const m = fuzzy::scoreWeighted({{utf8Name, 1.0}}, fuzzyQuery);
    bool const accepted = m.accepted();
    PathMatch path;

    if (!accepted) {
      QString const folders = QString::fromStdWString(candidate.path.parent_path().wstring());
      path = matchPath(folders, name, text, candidate.isDirectory);
    }

    bool const inFolders = path.found && path.startsWords;
    // the better the name fits its part of the text, the better; then the shorter one
    int const pathScore = path.found ? static_cast<int>(path.own) * 1000 - static_cast<int>(name.size()) : 0;

    scored.emplace_back(Scored{.result = IndexerFileResult{.path = std::move(candidate.path),
                                                           .category = category,
                                                           .mimeType = std::move(candidate.mimeType)},
                               .match = accepted    ? matchName(name, text, candidate.isDirectory)
                                        : inFolders ? NameMatch::InFolders
                                                    : NameMatch::None,
                               .score = accepted ? m.score : pathScore,
                               .modified = accepted || path.found ? candidate.modified : 0});
  }

  std::ranges::stable_sort(scored, std::ranges::greater{}, &Scored::rank);

  std::vector<IndexerFileResult> results;
  size_t const end = std::min(static_cast<size_t>(std::max(params.limit, 0)), scored.size());

  results.reserve(end);

  for (size_t i = 0; i < end; ++i) {
    scored[i].result.rank = static_cast<double>(end - i);
    results.emplace_back(std::move(scored[i].result));
  }

  return results;
}
