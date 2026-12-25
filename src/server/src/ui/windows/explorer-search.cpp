#include "ui/windows/explorer-search.hpp"
#include <QGuiApplication>
#include <QLoggingCategory>
#include <QQuickWindow>
#include <QScreen>
#include <QThread>
#include <QtConcurrent/QtConcurrentRun>
#include <QtMath>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include "navigation-controller.hpp"
#include "service-registry.hpp"
#include "services/app-service/app-service.hpp"
#include "services/files-service/file-service.hpp"
#include "ui/windows/launcher-window-platform.hpp"

namespace {

// Milliseconds since the key press. Off unless QT_LOGGING_RULES=vicinae.explorersearch.info=true is set.
Q_LOGGING_CATEGORY(lcTiming, "vicinae.explorersearch", QtWarningMsg)

constexpr std::size_t MAX_RESULTS = 50;
constexpr int INDEX_LIMIT = 300;
constexpr std::size_t MAX_MISSING_PICKS = 10;
constexpr int POOL_THREADS = 4;
// Explorer answers within a few milliseconds, but not while it is busy
constexpr auto FOLDER_TIMEOUT = std::chrono::milliseconds(60);
constexpr auto WATCH_INTERVAL = std::chrono::milliseconds(50);
constexpr auto SHELL_THREAD_SHUTDOWN = std::chrono::seconds(1);

double millisecondsSince(std::chrono::steady_clock::time_point time) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - time).count();
}

