#pragma once
#include <QAbstractListModel>
#include <QFuture>
#include <QPointer>
#include <QThreadPool>
#include <QTimer>
#include <chrono>
#include <memory>
#include <optional>
#include <vector>
#include "services/explorer-search/nearby-files.hpp"
#include "services/explorer-search/shell-worker.hpp"
#include "services/explorer-search/type-to-search-listener.hpp"
#include "services/files-service/abstract-file-indexer.hpp"
#include "ui/image/image-url.hpp"
#include "ui/qml-engine-scope.hpp"

struct ApplicationContext;
class QQuickWindow;
class QThread;

class NearbyFileModel : public QAbstractListModel {
  Q_OBJECT
  QML_ANONYMOUS

public:
  enum Role { Name = Qt::UserRole + 1, Folder, Icon };

  using QAbstractListModel::QAbstractListModel;

  int rowCount(const QModelIndex &parent = {}) const override;
  QVariant data(const QModelIndex &index, int role) const override;
  QHash<int, QByteArray> roleNames() const override;

  // Rows that stay where they are keep their delegates, so that their icons don't blink.
  void setFiles(std::vector<NearbyFile> files, const QString &query, const QString &folder);
  const std::vector<NearbyFile> &files() const { return m_files; }

private:
  // the name with the matched parts in <b>
  QString highlightedName(const NearbyFile &file) const;

  std::vector<NearbyFile> m_files;
  QStringList m_words;
  QString m_folder;
};

// The search popup in the corner of a File Explorer window or file dialog, opened by typing there.
class ExplorerSearch : public QObject {
  Q_OBJECT
  QML_NAMED_ELEMENT(ExplorerSearch)
  QML_SINGLETON

public:
  static ExplorerSearch *create(QQmlEngine *engine, QJSEngine *) {
    return QmlEngineScope::get<ExplorerSearch>(engine);
  }

private:
  Q_PROPERTY(QString query READ query WRITE setQuery NOTIFY queryChanged)
  Q_PROPERTY(NearbyFileModel *results READ results CONSTANT)
  Q_PROPERTY(int selectedIndex READ selectedIndex NOTIFY selectionChanged)
  Q_PROPERTY(QString selectedPath READ selectedPath NOTIFY selectionChanged)
  Q_PROPERTY(bool noResults READ noResults NOTIFY resultsChanged)

public:
  ExplorerSearch(ApplicationContext &ctx, QObject *parent);
  ~ExplorerSearch() override;

  QString query() const { return m_query; }
  void setQuery(const QString &query);
  NearbyFileModel *results() { return &m_model; }
  int selectedIndex() const { return m_selected; }
  QString selectedPath() const;
  bool noResults() const { return m_complete && m_model.files().empty(); }

  Q_INVOKABLE void registerWindow(QQuickWindow *window);
  Q_INVOKABLE void select(int index);
  Q_INVOKABLE void moveSelection(int offset);
  // Opens the selected item, or shows the folder it is in.
  Q_INVOKABLE void activate(bool showInFolder);
  Q_INVOKABLE void dismiss();

signals:
  void queryChanged();
  void selectionChanged();
  void resultsChanged();

private:
  using Items = std::vector<NearbyFile>;

  void prewarm();
  void handleTyped(const TypeToSearchListener::Typed &typed);
  void open(const TypeToSearchListener::Typed &typed);
  void handleFolder(quint64 request, const std::optional<QString> &folder);
  void show();
  void placeWindow();
  void takeForeground();
  void closeIfLeft();
  void close();

  void listFolder();
  void search();
  void rank(Items files, bool complete);
  void showResults(Items files, bool complete);
  void setSelected(int index);

  ApplicationContext &m_ctx;
  QPointer<QQuickWindow> m_window;
  NearbyFileModel m_model;

  std::optional<ShellWindow> m_target; // set while a search is open
  RECT m_targetBounds{};
  QString m_folder;
  QString m_query;
  quint64 m_session = 0;    // of the popup
  quint64 m_generation = 0; // of the query
  bool m_shown = false;
  bool m_wasActive = false;

  std::shared_ptr<const Items> m_folderItems; // null until listed
  QFuture<std::vector<IndexerFileResult>> m_indexQuery;
  bool m_current = false;  // the results are for the query as it is now
  bool m_complete = false; // and include the index's
  bool m_selectionMoved = false;
  int m_selected = -1;
  std::optional<bool> m_pendingActivation; // Enter came before the results; the value is showInFolder

  QTimer m_folderTimeout;
  QTimer m_watch;
  std::chrono::steady_clock::time_point m_keyTime;

  QThreadPool m_pool;
  QThread *m_shellThread;
  ShellWorker *m_shell; // on m_shellThread
  std::unique_ptr<TypeToSearchListener> m_listener;
};
