#pragma once
#include <common/file-category.hpp>
#include "services/files-service/file-preferences.hpp"
#include "services/root-item-manager/visit-tracker.hpp"
#include <qfuture.h>
#include <qobject.h>
#include <qtmetamacros.h>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

struct IndexerFileResult {
  std::filesystem::path path;
  double rank;
  vicinae::FileCategory category = vicinae::FileCategory::Other;
  std::optional<std::string> mimeType;
  // ties the file to the search text through past picks, filled in by the file service
  VisitTracker::QueryAffinity affinity;
};

struct IndexerQueryParams {
  int limit = 100;
  std::optional<vicinae::FileCategory> category;
  // Order by distance from this folder first: its own items, those below it, everything else. The caller
  // ranks further, so `limit` isn't applied. A newer query of this kind stops the one before it. Only
  // Vicinae's own index on Windows supports it, the others ignore it.
  std::optional<std::string> nearFolder;
};

class AbstractFileIndexer : public QObject {
  Q_OBJECT

public:
  enum class ScanKind { Full, Incremental };
  enum class ScanState { Started, Succeeded, Failed, Interrupted };

  struct ScanStatus {
    int scanId;
    ScanKind kind;
    ScanState state;
    std::filesystem::path entrypoint;
    size_t processedFileCount;

    bool isTerminal() const { return state != ScanState::Started; }
  };

signals:
  void scanStatusChanged(const AbstractFileIndexer::ScanStatus &status);

public:
  virtual void start() = 0;
  virtual void rebuildIndex() = 0;
  virtual void preferencesChanged(const FilePreferences &preferences) = 0;
  virtual QFuture<std::vector<IndexerFileResult>> queryAsync(std::string_view view,
                                                             const IndexerQueryParams &params = {}) = 0;
  virtual bool isAvailable() const = 0;
  // Results come from memory within a few milliseconds: worth a short wait instead of showing them late.
  virtual bool answersInstantly() const { return false; }

  struct KnownFile {
    bool exists = false;
    bool isDirectory = false;
  };

  // What the index knows about a path, without touching the disk. Null when it can't tell.
  virtual std::optional<KnownFile> lookUp(const std::filesystem::path &) const { return std::nullopt; }

  virtual std::chrono::milliseconds queryDebounce() const { return DEFAULT_QUERY_DEBOUNCE; }

  virtual ~AbstractFileIndexer() = default;

private:
  static constexpr std::chrono::milliseconds DEFAULT_QUERY_DEBOUNCE{100};
};