std::vector<NearbyFile> listDirectory(const QString &folder) {
  std::vector<NearbyFile> items;
  QString const prefix = folder.endsWith(u'\\') ? folder : folder + u'\\';
  // no length limit in this form
  QString const pattern = prefix.startsWith(QStringLiteral("\\\\"))
                              ? QStringLiteral("\\\\?\\UNC\\") + prefix.sliced(2) + u'*'
                              : QStringLiteral("\\\\?\\") + prefix + u'*';

  WIN32_FIND_DATAW data{};
  HANDLE const find = FindFirstFileExW(pattern.toStdWString().c_str(), FindExInfoBasic, &data,
                                       FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
  if (find == INVALID_HANDLE_VALUE) { return items; }

  do {
    std::wstring_view const name(data.cFileName);
    if (name == L"." || name == L"..") { continue; }
    items.emplace_back(
        NearbyFile{.path = prefix + QString::fromWCharArray(name.data(), static_cast<qsizetype>(name.size())),
                   .isDirectory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
  } while (FindNextFileW(find, &data));

  FindClose(find);
  return items;
}

bool isOnFixedDrive(const QString &path) {
  return path.size() > 3 && path.at(1) == u':' &&
         GetDriveTypeW(path.first(3).toStdWString().c_str()) == DRIVE_FIXED;
}

// Files opened from this text before belong in the results even when the index has too many better matches
// to return them.
void addMissingPicks(std::vector<NearbyFile> &files, std::vector<VisitTracker::Pick> picks) {
  std::erase_if(picks, [](const VisitTracker::Pick &pick) {
    return pick.affinity.tier == VisitTracker::QueryAffinity::None;
  });
  auto const count = std::min(picks.size(), MAX_MISSING_PICKS);
  std::ranges::partial_sort(picks, picks.begin() + static_cast<std::ptrdiff_t>(count), std::ranges::greater{},
                            &VisitTracker::Pick::affinity);

  for (std::size_t i = 0; i < count; ++i) {
    auto const path = QString::fromStdString(picks[i].key);
    if (!isOnFixedDrive(path)) { continue; }
    DWORD const attributes = GetFileAttributesW(path.toStdWString().c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) { continue; }
    files.emplace_back(NearbyFile{.path = path, .isDirectory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
  }
}

QScreen *screenAtNative(POINT point) {
  // a screen's origin is the same in native and logical coordinates, only sizes are scaled
  for (QScreen *screen : QGuiApplication::screens()) {
    QRect const native(screen->geometry().topLeft(), screen->geometry().size() * screen->devicePixelRatio());
    if (native.contains(point.x, point.y)) { return screen; }
  }
  return QGuiApplication::primaryScreen();
}

bool sameBounds(const RECT &a, const RECT &b) { return EqualRect(&a, &b) != 0; }

HWND handleOf(QWindow *window) { return reinterpret_cast<HWND>(window->winId()); } // NOLINT

} // namespace

int NearbyFileModel::rowCount(const QModelIndex &parent) const {
  return parent.isValid() ? 0 : static_cast<int>(m_files.size());
}

QHash<int, QByteArray> NearbyFileModel::roleNames() const {
  return {{Name, "name"}, {Folder, "folder"}, {Icon, "icon"}};
}

QVariant NearbyFileModel::data(const QModelIndex &index, int role) const {
  if (!checkIndex(index, CheckIndexOption::IndexIsValid)) { return {}; }

  auto const &file = m_files.at(static_cast<std::size_t>(index.row()));

  switch (role) {
  case Name:
    return highlightedName(file);
  case Folder:
    switch (file.distance) {
    case NearbyFile::Distance::InFolder:
      return QString();
    case NearbyFile::Distance::Below:
      return file.parentFolder().sliced(m_folder.size() + (m_folder.endsWith(u'\\') ? 0 : 1));
    case NearbyFile::Distance::Elsewhere:
      return file.parentFolder();
    }
    return {};
  case Icon:
    return QVariant::fromValue(ImageUrl(ImageURL::fileIcon(file.path.toStdWString())));
  default:
    return {};
  }
}

QString NearbyFileModel::highlightedName(const NearbyFile &file) const {
  auto const name = file.name();
  std::vector<bool> matched(static_cast<std::size_t>(name.size()));

  for (const QString &word : m_words) {
    for (auto at = name.indexOf(word, 0, Qt::CaseInsensitive); at >= 0;
         at = name.indexOf(word, at + word.size(), Qt::CaseInsensitive)) {
      std::fill_n(matched.begin() + at, word.size(), true);
    }
  }

  QString result;
  for (qsizetype start = 0; start < name.size();) {
    bool const highlight = matched[static_cast<std::size_t>(start)];
    auto end = start + 1;
    while (end < name.size() && matched[static_cast<std::size_t>(end)] == highlight) {
      ++end;
    }
    auto const part = name.sliced(start, end - start).toHtmlEscaped();
    result += highlight ? QStringLiteral("<b>%1</b>").arg(part) : part;
    start = end;
  }
  return result;
}

void NearbyFileModel::setFiles(std::vector<NearbyFile> files, const QString &query, const QString &folder) {
  auto const same = static_cast<int>(
      std::ranges::mismatch(m_files, files, {}, &NearbyFile::path, &NearbyFile::path).in1 - m_files.begin());
  auto const oldCount = static_cast<int>(m_files.size());
  auto const newCount = static_cast<int>(files.size());

  m_words = query.simplified().split(u' ', Qt::SkipEmptyParts);
  m_folder = folder;

  if (same < oldCount) {
    beginRemoveRows({}, same, oldCount - 1);
    m_files.resize(static_cast<std::size_t>(same));
    endRemoveRows();
  }
  if (same < newCount) {
    beginInsertRows({}, same, newCount - 1);
    m_files = std::move(files);
    endInsertRows();
  } else {
    m_files = std::move(files);
  }
  if (same > 0) { emit dataChanged(index(0), index(same - 1), {Name, Folder}); }
}

ExplorerSearch::ExplorerSearch(ApplicationContext &ctx, QObject *parent)
    : QObject(parent), m_ctx(ctx), m_shellThread(new QThread),
      m_shell(new ShellWorker([files = ctx.services->fileService()] { return files->quickSwitch(); })) {
  m_pool.setMaxThreadCount(POOL_THREADS);

  m_folderTimeout.setSingleShot(true);
  m_folderTimeout.setInterval(FOLDER_TIMEOUT);
  connect(&m_folderTimeout, &QTimer::timeout, this, &ExplorerSearch::show);

  m_watch.setInterval(WATCH_INTERVAL);
  connect(&m_watch, &QTimer::timeout, this, &ExplorerSearch::closeIfLeft);

  m_shellThread->setObjectName(QStringLiteral("explorer-search"));
  m_shell->moveToThread(m_shellThread);
  connect(m_shellThread, &QThread::started, m_shell, &ShellWorker::start);
  connect(m_shellThread, &QThread::finished, m_shell, &QObject::deleteLater);
  connect(m_shell, &ShellWorker::folderFound, this, &ExplorerSearch::handleFolder);
  connect(m_shell, &ShellWorker::openFailed, this, [this](const QString &path) {
    m_ctx.navigation->showHud(tr("Could not open %1").arg(NearbyFile{.path = path}.name()));
  });
  m_shellThread->start();

  m_listener = std::make_unique<TypeToSearchListener>(
      [files = ctx.services->fileService()] { return files->typeToSearch(); },
      [this](const TypeToSearchListener::Typed &typed) {
        QMetaObject::invokeMethod(this, [this, typed] { handleTyped(typed); }, Qt::QueuedConnection);
      });
}

ExplorerSearch::~ExplorerSearch() {
  m_listener.reset();
  m_indexQuery.cancelChain();
  m_pool.clear();
  m_pool.waitForDone();
  m_shellThread->quit();
  // a call into a program that hangs never returns; leaking the thread beats hanging with it
  if (m_shellThread->wait(SHELL_THREAD_SHUTDOWN)) { delete m_shellThread; } // NOLINT
}

void ExplorerSearch::registerWindow(QQuickWindow *window) {
  m_window = window;
  // it takes the foreground itself, after it is shown
  window->setProperty("_q_showWithoutActivating", true);
  connect(window, &QWindow::activeChanged, this, [this] {
    if (!m_window || !m_shown) { return; }
    if (m_window->isActive()) {
      m_wasActive = true;
    } else if (m_wasActive) {
      close();
    }
  });
  QTimer::singleShot(0, this, &ExplorerSearch::prewarm);
}

// The first frame of a window sets up its swap chain, shaders and fonts, which would delay the first search.
void ExplorerSearch::prewarm() {
  if (!m_window || m_shown || !m_ctx.services->fileService()->typeToSearch()) { return; }

  m_window->create();
  LauncherWindowPlatform::cloak(m_window);
  connect(
      m_window, &QQuickWindow::frameSwapped, this,
      [this] {
        if (m_window && !m_shown) { m_window->hide(); }
      },
      static_cast<Qt::ConnectionType>(Qt::QueuedConnection | Qt::SingleShotConnection));
  m_window->show();
}

QString ExplorerSearch::selectedPath() const {
  return m_selected < 0 ? QString() : m_model.files().at(static_cast<std::size_t>(m_selected)).path;
}

// Characters keep coming in here until the popup has the keyboard.
void ExplorerSearch::handleTyped(const TypeToSearchListener::Typed &typed) {
  if (!m_window) {
    m_listener->searchClosed();
    return;
  }
  if (!m_target || m_target->frame != typed.window.frame) {
    open(typed);
    return;
  }
  setQuery(m_query + typed.character);
}

void ExplorerSearch::open(const TypeToSearchListener::Typed &typed) {
  ++m_session;
  m_target = typed.window;
  m_targetBounds = visibleFrameBounds(typed.window.frame);
  m_keyTime = typed.time;
  m_folder.clear();
  m_folderItems.reset();
  m_model.setFiles({}, {}, {});
  setSelected(-1);
  m_query = typed.character;
  emit queryChanged();

  // Asked before the popup takes the focus, which keeps Explorer busy for a while.
  QMetaObject::invokeMethod(
      m_shell,
      [shell = m_shell, session = m_session, window = typed.window] { shell->findFolder(session, window); },
      Qt::QueuedConnection);
  m_folderTimeout.start();
}

void ExplorerSearch::handleFolder(quint64 request, const std::optional<QString> &folder) {
  if (request != m_session || !m_target) { return; }

  qCInfo(lcTiming) << "folder" << millisecondsSince(m_keyTime) << "ms";
  m_folderTimeout.stop();
  m_folder = folder.value_or(QString());
  listFolder();
  if (m_shown) {
    search();
  } else {
    show();
  }
}

void ExplorerSearch::show() {
  if (!m_target || !m_window) { return; }

  m_folderTimeout.stop();
  search();
  placeWindow();
  m_shown = true;
  m_wasActive = false;

  if (lcTiming().isInfoEnabled()) {
    connect(
        m_window, &QQuickWindow::frameSwapped, this,
        [key = m_keyTime] { qCInfo(lcTiming) << "popup drawn" << millisecondsSince(key) << "ms"; },
        static_cast<Qt::ConnectionType>(Qt::DirectConnection | Qt::SingleShotConnection));
  }

  LauncherWindowPlatform::cloak(m_window);
  m_window->show();
  LauncherWindowPlatform::uncloakAfterNextFrame(m_window);
  takeForeground();
  m_watch.start();
}

void ExplorerSearch::placeWindow() {
  QScreen *screen = screenAtNative({m_targetBounds.right - 1, m_targetBounds.bottom - 1});
  QPointF const origin = screen->geometry().topLeft();
  QPointF const corner =
      origin + (QPointF(m_targetBounds.right, m_targetBounds.bottom) - origin) / screen->devicePixelRatio();
  QRect const area = screen->availableGeometry();
  QSize const size = m_window->size();
  QPoint const position(qFloor(corner.x()) - size.width() - 1, qFloor(corner.y()) - size.height() - 1);

  m_window->setScreen(screen);
  m_window->setPosition(
      std::clamp(position.x(), area.left(), std::max(area.left(), area.right() - size.width())),
      std::clamp(position.y(), area.top(), std::max(area.top(), area.bottom() - size.height())));
}

void ExplorerSearch::takeForeground() {
  LauncherWindowPlatform::grantForeground();
  SetForegroundWindow(handleOf(m_window));
  m_window->requestActivate();
}

// Losing the focus closes the popup, but it may never have had it, and the window it belongs to can move or
// close without a focus change.
void ExplorerSearch::closeIfLeft() {
  if (!m_target || !m_window) { return; }

  HWND const foreground = GetForegroundWindow();
  bool const inFront = foreground == handleOf(m_window);

  if (!IsWindow(m_target->frame) || !sameBounds(visibleFrameBounds(m_target->frame), m_targetBounds)) {
    close();
  } else if (!inFront && foreground && (foreground != m_target->frame || m_wasActive)) {
    close();
  }
}

void ExplorerSearch::close() {
  if (!m_target) { return; }

  m_target.reset();
  ++m_generation;
  m_shown = false;
  m_pendingActivation.reset();
  m_folderTimeout.stop();
  m_watch.stop();
  m_indexQuery.cancelChain();
  m_shell->cancelSelection();
  m_listener->searchClosed();
  if (m_window) { m_window->hide(); }
}

void ExplorerSearch::dismiss() {
  if (!m_target) { return; }

  LauncherWindowPlatform::suppressHeldKeyReleases();
  SetForegroundWindow(m_target->frame);
  close();
}

void ExplorerSearch::setQuery(const QString &query) {
  if (query == m_query) { return; }
  m_query = query;
  m_keyTime = std::chrono::steady_clock::now();
  emit queryChanged();
  if (m_shown) { search(); }
}

// The index doesn't have every drive, and listing the folder is faster still.
void ExplorerSearch::listFolder() {
  if (m_folder.isEmpty()) { return; }

  QtConcurrent::run(&m_pool, [folder = m_folder] {
    return std::make_shared<const Items>(listDirectory(folder));
  }).then(this, [this, session = m_session](const std::shared_ptr<const Items> &items) {
    if (session != m_session || !m_target) { return; }
    m_folderItems = items;
    if (!m_shown) { return; }
    if (m_complete) {
      search();
    } else {
      rank({}, false);
    }
  });
}

void ExplorerSearch::search() {
  ++m_generation;
  m_current = false;
  m_complete = false;
  m_selectionMoved = false;
  m_pendingActivation.reset();
  m_indexQuery.cancelChain();

  if (m_query.trimmed().isEmpty()) {
    showResults({}, false);
    return;
  }

  if (m_folderItems) { rank({}, false); }

  m_indexQuery = m_ctx.services->fileService()->indexer()->queryAsync(
      m_query.simplified().toStdString(), {.limit = INDEX_LIMIT, .nearFolder = m_folder.toStdString()});
  m_indexQuery.then(this, [this, generation = m_generation](const std::vector<IndexerFileResult> &results) {
    if (generation != m_generation) { return; }

    Items files;
    files.reserve(results.size());
    for (const auto &result : results) {
      files.emplace_back(NearbyFile{.path = QString::fromStdWString(result.path.wstring()),
                                    .isDirectory = result.category == vicinae::FileCategory::Directory});
    }
    qCInfo(lcTiming) << "index" << millisecondsSince(m_keyTime) << "ms" << files.size();
    rank(std::move(files), true);
  });
}

void ExplorerSearch::rank(Items files, bool complete) {
  QtConcurrent::run(&m_pool, [service = m_ctx.services->fileService(), files = std::move(files),
                              items = m_folderItems, query = m_query, folder = m_folder, complete]() mutable {
    if (items) {
      auto nearby = filterNearby(*items, query);
      nearby.insert(nearby.end(), std::make_move_iterator(files.begin()),
                    std::make_move_iterator(files.end()));
      files = std::move(nearby);
    }
    auto const picks = service->picks(query.toStdString());
    if (complete) { addMissingPicks(files, picks); }
    return rankNearby(std::move(files), query, folder, picks, MAX_RESULTS);
  }).then(this, [this, generation = m_generation, complete](const Items &ranked) {
    // the partial results may come in after the complete ones
    if (generation != m_generation || (m_complete && !complete)) { return; }
    // nothing in this folder: keep showing the previous results until the rest is known
    if (ranked.empty() && !complete) { return; }
    showResults(ranked, complete);
  });
}

void ExplorerSearch::showResults(Items files, bool complete) {
  auto const previous = selectedPath();

  m_model.setFiles(std::move(files), m_query, m_folder);
  m_current = true;
  m_complete = complete;
  emit resultsChanged();

  auto const &shown = m_model.files();
  int next = shown.empty() ? -1 : 0;
  if (m_selectionMoved) {
    if (auto const it = std::ranges::find(shown, previous, &NearbyFile::path); it != shown.end()) {
      next = static_cast<int>(it - shown.begin());
    }
  }
  setSelected(next);
  qCInfo(lcTiming) << (complete ? "all results" : "folder results") << millisecondsSince(m_keyTime) << "ms";

  if (auto const pending = std::exchange(m_pendingActivation, std::nullopt)) { activate(*pending); }
}

void ExplorerSearch::setSelected(int index) {
  m_selected = index;
  emit selectionChanged();

  if (index < 0 || !m_target) {
    m_shell->cancelSelection();
    return;
  }
  auto const &file = m_model.files().at(static_cast<std::size_t>(index));
  if (file.distance == NearbyFile::Distance::InFolder) {
    m_shell->requestSelection(*m_target, file.path);
  } else {
    m_shell->cancelSelection();
  }
}

void ExplorerSearch::select(int index) {
  if (index < 0 || index >= m_model.rowCount()) { return; }
  m_selectionMoved = true;
  setSelected(index);
}

void ExplorerSearch::moveSelection(int offset) {
  if (m_model.files().empty()) { return; }
  select(std::clamp(m_selected + offset, 0, m_model.rowCount() - 1));
}

void ExplorerSearch::activate(bool showInFolder) {
  if (!m_target) { return; }
  // fast typists press Enter before the results for the last letters are there
  if (!m_current) {
    m_pendingActivation = showInFolder;
    return;
  }
  if (m_selected < 0) {
    if (!m_complete) { m_pendingActivation = showInFolder; }
    return;
  }

  auto const file = m_model.files().at(static_cast<std::size_t>(m_selected));
  auto const window = *m_target;
  auto const query = m_query.toStdString();
  bool const inExplorer = window.kind == ShellWindow::Kind::Explorer;
  bool const isShortcut = file.path.endsWith(QStringLiteral(".lnk"), Qt::CaseInsensitive);

  LauncherWindowPlatform::suppressHeldKeyReleases();
  LauncherWindowPlatform::grantForeground();
  SetForegroundWindow(window.frame);
  close();

  if (!showInFolder && inExplorer && isShortcut && m_ctx.services->appDb()->openTarget(file.path)) {
    // launched through its target, which skips every context menu handler for shortcuts
  } else {
    auto const path = showInFolder && !file.isDirectory ? file.parentFolder() : file.path;
    QMetaObject::invokeMethod(
        m_shell,
        [shell = m_shell, window, path, isDirectory = file.isDirectory || showInFolder] {
          shell->open(window, path, isDirectory);
        },
        Qt::QueuedConnection);
  }

  m_ctx.services->fileService()->recordAccess(std::filesystem::path(file.path.toStdWString()), query);
}
