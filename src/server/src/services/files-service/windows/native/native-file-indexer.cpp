#include "native-file-indexer.hpp"
#include <QtConcurrent/QtConcurrentRun>
#include <QPromise>
#include <qlogging.h>
#include <qstring.h>
#include <algorithm>
#include <thread>
#include <common/file-category.hpp>
#include "services/files-service/windows/win-file-candidates.hpp"
#include "vicinae.hpp"

namespace {

constexpr std::size_t MAX_SEARCH_THREADS = 8;
constexpr std::uint32_t CANDIDATES_PER_DRIVE = 250;
constexpr std::uint64_t EPOCH_AS_FILETIME_SECONDS = 11'644'473'600;
constexpr std::uint64_t FILETIME_TICKS = 10'000'000;

fidx::ExclusionRules exclusionRules(const WinExcludedPaths &excluded) {
  fidx::ExclusionRules rules;
  for (const auto &prefix : excluded.prefixes()) {
    rules.paths.emplace_back(QString::fromStdWString(prefix).toStdString());
  }
  return rules;
}

fidx::Query buildQuery(const std::string &text, const IndexerQueryParams &params) {
  using vicinae::FileCategory;

  fidx::Query query{.text = text, .limit = CANDIDATES_PER_DRIVE, .matchFolders = true};

  if (params.nearFolder) { query.nearFolder = *params.nearFolder; }
  if (!params.category) { return query; }

  if (*params.category == FileCategory::Directory) {
    query.foldersOnly = true;
  } else if (*params.category == FileCategory::Other) {
    query.filesOnly = true;
    for (FileCategory const category : vicinae::EXTENSION_CATEGORIES) {
      auto const extensions = vicinae::extensionsForCategory(category);
      query.excludedExtensions.insert(query.excludedExtensions.end(), extensions.begin(), extensions.end());
    }
  } else {
    auto const extensions = vicinae::extensionsForCategory(*params.category);
    query.extensions.assign(extensions.begin(), extensions.end());
  }

  return query;
}

} // namespace

NativeFileIndexer::NativeFileIndexer()
    : m_pool(std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, MAX_SEARCH_THREADS)) {
  m_queries.setMaxThreadCount(2);
}

NativeFileIndexer::~NativeFileIndexer() { m_queries.waitForDone(); }

void NativeFileIndexer::setEnabled(bool enabled) {
  std::vector<std::unique_ptr<fidx::win::VolumeIndexer>> stopped; // joined outside of the lock
  std::scoped_lock lock(m_mutex);

  if (enabled != m_volumes.empty()) { return; }

  if (!enabled) {
    stopped = std::move(m_volumes);
    m_volumes.clear();
    return;
  }

  auto const directory = Omnicast::cacheDir() / "file-index";
  std::error_code ec;
  std::filesystem::create_directories(directory, ec);

  for (char const letter : fidx::win::indexableDrives()) {
    m_volumes.emplace_back(std::make_unique<fidx::win::VolumeIndexer>(
        letter, directory / (std::string{letter} + ".fidx"), exclusionRules(m_excluded), m_pool,
        [](const std::string &message) { qInfo() << "File index:" << QString::fromStdString(message); }));
  }
}

void NativeFileIndexer::preferencesChanged(const FilePreferences &preferences) {
  WinExcludedPaths excluded{preferences.excludedIndexingPaths};
  std::scoped_lock lock(m_mutex);

  if (excluded.prefixes() == m_excluded.prefixes()) { return; }

  m_excluded = std::move(excluded);

  for (const auto &volume : m_volumes) {
    volume->setExclusions(exclusionRules(m_excluded));
  }
}

void NativeFileIndexer::rebuildIndex() {
  std::scoped_lock lock(m_mutex);
  for (const auto &volume : m_volumes) {
    volume->rebuild();
  }
}

