#pragma once
#include <string_view>
#include "everything/everything-file-indexer.hpp"
#include "native/native-file-indexer.hpp"
#include "services/files-service/abstract-file-indexer.hpp"
#include "wsearch/win-file-indexer.hpp"

class WinFileIndexerSelector : public AbstractFileIndexer {
public:
  void start() override {}
  void rebuildIndex() override { m_native.rebuildIndex(); }
  void preferencesChanged(const FilePreferences &preferences) override;
  bool isAvailable() const override;
  bool answersInstantly() const override;
  std::optional<KnownFile> lookUp(const std::filesystem::path &path) const override;
  std::chrono::milliseconds queryDebounce() const override;

  QFuture<std::vector<IndexerFileResult>> queryAsync(std::string_view query,
                                                     const IndexerQueryParams &params = {}) override;

private:
  bool usesNative() const;
  const AbstractFileIndexer &active(std::string_view query = {}) const;

  FileSearchBackend m_backend = FileSearchBackend::Auto;
  WinFileIndexer m_windowsSearch;
  EverythingFileIndexer m_everything;
  NativeFileIndexer m_native;
};
