#include "builtins/file/search-files-view-host.hpp"
#include "keyboard/keybind.hpp"
#include "service-registry.hpp"
#include "services/builtin-icon/builtin-icon.hpp"
#include "services/files-service/file-service.hpp"
#include "ui/action-panel/action-panel-state.hpp"
#include "ui/action-panel/action.hpp"
#include "utils/utils.hpp"
#include "ui/views/view-utils.hpp"
#include <common/file-category.hpp>
#include <QFileInfo>
#include <QMimeDatabase>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>
#include <ranges>

using namespace std::chrono_literals;

namespace fs = std::filesystem;

namespace {

bool isExplicitPathQuery(QStringView text) {
  if (text.isEmpty()) return false;

  if (text.startsWith(u'/') || text == u"~" || text.startsWith(u"~/")) return true;
  if (text == u"." || text == u"..") return true;
  if (text.startsWith(u"./") || text.startsWith(u"../")) return true;

#ifdef Q_OS_WIN
  if (text.startsWith(u'\\') || text.contains(u'\\')) return true;
  if (text.size() >= 3 && text.at(1) == u':' && (text.at(2) == u'/' || text.at(2) == u'\\')) { return true; }
#endif

  return false;
}

vicinae::FileCategory categoryForPath(const fs::path &path) {
  std::error_code ec;
  return vicinae::fileCategoryFor(path, fs::is_directory(path, ec));
}

// Of its own, so that a stuck disk only holds up previews. Never destroyed: that would wait for the disk.
QThreadPool *detailPool() {
  static auto *pool = [] {
    auto *created = new QThreadPool;
    created->setMaxThreadCount(2);
    return created;
  }();
  return pool;
}

constexpr qint64 SLOW_SEARCH_MS = 150;

} // namespace

QUrl SearchFilesViewHost::qmlComponentUrl() const { return qml::componentUrl(u"SearchFilesView"); }

QUrl SearchFilesViewHost::qmlSearchAccessoryUrl() const {
  return qml::componentUrl(u"CategoryFilterAccessory");
}

QVariantMap SearchFilesViewHost::qmlProperties() {
  return {{QStringLiteral("host"), QVariant::fromValue(this)}};
}

void SearchFilesViewHost::initialize() {
  BaseView::initialize();
  initModel();

  m_section.setOnFileSelected([this](const fs::path &p) { loadDetail(p); });
  m_section.setOnToggleDetail([this] { toggleDetail(); });
  m_section.setOnToggleFoldersOnly([this] { toggleFoldersOnly(); });
  m_section.setFoldersOnlyActionTitle([this] { return foldersOnlyActionTitle(); });
  m_detailEnabled = command()->storage().getItem("showDetail").toBool(true);
  m_section.setShowParentPath(!m_detailEnabled);
  model()->addSource(&m_section);

  setSearchPlaceholderText(tr("Search for files..."));
  m_categoryFilterModel.setStringOptions(categoryFilterOptions());
  restoreCategoryFilter();
  setActions(emptyActionPanel());

  m_debounce.setSingleShot(true);
  connect(&m_debounce, &QTimer::timeout, this, &SearchFilesViewHost::handleDebounce);
  connect(&m_pendingResults, &Watcher::finished, this, &SearchFilesViewHost::handleSearchResults);
  connect(&m_pendingDetail, &QFutureWatcher<FileDetail>::finished, this, &SearchFilesViewHost::handleDetail);
  connect(&m_pendingRecent, &RecentWatcher::finished, this, &SearchFilesViewHost::handleRecentFiles);
}

void SearchFilesViewHost::loadInitialData() { renderEmptyQuery(); }

void SearchFilesViewHost::textChanged(const QString &text) {
  if (m_pendingResults.isRunning()) m_pendingResults.future().cancelChain();
  if (m_pendingRecent.isRunning()) m_pendingRecent.cancel();

  if (text.isEmpty()) {
    m_debounce.stop();
    renderEmptyQuery();
    return;
  }

  std::error_code ec;
  auto const trimmed = QStringView{text}.trimmed();
  auto path = expandPath(trimmed.toString().toStdString());
  if (isExplicitPathQuery(trimmed) && path != "/" && fs::exists(path, ec)) {
    m_debounce.stop();
    m_resultMode = ResultMode::DirectPath;
    setLoading(false);

    if (auto category = selectedCategory(); category && categoryForPath(path) != *category) {
      m_section.setFiles({}, tr("Direct file path"));
      return;
    }

    m_section.setFiles({{.path = path}}, tr("Direct file path"));
    return;
  }

  auto const debounce = context()->services->fileService()->indexer()->queryDebounce();

  if (debounce == 0ms) {
    handleDebounce();
    return;
  }

  m_debounce.start(debounce);
}

