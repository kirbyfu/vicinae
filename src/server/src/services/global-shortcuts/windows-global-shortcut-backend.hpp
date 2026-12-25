#pragma once
#include <expected>
#include <mutex>
#include <thread>
#include <vector>
#include "services/global-shortcuts/abstract-global-shortcut-backend.hpp"

// Sees the keys no shortcut has taken. Called on the hook's thread, which every key press waits for.
class WindowsKeyListener {
public:
  struct Key {
    unsigned int vk;
    unsigned int scanCode;
    bool down;
    bool withAlt; // WM_SYSKEYDOWN, which AltGr isn't
    bool injected;
  };

  virtual ~WindowsKeyListener() = default;

  // True keeps the key from the focused window.
  virtual bool handleKey(const Key &key) = 0;
};

class WindowsGlobalShortcutBackend : public AbstractGlobalShortcutBackend {
  Q_OBJECT

public:
  WindowsGlobalShortcutBackend() = default;
  ~WindowsGlobalShortcutBackend() override;

  QString id() const override { return "win32-hotkey"; }

  bool start() override;
  std::expected<void, QString> bindShortcut(const GlobalShortcutRequest &request) override;
  void unbindShortcut(const QString &id) override;
  void unbindAll() override;
  void setCapturing(bool capturing) override;

  bool dispatchKey(unsigned int vk, unsigned int mods, bool down);

  static void suppressNextKeyUp(unsigned int vk);

  // One at a time, null for none. The previous one isn't called anymore once this returns.
  static void setKeyListener(WindowsKeyListener *listener);

private:
  struct HookTarget {
    unsigned int vk;
    unsigned int mods;
    int regId;
    QString id;
    bool down;
  };

  bool dispatchModifier(unsigned int bit, unsigned int mods, bool down);
  void activate(const QString &id);
  void release(const QString &id);

  std::mutex m_targetsMutex;
  std::vector<HookTarget> m_targets;
  std::thread m_hookThread;
  unsigned long m_hookThreadId = 0;
  int m_nextRegistrationId = 1;
  unsigned int m_chord = 0;
  bool m_capturing = false;
  bool m_started = false;
};
