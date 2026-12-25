#include "text.hpp"

#include <algorithm>

#include <cstdio>

namespace portfabric::detail {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

}  // namespace

void append_u64(std::string& out, std::uint64_t value) {
  char buffer[24];
  const int written =
      std::snprintf(buffer, sizeof(buffer), "%llu", static_cast<unsigned long long>(value));
  if (written > 0) {
    out.append(buffer, static_cast<std::size_t>(written));
  }
}

std::string format_u64(std::uint64_t value) {
  std::string out;
  append_u64(out, value);
  return out;
}

void append_bool(std::string& out, bool value) { out.append(value ? "true" : "false"); }

bool is_valid_utf8(std::string_view text) noexcept {
  std::size_t index = 0;
  const std::size_t size = text.size();
  while (index < size) {
    const auto byte = static_cast<unsigned char>(text[index]);
    std::size_t extra = 0;
    std::uint32_t code_point = 0;
    std::uint32_t minimum = 0;
    if (byte < 0x80u) {
      ++index;
      continue;
    } else if ((byte & 0xe0u) == 0xc0u) {
      extra = 1;
      code_point = byte & 0x1fu;
      minimum = 0x80u;
    } else if ((byte & 0xf0u) == 0xe0u) {
      extra = 2;
      code_point = byte & 0x0fu;
      minimum = 0x800u;
    } else if ((byte & 0xf8u) == 0xf0u) {
      extra = 3;
      code_point = byte & 0x07u;
      minimum = 0x10000u;
    } else {
      return false;
    }
    if (index + extra >= size) {
      return false;
    }
    for (std::size_t offset = 1; offset <= extra; ++offset) {
      const auto continuation = static_cast<unsigned char>(text[index + offset]);
      if ((continuation & 0xc0u) != 0x80u) {
        return false;
      }
      code_point = (code_point << 6u) | (continuation & 0x3fu);
    }
    if (code_point < minimum || code_point > 0x10ffffu) {
      return false;
    }
    if (code_point >= 0xd800u && code_point <= 0xdfffu) {
      return false;
    }
    index += extra + 1;
  }
  return true;
}

bool validate_text(std::string_view text, std::size_t max_length, std::string& error) {
  if (text.size() > max_length) {
    error = "text exceeds maximum length ";
    append_u64(error, static_cast<std::uint64_t>(max_length));
    return false;
  }
  if (!is_valid_utf8(text)) {
    error = "text is not well formed UTF-8";
    return false;
  }
  for (const char ch : text) {
    const auto value = static_cast<unsigned char>(ch);
    if (value < 0x20u || value == 0x7fu) {
      error = "text contains a control character";
      return false;
    }
  }
  return true;
}

std::string single_line(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    if (ch == '\n' || ch == '\r') {
      out.push_back(' ');
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

std::string bounded_line(std::string_view text, std::size_t max_length) {
  std::string out;
  out.reserve((std::min)(text.size(), max_length));
  for (const char ch : text) {
    if (out.size() == max_length) {
      break;
    }
    const auto value = static_cast<unsigned char>(ch);
    out.push_back(value < 0x20u || value == 0x7fu ? ' ' : ch);
  }
  // A cut may leave a part of a character behind; text that is not UTF-8 is not kept at all.
  for (int trailing = 0; trailing < 3 && !out.empty() && !is_valid_utf8(out); ++trailing) {
    out.pop_back();
  }
  return is_valid_utf8(out) ? out : std::string();
}

std::string bytes_to_hex(const std::byte* data, std::size_t size) {
  std::string out;
  out.reserve(size * 2u);
  for (std::size_t index = 0; index < size; ++index) {
    const auto value = std::to_integer<unsigned char>(data[index]);
    out.push_back(kHexDigits[(value >> 4u) & 0x0fu]);
    out.push_back(kHexDigits[value & 0x0fu]);
  }
  return out;
}

std::string to_hex(const std::vector<std::byte>& bytes) {
  return bytes_to_hex(bytes.data(), bytes.size());
}

std::uint64_t fnv1a(std::string_view bytes) noexcept {
  std::uint64_t hash = 1469598103934665603ull;
  for (const char ch : bytes) {
    hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(ch));
    hash *= 1099511628211ull;
  }
  return hash;
}

bool checked_multiply(std::uint64_t lhs, std::uint64_t rhs, std::uint64_t& out) noexcept {
  if (lhs != 0 && rhs > 0xffffffffffffffffull / lhs) {
    return false;
  }
  out = lhs * rhs;
  return true;
}

bool checked_add(std::uint64_t lhs, std::uint64_t rhs, std::uint64_t& out) noexcept {
  if (rhs > 0xffffffffffffffffull - lhs) {
    return false;
  }
  out = lhs + rhs;
  return true;
}

}  // namespace portfabric::detail
