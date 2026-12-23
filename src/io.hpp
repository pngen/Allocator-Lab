#pragma once

// Allocator Lab 1.0.0
// Files and JSON text, as the trace, report and command line code use them.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "allocator_lab/error.hpp"

namespace allocator_lab::detail {

/// The largest file the lab reads. Nothing larger is written as a trace either.
constexpr std::uint64_t kMaxFileBytes = 1ull << 30;

/// Replace a file as a whole: until the new content is complete the old one stays.
Error write_file(const std::filesystem::path& path, std::string_view content);
Error read_file(const std::filesystem::path& path, std::string& out);

/// The path as UTF-8, for messages.
std::string path_text(const std::filesystem::path& path);

/// Append a JSON string with its quotes. Bytes that are not UTF-8 become U+FFFD.
void append_json(std::string& out, std::string_view text);
/// Numbers never depend on the locale. What is not a finite number becomes null.
void append_json(std::string& out, double value);

} // namespace allocator_lab::detail
