// Allocator Lab 1.0.0
// Trace serialization, validation and replay validation.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include "allocator_lab/trace.hpp"

#include <charconv>
#include <limits>
#include <string_view>
#include <utility>

#include "allocator_lab/config.hpp"
#include "io.hpp"

namespace allocator_lab {
namespace {

constexpr std::uint64_t kU32 = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint64_t kU64 = std::numeric_limits<std::uint64_t>::max();
constexpr std::uint64_t kLastOperation = static_cast<std::uint64_t>(TraceOperationType::PhaseMarker);
constexpr std::uint64_t kLastDomain = static_cast<std::uint64_t>(MemoryDomain::Mapped);
constexpr std::uint64_t kMaxNameBytes = 1u << 24;

Error malformed(std::string what) { return make_error(ErrorCode::trace_malformed, std::move(what)); }
bool known_error_code(std::uint64_t v) { return v <= static_cast<std::uint64_t>(ErrorCode::payload_integrity); }

// Strict JSON, read as it comes: a trace is an object with an array of flat objects, and
// nothing but its entries is kept.
class JsonReader {
public:
    explicit JsonReader(std::string_view s) : s_(s) {}

    bool at_end() { space(); return pos_ == s_.size(); }

    bool string(std::string& out) {
        out.clear();
        if (!take('"')) return false;
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') { out += c; continue; }
            if (pos_ >= s_.size()) return false;
            switch (s_[pos_++]) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'u': if (!code_point(out)) return false; break;
                default: return false;
            }
        }
        return false;
    }
    /// A whole number without sign, fraction or exponent that is no larger than `max`.
    bool number(std::uint64_t& v, std::uint64_t max) {
        space();
        const char* b = s_.data() + pos_;
        const char* e = s_.data() + s_.size();
        const auto r = std::from_chars(b, e, v);
        if (r.ec != std::errc() || (*b == '0' && r.ptr - b > 1) || v > max) return false;
        pos_ += static_cast<std::size_t>(r.ptr - b);
        return true;
    }
    bool boolean(bool& v) {
        space();
        if (literal("true")) { v = true; return true; }
        if (literal("false")) { v = false; return true; }
        return false;
    }
    /// member(key) reads the value that belongs to the key.
    template <typename F>
    bool object(F&& member) {
        return list('{', '}', [&] {
            std::string key;
            return string(key) && take(':') && member(key);
        });
    }
    template <typename F>
    bool array(F&& item) { return list('[', ']', std::forward<F>(item)); }

