#pragma once
#include <QString>
#include <optional>
#include <windows.h>

// A window that shows the content of a folder: a File Explorer tab or an Open/Save dialog.
struct ShellWindow {
  enum class Kind { Explorer, FileDialog };

  Kind kind;
  HWND frame;
  HWND tab; // Explorer only

  bool operator==(const ShellWindow &) const = default;
};

bool isExplorerFrame(HWND window);
bool isFileDialog(HWND window);
bool isFolderDialog(HWND window); // the old tree of SHBrowseForFolder
bool isFileList(HWND window);

HWND visibleExplorerTab(HWND frame);

// `focus` picks the Explorer tab and may be null.
std::optional<ShellWindow> shellWindowFor(HWND frame, HWND focus);

// Without the invisible resize borders, in native pixels.
RECT visibleFrameBounds(HWND window);

// The dialogs live in other programs. These drive them through their File name box, and wait for up to a
// few seconds for a dialog that is still opening or doesn't respond.
std::optional<QString> fileDialogFolder(HWND dialog);

struct FileNameRestore {
  HWND edit;
  QString text;
};

// The dialog clears the name typed so far. Put it back with restoreFileName() once it has moved.
bool navigateFileDialog(HWND dialog, const QString &folder, std::optional<FileNameRestore> &restore);
void restoreFileName(const FileNameRestore &restore);

// Opens or saves `path`, as if it had been typed and confirmed.
bool submitFileDialog(HWND dialog, const QString &path);

bool navigateFolderDialog(HWND dialog, const QString &folder);
