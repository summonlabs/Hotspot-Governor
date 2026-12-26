// Command line check shared by the programs.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace hgm_tools {

enum class OptionKind { Flag, Text, Number, Choice };

struct OptionRule {
  std::string_view name;
  OptionKind kind = OptionKind::Flag;
  // Number: the accepted range, both ends included.
  std::uint64_t minimum = 0;
  std::uint64_t maximum = UINT64_MAX;
  // Choice: the two accepted words.
  std::string_view first{};
  std::string_view second{};
};

// Checks args[from...] completely before any of them is used, so that nothing a
// caller asked for is dropped, cut or replaced by a default. Returns what is
// wrong, or an empty string.
inline std::string check_options(const std::vector<std::string>& args, std::size_t from,
                                 std::initializer_list<OptionRule> rules) {
  std::vector<std::string_view> seen;
  for (std::size_t i = from; i < args.size(); ++i) {
    const std::string& name = args[i];
    const auto rule = std::find_if(rules.begin(), rules.end(),
                                   [&name](const OptionRule& entry) { return entry.name == name; });
    if (rule == rules.end()) return "unknown option: " + name;
    if (std::find(seen.begin(), seen.end(), rule->name) != seen.end()) {
      return "option given twice: " + name;
    }
    seen.push_back(rule->name);
    if (rule->kind == OptionKind::Flag) continue;
    if (i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with("--")) {
      return "option needs a value: " + name;
    }
    const std::string& value = args[++i];
    if (rule->kind == OptionKind::Choice && value != rule->first && value != rule->second) {
      return name + " must be " + std::string(rule->first) + " or " + std::string(rule->second) +
             ", not " + value;
    }
    if (rule->kind == OptionKind::Number) {
      std::uint64_t number = 0;
      const char* const end = value.data() + value.size();
      const std::from_chars_result parsed = std::from_chars(value.data(), end, number);
      if (parsed.ec != std::errc{} || parsed.ptr != end || number < rule->minimum ||
          number > rule->maximum) {
        return name + " must be a whole number from " + std::to_string(rule->minimum) + " to " +
               std::to_string(rule->maximum) + ", not " + value;
      }
    }
  }
  return std::string();
}

// True when everything printed so far has reached its destination. The stream alone does not
// tell: with the GNU library std::cout stays good although the write behind it failed.
inline bool output_arrived() {
  std::cout.flush();
  return static_cast<bool>(std::cout) && std::fflush(stdout) == 0 && std::ferror(stdout) == 0;
}

}  // namespace hgm_tools