bool NativeFileIndexer::isAvailable() const {
  std::scoped_lock lock(m_mutex);
  return std::ranges::all_of(m_volumes, [](const auto &v) { return v->settled(); }) &&
         std::ranges::any_of(m_volumes, [](const auto &v) { return v->index() != nullptr; });
}

std::optional<AbstractFileIndexer::KnownFile>
NativeFileIndexer::lookUp(const std::filesystem::path &path) const {
  constexpr std::uint32_t MAX_NAMESAKES = 5000;
  QString const text = QString::fromStdWString(path.wstring());
  QString const name = QString::fromStdWString(path.filename().wstring());
  std::shared_ptr<const fidx::Index> index;

  if (text.size() < 4 || text.at(1) != u':' || name.isEmpty()) { return std::nullopt; }

  {
    std::scoped_lock lock(m_mutex);
    for (const auto &volume : m_volumes) {
      if (QChar(volume->letter()) == text.at(0).toUpper()) { index = volume->index(); }
    }
  }

  if (!index) { return std::nullopt; }

  auto const result = index->search({.text = name.toStdString(), .limit = MAX_NAMESAKES}, m_pool);

  for (const fidx::Hit &hit : result.hits) {
    if (hit.tier != fidx::Tier::ExactName) { break; } // the best come first
    if (QString::fromStdString(hit.path).compare(text, Qt::CaseInsensitive) == 0) {
      return KnownFile{.exists = true, .isDirectory = hit.isDirectory};
    }
  }

  if (result.totalMatches > MAX_NAMESAKES) { return std::nullopt; }

  return KnownFile{};
}

std::vector<std::shared_ptr<const fidx::Index>> NativeFileIndexer::indexes() const {
  std::vector<std::shared_ptr<const fidx::Index>> result;
  std::scoped_lock lock(m_mutex);

  for (const auto &volume : m_volumes) {
    if (auto index = volume->index()) { result.emplace_back(std::move(index)); }
  }

  return result;
}

std::vector<IndexerFileResult> NativeFileIndexer::runQuery(const std::string &query,
                                                           const IndexerQueryParams &params,
                                                           const std::stop_token &stop,
                                                           const std::function<bool()> &isCanceled) const {
  if (params.limit <= 0) { return {}; }

  std::string const text = QString::fromStdString(query).trimmed().toStdString();
  fidx::Query const request = buildQuery(text, params);
  std::vector<WinFileCandidate> candidates;

  for (const auto &index : indexes()) {
    if (isCanceled() || stop.stop_requested()) { return {}; }

    for (const fidx::Hit &hit : index->search(request, m_pool, nullptr, stop).hits) {
      candidates.emplace_back(WinFileCandidate{
          .path = QString::fromStdString(hit.path).toStdWString(),
          .isDirectory = hit.isDirectory,
          .modified = hit.mtime ? (hit.mtime + EPOCH_AS_FILETIME_SECONDS) * FILETIME_TICKS : 0,
      });
    }
  }

  if (params.nearFolder) { return orderedWinFileResults(std::move(candidates), params); }
  if (!text.empty()) { return rankedWinFileResults(std::move(candidates), text, params); }

  std::ranges::stable_sort(candidates, std::ranges::greater{}, &WinFileCandidate::modified);
  auto results = orderedWinFileResults(std::move(candidates), params);

  if (std::cmp_greater(results.size(), params.limit)) {
    results.resize(static_cast<std::size_t>(params.limit));
  }

  return results;
}

QFuture<std::vector<IndexerFileResult>> NativeFileIndexer::queryAsync(std::string_view query,
                                                                      const IndexerQueryParams &params) {
  std::stop_token stop;

  if (params.nearFolder) {
    m_nearbyQuery.request_stop();
    m_nearbyQuery = {};
    stop = m_nearbyQuery.get_token();
  }

  return QtConcurrent::run(&m_queries, [this, params, stop, q = std::string(query)](
                                           QPromise<std::vector<IndexerFileResult>> &promise) {
    promise.addResult(runQuery(q, params, stop, [&promise] { return promise.isCanceled(); }));
  });
}
