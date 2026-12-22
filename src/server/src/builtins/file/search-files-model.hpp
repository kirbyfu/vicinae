#pragma once
#include "ui/views/section-list-model.hpp"
#include <filesystem>
#include <functional>
#include <optional>

struct FileRow {
  std::filesystem::path path;
  std::optional<bool> isDirectory = std::nullopt; // unknown for files that don't come from an indexer
};

class SearchFilesSection : public SectionSource {
public:
  void setFiles(std::vector<FileRow> files, const QString &sectionName);

  QString sectionName() const override { return m_sectionName; }
  int count() const override { return static_cast<int>(m_files.size()); }

  const std::filesystem::path &fileAt(int i) const { return m_files.at(i).path; }

  void setOnFileSelected(std::function<void(const std::filesystem::path &)> cb) {
    m_onFileSelected = std::move(cb);
  }

  void setOnToggleDetail(std::function<void()> cb) { m_onToggleDetail = std::move(cb); }
  void setOnToggleFoldersOnly(std::function<void()> cb) { m_onToggleFoldersOnly = std::move(cb); }
  void setFoldersOnlyActionTitle(std::function<QString()> titleFn) {
    m_foldersOnlyActionTitle = std::move(titleFn);
  }

  // Shows each file's parent directory as the subtitle, for when no detail panel shows the path.
  void setShowParentPath(bool value);

  void onSelected(int i) override {
    if (m_onFileSelected) m_onFileSelected(m_files.at(i).path);
  }

  QString itemId(int i) const override;

  bool isDraggable(int) const override { return true; }
  std::unique_ptr<QMimeData> dragMimeData(int i) const override;

protected:
  QString itemTitle(int i) const override;
  QString itemSubtitle(int i) const override;
  std::optional<ImageURL> itemIcon(int i) const override;
  std::unique_ptr<ActionPanelState> actionPanel(int i) const override;

private:
  std::vector<FileRow> m_files;
  QString m_sectionName;
  std::function<void(const std::filesystem::path &)> m_onFileSelected;
  std::function<void()> m_onToggleDetail;
  std::function<void()> m_onToggleFoldersOnly;
  std::function<QString()> m_foldersOnlyActionTitle;
  bool m_showParentPath = false;
};
