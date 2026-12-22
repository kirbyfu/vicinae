#pragma once
#include <optional>

class FileCategoryFilterState {
public:
  static constexpr int ALL_INDEX = 0;
  static constexpr int DIRECTORIES_INDEX = 2;

  int current() const { return m_current; }
  bool isFoldersOnly() const { return m_current == DIRECTORIES_INDEX; }
  bool isTemporaryToggle() const { return m_previousBeforeToggle.has_value(); }

  int nextToggleTarget() const {
    if (m_current != DIRECTORIES_INDEX) return DIRECTORIES_INDEX;
    return m_previousBeforeToggle.value_or(ALL_INDEX);
  }

  void restore(int index) {
    m_current = index;
    m_previousBeforeToggle.reset();
  }

  // Returns true if the active category index changed.
  bool apply(int index, bool persist) {
    if (persist) {
      const bool changed = (m_current != index);
      m_current = index;
      m_previousBeforeToggle.reset();
      return changed;
    }

    if (m_current == index) return false;

    if (index == DIRECTORIES_INDEX) {
      m_previousBeforeToggle = m_current;
    } else {
      m_previousBeforeToggle.reset();
    }
    m_current = index;
    return true;
  }

  int toggleFoldersOnly() {
    const int target = nextToggleTarget();
    apply(target, /*persist=*/false);
    return target;
  }

private:
  int m_current = ALL_INDEX;
  std::optional<int> m_previousBeforeToggle;
};
