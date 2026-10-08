// Identifier syntax checks shared by descriptors, graphs and domains.
#pragma once

#include <algorithm>
#include <string_view>

namespace fe::detail {

inline bool is_identifier_char(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
         c == '-';
}

// Non-empty; ASCII letters, digits, '_' and '-'.
inline bool is_identifier(std::string_view text) noexcept {
  return !text.empty() && std::all_of(text.begin(), text.end(), is_identifier_char);
}

// Node type IDs additionally allow '.' and '/'.
inline bool is_type_identifier(std::string_view text) noexcept {
  return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) {
    return is_identifier_char(c) || c == '.' || c == '/';
  });
}

}  // namespace fe::detail
