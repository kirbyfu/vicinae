#include "win-file-indexer-selector.hpp"

namespace {

// Everything's operators, wildcards and paths, plus our regex prefix. Our own index takes them literally, and
// file names can't contain any of them.
constexpr std::string_view EVERYTHING_SYNTAX = ":\"*?|<>\\/";
constexpr char REGEX_PREFIX = '@';

bool usesEverythingSyntax(std::string_view query) {
  return query.starts_with(REGEX_PREFIX) || query.find_first_of(EVERYTHING_SYNTAX) != std::string_view::npos;
}

} // namespace

void WinFileIndexerSelector::preferencesChanged(const FilePreferences &preferences) {
  m_backend = preferences.searchBackend;
  m_everything.preferencesChanged(preferences);
  m_windowsSearch.preferencesChanged(preferences);
  m_native.preferencesChanged(preferences);
  m_native.setEnabled(usesNative());
}

bool WinFileIndexerSelector::usesNative() const {
  return m_backend == FileSearchBackend::Auto || m_backend == FileSearchBackend::Vicinae;
}

const AbstractFileIndexer &WinFileIndexerSelector::active(std::string_view query) const {
  switch (m_backend) {
  case FileSearchBackend::WindowsSearch:
    return m_windowsSearch;
  case FileSearchBackend::Everything:
    return m_everything;
  case FileSearchBackend::Vicinae:
    return m_native;
  case FileSearchBackend::Auto:
    break;
  }

  bool const native = m_native.isAvailable();

  if (native && !usesEverythingSyntax(query)) { return m_native; }
  if (m_everything.isAvailable()) { return m_everything; }
  if (native) { return m_native; }

  return m_windowsSearch;
}

bool WinFileIndexerSelector::isAvailable() const { return active().isAvailable(); }

bool WinFileIndexerSelector::answersInstantly() const { return active().answersInstantly(); }

std::optional<AbstractFileIndexer::KnownFile>
WinFileIndexerSelector::lookUp(const std::filesystem::path &path) const {
  return usesNative() ? m_native.lookUp(path) : std::nullopt;
}

std::chrono::milliseconds WinFileIndexerSelector::queryDebounce() const { return active().queryDebounce(); }

QFuture<std::vector<IndexerFileResult>> WinFileIndexerSelector::queryAsync(std::string_view query,
                                                                           const IndexerQueryParams &params) {
  return const_cast<AbstractFileIndexer &>(active(query)).queryAsync(query, params);
}
