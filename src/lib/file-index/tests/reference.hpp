#pragma once
#include <algorithm>
#include <map>
#include <ranges>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>
#include "file-index/index.hpp"
#include "file-index/text.hpp"

namespace fidx {

/// Deliberately naive model of what the index must answer: a map of records and a linear search.
class ReferenceIndex {
public:
  explicit ReferenceIndex(ExclusionRules rules = {}) : m_rules(std::move(rules)) {}

  struct Item {
    std::uint64_t parent = 0;
    std::string name;
    std::uint32_t mtime = 0;
    bool isDirectory = false;
  };

  void setRules(ExclusionRules rules) { m_rules = std::move(rules); }

  void apply(const Change &change) {
    const auto &record = change.record;
    const auto live = m_byRecord.find(recordNumber(record.frn));
    if (change.kind == Change::Kind::Remove) {
      if (live == m_byRecord.end() || live->second != record.frn) return;
      m_items.erase(record.frn);
      m_byRecord.erase(live);
      return;
    }
    auto mtime = record.mtime;
    if (live != m_byRecord.end()) {
      const auto &old = m_items.at(live->second);
      if (live->second == record.frn && old.isDirectory == record.isDirectory && mtime == 0)
        mtime = old.mtime;
      m_items.erase(live->second);
    }
    m_byRecord[recordNumber(record.frn)] = record.frn;
    m_items[record.frn] = {record.parentFrn, std::string(record.name), mtime, record.isDirectory};
  }

  /// Path without the root, or nothing when an ancestor is unknown or the item is excluded.
  std::optional<std::string> visiblePath(std::uint64_t frn) const {
    std::vector<std::uint64_t> chain;
    auto at = frn;
    while (at != 5) {
      const auto it = m_items.find(at);
      if (it == m_items.end() || chain.size() > m_items.size()) return std::nullopt;
      if (!chain.empty() && !it->second.isDirectory) return std::nullopt;
      chain.push_back(at);
      at = it->second.parent;
    }
    std::string path = "C:";
    for (const auto part : chain | std::views::reverse) {
      const auto &item = m_items.at(part);
      path += "\\" + item.name;
      if (!item.isDirectory) continue;
      const auto same = [](const std::string &a, const std::string &b) { return foldText(a) == foldText(b); };
      if (std::ranges::any_of(m_rules.paths, [&](const auto &p) { return same(p, path); }))
        return std::nullopt;
      if (std::ranges::any_of(m_rules.folderNames, [&](const auto &n) { return same(n, item.name); })) {
        return std::nullopt;
      }
    }
    return path;
  }

  /// Restricted optimal string alignment: smallest distance between `word` and any substring of `name`.
  static bool withinOneEdit(const std::string &word, const std::string &name) {
    const auto m = word.size();
    std::vector<std::vector<int>> d(m + 1, std::vector<int>(name.size() + 1, 0));
    for (std::size_t i = 1; i <= m; ++i) {
      d[i][0] = static_cast<int>(i);
      for (std::size_t j = 1; j <= name.size(); ++j) {
        d[i][j] =
            std::min({d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + (word[i - 1] != name[j - 1])});
        if (i > 1 && j > 1 && word[i - 1] == name[j - 2] && word[i - 2] == name[j - 1]) {
          d[i][j] = std::min(d[i][j], d[i - 2][j - 2] + 1);
        }
      }
    }
    return *std::ranges::min_element(d[m]) <= 1;
  }

  QueryResult search(const Query &query) const {
    std::vector<std::string> words;
    std::string phrase;
    for (const auto part : std::views::split(foldText(query.text), ' ')) {
      const std::string word(part.begin(), part.end());
      if (word.empty()) continue;
      phrase += (phrase.empty() ? "" : " ") + word;
      words.push_back(word);
    }
    QueryResult result;

    const auto near = query.nearFolder.empty() ? std::string{} : foldText(query.nearFolder);
    const auto distance = [&](const std::string &path) {
      const auto folded = foldText(path);
      if (near.empty() || !folded.starts_with(near + "\\")) return 2;
      return folded.find('\\', near.size() + 1) == std::string::npos ? 0 : 1;
    };

    using Key = std::tuple<int, int, std::size_t, std::uint32_t, std::uint64_t>;
    std::vector<std::pair<Key, Hit>> found;
    for (const auto &[frn, item] : m_items) {
      if (query.foldersOnly && !item.isDirectory) continue;
      const auto name = foldText(item.name);
      if (!query.extensions.empty()) {
        if (item.isDirectory) continue;
        if (std::ranges::none_of(query.extensions,
                                 [&](const auto &e) { return name.ends_with("." + foldText(e)); })) {
          continue;
        }
      }
      const bool exact =
          std::ranges::all_of(words, [&](const auto &w) { return name.find(w) != std::string::npos; });
      if (!exact) {
        if (query.matchFolders) {
          if (std::ranges::none_of(words, [&](const auto &w) { return name.contains(w); })) continue;
          if (!visiblePath(frn)) continue; // the ancestors may form a loop
          if (!std::ranges::all_of(words, [&](const auto &w) { return inPath(frn, w, false); })) continue;
        } else if (!query.typoTolerant) {
          continue;
        }
        const bool close = query.matchFolders || std::ranges::all_of(words, [&](const auto &w) {
                             if (name.find(w) != std::string::npos) return true;
                             const bool ascii = std::ranges::all_of(
                                 w, [](char c) { return static_cast<unsigned char>(c) < 0x80; });
                             return w.size() >= 4 && ascii && withinOneEdit(w, name);
                           });
        if (!close) continue;
      }
      const auto path = visiblePath(frn);
      if (!path) continue;
      const auto tier = !exact && query.matchFolders ? folderTier(frn, words)
                        : exact                      ? tierOf(item, name, words, phrase, query.typoTolerant)
                                                     : Tier::Typo;
      found.push_back(
          {{distance(*path), static_cast<int>(tier), words.empty() ? 0 : name.size(), ~item.mtime, frn},
           {*path, frn, item.mtime, tier, item.isDirectory}});
    }
    std::ranges::sort(found, {}, [](const auto &f) { return f.first; });
    result.totalMatches = found.size();
    for (auto &[key, hit] : found | std::views::take(query.limit)) {
      result.hits.push_back(std::move(hit));
    }
    return result;
  }