    /// Any value; the depth is bounded so that input cannot exhaust the stack.
    bool skip(int depth = 0) {
        space();
        if (pos_ >= s_.size() || depth >= 64) return false;
        std::string ignored;
        switch (s_[pos_]) {
            case '{': return object([&](const std::string&) { return skip(depth + 1); });
            case '[': return array([&] { return skip(depth + 1); });
            case '"': return string(ignored);
            case 't': return literal("true");
            case 'f': return literal("false");
            case 'n': return literal("null");
            default: return any_number();
        }
    }

private:
    void space() { while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\n' || s_[pos_] == '\r' || s_[pos_] == '\t')) ++pos_; }
    bool take(char c) {
        space();
        if (pos_ >= s_.size() || s_[pos_] != c) return false;
        ++pos_;
        return true;
    }
    bool literal(std::string_view word) {
        if (s_.substr(pos_, word.size()) != word) return false;
        pos_ += word.size();
        return true;
    }
    template <typename F>
    bool list(char open, char close, F&& item) {
        if (!take(open)) return false;
        if (take(close)) return true;
        do { if (!item()) return false; } while (take(','));
        return take(close);
    }
    std::size_t digits() {
        const std::size_t start = pos_;
        while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        return pos_ - start;
    }
    bool any_number() {
        if (s_[pos_] == '-') ++pos_;
        const bool zero = pos_ < s_.size() && s_[pos_] == '0';
        const std::size_t whole = digits();
        if (whole == 0 || (zero && whole > 1)) return false;
        if (pos_ < s_.size() && s_[pos_] == '.') { ++pos_; if (digits() == 0) return false; }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (digits() == 0) return false;
        }
        return true;
    }
    bool hex4(std::uint32_t& v) {
        if (s_.size() - pos_ < 4) return false;
        const char* b = s_.data() + pos_;
        const auto r = std::from_chars(b, b + 4, v, 16);
        if (r.ec != std::errc() || r.ptr != b + 4) return false;
        pos_ += 4;
        return true;
    }
    bool code_point(std::string& out) {
        std::uint32_t c = 0, low = 0;
        if (!hex4(c) || (c >= 0xDC00 && c <= 0xDFFF)) return false;
        if (c >= 0xD800 && c <= 0xDBFF) {   // the first half of a pair
            if (!literal("\\u") || !hex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
            c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
        }
        const auto byte = [&](std::uint32_t b) { out += static_cast<char>(b); };
        if (c < 0x80) byte(c);
        else if (c < 0x800) { byte(0xC0 | (c >> 6)); byte(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { byte(0xE0 | (c >> 12)); byte(0x80 | ((c >> 6) & 0x3F)); byte(0x80 | (c & 0x3F)); }
        else { byte(0xF0 | (c >> 18)); byte(0x80 | ((c >> 12) & 0x3F)); byte(0x80 | ((c >> 6) & 0x3F)); byte(0x80 | (c & 0x3F)); }
        return true;
    }

    std::string_view s_;
    std::size_t pos_ = 0;
};

// The numbers of an entry, in the order in which both formats name them.
enum : unsigned { kSeq, kStep, kOp, kId, kSize, kAlignment, kDomain, kWorker, kTag, kNumbers };
struct NumberField { const char* name; std::uint64_t max; };
constexpr NumberField kFields[kNumbers] = {
    { "seq", kU64 }, { "step", kU64 }, { "op", kLastOperation }, { "id", kU64 }, { "size", kU64 },
    { "alignment", kU64 }, { "domain", kLastDomain }, { "worker", kU32 }, { "tag", kU32 } };

TraceEntry entry_of(const std::uint64_t (&n)[kNumbers]) {
    TraceEntry e;
    e.seq = n[kSeq]; e.step = n[kStep]; e.op = static_cast<TraceOperationType>(n[kOp]); e.id = n[kId];
    e.size = n[kSize]; e.alignment = n[kAlignment]; e.domain = static_cast<MemoryDomain>(n[kDomain]);
    e.worker = static_cast<WorkerId>(n[kWorker]); e.tag = static_cast<std::uint32_t>(n[kTag]);
    return e;
}

// Reads one entry; the error names what is missing, repeated or out of range.
Error read_entry(JsonReader& in, TraceEntry& e) {
    std::uint64_t n[kNumbers] = {}, code = 0;
    unsigned seen = 0;
    bool has_status = false, success = false;
    std::string bad;
    const auto once = [&](unsigned bit) { const bool first = (seen & (1u << bit)) == 0; seen |= 1u << bit; return first; };
    const bool ok = in.object([&](const std::string& key) {
        bad = key;
        for (unsigned i = 0; i < kNumbers; ++i) if (key == kFields[i].name) return once(i) && in.number(n[i], kFields[i].max);
        if (key == "has_status") return once(kNumbers) && in.boolean(has_status);
        if (key == "status_success") return once(kNumbers + 1) && in.boolean(success);
        if (key == "error_code") return once(kNumbers + 2) && in.number(code, 65535) && known_error_code(code);
        return in.skip();
    });
    if (!ok) return malformed("malformed entry" + (bad.empty() ? std::string() : " at '" + bad + "'"));
    for (unsigned i = 0; i < kNumbers; ++i) if ((seen & (1u << i)) == 0) return malformed(std::string("entry missing ") + kFields[i].name);
    e = entry_of(n);
    e.has_status = has_status;
    if (has_status) { e.status_success = success; e.error_code = static_cast<std::uint16_t>(code); }
    return Error{};
}

void append(std::string& out, const char* name, std::uint64_t value) {
    out += '"'; out += name; out += "\": "; out += std::to_string(value);
}

Error check_storable(const Trace& trace) {
    if (trace.name.size() > kMaxNameBytes) return make_error(ErrorCode::trace_rejected, "the name of the trace is too long");
    return validate_trace(trace);
}
Error store(const std::filesystem::path& path, std::string_view bytes) {
    if (bytes.size() > detail::kMaxFileBytes) return make_error(ErrorCode::size_too_large, "the trace is larger than 1 GiB in this format");
    return detail::write_file(path, bytes);
}

Error from_binary(std::string_view bytes, Trace& out) {
    std::size_t p = 0;
    const auto read = [&](std::size_t n, std::uint64_t& v) {
        if (bytes.size() - p < n) return false;
        v = 0;
        for (std::size_t i = 0; i < n; ++i) v |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[p + i])) << (8 * i);
        p += n;
        return true;
    };
    std::uint64_t magic = 0, version = 0, name_size = 0, count = 0;
    Trace trace;
    if (!read(4, magic) || magic != kTraceMagic) return malformed("bad binary magic");
    if (!read(4, version)) return malformed("truncated version");
    if (version != kTraceVersion) return make_error(ErrorCode::trace_rejected, "unsupported trace version");
    if (!read(8, trace.seed)) return malformed("truncated seed");
    if (!read(4, name_size) || name_size > bytes.size() - p) return malformed("truncated name");
    if (name_size > kMaxNameBytes) return malformed("oversized name");
    trace.name = bytes.substr(p, static_cast<std::size_t>(name_size));
    p += static_cast<std::size_t>(name_size);
    if (!read(4, count)) return malformed("truncated count");
    // Every entry occupies kEntryBytes: a count that does not agree with the remaining
    // bytes is malformed, and nothing is reserved for it.
    constexpr std::size_t kWidths[kNumbers] = { 8, 8, 4, 8, 8, 8, 4, 4, 4 };
    constexpr std::size_t kEntryBytes = 68;
    if (count > (bytes.size() - p) / kEntryBytes) return malformed("entry count exceeds the data");
    if (count * kEntryBytes != bytes.size() - p) return malformed("trailing bytes in binary trace");
    trace.entries.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        std::uint64_t n[kNumbers] = {}, has_status = 0, success = 0, code = 0;
        for (unsigned f = 0; f < kNumbers; ++f) {
            // The whole number is compared, not what is left of it in a narrower type.
            if (!read(kWidths[f], n[f]) || n[f] > kFields[f].max) return malformed(std::string("malformed ") + kFields[f].name);
        }
        if (!read(4, has_status) || !read(4, success) || !read(4, code) || has_status > 1 || success > 1 || !known_error_code(code)) return malformed("malformed status");
        TraceEntry e = entry_of(n);
        e.has_status = has_status != 0;
        if (e.has_status) { e.status_success = success != 0; e.error_code = static_cast<std::uint16_t>(code); }
        trace.entries.push_back(e);
    }
    if (Error err = validate_trace(trace)) return err;
    out = std::move(trace);
    return Error{};
}

} // namespace

