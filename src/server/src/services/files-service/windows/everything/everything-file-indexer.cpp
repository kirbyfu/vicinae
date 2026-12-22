#include <QtConcurrent/QtConcurrentRun>
#include <QPromise>
#include <qlogging.h>
#include <qstring.h>
#include <algorithm>
#include <chrono>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_set>
#include <common/file-category.hpp>
#include "everything-file-indexer.hpp"

namespace {

constexpr char REGEX_PREFIX = '@';
constexpr std::chrono::milliseconds SLOW_QUERY_THRESHOLD{1000};
constexpr int MIN_CANDIDATE_POOL = 250;
constexpr int CANDIDATE_POOL_MULTIPLIER = 5;
// name-sorted queries cost Everything about the same whatever the number of results
constexpr int NAME_CANDIDATE_POOL = 5000;
constexpr int PREFIX_CANDIDATE_POOL = 500;
constexpr std::string_view SEARCH_SYNTAX = ":\"*?|!<>\\/";

std::optional<std::wstring> categoryFilter(vicinae::FileCategory category) {
  using vicinae::FileCategory;

  if (category == FileCategory::Directory) { return L"folder:"; }

  bool const other = category == FileCategory::Other;
  std::span<const FileCategory> const categories =
      other ? std::span<const FileCategory>{vicinae::EXTENSION_CATEGORIES}
            : std::span<const FileCategory>{&category, 1};
  std::wstring filter = other ? L"file: !ext:" : L"ext:";
  bool first = true;

  for (FileCategory c : categories) {
    for (std::string_view ext : vicinae::extensionsForCategory(c)) {
      if (!first) { filter += L';'; }
      first = false;
      filter += std::wstring{ext.begin(), ext.end()};
    }
  }

  if (first) { return std::nullopt; }

  return filter;
}

EverythingSearch buildSearch(std::string_view query, const IndexerQueryParams &params) {
  EverythingSearch search{.maxResults = params.limit};

  if (query.starts_with(REGEX_PREFIX)) {
    search.regex = true;
    query.remove_prefix(1);
  }

  search.text =
      QString::fromUtf8(query.data(), static_cast<qsizetype>(query.size())).trimmed().toStdWString();

  if (search.text.empty()) { search.regex = false; }

  if (params.category && !search.regex) {
    if (auto filter = categoryFilter(*params.category)) {
      search.text = search.text.empty() ? *filter : *filter + L' ' + search.text;
    }
  }

  return search;
}

// The queries whose merged results get ranked by name.
std::vector<EverythingSearch> rankedSearches(std::string_view nameQuery, const EverythingSearch &search,
                                             const IndexerQueryParams &params) {
  EverythingSearch matches = search;

  // search syntax can match on anything, not just the name: keep the most recent matches
  if (nameQuery.find_first_of(SEARCH_SYNTAX) != std::string_view::npos) {
    matches.maxResults = std::max(MIN_CANDIDATE_POOL, params.limit * CANDIDATE_POOL_MULTIPLIER);
    return {std::move(matches)};
  }

  // Everything can't sort by relevance and any other order can cut the best names. Names starting with the
  // text come from their own query: it is nearly free, and sorted by name it starts with the exact ones.
  EverythingSearch prefix = buildSearch("startwith:\"" + std::string{nameQuery} + '"', params);

  prefix.maxResults = std::max(PREFIX_CANDIDATE_POOL, params.limit);
  prefix.sort = EverythingSort::Name;
  matches.maxResults = std::max(NAME_CANDIDATE_POOL, params.limit);
  matches.sort = EverythingSort::Name;

  return {std::move(prefix), std::move(matches)};
}

} // namespace

EverythingFileIndexer::EverythingFileIndexer(ClientFactory connectClient)
    : m_connectClient(std::move(connectClient)) {}

bool EverythingFileIndexer::ensureClient() const {
  if (m_client && m_client->isConnected()) { return true; }

  m_client = m_connectClient(m_instanceName);

  return m_client != nullptr;
}

bool EverythingFileIndexer::isAvailable() const {
  // Called from the UI thread (backend selection, extension launch). Never wait behind an
  // in-flight query: it can be blocked on Everything's IPC for as long as Everything is stalled.
  std::unique_lock lock(m_mutex, std::try_to_lock);

  if (!lock.owns_lock()) { return m_available; }

  m_available = ensureClient();
  return m_available;
}

void EverythingFileIndexer::setInstanceName(std::wstring name) {
  std::scoped_lock lock(m_mutex);

  if (name == m_instanceName) { return; }

  m_instanceName = std::move(name);
  m_client.reset();
}

std::vector<IndexerFileResult> EverythingFileIndexer::runQuery(const std::string &query,
                                                               const IndexerQueryParams &params,
                                                               const std::function<bool()> &isCanceled) {
  if (params.limit <= 0) { return {}; }

  EverythingSearch search = buildSearch(query, params);

  if (search.text.empty()) { return {}; }

  // Regex and category-only listings keep Everything's order: most recently modified first.
  std::string const nameQuery = QString::fromStdString(query).trimmed().toStdString();
  bool const rankByName = !search.regex && !nameQuery.empty();
  std::vector<EverythingSearch> const searches =
      rankByName ? rankedSearches(nameQuery, search, params) : std::vector{std::move(search)};
  std::vector<WinFileCandidate> candidates;

  {
    std::scoped_lock lock(m_mutex);

    // superseded while waiting behind another query: leave the client and its availability alone
    if (isCanceled()) { return {}; }

    m_available = ensureClient();

    if (!m_available) { return {}; }

    std::unordered_set<std::filesystem::path::string_type> seen;

    for (const EverythingSearch &part : searches) {
      if (isCanceled()) { return {}; }

      auto const started = std::chrono::steady_clock::now();
      auto found = m_client->search(part);
      auto const elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);

      if (elapsed >= SLOW_QUERY_THRESHOLD) {
        qWarning() << "EverythingFileIndexer: query" << QString::fromStdWString(part.text) << "took"
                   << elapsed.count() << "ms";
      }

      if (!found) {
        m_client.reset();
        m_available = false;
        return {};
      }

      if (searches.size() == 1) {
        candidates = std::move(*found);
        break;
      }

      for (WinFileCandidate &candidate : *found) {
        if (seen.insert(candidate.path.native()).second) { candidates.emplace_back(std::move(candidate)); }
      }
    }
  }

  if (rankByName) { return rankedWinFileResults(std::move(candidates), nameQuery, params); }

  return orderedWinFileResults(std::move(candidates), params);
}

QFuture<std::vector<IndexerFileResult>> EverythingFileIndexer::queryAsync(std::string_view query,
                                                                          const IndexerQueryParams &params) {
  return QtConcurrent::run(
      [this, params, q = std::string(query)](QPromise<std::vector<IndexerFileResult>> &promise) {
        promise.addResult(runQuery(q, params, [&promise] { return promise.isCanceled(); }));
      });
}
