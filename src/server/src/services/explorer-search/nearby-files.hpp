#pragma once
#include <QString>
#include <QStringList>
#include <cstdint>
#include <span>
#include <vector>
#include "services/root-item-manager/visit-tracker.hpp"
#include "utils/name-match.hpp"

struct NearbyFile {
  // smaller is better
  enum class Distance : std::uint8_t { InFolder, Below, Elsewhere };

  QString path;
  bool isDirectory = false;
  Distance distance = Distance::Elsewhere;

  QString name() const;
  QString parentFolder() const;
};

// Case-insensitive key for a path. A trailing backslash doesn't matter.
QString nearbyPathKey(const QString &path);

NearbyFile::Distance distanceFromFolder(const QString &path, const QString &folder);

// The items of `folder` whose name contains every word of `query`.
std::vector<NearbyFile> filterNearby(std::span<const NearbyFile> items, const QString &query);

// Best first and without duplicates, at most `limit`: by distance from `folder`, then past picks (from this
// text, from a longer one, from any), then the name match, shorter names, and the input order.
std::vector<NearbyFile> rankNearby(std::vector<NearbyFile> files, const QString &query, const QString &folder,
                                   std::span<const VisitTracker::Pick> picks, std::size_t limit);
