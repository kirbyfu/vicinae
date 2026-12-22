#include "file-index/text.hpp"
#include <algorithm>
#include <array>

namespace fidx {

namespace {

struct FoldRange {
  char32_t first;
  char32_t last;
  std::uint32_t step;
  std::int32_t delta;
};

constexpr auto FOLD_RANGES = std::to_array<FoldRange>({
#include "fold-table.inc"
});

constexpr bool isContinuation(char c) { return (static_cast<unsigned char>(c) & 0xC0) == 0x80; }
constexpr std::uint32_t low6(char c) { return static_cast<unsigned char>(c) & 0x3F; }

} // namespace

char32_t foldCodePoint(char32_t cp) {
  if (cp < 0x80) return isAsciiUpper(static_cast<unsigned char>(cp)) ? cp + 0x20 : cp;
  if (cp >= 0x3000 && cp < 0xA640) return cp; // CJK and kana: no case
  auto it = std::ranges::upper_bound(FOLD_RANGES, cp, {}, &FoldRange::first);
  if (it == FOLD_RANGES.begin()) return cp;
  --it;
  if (cp > it->last || (cp - it->first) % it->step != 0) return cp;
  return static_cast<char32_t>(static_cast<std::int32_t>(cp) + it->delta);
}

Decoded decodeUtf8(std::string_view text, std::size_t offset) {
  const auto lead = static_cast<unsigned char>(text[offset]);
  const auto left = text.size() - offset;
  const auto at = [&](std::size_t i) { return text[offset + i]; };

  if (lead < 0x80) return {lead, 1, true};
  if (lead >= 0xC2 && lead < 0xE0 && left >= 2 && isContinuation(at(1))) {
    return {((lead & 0x1FU) << 6) | low6(at(1)), 2, true};
  }
  if (lead >= 0xE0 && lead < 0xF0 && left >= 3 && isContinuation(at(1)) && isContinuation(at(2))) {
    const char32_t cp = ((lead & 0x0FU) << 12) | (low6(at(1)) << 6) | low6(at(2));
    if (cp >= 0x800) return {cp, 3, true};
  }
  if (lead >= 0xF0 && lead < 0xF5 && left >= 4 && isContinuation(at(1)) && isContinuation(at(2)) &&
      isContinuation(at(3))) {
    const char32_t cp = ((lead & 0x07U) << 18) | (low6(at(1)) << 12) | (low6(at(2)) << 6) | low6(at(3));
    if (cp >= 0x10000 && cp < 0x110000) return {cp, 4, true};
  }
  return {lead, 1, false};
}

void appendUtf8(std::string &out, char32_t cp) {
  const auto put = [&](std::uint32_t byte) { out.push_back(static_cast<char>(byte)); };
  if (cp < 0x80) {
    put(cp);
  } else if (cp < 0x800) {
    put(0xC0 | (cp >> 6));
    put(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    put(0xE0 | (cp >> 12));
    put(0x80 | ((cp >> 6) & 0x3F));
    put(0x80 | (cp & 0x3F));
  } else {
    put(0xF0 | (cp >> 18));
    put(0x80 | ((cp >> 12) & 0x3F));
    put(0x80 | ((cp >> 6) & 0x3F));
    put(0x80 | (cp & 0x3F));
  }
}

void appendUtf16AsUtf8(std::string &out, std::u16string_view text) {
  for (std::size_t i = 0; i < text.size(); ++i) {
    char32_t cp = text[i];
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
      continue;
    }
    if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < text.size()) {
      const char32_t low = text[i + 1];
      if (low >= 0xDC00 && low < 0xE000) {
        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
        ++i;
      }
    }
    appendUtf8(out, cp);
  }
}

std::u16string utf8ToUtf16(std::string_view text) {
  std::u16string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size();) {
    const auto [cp, length, valid] = decodeUtf8(text, i);
    if (cp >= 0x10000) {
      out.push_back(static_cast<char16_t>(0xD800 + ((cp - 0x10000) >> 10)));
      out.push_back(static_cast<char16_t>(0xDC00 + ((cp - 0x10000) & 0x3FF)));
    } else {
      out.push_back(static_cast<char16_t>(cp));
    }
    i += length;
  }
  return out;
}

std::string foldText(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size();) {
    const auto [cp, length, valid] = decodeUtf8(text, i);
    if (valid) {
      appendUtf8(out, foldCodePoint(cp));
    } else {
      out.push_back(text[i]);
    }
    i += length;
  }
  return out;
}

} // namespace fidx
