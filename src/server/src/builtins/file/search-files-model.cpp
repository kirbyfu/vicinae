#include <QCoreApplication>
#include <QUrl>

#include "builtins/file/search-files-model.hpp"
#include "keyboard/keybind.hpp"
#include "utils/file-list-item.hpp"
#include "utils/utils.hpp"

void SearchFilesSection::setFiles(std::vector<FileRow> files, const QString &sectionName) {
  m_files = std::move(files);
  m_sectionName = sectionName;
  notifyChanged();
}

void SearchFilesSection::setShowParentPath(bool value) {
  if (m_showParentPath == value) return;
  m_showParentPath = value;
  notifyChanged();
}

QString SearchFilesSection::itemId(int i) const {
  return QString::fromStdString(m_files.at(i).path.string());
}

QString SearchFilesSection::itemTitle(int i) const {
  return QString::fromStdString(getLastPathComponent(m_files.at(i).path));
}

QString SearchFilesSection::itemSubtitle(int i) const {
  if (!m_showParentPath) return {};
  return QString::fromStdString(compressPath(m_files.at(i).path.parent_path()).string());
}

std::optional<ImageURL> SearchFilesSection::itemIcon(int i) const {
  return ImageURL::fileIcon(m_files.at(i).path);
}

std::unique_ptr<ActionPanelState> SearchFilesSection::actionPanel(int i) const {
  auto panel = FileActions::actionPanel(m_files.at(i).path, scope().appContext(), m_files.at(i).isDirectory);

  if (m_onToggleFoldersOnly || m_onToggleDetail) {
    auto *viewSection = panel->createSection();

    if (m_onToggleFoldersOnly) {
      const QString title = m_foldersOnlyActionTitle
                                ? m_foldersOnlyActionTitle()
                                : QCoreApplication::translate("SearchFilesSection", "Show Folders Only");
      auto *toggleFolders =
          new StaticAction(title, ImageURL::builtin(BuiltinIcon::Folder), m_onToggleFoldersOnly);
      toggleFolders->setShortcut(Keybind::ToggleFoldersOnly);
      viewSection->addAction(toggleFolders);
    }

    if (m_onToggleDetail) {
      auto *toggle =
          new StaticAction(QCoreApplication::translate("SearchFilesSection", "Toggle Details"),
                           ImageURL::builtin(BuiltinIcon::AppWindowSidebarRight), m_onToggleDetail);
      toggle->setShortcut(Keyboard::Shortcut(Qt::Key_D, Qt::ControlModifier | Qt::ShiftModifier));
      viewSection->addAction(toggle);
    }
  }

  return panel;
}

std::unique_ptr<QMimeData> SearchFilesSection::dragMimeData(int i) const {
  auto data = std::make_unique<QMimeData>();
  auto path = QString::fromStdString(m_files.at(i).path.string());
  data->setUrls({QUrl::fromLocalFile(path)});
  data->setText(path);
  return data;
}
