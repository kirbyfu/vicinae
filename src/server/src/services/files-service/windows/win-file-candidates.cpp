#include "win-file-candidates.hpp"
#include <qstring.h>
#include <algorithm>
#include <ranges>
#include <tuple>
#include "fuzzy/fuzzy-searchable.hpp"

namespace {

enum class NameMatch { None, Contains, WordStarts, Prefix, PrefixWord, Stem, Exact };

bool isWordStart(QStringView name, qsizetype pos) {
  if (pos == 0) { return true; }

  QChar const previous = name.at(pos - 1);
  QChar const current = name.at(pos);

  return !previous.isLetterOrNumber() || !current.isLetterOrNumber() ||
         (previous.isLower() && current.isUpper()) || (previous.isDigit() != current.isDigit());
}

bool isWordEnd(QStringView name, qsizetype pos) { return pos == name.size() || isWordStart(name, pos); }

bool containsWordStart(QStringView name, QStringView word) {
  for (qsizetype pos = name.indexOf(word, 0, Qt::CaseInsensitive); pos >= 0;
       pos = name.indexOf(word, pos + 1, Qt::CaseInsensitive)) {
    if (isWordStart(name, pos)) { return true; }
  }

  return false;
}

NameMatch matchName(QStringView name, bool isDirectory, QStringView query, const QStringList &words) {
  if (name.startsWith(query, Qt::CaseInsensitive)) {
    if (name.size() == query.size()) { return NameMatch::Exact; }
    if (!isDirectory && name.lastIndexOf(u'.') == query.size()) { return NameMatch::Stem; }
    return isWordEnd(name, query.size()) ? NameMatch::PrefixWord : NameMatch::Prefix;
  }

  auto const startsWord = [&](const QString &word) { return containsWordStart(name, word); };

  return std::ranges::all_of(words, startsWord) ? NameMatch::WordStarts : NameMatch::Contains;
}

} // namespace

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
  QStringList const words = text.split(u' ', Qt::SkipEmptyParts);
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

    scored.emplace_back(
        Scored{.result = IndexerFileResult{.path = std::move(candidate.path),
                                           .category = category,
                                           .mimeType = std::move(candidate.mimeType)},
               .match = accepted ? matchName(name, candidate.isDirectory, text, words) : NameMatch::None,
               .score = accepted ? m.score : 0,
               .modified = accepted ? candidate.modified : 0});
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
