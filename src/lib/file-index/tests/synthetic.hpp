#pragma once
#include <cstdint>
#include <filesystem>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>
#include "file-index/index.hpp"

namespace fidx {

/// What an MFT enumeration delivers, packed: UTF-16 names and file reference numbers in record order.
struct RecordStream {
  std::vector<std::uint64_t> frns;
  std::vector<std::uint64_t> parents;
  std::vector<std::uint32_t> mtimes;
  std::vector<std::uint8_t> directories;
  std::vector<std::uint32_t> nameEnds;
  std::u16string names;

  std::size_t size() const { return frns.size(); }
  std::u16string_view name(std::size_t i) const {
    const auto begin = i == 0 ? 0 : nameEnds[i - 1];
    return std::u16string_view(names).substr(begin, nameEnds[i] - begin);
  }
};

struct SyntheticOptions {
  std::size_t entries = 3'700'000;
  std::uint64_t seed = 1;
  std::vector<std::string> harvestedNames; // real file names mixed in when not empty; never written to disk
};

class Synthesizer {
public:
  explicit Synthesizer(std::uint64_t seed) : m_random(seed) {}

  enum class Area : std::uint8_t { System, Programs, Packages, Git, Source, Cache, Photos, Documents, Media };
  static constexpr std::size_t AREAS = 9;

  std::string directoryName(Area area);
  std::string fileName(Area area);
  std::uint64_t below(std::uint64_t bound) { return bound == 0 ? 0 : m_random() % bound; }
  bool chance(double p) { return std::uniform_real_distribution<>(0, 1)(m_random) < p; }
  double unit() { return std::uniform_real_distribution<>(0, 1)(m_random); }

private:
  std::string_view word();
  std::string words(unsigned count);
  std::string hex(unsigned digits);
  std::string number(std::uint64_t bound, unsigned width = 0);

  std::mt19937_64 m_random;
};

RecordStream synthesize(const SyntheticOptions &options);

/// File names below `roots`, for seeding. Reads directory listings only.
std::vector<std::string> harvestNames(const std::vector<std::filesystem::path> &roots, std::size_t limit);

/// Feeds a stream to the index in batches, converting names from UTF-16 as a real enumeration would.
void buildIndex(Index &index, const RecordStream &stream);

} // namespace fidx