std::string trace_to_json(const Trace& trace) {
    std::string out;
    out.reserve(trace.entries.size() * 180 + trace.name.size() + 128);
    out += "{\n  "; append(out, "version", trace.version);
    out += ",\n  "; append(out, "seed", trace.seed);
    out += ",\n  \"name\": "; detail::append_json(out, trace.name);
    out += ",\n  \"entries\": [\n";
    for (std::size_t i = 0; i < trace.entries.size(); ++i) {
        const TraceEntry& e = trace.entries[i];
        const std::uint64_t n[kNumbers] = { e.seq, e.step, static_cast<std::uint64_t>(e.op), e.id, e.size, e.alignment,
                                            static_cast<std::uint64_t>(e.domain), e.worker, e.tag };
        out += "    { ";
        for (unsigned f = 0; f < kNumbers; ++f) { append(out, kFields[f].name, n[f]); out += ", "; }
        out += e.has_status ? "\"has_status\": true" : "\"has_status\": false";
        if (e.has_status) {
            out += e.status_success ? ", \"status_success\": true, " : ", \"status_success\": false, ";
            append(out, "error_code", e.error_code);
        }
        out += i + 1 < trace.entries.size() ? " },\n" : " }\n";
    }
    out += "  ]\n}\n";
    return out;
}

Error trace_from_json(const std::string& text, Trace& out) {
    JsonReader in(text);
    Trace trace;
    Error error;
    bool version = false, seed = false, name = false, entries = false;
    const auto refuse = [&](Error e) { if (error.ok()) error = std::move(e); return false; };
    const bool ok = in.object([&](const std::string& key) {
        if (key == "version") {
            std::uint64_t v = 0;
            if (std::exchange(version, true) || !in.number(v, kU64)) return refuse(malformed("missing/invalid version"));
            return v == kTraceVersion || refuse(make_error(ErrorCode::trace_rejected, "unsupported trace version"));
        }
        if (key == "seed") return (!std::exchange(seed, true) && in.number(trace.seed, kU64)) || refuse(malformed("invalid seed"));
        if (key == "name") return (!std::exchange(name, true) && in.string(trace.name)) || refuse(malformed("invalid name"));
        if (key != "entries") return in.skip();
        if (std::exchange(entries, true)) return refuse(malformed("more than one entries array"));
        return in.array([&] {
            TraceEntry e;
            if (Error bad = read_entry(in, e)) return refuse(std::move(bad));
            trace.entries.push_back(e);
            return true;
        });
    });
    if (!error.ok()) return error;
    if (!ok || !in.at_end()) return malformed("trace JSON is not a valid object");
    if (!version) return malformed("missing/invalid version");
    if (!entries) return malformed("missing entries array");
    if (Error err = check_storable(trace)) return err;
    out = std::move(trace);
    return Error{};
}

