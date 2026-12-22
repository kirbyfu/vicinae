#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace fidx {

constexpr bool isAsciiUpper(unsigned char c) { return c >= 'A' && c <= 'Z'; }
constexpr bool isAsciiAlpha(unsigned char c) { return (c | 0x20) >= 'a' && (c | 0x20) <= 'z'; }
constexpr bool isAsciiDigit(unsigned char c) { return c >= '0' && c <= '9'; }

/// Simple (1:1) Unicode case folding.
char32_t foldCodePoint(char32_t cp);

struct Decoded {
  char32_t codePoint;
  unsigned length;
  bool valid;
};

/// Decodes one code point at `offset`. Lone surrogates encoded as three bytes (WTF-8) are accepted; any other
/// malformed byte is reported as invalid with length 1.
Decoded decodeUtf8(std::string_view text, std::size_t offset);
void appendUtf8(std::string &out, char32_t cp);

/// NTFS names are arbitrary UTF-16, so unpaired surrogates are kept (WTF-8) and the round trip is lossless.
void appendUtf16AsUtf8(std::string &out, std::u16string_view text);
std::u16string utf8ToUtf16(std::string_view text);

std::string foldText(std::string_view text);

} // namespace fidx
