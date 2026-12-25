#pragma once
#include <QChar>
#include <atomic>
#include <chrono>
#include <functional>
#include <optional>
#include "services/explorer-search/shell-window.hpp"
#include "services/global-shortcuts/windows-global-shortcut-backend.hpp"

// Turns keys typed into the file list of a File Explorer window or a file dialog into characters, and keeps
// them from it. The shared low-level hook means no code has to run inside Explorer.
class TypeToSearchListener : public WindowsKeyListener {
public:
  struct Typed {
    QChar character;
    ShellWindow window;
    std::chrono::steady_clock::time_point time; // of the key press
  };

  // Both run on the hook's thread and have to return quickly.
  TypeToSearchListener(std::function<bool()> isEnabled, std::function<void(const Typed &)> onTyped);
  ~TypeToSearchListener() override;

  TypeToSearchListener(const TypeToSearchListener &) = delete;
  TypeToSearchListener &operator=(const TypeToSearchListener &) = delete;

  bool handleKey(const Key &key) override;

  // From the first character on, Space belongs to the search too. Before that it selects files.
  void searchClosed() { m_searching = false; }

private:
  std::optional<QChar> characterFor(const Key &key, unsigned long windowThread) const;

  std::function<bool()> m_isEnabled;
  std::function<void(const Typed &)> m_onTyped;
  std::atomic<bool> m_searching = false;
  // the hook's thread gets no keyboard messages, so GetKeyState doesn't know
  bool m_capsLock = false;
  bool m_capsLockHeld = false;
};
