#include "services/explorer-search/type-to-search-listener.hpp"
#include <array>
#include <windows.h>

namespace {

// leaves dead keys of the focused window alone, Windows 10 1607 and later
constexpr UINT KEEP_KEYBOARD_STATE = 0x4;
constexpr DWORD GUI_BUSY = GUI_INMOVESIZE | GUI_INMENUMODE | GUI_SYSTEMMENUMODE | GUI_POPUPMENUMODE;

constexpr std::array CHARACTER_MODIFIERS = {VK_SHIFT,    VK_LSHIFT, VK_RSHIFT, VK_CONTROL, VK_LCONTROL,
                                            VK_RCONTROL, VK_MENU,   VK_LMENU,  VK_RMENU};

bool isHeld(int vk) { return GetAsyncKeyState(vk) < 0; }

} // namespace

TypeToSearchListener::TypeToSearchListener(std::function<bool()> isEnabled,
                                           std::function<void(const Typed &)> onTyped)
    : m_isEnabled(std::move(isEnabled)), m_onTyped(std::move(onTyped)),
      m_capsLock((GetKeyState(VK_CAPITAL) & 1) != 0) {
  WindowsGlobalShortcutBackend::setKeyListener(this);
}

TypeToSearchListener::~TypeToSearchListener() { WindowsGlobalShortcutBackend::setKeyListener(nullptr); }

bool TypeToSearchListener::handleKey(const Key &key) {
  if (key.vk == VK_CAPITAL) {
    if (key.down && !m_capsLockHeld) { m_capsLock = !m_capsLock; }
    m_capsLockHeld = key.down;
    return false;
  }

  if (!key.down || key.withAlt || key.injected || !m_isEnabled()) { return false; }
  if (isHeld(VK_LWIN) || isHeld(VK_RWIN)) { return false; }

  HWND const foreground = GetForegroundWindow();
  if (!isExplorerFrame(foreground) && !isFileDialog(foreground)) { return false; }

  DWORD const thread = GetWindowThreadProcessId(foreground, nullptr);
  GUITHREADINFO info{.cbSize = sizeof(GUITHREADINFO)};
  if (!GetGUIThreadInfo(thread, &info) || (info.flags & GUI_BUSY) != 0) { return false; }
  if (!isFileList(info.hwndFocus)) { return false; }

  auto const character = characterFor(key, thread);
  if (!character) { return false; }

  auto const window = shellWindowFor(foreground, info.hwndFocus);
  if (!window) { return false; }

  m_searching = true;
  m_onTyped({.character = *character, .window = *window, .time = std::chrono::steady_clock::now()});
  return true;
}

std::optional<QChar> TypeToSearchListener::characterFor(const Key &key, unsigned long windowThread) const {
  std::array<BYTE, 256> state{};
  std::array<wchar_t, 8> buffer{};

  for (int const vk : CHARACTER_MODIFIERS) {
    if (isHeld(vk)) { state[static_cast<std::size_t>(vk)] = 0x80; }
  }
  if (m_capsLock) { state[VK_CAPITAL] = 0x01; }

  // 0 for keys without a character, negative for dead keys
  int const length =
      ToUnicodeEx(key.vk, key.scanCode, state.data(), buffer.data(), static_cast<int>(buffer.size()),
                  KEEP_KEYBOARD_STATE, GetKeyboardLayout(windowThread));
  if (length != 1) { return std::nullopt; }

  QChar const character(buffer.front());
  if (character.category() == QChar::Other_Control) { return std::nullopt; }
  if (character.isSpace() && !m_searching) { return std::nullopt; }

  return character;
}
