#pragma once
#include <QString>
#include <algorithm>
#include <compare>
#include <cstddef>
#include <vector>
#include "services/root-item-manager/visit-tracker.hpp"
#include "utils/name-match.hpp"

// Merges file results into the root search results.
namespace root_search {

using Affinity = VisitTracker::QueryAffinity;

struct ItemEntry {
  bool aliased = false; // the search text is the start of its alias
  Affinity affinity;
  NameMatch title = NameMatch::Contains;
  bool keyword = false; // a keyword or subtitle matches at the start of a word
};

struct FileEntry {
  Affinity affinity;
  NameMatch name = NameMatch::None;
};

struct MergedEntry {
  bool isFile = false;
  std::size_t index = 0;

  bool operator==(const MergedEntry &) const = default;
};

// Files beyond this number that were not picked before stay in their own section.
inline constexpr std::size_t MAX_MERGED_FILES = 5;

// Order of everything that goes into the result list; files that are not part of it belong in the section
// below.
//
// Both inputs are sorted and keep their order. Matching aliases come first, then whatever was picked for this
// text before, file or not, the latest pick first. After that a file only passes entries that match worse
// than it does: one named exactly like the text goes above those found through a keyword or scattered
// letters, one starting with it above the latter only.
inline std::vector<MergedEntry> mergeResults(const std::vector<ItemEntry> &items,
                                             const std::vector<FileEntry> &files) {
  struct Rank {
    bool aliased = false;
    Affinity affinity;
    int match = 0;

    auto operator<=>(const Rank &) const = default;
  };

  constexpr int SCATTERED = 0;
  constexpr int FILE_PREFIX = 1;
  constexpr int KEYWORD = 2;
  constexpr int FILE_EXACT = 3;
  constexpr int TITLE = 4;

  std::vector<Rank> itemRanks;
  itemRanks.reserve(items.size());

  for (const ItemEntry &item : items) {
    int const match = item.title >= NameMatch::WordStarts ? TITLE : item.keyword ? KEYWORD : SCATTERED;
    itemRanks.push_back({item.aliased, item.affinity, match});
  }

  // items keep their order, so a file may only go above one if it beats everything below it as well
  for (std::size_t i = itemRanks.size(); i-- > 1;) {
    itemRanks[i - 1] = std::max(itemRanks[i - 1], itemRanks[i]);
  }

  struct RankedFile {
    Rank rank;
    std::size_t index;
  };

  std::vector<RankedFile> merged;
  std::size_t unpicked = 0;

  for (std::size_t i = 0; i < files.size(); ++i) {
    const FileEntry &file = files[i];
    bool const picked = file.affinity.tier != Affinity::None;
    bool const exact = file.name >= NameMatch::Stem;

    if (!picked && (file.name < NameMatch::Prefix || unpicked >= MAX_MERGED_FILES)) { continue; }
    if (!picked) { ++unpicked; }

    merged.push_back({{false, file.affinity, exact ? FILE_EXACT : FILE_PREFIX}, i});
  }

  std::ranges::stable_sort(merged, std::ranges::greater{}, &RankedFile::rank);

  std::vector<MergedEntry> order;
  order.reserve(items.size() + merged.size());
  std::size_t next = 0;

  for (std::size_t i = 0; i < items.size(); ++i) {
    while (next < merged.size() && merged[next].rank > itemRanks[i]) {
      order.push_back({true, merged[next++].index});
    }
    order.push_back({false, i});
  }

  // nothing left to pass: the rest only leads its own section
  for (; next < merged.size() && merged[next].rank.affinity.tier != Affinity::None; ++next) {
    order.push_back({true, merged[next].index});
  }

  return order;
}

} // namespace root_search
