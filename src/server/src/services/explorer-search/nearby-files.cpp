#include "services/explorer-search/nearby-files.hpp"
#include <algorithm>
#include <compare>
#include <unordered_map>
#include <unordered_set>

namespace {

struct RankKey {
  int distance;
  int pick;
  std::uint64_t pickAge; // smaller for more recent picks
  int match;
  qsizetype length;

  auto operator<=>(const RankKey &) const = default;
};

struct PickRank {
  int order;
  std::uint64_t age;
};

constexpr PickRank NEVER_PICKED{.order = 3, .age = 0};

PickRank pickRank(const VisitTracker::Pick &pick) {
  switch (pick.affinity.tier) {
  case VisitTracker::QueryAffinity::Exact:
    return {.order = 0, .age = ~pick.affinity.lastPickedAt};
  case VisitTracker::QueryAffinity::Prefix:
    return {.order = 1, .age = ~pick.affinity.lastPickedAt};
  case VisitTracker::QueryAffinity::None:
    break;
  }
  return {.order = 2, .age = ~pick.lastVisitedAt};
}

bool containsEveryWord(QStringView name, const QStringList &words) {
  return std::ranges::all_of(words,
                             [&](const QString &word) { return name.contains(word, Qt::CaseInsensitive); });
}

} // namespace

QString NearbyFile::name() const { return path.sliced(path.lastIndexOf(u'\\') + 1); }

QString NearbyFile::parentFolder() const {
  auto const end = path.lastIndexOf(u'\\');
  // a drive root keeps its backslash: C: alone means the drive's current directory
  return end == 2 ? path.first(3) : path.first(std::max<qsizetype>(end, 0));
}

QString nearbyPathKey(const QString &path) {
  return (path.endsWith(u'\\') ? path.chopped(1) : path).toLower();
}

NearbyFile::Distance distanceFromFolder(const QString &path, const QString &folder) {
  using Distance = NearbyFile::Distance;

  if (folder.isEmpty()) { return Distance::Elsewhere; }

  auto const length = folder.endsWith(u'\\') ? folder.size() - 1 : folder.size();

  if (path.size() <= length + 1 || path.at(length) != u'\\' ||
      !path.startsWith(QStringView(folder).first(length), Qt::CaseInsensitive)) {
    return Distance::Elsewhere;
  }

  return path.indexOf(u'\\', length + 1) < 0 ? Distance::InFolder : Distance::Below;
}

std::vector<NearbyFile> filterNearby(std::span<const NearbyFile> items, const QString &query) {
  auto const words = query.simplified().split(u' ', Qt::SkipEmptyParts);
  std::vector<NearbyFile> result;

  if (words.isEmpty()) { return result; }

  for (const NearbyFile &item : items) {
    auto const name = QStringView(item.path).sliced(item.path.lastIndexOf(u'\\') + 1);
    if (containsEveryWord(name, words)) { result.emplace_back(item); }
  }

  return result;
}

std::vector<NearbyFile> rankNearby(std::vector<NearbyFile> files, const QString &query, const QString &folder,
                                   std::span<const VisitTracker::Pick> picks, std::size_t limit) {
  auto const text = query.simplified();
  auto const words = text.split(u' ', Qt::SkipEmptyParts);
  std::unordered_map<QString, PickRank> pickRanks;

  pickRanks.reserve(picks.size());
  for (const auto &pick : picks) {
    pickRanks.emplace(nearbyPathKey(QString::fromStdString(pick.key)), pickRank(pick));
  }

  struct Ranked {
    RankKey key;
    std::size_t index;
    auto operator<=>(const Ranked &) const = default;
  };

  std::vector<Ranked> ranked;
  std::unordered_set<QString> seen;

  ranked.reserve(files.size());
  seen.reserve(files.size());

  for (std::size_t i = 0; i < files.size(); ++i) {
    auto &file = files[i];
    auto key = nearbyPathKey(file.path);
    auto const found = pickRanks.find(key);
    auto const pick = found == pickRanks.end() ? NEVER_PICKED : found->second;

    if (!seen.insert(std::move(key)).second) { continue; }

    auto const name = file.name();
    auto const match =
        containsEveryWord(name, words) ? matchName(name, text, file.isDirectory) : NameMatch::None;

    file.distance = distanceFromFolder(file.path, folder);
    ranked.push_back({.key = {.distance = static_cast<int>(file.distance),
                              .pick = pick.order,
                              .pickAge = pick.age,
                              .match = -static_cast<int>(match),
                              .length = name.size()},
                      .index = i});
  }

  auto const end = std::min(limit, ranked.size());
  std::ranges::partial_sort(ranked, ranked.begin() + static_cast<std::ptrdiff_t>(end));

  std::vector<NearbyFile> result;
  result.reserve(end);
  for (std::size_t i = 0; i < end; ++i) {
    result.emplace_back(std::move(files[ranked[i].index]));
  }

  return result;
}
