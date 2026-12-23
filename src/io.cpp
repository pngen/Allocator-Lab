// Allocator Lab 1.0.0
// Files and JSON text.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include "io.hpp"

#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <system_error>
#include <thread>

#if defined(_WIN32)
  #include <process.h>
#else
  #include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace allocator_lab::detail {
namespace {

long process_id() {
#if defined(_WIN32)
    return _getpid();
#else
    return static_cast<long>(getpid());
#endif
}

// The length of the UTF-8 sequence at the start of s, 0 when there is none.
std::size_t utf8_length(std::string_view s) {
    const auto at = [&](std::size_t i) { return i < s.size() ? static_cast<unsigned char>(s[i]) : 0u; };
    const unsigned a = at(0), b = at(1);
    const auto follows = [&](std::size_t i) { return (at(i) & 0xC0) == 0x80; };
    if (a < 0x80) return 1;
    if (a >= 0xC2 && a <= 0xDF) return follows(1) ? 2 : 0;
    if (a >= 0xE0 && a <= 0xEF) {
        if ((a == 0xE0 && b < 0xA0) || (a == 0xED && b > 0x9F)) return 0;
        return follows(1) && follows(2) ? 3 : 0;
    }
    if (a >= 0xF0 && a <= 0xF4) {
        if ((a == 0xF0 && b < 0x90) || (a == 0xF4 && b > 0x8F)) return 0;
        return follows(1) && follows(2) && follows(3) ? 4 : 0;
    }
    return 0;
}

// Another program may have the file open for a moment.
bool replace(const fs::path& from, const fs::path& to, std::error_code& ec) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (;;) {
        fs::rename(from, to, ec);
        if (!ec) return true;
        const bool busy = ec == std::errc::permission_denied || ec == std::errc::no_lock_available || ec == std::errc::device_or_resource_busy;
        std::error_code ignored;
        const fs::file_status st = fs::status(to, ignored);
        const bool final = fs::is_directory(st) || (fs::exists(st) && (st.permissions() & fs::perms::owner_write) == fs::perms::none);
        if (!busy || final || std::chrono::steady_clock::now() >= until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

} // namespace

std::string path_text(const fs::path& path) {
    const std::u8string s = path.u8string();
    return std::string(s.begin(), s.end());
}

Error write_file(const fs::path& path, std::string_view content) {
    static std::atomic<unsigned> counter{0};
    fs::path temporary = path;
    temporary += ".tmp" + std::to_string(process_id()) + "-" + std::to_string(++counter);
    std::error_code ec;
    {
        std::ofstream f(temporary, std::ios::binary | std::ios::trunc);
        if (!f) return make_error(ErrorCode::operation_failed, "cannot create a file beside " + path_text(path));
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
        f.close();
        if (!f) {
            fs::remove(temporary, ec);
            return make_error(ErrorCode::operation_failed, "cannot write " + path_text(path));
        }
    }
    if (replace(temporary, path, ec)) return Error{};
    const std::string why = ec.message();
    fs::remove(temporary, ec);
    return make_error(ErrorCode::operation_failed, "cannot replace " + path_text(path) + ": " + why);
}

Error read_file(const fs::path& path, std::string& out) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return make_error(ErrorCode::operation_failed, "cannot open " + path_text(path));
    const std::streamoff size = f.tellg();
    if (size < 0) return make_error(ErrorCode::operation_failed, "cannot read " + path_text(path));
    if (static_cast<std::uint64_t>(size) > kMaxFileBytes) return make_error(ErrorCode::size_too_large, path_text(path) + " is larger than 1 GiB");
    std::string data(static_cast<std::size_t>(size), '\0');
    f.seekg(0);
    f.read(data.data(), size);
    if (f.gcount() != size) return make_error(ErrorCode::operation_failed, "cannot read all of " + path_text(path));
    out = std::move(data);
    return Error{};
}

void append_json(std::string& out, std::string_view text) {
    static constexpr char hex[] = "0123456789abcdef";
    out += '"';
    while (!text.empty()) {
        const char c = text.front();
        const std::size_t n = utf8_length(text);
        if (n == 0) { out += "\\ufffd"; text.remove_prefix(1); continue; }
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (static_cast<unsigned char>(c) < 0x20) { out += "\\u00"; out += hex[(c >> 4) & 15]; out += hex[c & 15]; }
        else out.append(text.substr(0, n));
        text.remove_prefix(n);
    }
    out += '"';
}

void append_json(std::string& out, double value) {
    if (!std::isfinite(value)) { out += "null"; return; }
    char buf[40];
    const auto r = std::to_chars(buf, buf + sizeof(buf), value);
    out.append(buf, r.ptr);
}

} // namespace allocator_lab::detail