std::vector<std::uint8_t> trace_to_binary(const Trace& trace) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(trace.entries.size() * 68 + trace.name.size() + 24);
    const auto put = [&](int n, std::uint64_t v) { for (int i = 0; i < n; ++i) bytes.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
    put(4, kTraceMagic); put(4, trace.version); put(8, trace.seed);
    put(4, trace.name.size());
    bytes.insert(bytes.end(), trace.name.begin(), trace.name.end());
    put(4, trace.entries.size());
    for (const auto& e : trace.entries) {
        put(8, e.seq); put(8, e.step); put(4, static_cast<std::uint64_t>(e.op)); put(8, e.id);
        put(8, e.size); put(8, e.alignment); put(4, static_cast<std::uint64_t>(e.domain));
        put(4, e.worker); put(4, e.tag);
        put(4, e.has_status); put(4, e.has_status && e.status_success); put(4, e.has_status ? e.error_code : 0);
    }
    return bytes;
}

Error trace_from_binary(const std::vector<std::uint8_t>& bytes, Trace& out) {
    return from_binary(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), out);
}

void TraceReplayValidator::reset(std::uint64_t seed) { (void)seed; live_ids_.clear(); processed_ = 0; }

Error TraceReplayValidator::validate(const TraceEntry& e) {
    switch (e.op) {
        case TraceOperationType::Allocate:
            if (!live_ids_.insert(e.id).second) return make_error(ErrorCode::trace_rejected, "duplicate live allocation id");
            break;
        case TraceOperationType::Free:
            if (live_ids_.erase(e.id) == 0) return make_error(ErrorCode::trace_rejected, "free of non-live/nonexistent id");
            break;
        case TraceOperationType::Reallocate:
            if (!is_live(e.id)) return make_error(ErrorCode::trace_rejected, "reallocate of non-live id");
            break;
        case TraceOperationType::Reset:
            live_ids_.clear();   // nothing survives a reset
            break;
        case TraceOperationType::Trim:
        case TraceOperationType::Barrier:
        case TraceOperationType::PhaseMarker:
            break;
    }
    ++processed_;
    return Error{};
}

Error validate_trace(const Trace& trace) {
    if (trace.version != kTraceVersion) return make_error(ErrorCode::trace_rejected, "unsupported trace version");
    if (trace.entry_count() > Bounds{}.max_trace_entries) return make_error(ErrorCode::trace_rejected, "the trace has too many entries");
    TraceReplayValidator v;
    for (const TraceEntry& e : trace.entries) {
        if (static_cast<std::uint64_t>(e.op) > kLastOperation) return malformed("malformed op value");
        if (static_cast<std::uint64_t>(e.domain) > kLastDomain) return malformed("malformed domain value");
        if (e.has_status && !known_error_code(e.error_code)) return malformed("malformed error code");
        const bool allocates = e.op == TraceOperationType::Allocate || e.op == TraceOperationType::Reallocate;
        if (e.id == 0 && (allocates || e.op == TraceOperationType::Free)) return malformed("allocation id 0 is reserved");
        if (allocates) {
            if (static_cast<std::size_t>(e.size) != e.size) return malformed("size overflow");
            if (e.alignment != 0 && !is_power_of_two(e.alignment)) return malformed("alignment not power of two");
        }
        if (Error err = v.validate(e)) return err;
    }
    return Error{};
}

Error save_trace_json(const Trace& trace, const std::filesystem::path& path) {
    if (Error e = check_storable(trace)) return e;
    return store(path, trace_to_json(trace));
}

Error save_trace_binary(const Trace& trace, const std::filesystem::path& path) {
    if (Error e = check_storable(trace)) return e;
    const std::vector<std::uint8_t> b = trace_to_binary(trace);
    return store(path, std::string_view(reinterpret_cast<const char*>(b.data()), b.size()));
}

Error load_trace_json(const std::filesystem::path& path, Trace& out) {
    std::string text;
    if (Error e = detail::read_file(path, text)) return e;
    return trace_from_json(text, out);
}

Error load_trace_binary(const std::filesystem::path& path, Trace& out) {
    std::string bytes;
    if (Error e = detail::read_file(path, bytes)) return e;
    return from_binary(bytes, out);
}

Error load_trace(const std::filesystem::path& path, Trace& out) {
    std::string bytes;
    if (Error e = detail::read_file(path, bytes)) return e;
    // The binary format starts with its magic, which no JSON text does.
    return bytes.size() >= 4 && bytes.compare(0, 4, "RTLA") == 0 ? from_binary(bytes, out) : trace_from_json(bytes, out);
}

} // namespace allocator_lab
