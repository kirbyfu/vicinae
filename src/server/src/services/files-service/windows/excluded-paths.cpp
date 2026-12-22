#include "excluded-paths.hpp"
#include <algorithm>
#include <optional>
#include <QChar>
#include <QString>

namespace {

constexpr bool isSeparator(QChar c) { return c == u'\\' || c == u'/'; }

constexpr bool isAsciiAlpha(QChar c) { return (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z'); }

char16_t foldChar(char16_t c) {
  if (c >= u'A' && c <= u'Z') { return static_cast<char16_t>(c + (u'a' - u'A')); }
  if (c < 0x80) { return c; }
  return QChar::toCaseFolded(c);
}

std::u16string foldString(QStringView s) {
  std::u16string out;
  out.reserve(static_cast<std::size_t>(s.size()));
  for (QChar c : s) {
    out.push_back(foldChar(c.unicode()));
  }
  return out;
}

bool hasDotSegment(QStringView tail) {
  qsizetype pos = 0;
  while (pos < tail.size()) {
    qsizetype next = tail.indexOf(u'\\', pos);
    if (next < 0) { next = tail.size(); }
    QStringView const seg = tail.sliced(pos, next - pos);
    if (seg == u"." || seg == u"..") { return true; }
    pos = next + 1;
  }
  return false;
}

bool startsWithDevicePrefix(QStringView s) {
  return s.size() >= 4 && isSeparator(s[0]) && isSeparator(s[1]) && s[2] == u'?' && isSeparator(s[3]);
}

bool startsWithUncDevicePrefix(QStringView s) {
  return startsWithDevicePrefix(s) && s.size() >= 8 && foldChar(s[4].unicode()) == u'u' &&
         foldChar(s[5].unicode()) == u'n' && foldChar(s[6].unicode()) == u'c' && isSeparator(s[7]);
}

QString collapseBackslashesFrom(const QString &s, qsizetype start) {
  QString out;
  out.reserve(s.size());
  out.append(QStringView{s}.first(start));

  bool prevSlash = false;
  for (qsizetype i = start; i < s.size(); ++i) {
    QChar const c = s[i];
    if (c == u'\\') {
      if (!prevSlash) { out.append(c); }
      prevSlash = true;
    } else {
      out.append(c);
      prevSlash = false;
    }
  }
  return out;
}

struct NormalizedEntry {
  std::u16string folded;
  std::wstring display;
  bool isDriveRoot = false;
};

std::optional<NormalizedEntry> normalizeEntry(std::string_view raw) {
  QString s = QString::fromUtf8(raw.data(), static_cast<qsizetype>(raw.size())).trimmed();
  if (s.isEmpty()) { return std::nullopt; }

  for (QChar c : s) {
    if (c == u'"' || c.unicode() < 0x20) { return std::nullopt; }
  }

  s.replace(u'/', u'\\');

  if (startsWithUncDevicePrefix(s)) {
    s = QStringLiteral("\\\\") + s.sliced(8);
  } else if (startsWithDevicePrefix(s)) {
    s = s.sliced(4);
  }

  if (s.size() >= 2 && isAsciiAlpha(s[0]) && s[1] == u':') {
    if (s[0] >= u'a' && s[0] <= u'z') { s[0] = QChar(s[0].unicode() - (u'a' - u'A')); }

    if (s.size() == 2) {
      s += u'\\';
    } else if (s[2] != u'\\') {
      return std::nullopt;
    } else {
      s = collapseBackslashesFrom(s, 2);
      while (s.size() > 3 && s.endsWith(u'\\')) {
        s.chop(1);
      }
    }

    if (s.size() > 3 && hasDotSegment(QStringView{s}.sliced(3))) { return std::nullopt; }

    return NormalizedEntry{
        .folded = foldString(s),
        .display = s.toStdWString(),
        .isDriveRoot = s.size() == 3,
    };
  }

  if (s.size() >= 2 && s[0] == u'\\' && s[1] == u'\\') {
    s = collapseBackslashesFrom(s, 2);
    while (s.size() > 2 && s.endsWith(u'\\')) {
      s.chop(1);
    }

    qsizetype const shareSep = s.indexOf(u'\\', 2);
    if (shareSep <= 2 || shareSep + 1 >= s.size()) { return std::nullopt; }

    QStringView const server = QStringView{s}.sliced(2, shareSep - 2);
    if (server == u"." || server == u".." || server == u"?") { return std::nullopt; }

    if (hasDotSegment(QStringView{s}.sliced(shareSep + 1))) { return std::nullopt; }

    return NormalizedEntry{
        .folded = foldString(s),
        .display = s.toStdWString(),
        .isDriveRoot = false,
    };
  }

  return std::nullopt;
}

} // namespace

WinExcludedPaths::WinExcludedPaths(std::span<const std::string> paths) {
  std::vector<Entry> normalized;
  normalized.reserve(paths.size());

  for (const std::string &raw : paths) {
    if (auto entry = normalizeEntry(raw)) {
      normalized.emplace_back(Entry{
          .folded = std::move(entry->folded),
          .display = std::move(entry->display),
          .isDriveRoot = entry->isDriveRoot,
      });
    }
  }

  std::vector<bool> keep(normalized.size(), true);

  for (std::size_t i = 0; i < normalized.size(); ++i) {
    QStringView const candidate{normalized[i].folded.data(),
                                static_cast<qsizetype>(normalized[i].folded.size())};

    for (std::size_t j = 0; j < normalized.size(); ++j) {
      if (i == j) { continue; }
      if (normalized[j].folded.size() > normalized[i].folded.size()) { continue; }
      if (normalized[j].folded.size() == normalized[i].folded.size() && j > i) { continue; }
      if (matchesEntry(candidate, normalized[j])) {
        keep[i] = false;
        break;
      }
    }
  }

  m_entries.reserve(normalized.size());

  for (std::size_t i = 0; i < normalized.size(); ++i) {
    if (keep[i]) { m_entries.emplace_back(std::move(normalized[i])); }
  }
}

bool WinExcludedPaths::matchesEntry(QStringView path, const Entry &entry) {
  if (entry.isDriveRoot) {
    if (path.size() < 2) { return false; }
    if (foldChar(path[0].unicode()) != entry.folded[0] || path[1] != u':') { return false; }
    return path.size() == 2 || isSeparator(path[2]);
  }

  std::size_t const n = entry.folded.size();
  qsizetype const m = path.size();
  std::size_t i = 0;
  qsizetype j = 0;

  if (n >= 2 && entry.folded[0] == u'\\' && entry.folded[1] == u'\\') {
    if (m < 2 || !isSeparator(path[0]) || !isSeparator(path[1])) { return false; }
    i = 2;
    j = 2;
    if (j < m && isSeparator(path[j])) { return false; }
  }

  while (i < n) {
    if (j >= m) { return false; }

    if (entry.folded[i] == u'\\') {
      if (!isSeparator(path[j])) { return false; }
      ++i;
      while (j < m && isSeparator(path[j])) {
        ++j;
      }
    } else {
      if (foldChar(path[j].unicode()) != entry.folded[i]) { return false; }
      ++i;
      ++j;
    }
  }

  return j == m || isSeparator(path[j]);
}

bool WinExcludedPaths::contains(QStringView path) const {
  if (m_entries.empty() || path.isEmpty()) { return false; }

  QString unprefixed;
  if (startsWithUncDevicePrefix(path)) {
    unprefixed.reserve(path.size() - 6);
    unprefixed += u"\\\\";
    unprefixed += path.sliced(8);
    path = unprefixed;
  } else if (startsWithDevicePrefix(path)) {
    path = path.sliced(4);
  }

  return std::ranges::any_of(m_entries, [path](const Entry &entry) { return matchesEntry(path, entry); });
}

bool WinExcludedPaths::contains(std::wstring_view path) const {
  if (m_entries.empty() || path.empty()) { return false; }

  if constexpr (sizeof(wchar_t) == sizeof(char16_t)) {
    return contains(
        QStringView{reinterpret_cast<const char16_t *>(path.data()), static_cast<qsizetype>(path.size())});
  } else {
    QString const qPath = QString::fromWCharArray(path.data(), static_cast<qsizetype>(path.size()));
    return contains(QStringView{qPath});
  }
}

bool WinExcludedPaths::contains(std::string_view utf8Path) const {
  if (m_entries.empty() || utf8Path.empty()) { return false; }
  QString const qPath = QString::fromUtf8(utf8Path.data(), static_cast<qsizetype>(utf8Path.size()));
  return contains(QStringView{qPath});
}

bool WinExcludedPaths::containsPath(const std::filesystem::path &path) const {
  if (m_entries.empty()) { return false; }
#ifdef Q_OS_WIN
  return contains(std::wstring_view{path.native()});
#else
  return contains(std::string_view{path.native()});
#endif
}

std::vector<std::wstring> WinExcludedPaths::prefixes() const {
  std::vector<std::wstring> result;
  result.reserve(m_entries.size());

  for (const Entry &entry : m_entries) {
    if (entry.isDriveRoot) {
      result.emplace_back(entry.display);
    } else {
      result.emplace_back(entry.display + L'\\');
    }
  }

  return result;
}

std::wstring WinExcludedPaths::everythingExclusionTerms() const {
  if (m_entries.empty()) { return {}; }

  std::wstring terms;
  for (const Entry &entry : m_entries) {
    if (!terms.empty()) { terms += L' '; }
    terms += L"!\"";
    terms += entry.display;
    if (!entry.isDriveRoot) { terms += L'\\'; }
    terms += L'"';
  }

  return terms;
}