void SearchFilesViewHost::renderRecentFiles() {
  auto fileService = context()->services->fileService();

  if (m_pendingRecent.isRunning()) m_pendingRecent.cancel();

  m_resultMode = ResultMode::Recent;
  setLoading(true);
  m_pendingRecent.setFuture(
      fileService->recentFilesAsync({.limit = RECENT_FILES_LIMIT, .category = selectedCategory()}));
}

void SearchFilesViewHost::handleRecentFiles() {
  if (!m_pendingRecent.isFinished() || m_pendingRecent.isCanceled()) return;
  if (m_resultMode != ResultMode::Recent) return;
  if (!searchText().isEmpty()) return;

  auto recentFiles = m_pendingRecent.result();

  if (recentFiles.empty()) {
    startIndexedSearch({});
    return;
  }

  setLoading(false);
  std::vector<FileRow> rows;
  rows.reserve(recentFiles.size());
  for (auto &path : recentFiles) {
    rows.push_back({.path = std::move(path)});
  }
  m_section.setFiles(std::move(rows), tr("Recently Accessed"));
}

void SearchFilesViewHost::renderEmptyQuery() {
  if (!context()->services->fileService()->recentFiles()->isAvailable()) {
    startIndexedSearch({});
    return;
  }

  renderRecentFiles();
}

void SearchFilesViewHost::startIndexedSearch(const QString &query) {
  auto fileService = context()->services->fileService();

  if (m_pendingResults.isRunning()) m_pendingResults.future().cancelChain();

  m_lastSearchText = query;
  m_resultMode = ResultMode::IndexedSearch;
  setLoading(true);
  m_searchTimer.start();
  auto future = fileService->queryAsync(query.toStdString(), {.category = selectedCategory()});
  // the watcher still reports it; this only keeps the previous results from being drawn once more
  fileService->waitBriefly(future);
  m_pendingResults.setFuture(future);
}

void SearchFilesViewHost::handleDebounce() {
  QString const query = searchText();

  if (query.isEmpty()) {
    renderEmptyQuery();
    return;
  }

  startIndexedSearch(query);
}

void SearchFilesViewHost::handleSearchResults() {
  if (!m_pendingResults.isFinished() || m_pendingResults.isCanceled()) return;
  if (m_resultMode != ResultMode::IndexedSearch) return;
  if (searchText() != m_lastSearchText) return;

  qint64 const found = m_searchTimer.elapsed();
  setLoading(false);
  std::vector<FileRow> rows;

  for (auto &file : m_pendingResults.result()) {
    rows.push_back({std::move(file.path), file.category == vicinae::FileCategory::Directory});
  }

  m_section.setFiles(std::move(rows), m_lastSearchText.isEmpty() ? tr("Recently Modified") : tr("Results"));

  if (qint64 const total = m_searchTimer.elapsed(); total >= SLOW_SEARCH_MS) {
    qInfo().noquote() << QStringLiteral("Slow file search: results after %1 ms, shown %2 ms later")
                             .arg(found)
                             .arg(total - found);
  }
}

// The preview reads the file, which can take long on a slow, sleeping or remote disk. The selection moves
// with every key typed, so none of that may happen on this thread.
void SearchFilesViewHost::loadDetail(const fs::path &path) {
  bool const sameFile = m_selectedPath == path && m_hasDetail;

  m_selectedPath = path;
  if (!m_detailEnabled) return;

  m_hasDetail = true;
  m_detailName = QString::fromStdString(getLastPathComponent(path));
  m_detailPath = QString::fromStdString(compressPath(path).string());

  if (!sameFile) {
    m_detailMimeType.clear();
    m_detailLastModified.clear();
    m_detailImageSource.clear();
    m_detailTextContent.clear();
  }

  emit detailChanged();

  m_pendingDetail.cancel(); // skipped if it has not started yet
  m_pendingDetail.setFuture(QtConcurrent::run(detailPool(), [path]() {
    QMimeDatabase mimeDb;
    auto preview = qml::resolveFilePreview(path, mimeDb);

    return FileDetail{
        .path = path,
        .mimeType = std::move(preview.mimeType),
        .lastModified = QFileInfo(QString::fromStdString(path.string())).lastModified().toString(),
        .imageSource = std::move(preview.imageSource),
        .textContent = std::move(preview.textContent),
    };
  }));
}