  const std::unordered_map<std::uint64_t, Item> &items() const { return m_items; }

private:
  bool inPath(std::uint64_t frn, const std::string &word, bool atStart) const {
    for (; frn != 5; frn = m_items.at(frn).parent) {
      if (!m_items.contains(frn)) return false;
      const auto &item = m_items.at(frn);
      const auto name = foldText(item.name);
      for (auto at = name.find(word); at != std::string::npos; at = name.find(word, at + 1)) {
        if (!atStart || boundaryAt(item.name, name, at)) return true;
      }
    }
    return false;
  }

  Tier folderTier(std::uint64_t frn, const std::vector<std::string> &words) const {
    const bool starts = std::ranges::all_of(words, [&](const auto &word) {
      const bool implied = std::ranges::any_of(
          words, [&](const auto &o) { return o.size() > word.size() && o.find(word) != std::string::npos; });
      return implied || inPath(frn, word, true);
    });
    return starts ? Tier::FolderWords : Tier::FolderSubstring;
  }

  static Tier tierOf(const Item &item, const std::string &name, const std::vector<std::string> &words,
                     const std::string &phrase, bool keepAll) {
    if (words.empty()) return Tier::Substring;
    if (name == phrase) return Tier::ExactName;
    if (name.starts_with(phrase)) {
      const auto dot = name.rfind('.');
      return !item.isDirectory && dot == phrase.size() ? Tier::ExactStem : Tier::Prefix;
    }
    std::set<std::string> distinct;
    for (const auto &word : words) {
      const bool implied = std::ranges::any_of(
          words, [&](const auto &o) { return o.size() > word.size() && o.find(word) != std::string::npos; });
      if (keepAll || !implied) distinct.insert(word);
    }
    bool leads = false;
    for (const auto &word : distinct) {
      bool boundary = false;
      for (auto at = name.find(word); at != std::string::npos; at = name.find(word, at + 1)) {
        boundary = boundary || boundaryAt(item.name, name, at);
      }
      if (!boundary) return Tier::Substring;
      leads = leads || name.starts_with(word);
    }
    return leads && distinct.size() > 1 ? Tier::Prefix : Tier::WordBoundary;
  }

  static bool boundaryAt(const std::string &original, const std::string &name, std::size_t at) {
    if (at == 0) return true;
    const auto kind = [](char c) {
      const auto u = static_cast<unsigned char>(c);
      return u >= 0x80 ? 'w' : isAsciiAlpha(u) ? 'a' : isAsciiDigit(u) ? 'd' : ' ';
    };
    if (kind(name[at - 1]) == ' ') return true;
    if (kind(name[at]) == ' ') return false;
    if (kind(name[at]) != kind(name[at - 1])) return true;
    // Folding can change byte lengths, so find the original character by counting code points.
    const auto position = std::ranges::count_if(std::string_view(name).substr(0, at), [](char c) {
      return (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    });
    std::size_t byte = 0;
    std::size_t before = 0;
    for (std::ptrdiff_t i = 0; i < position; ++i) {
      before = byte;
      byte += decodeUtf8(original, byte).length;
    }
    return isAsciiUpper(static_cast<unsigned char>(original[byte])) &&
           !isAsciiUpper(static_cast<unsigned char>(original[before]));
  }

  ExclusionRules m_rules;
  std::unordered_map<std::uint64_t, Item> m_items;
  std::unordered_map<std::uint64_t, std::uint64_t> m_byRecord;
};

} // namespace fidx
