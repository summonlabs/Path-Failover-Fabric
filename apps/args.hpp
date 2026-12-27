// Minimal command line helpers shared by the tools.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// After windows.h, which declares what this header needs.
#include <shellapi.h>
#endif

namespace pff::tools {

// The arguments of the process in UTF-8. On Windows main() receives them in the
// system code page, which replaces every letter it does not have: a state
// directory with such a letter would silently become another directory.
class Arguments {
 public:
  Arguments(int argc, char** argv) {
#ifdef _WIN32
    static_cast<void>(argc);
    static_cast<void>(argv);
    int count = 0;
    wchar_t** const wide = ::CommandLineToArgvW(::GetCommandLineW(), &count);
    if (wide == nullptr) {
      throw std::runtime_error("cannot read the command line");
    }
    bool valid = true;
    for (int i = 0; i < count && valid; ++i) {
      const int size =
          ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, nullptr, 0, nullptr, nullptr);
      valid = size > 0;
      if (valid) {
        std::string text(static_cast<std::size_t>(size), '\0');
        ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, text.data(), size, nullptr,
                              nullptr);
        text.pop_back();  // the terminating zero
        text_.push_back(std::move(text));
      }
    }
    ::LocalFree(wide);
    if (!valid) {
      throw std::runtime_error("an argument is not valid Unicode");
    }
#else
    for (int i = 0; i < argc; ++i) {
      text_.emplace_back(argv[i]);
    }
#endif
    for (std::string& text : text_) {
      pointers_.push_back(text.data());
    }
    pointers_.push_back(nullptr);
  }

  Arguments(const Arguments&) = delete;
  Arguments& operator=(const Arguments&) = delete;

  [[nodiscard]] int count() const noexcept { return static_cast<int>(text_.size()); }
  [[nodiscard]] char** values() noexcept { return pointers_.data(); }

 private:
  std::vector<std::string> text_;
  std::vector<char*> pointers_;
};

inline std::filesystem::path to_path(const std::string& text) {
#ifdef _WIN32
  return std::filesystem::path(std::u8string(text.begin(), text.end()));
#else
  return std::filesystem::path(text);
#endif
}

inline std::optional<std::string> arg_value(int argc, char** argv, std::string_view key) {
  for (int i = 1; i + 1 < argc; ++i) {
    if (argv[i] != nullptr && key == argv[i]) {
      return std::string(argv[i + 1]);
    }
  }
  return std::nullopt;
}

inline bool flag_present(int argc, char** argv, std::string_view key) {
  for (int i = 1; i < argc; ++i) {
    if (argv[i] != nullptr && key == argv[i]) {
      return true;
    }
  }
  return false;
}

inline std::string arg_or(int argc, char** argv, std::string_view key, std::string fallback) {
  const auto value = arg_value(argc, argv, key);
  return value.has_value() ? *value : std::move(fallback);
}

inline std::optional<std::string> command(int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    if (argv[i] == nullptr) {
      continue;
    }
    const std::string_view view(argv[i]);
    if (view.size() >= 2 && view[0] == '-' && view[1] == '-') {
      ++i;
      continue;
    }
    return std::string(view);
  }
  return std::nullopt;
}

// What one command accepts. An option is written as "--name value", a flag as
// "--name" alone.
struct Accepted {
  std::vector<std::string_view> required;
  std::vector<std::string_view> optional;
  std::vector<std::string_view> flags;
  std::size_t words = 0;  // words that are neither options nor their values
};

// Checks the whole command line before anything is done with it and describes
// the first word that is wrong. A misspelt, repeated or incomplete option is
// never dropped in silence: the program would act on a default the caller did
// not ask for.
inline std::string check_arguments(int argc, char** argv, const Accepted& accepted) {
  const auto listed = [](const std::vector<std::string_view>& names, std::string_view name) {
    return std::find(names.begin(), names.end(), name) != names.end();
  };
  std::vector<std::string_view> seen;
  std::size_t words = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string_view word(argv[i]);
    if (word.empty() || word[0] != '-') {
      if (++words > accepted.words) {
        return "unexpected argument \"" + std::string(word) + "\"";
      }
      continue;
    }
    const bool flag = listed(accepted.flags, word);
    if (!flag && !listed(accepted.required, word) && !listed(accepted.optional, word)) {
      return "unknown option " + std::string(word);
    }
    if (listed(seen, word)) {
      return "option " + std::string(word) + " is given twice";
    }
    seen.push_back(word);
    if (flag) {
      continue;
    }
    const std::string_view value = i + 1 < argc ? std::string_view(argv[i + 1]) : std::string_view();
    if (value.empty() || value.substr(0, 2) == "--") {
      return "option " + std::string(word) + " needs a value";
    }
    ++i;
  }
  for (const std::string_view name : accepted.required) {
    if (!listed(seen, name)) {
      return "option " + std::string(name) + " is required";
    }
  }
  return std::string();
}

// A plain decimal number inside the given bounds. Leading zeros are refused:
// the tools print identities as sixteen hexadecimal digits, and such an identity
// read as a decimal number names another path.
inline std::uint64_t arg_u64(int argc, char** argv, std::string_view key, std::uint64_t fallback,
                             std::uint64_t low, std::uint64_t high, std::string& problem) {
  const auto value = arg_value(argc, argv, key);
  if (!value.has_value()) {
    return fallback;
  }
  std::uint64_t number = 0;
  const char* const end = value->data() + value->size();
  const auto parsed = std::from_chars(value->data(), end, number, 10);
  if (parsed.ec != std::errc() || parsed.ptr != end || number < low || number > high ||
      (value->size() > 1 && value->front() == '0')) {
    if (problem.empty()) {
      problem = "option " + std::string(key) + " needs a decimal number from " + std::to_string(low) +
                " to " + std::to_string(high) + ", not \"" + *value + "\"";
    }
    return fallback;
  }
  return number;
}

// True once everything printed so far has reached its destination.
inline bool output_written() { return std::fflush(stdout) == 0 && std::ferror(stdout) == 0; }

}  // namespace pff::tools