void SearchFilesViewHost::handleDetail() {
  if (m_pendingDetail.future().resultCount() == 0) return;

  auto detail = m_pendingDetail.result();
  if (m_selectedPath != detail.path || !m_hasDetail) return;

  m_detailMimeType = std::move(detail.mimeType);
  m_detailLastModified = std::move(detail.lastModified);
  m_detailImageSource = std::move(detail.imageSource);
  m_detailTextContent = std::move(detail.textContent);
  emit detailChanged();
}

void SearchFilesViewHost::clearDetail() {
  m_selectedPath.reset();
  m_hasDetail = false;
  m_detailName.clear();
  m_detailPath.clear();
  m_detailMimeType.clear();
  m_detailLastModified.clear();
  m_detailImageSource.clear();
  m_detailTextContent.clear();
  emit detailChanged();
}

void SearchFilesViewHost::toggleDetail() {
  m_detailEnabled = !m_detailEnabled;
  command()->storage().setItem("showDetail", m_detailEnabled);
  m_section.setShowParentPath(!m_detailEnabled);

  if (m_detailEnabled && m_selectedPath) {
    loadDetail(*m_selectedPath);
    return;
  }

  emit detailChanged();
}

static const QStringList &categoryFilterKeys() {
  static const QStringList keys = {
      QStringLiteral("All"),       QStringLiteral("Other"),    QStringLiteral("Directories"),
      QStringLiteral("Images"),    QStringLiteral("Videos"),   QStringLiteral("Audio"),
      QStringLiteral("Documents"), QStringLiteral("Archives"), QStringLiteral("Applications"),
  };
  return keys;
}

QStringList SearchFilesViewHost::categoryFilterOptions() const {
  return {tr("All"),   tr("Other"),     tr("Directories"), tr("Images"),      tr("Videos"),
          tr("Audio"), tr("Documents"), tr("Archives"),    tr("Applications")};
}

QString SearchFilesViewHost::foldersOnlyActionTitle() const {
  const int target = m_categoryFilter.nextToggleTarget();
  if (target == FileCategoryFilterState::DIRECTORIES_INDEX) return tr("Show Folders Only");
  if (target == FileCategoryFilterState::ALL_INDEX) return tr("Show All Results");
  return tr("Show %1").arg(categoryFilterOptions().value(target));
}

std::unique_ptr<ActionPanelState> SearchFilesViewHost::emptyActionPanel() {
  auto panel = std::make_unique<ActionPanelState>();
  auto *section = panel->createSection();
  auto *toggleFolders = new StaticAction(foldersOnlyActionTitle(), ImageURL::builtin(BuiltinIcon::Folder),
                                         [this] { toggleFoldersOnly(); });
  toggleFolders->setShortcut(Keybind::ToggleFoldersOnly);
  section->addAction(toggleFolders);
  return panel;
}

void SearchFilesViewHost::toggleFoldersOnly() {
  setCategoryFilter(m_categoryFilter.nextToggleTarget(), /*persist=*/false);
}

void SearchFilesViewHost::setCategoryFilter(int index, bool persist) {
  if (index < 0 || index >= categoryFilterOptions().size()) return;

  const bool wasTemporary = m_categoryFilter.isTemporaryToggle();
  const bool changed = m_categoryFilter.apply(index, persist);

  if (persist) {
    if (!changed && !wasTemporary) return;
    command()->storage().setItem("fileCategory", categoryFilterKeys().value(index));
  } else if (!changed) {
    return;
  }

  if (changed) emit currentCategoryFilterChanged();
  model()->refreshActionPanel();

  if (!changed) return;

  if (searchText().isEmpty()) {
    renderEmptyQuery();
  } else {
    textChanged(searchText());
  }
}

void SearchFilesViewHost::restoreCategoryFilter() {
  const auto saved = command()->storage().getItem("fileCategory");
  if (saved.isUndefined() || saved.isNull()) return;

  const int index = categoryFilterKeys().indexOf(saved.toString());
  if (index <= 0) return;

  m_categoryFilter.restore(index);
  emit currentCategoryFilterChanged();
}

std::optional<vicinae::FileCategory> SearchFilesViewHost::selectedCategory() const {
  switch (m_categoryFilter.current()) {
  case 1:
    return vicinae::FileCategory::Other;
  case 2:
    return vicinae::FileCategory::Directory;
  case 3:
    return vicinae::FileCategory::Image;
  case 4:
    return vicinae::FileCategory::Video;
  case 5:
    return vicinae::FileCategory::Audio;
  case 6:
    return vicinae::FileCategory::Document;
  case 7:
    return vicinae::FileCategory::Archive;
  case 8:
    return vicinae::FileCategory::Application;
  default:
    return std::nullopt;
  }
}
