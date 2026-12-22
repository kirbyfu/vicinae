#pragma once
#include <QString>
#include <QStringList>
#include <QStringView>
#include <algorithm>

// How well a name matches a search text, from worst to best. `Contains` is also what a name gets that does
// not match at all: callers filter first.
// `InFolders` needs the names of the folders above, see matchPath.
enum class NameMatch { None, Contains, InFolders, WordStarts, Prefix, PrefixWord, Stem, Exact };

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

struct PathMatch {
  bool found = false;              // every word is in the name or in the folders above, and one in the name
  bool startsWords = false;        // all of them at the start of a word
  NameMatch own = NameMatch::None; // of the words that are in the name itself
};

// For texts whose words are spread over a path: "sync misc" finds D:\Syncthing\Misc.
inline PathMatch matchPath(QStringView folders, QStringView name, QStringView query,
                           bool isDirectory = false) {
  PathMatch match{.found = true, .startsWords = true};
  QStringList own;

  for (QStringView const word : query.split(u' ', Qt::SkipEmptyParts)) {
    bool const inName = name.contains(word, Qt::CaseInsensitive);
    if (inName) { own.append(word.toString()); }
    if (!inName && !folders.contains(word, Qt::CaseInsensitive)) { return {}; }
    match.startsWords &= containsWordStart(name, word) || containsWordStart(folders, word);
  }

  if (own.isEmpty()) { return {}; }

  match.own = matchName(name, own.join(u' '), isDirectory);
  return match;
}
