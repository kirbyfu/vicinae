#pragma once
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace fidx {

namespace simd {

#if defined(__AVX2__)
constexpr std::size_t WIDTH = 32;
constexpr const char *NAME = "AVX2";
using Vec = __m256i;
inline Vec splat(char c) { return _mm256_set1_epi8(c); }
inline std::uint32_t matchPair(const char *a, Vec va, const char *b, Vec vb) {
  const auto x = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(a)), va);
  const auto y = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(b)), vb);
  return static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_and_si256(x, y)));
}
#elif defined(__SSE2__) || defined(_M_X64)
constexpr std::size_t WIDTH = 16;
constexpr const char *NAME = "SSE2";
using Vec = __m128i;
inline Vec splat(char c) { return _mm_set1_epi8(c); }
inline std::uint32_t matchPair(const char *a, Vec va, const char *b, Vec vb) {
  const auto x = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(a)), va);
  const auto y = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(b)), vb);
  return static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_and_si128(x, y)));
}
#else
constexpr std::size_t WIDTH = 8;
constexpr const char *NAME = "scalar";
using Vec = char;
inline Vec splat(char c) { return c; }
inline std::uint32_t matchPair(const char *a, Vec va, const char *b, Vec vb) {
  std::uint32_t mask = 0;
  for (std::size_t i = 0; i < WIDTH; ++i) {
    mask |= static_cast<std::uint32_t>(a[i] == va && b[i] == vb) << i;
  }
  return mask;
}
#endif

} // namespace simd

constexpr std::size_t NPOS = static_cast<std::size_t>(-1);

/// Rough commonness of a byte in file names, used to pick the most selective bytes to compare first.
constexpr unsigned byteCommonness(unsigned char c) {
  if (c >= 0x80) return c >= 0xE3 && c < 0xEA ? 6 : 3;
  constexpr std::string_view BY_COMMONNESS = "e.sa-tinro_c01dlp2mu3h4568b79fgyvwxkzjq";
  const auto rank = BY_COMMONNESS.find(static_cast<char>(c));
  return rank == std::string_view::npos ? 2 : static_cast<unsigned>(BY_COMMONNESS.size() - rank + 2);
}

/// A folded search word with the two byte positions the SIMD prefilter compares.
class Needle {
public:
  explicit Needle(std::string text) : m_text(std::move(text)) {
    const auto common = [&](std::size_t i) { return byteCommonness(static_cast<unsigned char>(m_text[i])); };
    for (std::size_t i = 1; i < m_text.size(); ++i) {
      if (common(i) < common(m_a)) m_a = i;
    }
    m_b = m_a == 0 && m_text.size() > 1 ? 1 : 0;
    for (std::size_t i = 0; i < m_text.size(); ++i) {
      if (i != m_a && common(i) < common(m_b)) m_b = i;
    }
    m_selectivity = common(m_a) * (m_text.size() > 1 ? common(m_b) : 64);
  }

  const std::string &text() const { return m_text; }
  std::size_t size() const { return m_text.size(); }
  std::size_t a() const { return m_a; }
  std::size_t b() const { return m_b; }
  /// Lower means fewer expected prefilter hits.
  unsigned selectivity() const { return m_selectivity; }

  bool matchesAt(const char *at) const {
    return m_text.size() <= 2 || std::memcmp(at, m_text.data(), m_text.size()) == 0;
  }

private:
  std::string m_text;
  std::size_t m_a = 0;
  std::size_t m_b = 0;
  unsigned m_selectivity = 0;
};

/// Calls `onHit(position)` for occurrences in [begin, end). It returns the position to resume from, which
/// lets the caller skip the rest of a name that already matched.
template <typename OnHit>
void scanAll(const char *data, std::size_t begin, std::size_t end, const Needle &needle, OnHit &&onHit) {
  const auto size = needle.size();
  if (end - begin < size) return;
  const auto last = end - size;
  const auto va = simd::splat(needle.text()[needle.a()]);
  const auto vb = simd::splat(needle.text()[needle.b()]);
  auto pos = begin;

  while (pos + simd::WIDTH <= last + 1) {
    auto mask = simd::matchPair(data + pos + needle.a(), va, data + pos + needle.b(), vb);
    auto next = pos + simd::WIDTH;
    while (mask != 0) {
      const auto bit = static_cast<unsigned>(std::countr_zero(mask));
      const auto at = pos + bit;
      mask &= mask - 1;
      if (!needle.matchesAt(data + at)) continue;
      const std::size_t resume = onHit(at);
      if (resume >= next) {
        next = resume;
        break;
      }
      mask &= ~std::uint32_t{0} << (resume - pos);
    }
    pos = next;
  }
  while (pos <= last) {
    if (std::memcmp(data + pos, needle.text().data(), size) == 0) {
      pos = onHit(pos);
    } else {
      ++pos;
    }
  }
}

/// First occurrence inside one name, or NPOS. `blobEnd` bounds how far the vector loads may read past the
/// name.
inline std::size_t findIn(const char *data, std::size_t begin, std::size_t end, std::size_t blobEnd,
                          const Needle &needle) {
  const auto size = needle.size();
  if (end - begin < size) return NPOS;
  const auto last = end - size;
  const auto va = simd::splat(needle.text()[needle.a()]);
  const auto vb = simd::splat(needle.text()[needle.b()]);
  auto pos = begin;
  while (pos <= last && pos + size + simd::WIDTH <= blobEnd + 1) {
    auto mask = simd::matchPair(data + pos + needle.a(), va, data + pos + needle.b(), vb);
    while (mask != 0) {
      const auto at = pos + static_cast<unsigned>(std::countr_zero(mask));
      if (at > last) return NPOS;
      if (needle.matchesAt(data + at)) return at;
      mask &= mask - 1;
    }
    pos += simd::WIDTH;
  }
  for (; pos <= last; ++pos) {
    if (std::memcmp(data + pos, needle.text().data(), size) == 0) return pos;
  }
  return NPOS;
}

} // namespace fidx
