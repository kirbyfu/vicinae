#pragma once
#include <QString>
#include <QStringList>
#include <QStringView>
#include <algorithm>

// How well a name matches a search text, from worst to best. `Contains` is also what a name gets that does
// not match at all: callers filter first.
enum class NameMatch { None, Contains, WordStarts, Prefix, PrefixWord, Stem, Exact };

inline bool isWordStart(QStringView name, qsizetype pos) {
  if (pos == 0) { return true; }

  QChar const previous = name.at(pos - 1);
  QChar const current = name.at(pos);

  return !previous.isLetterOrNumber() || !current.isLetterOrNumber() ||
         (previous.isLower() && current.isUpper()) || (previous.isDigit() != current.isDigit());
}

inline bool isWordEnd(QStringView name, qsizetype pos) {
  return pos == name.size() || isWordStart(name, pos);
}

inline bool containsWordStart(QStringView name, QStringView word) {
  for (qsizetype pos = name.indexOf(word, 0, Qt::CaseInsensitive); pos >= 0;
       pos = name.indexOf(word, pos + 1, Qt::CaseInsensitive)) {
    if (isWordStart(name, pos)) { return true; }
  }

  return false;
}

inline NameMatch matchName(QStringView name, QStringView query, bool isDirectory = false) {
  if (name.startsWith(query, Qt::CaseInsensitive)) {
    if (name.size() == query.size()) { return NameMatch::Exact; }
    if (!isDirectory && name.lastIndexOf(u'.') == query.size()) { return NameMatch::Stem; }
    return isWordEnd(name, query.size()) ? NameMatch::PrefixWord : NameMatch::Prefix;
  }

  auto const words = query.split(u' ', Qt::SkipEmptyParts);
  auto const startsWord = [&](QStringView word) { return containsWordStart(name, word); };

  return std::ranges::all_of(words, startsWord) ? NameMatch::WordStarts : NameMatch::Contains;
}
