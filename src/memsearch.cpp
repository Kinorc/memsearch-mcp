#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr char kIndexMagic[8] = {'M', 'S', 'I', 'D', 'X', '0', '0', '4'};
constexpr uint32_t kIndexVersion = 4;
constexpr uint32_t kTokenizerVersion = 2;
constexpr uint32_t kEndianMarker = 0x01020304u;

constexpr uint8_t kFieldHeading = 1u << 0;
constexpr uint8_t kFieldTag = 1u << 1;
constexpr uint8_t kFieldFile = 1u << 2;
constexpr uint8_t kFieldSummary = 1u << 3;
constexpr uint8_t kFieldBody = 1u << 4;

enum class OutputMode : uint8_t { Index = 0, Snippet = 1, Section = 2 };
enum class OutputFormat : uint8_t { Text = 0, Json = 1, Jsonl = 2 };
enum class SortMode : uint8_t { Relevance = 0, Newest = 1 };
enum class SyncMode : uint8_t { Auto = 0, None = 1, Rebuild = 2 };
enum class DocTier : uint8_t { Turn = 0, Brief = 1, Digest = 2 };
enum class Importance : uint8_t { Normal = 0, Critical = 1, Ephemeral = 2 };

struct Config {
    fs::path root_dir;
    fs::path index_dir;
    std::string query;
    std::string project_filter;
    std::vector<std::string> tag_filters;
    std::string agent_filter;
    std::string file_filter;
    std::string tier_filter;
    std::string importance_filter;
    std::string from_date;
    std::string to_date;
    std::string update_file;
    size_t max_chars = 4000;
    int context_lines = 2;
    int limit = 8;
    OutputMode mode = OutputMode::Snippet;
    OutputFormat format = OutputFormat::Text;
    SortMode sort = SortMode::Relevance;
    SyncMode sync = SyncMode::Auto;
    bool include_all = false;
    bool active_only = false;
    bool no_index = false;
    bool show_stats = false;
    bool list_projects = false;
    bool show_manifest = false;
    bool max_chars_explicit = false;
    bool show_help = false;
};

struct QueryTerm {
    std::string text;  // lowercased raw term/phrase
    bool is_phrase = false;
};

struct ParsedQuery {
    std::vector<std::vector<QueryTerm>> or_branches;
    std::vector<QueryTerm> excludes;
    std::vector<QueryTerm> all_positive;
    bool empty = true;
};

struct FileEntry {
    std::string rel_path;
    int64_t mtime_ns = 0;
    uint64_t size = 0;
    uint64_t content_hash = 0;
};

struct DocMeta {
    std::string id;
    std::string rel_path;
    std::string project;
    std::string date;       // YYYY-MM-DD
    std::string timestamp;  // ISO-8601 or HH:MM
    std::string agent;
    std::string h1_title;
    std::string heading;
    std::string summary;
    std::string superseded_by;
    std::vector<std::string> tags;
    std::vector<std::string> files_mentioned;
    std::vector<std::string> supersedes;
    std::vector<std::string> source_ids;       // for tier == Digest
    std::vector<std::string> project_aliases;  // for tier == Brief
    uint32_t file_idx = 0;
    uint32_t start_line = 1;
    uint32_t end_line = 1;
    uint32_t doc_len = 0;
    DocTier tier = DocTier::Turn;
    Importance importance = Importance::Normal;
    bool is_superseded = false;
    bool inline_superseded = false;
};

struct Posting {
    uint32_t doc_id = 0;
    uint16_t body_tf = 0;
    uint16_t meta_tf = 0;
    uint8_t field_mask = 0;
};

struct IndexData {
    std::string root_canonical;
    int64_t last_full_sync = 0;
    int64_t sup_mtime_ns = 0;
    uint64_t sup_size = 0;
    double avg_doc_len = 1.0;
    std::vector<FileEntry> files;
    std::vector<DocMeta> docs;
    std::unordered_map<std::string, std::vector<Posting>> postings;
    std::unordered_map<std::string, std::string> external_supersessions;  // old_id -> new_id
};

struct ParsedSection {
    DocMeta meta;
    std::vector<std::string> lines;
};

struct SnippetWindow {
    std::vector<std::string> lines;
    int start_line = 0;
    int end_line = 0;
    int hits = 0;
};

struct MatchResult {
    DocMeta meta;
    std::string breadcrumb;
    std::string full_section;
    std::vector<SnippetWindow> snippets;
    double score = 0.0;
    int total_hit_lines = 0;
    uint32_t doc_idx = 0;
    bool fuzzy_matched = false;
};

// ------------------------- Hashing, String & UTF-8 Helpers -------------------------

uint64_t fnv1a64(const void* data, size_t len) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(bytes[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

std::string hex_u64(uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return std::string(buf);
}

std::string ascii_lower(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string_view trim_sv(std::string_view sv) {
    while (!sv.empty() &&
           (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() &&
           (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

std::string trim(std::string_view sv) {
    return std::string(trim_sv(sv));
}

void strip_cr(std::string& s) {
    if (!s.empty() && s.back() == '\r') {
        s.pop_back();
    }
}

void strip_utf8_bom(std::string& s) {
    if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF &&
        static_cast<unsigned char>(s[1]) == 0xBB && static_cast<unsigned char>(s[2]) == 0xBF) {
        s.erase(0, 3);
    }
}

std::string normalize_slashes_lower(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        if (c == '\\') {
            out.push_back('/');
        } else if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string normalize_tag(std::string_view raw) {
    std::string_view sv = trim_sv(raw);
    while (!sv.empty() && (sv.front() == '#' || sv.front() == ',' || sv.front() == '[' ||
                           sv.front() == '"' || sv.front() == '\'' || sv.front() == '`')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ',' || sv.back() == ']' || sv.back() == ';' ||
                           sv.back() == '.' || sv.back() == '"' || sv.back() == '\'' ||
                           sv.back() == '`')) {
        sv.remove_suffix(1);
    }
    return ascii_lower(sv);
}

void append_unique_str(std::vector<std::string>& vec, std::string val) {
    if (val.empty()) {
        return;
    }
    if (std::find(vec.begin(), vec.end(), val) == vec.end()) {
        vec.push_back(std::move(val));
    }
}

void parse_tag_list(std::string_view text, std::vector<std::string>& out) {
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() &&
               (text[i] == ' ' || text[i] == '\t' || text[i] == ',' || text[i] == '[' ||
                text[i] == ']')) {
            ++i;
        }
        size_t start = i;
        while (i < text.size() && text[i] != ' ' && text[i] != '\t' && text[i] != ',' &&
               text[i] != ']') {
            ++i;
        }
        if (i > start) {
            append_unique_str(out, normalize_tag(text.substr(start, i - start)));
        }
    }
}

void parse_id_list(std::string_view text, std::vector<std::string>& out) {
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() &&
               (text[i] == ' ' || text[i] == '\t' || text[i] == ',' || text[i] == '[' ||
                text[i] == ']' || text[i] == '`')) {
            ++i;
        }
        size_t start = i;
        while (i < text.size() && text[i] != ' ' && text[i] != '\t' && text[i] != ',' &&
               text[i] != ']' && text[i] != '`') {
            ++i;
        }
        if (i > start) {
            std::string id = trim(text.substr(start, i - start));
            while (!id.empty() && (id.back() == ';' || id.back() == '.')) {
                id.pop_back();
            }
            if (!id.empty() && ascii_lower(id) != "none") {
                append_unique_str(out, std::move(id));
            }
        }
    }
}

bool is_digits(std::string_view sv) {
    if (sv.empty()) return false;
    for (unsigned char c : sv) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

bool is_valid_date(std::string_view sv) {
    if (sv.size() != 10 || sv[4] != '-' || sv[7] != '-' || !is_digits(sv.substr(0, 4)) ||
        !is_digits(sv.substr(5, 2)) || !is_digits(sv.substr(8, 2))) {
        return false;
    }
    int y = std::stoi(std::string(sv.substr(0, 4)));
    int m = std::stoi(std::string(sv.substr(5, 2)));
    int d = std::stoi(std::string(sv.substr(8, 2)));
    if (y < 1970 || y > 9999 || m < 1 || m > 12 || d < 1) return false;
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int max_d = kDays[m - 1];
    bool leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    if (m == 2 && leap) max_d = 29;
    return d <= max_d;
}

std::string extract_date_prefix(std::string_view filename) {
    if (filename.size() >= 10 && is_valid_date(filename.substr(0, 10))) {
        return std::string(filename.substr(0, 10));
    }
    return {};
}

int64_t date_to_days(std::string_view d) {
    if (!is_valid_date(d)) return 0;
    int y = std::stoi(std::string(d.substr(0, 4)));
    int m = std::stoi(std::string(d.substr(5, 2)));
    int day = std::stoi(std::string(d.substr(8, 2)));
    // Civil date to days since 1970-01-01 (Howard Hinnant algorithm)
    y -= (m <= 2) ? 1 : 0;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * static_cast<unsigned>(m + (m > 2 ? -3 : 9)) + 2u) / 5u +
                         static_cast<unsigned>(day) - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

int64_t current_utc_days() {
    std::time_t now = std::time(nullptr);
    return static_cast<int64_t>(now / 86400);
}

int64_t current_epoch_sec() {
    return static_cast<int64_t>(std::time(nullptr));
}

std::string truncate_utf8(std::string_view s, size_t max_bytes, std::string_view suffix = "") {
    if (s.size() <= max_bytes) return std::string(s);
    if (max_bytes <= suffix.size()) return std::string(suffix.substr(0, max_bytes));
    size_t cut = max_bytes - suffix.size();
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    std::string out(s.substr(0, cut));
    out.append(suffix);
    return out;
}

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

bool fstat_fingerprint(int fd, int64_t& mtime_ns_out, uint64_t& size_out) {
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        return false;
    }
#if defined(__APPLE__)
    mtime_ns_out = static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000000000LL +
                   static_cast<int64_t>(st.st_mtimespec.tv_nsec);
#else
    mtime_ns_out = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
                   static_cast<int64_t>(st.st_mtim.tv_nsec);
#endif
    size_out = static_cast<uint64_t>(st.st_size);
    return true;
}

bool stat_fingerprint(const fs::path& p, int64_t& mtime_ns_out, uint64_t& size_out) {
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0) {
        return false;
    }
#if defined(__APPLE__)
    mtime_ns_out = static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000000000LL +
                   static_cast<int64_t>(st.st_mtimespec.tv_nsec);
#else
    mtime_ns_out = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
                   static_cast<int64_t>(st.st_mtim.tv_nsec);
#endif
    size_out = static_cast<uint64_t>(st.st_size);
    return true;
}

bool hash_file_bytes(const fs::path& p, uint64_t& hash_out) {
    std::ifstream in(p, std::ios::binary);
    if (!in.is_open()) return false;
    uint64_t h = 14695981039346656037ULL;
    char buf[8192];
    while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
        const auto n = static_cast<size_t>(in.gcount());
        for (size_t i = 0; i < n; ++i) {
            h ^= static_cast<uint64_t>(static_cast<unsigned char>(buf[i]));
            h *= 1099511628211ULL;
        }
    }
    if (in.bad()) return false;
    hash_out = h;
    return true;
}

bool is_within_root(const fs::path& root_canon, const fs::path& candidate, fs::path& resolved_out) {
    std::error_code ec;
    fs::path resolved = fs::weakly_canonical(candidate, ec);
    if (ec) return false;
    auto rit = root_canon.begin();
    auto cit = resolved.begin();
    for (; rit != root_canon.end(); ++rit, ++cit) {
        if (cit == resolved.end() || *rit != *cit) {
            return false;
        }
    }
    resolved_out = std::move(resolved);
    return true;
}

struct FenceTracker {
    bool active = false;
    char ch = '\0';
    size_t len = 0;

    bool update(std::string_view line) {
        size_t i = 0;
        while (i < line.size() && i < 3 && line[i] == ' ') ++i;
        if (i >= line.size() || (line[i] != '`' && line[i] != '~')) {
            return active;
        }
        const char fc = line[i];
        size_t cnt = 0;
        while (i + cnt < line.size() && line[i + cnt] == fc) ++cnt;
        if (cnt < 3) return active;
        std::string_view rest = trim_sv(line.substr(i + cnt));
        if (!active) {
            // Backtick info strings cannot contain backticks in CommonMark
            if (fc == '`' && rest.contains('`')) return false;
            active = true;
            ch = fc;
            len = cnt;
        } else if (fc == ch && cnt >= len && rest.empty()) {
            active = false;
            ch = '\0';
            len = 0;
        }
        return active;
    }
};

const char* tier_name(DocTier t) {
    switch (t) {
        case DocTier::Brief:
            return "brief";
        case DocTier::Digest:
            return "digest";
        case DocTier::Turn:
            return "turn";
    }
    return "turn";
}

const char* importance_name(Importance imp) {
    switch (imp) {
        case Importance::Critical:
            return "critical";
        case Importance::Ephemeral:
            return "ephemeral";
        case Importance::Normal:
            return "normal";
    }
    return "normal";
}

// ------------------------- Tokenizer, Stemmer & Fuzzy -------------------------

bool is_alnum_ascii(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool is_ident_char(unsigned char c) {
    return is_alnum_ascii(c) || c == '_' || c == '-' || c == '.' || c == '/' || c == '+' || c == '#';
}

// Split an ASCII alphanumeric word on camelCase / PascalCase boundaries:
// e.g. "getProjectBrief" -> ["get", "project", "brief"], "XMLParser" -> ["xml", "parser"].
std::vector<std::string> split_camel_case(std::string_view raw) {
    std::vector<std::string> parts;
    if (raw.empty()) return parts;
    size_t start = 0;
    for (size_t i = 1; i < raw.size(); ++i) {
        unsigned char prev = static_cast<unsigned char>(raw[i - 1]);
        unsigned char curr = static_cast<unsigned char>(raw[i]);
        bool prev_lower = (prev >= 'a' && prev <= 'z');
        bool prev_digit = (prev >= '0' && prev <= '9');
        bool curr_upper = (curr >= 'A' && curr <= 'Z');
        bool next_lower =
            (i + 1 < raw.size() && raw[i + 1] >= 'a' && raw[i + 1] <= 'z');
        bool boundary = (prev_lower && curr_upper) || (prev_digit && curr_upper) ||
                        (curr_upper && next_lower && prev >= 'A' && prev <= 'Z');
        if (boundary && i > start) {
            parts.push_back(ascii_lower(raw.substr(start, i - start)));
            start = i;
        }
    }
    if (start < raw.size()) {
        parts.push_back(ascii_lower(raw.substr(start)));
    }
    return parts;
}

// Extract UTF-8 codepoint start byte offsets within a non-ASCII run.
std::vector<size_t> utf8_codepoint_offsets(std::string_view s) {
    std::vector<size_t> offs;
    for (size_t i = 0; i < s.size();) {
        offs.push_back(i);
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t step = 1;
        if ((c & 0xE0) == 0xC0) step = 2;
        else if ((c & 0xF0) == 0xE0) step = 3;
        else if ((c & 0xF8) == 0xF0) step = 4;
        if (i + step > s.size()) step = 1;
        i += step;
    }
    offs.push_back(s.size());
    return offs;
}

// Lightweight conservative English stemmer (avoids over-stemming short nouns).
std::string light_stem(std::string_view tok) {
    std::string s(tok);
    if (s.size() < 5) return s;
    auto ends = [&](std::string_view suf, size_t min_stem) {
        return s.size() >= suf.size() + min_stem && s.ends_with(suf);
    };
    if (ends("ation", 4)) {
        s.resize(s.size() - 5);
    } else if (ends("tion", 4)) {
        s.resize(s.size() - 3);
    } else if (ends("ment", 4)) {
        s.resize(s.size() - 4);
    } else if (ends("ing", 3)) {
        s.resize(s.size() - 3);
        if (s.size() >= 4 && s[s.size() - 1] == s[s.size() - 2]) {
            s.pop_back();
        }
    } else if (ends("ied", 3)) {
        s.resize(s.size() - 3);
        s.push_back('y');
    } else if (ends("ies", 3)) {
        s.resize(s.size() - 3);
        s.push_back('y');
    } else if (ends("ed", 3)) {
        s.resize(s.size() - 2);
        if (s.size() >= 4 && s[s.size() - 1] == s[s.size() - 2]) {
            s.pop_back();
        }
    } else if (ends("es", 4)) {
        s.resize(s.size() - 2);
    } else if (s.size() >= 5 && s.ends_with("s") && !s.ends_with("ss") && !s.ends_with("us") &&
               !s.ends_with("is")) {
        s.pop_back();
    } else if (ends("er", 5)) {
        s.resize(s.size() - 2);
    } else if (ends("ly", 4)) {
        s.resize(s.size() - 2);
    }
    return s;
}

// Tokenize text into normalized base terms + camelCase parts + CJK bigrams + preserved compound forms.
// Returns primary token count added.
uint32_t tokenize_into_counts(std::string_view text, uint8_t field_bit, bool is_meta,
                              std::unordered_map<std::string, Posting>& local_terms) {
    uint32_t primary_tokens = 0;
    size_t i = 0;
    const size_t n = text.size();

    auto record = [&](const std::string& tok, bool count_tf) {
        if (tok.size() < 2 || tok.size() > 64) return;
        auto& p = local_terms[tok];
        p.field_mask |= field_bit;
        if (count_tf) {
            if (is_meta) {
                if (p.meta_tf < 65000) ++p.meta_tf;
            } else {
                if (p.body_tf < 65000) ++p.body_tf;
            }
        } else {
            if (is_meta && p.meta_tf == 0) p.meta_tf = 1;
            if (!is_meta && p.body_tf == 0) p.body_tf = 1;
        }
    };

    while (i < n) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        // UTF-8 non-ASCII token run: index full run (if <= 64B) AND overlapping 2-codepoint bigrams
        // so partial CJK/Japanese/Unicode queries match accurately.
        if (c >= 0x80) {
            size_t start = i;
            while (i < n && static_cast<unsigned char>(text[i]) >= 0x80) {
                ++i;
            }
            std::string_view urun = text.substr(start, i - start);
            if (urun.size() <= 64) {
                record(std::string(urun), true);
                ++primary_tokens;
            }
            auto offs = utf8_codepoint_offsets(urun);
            if (offs.size() >= 3) {
                // offs has (num_codepoints + 1) entries; emit overlapping 2-codepoint bigrams
                const size_t cp_cnt = offs.size() - 1;
                const size_t max_bigrams = std::min<size_t>(cp_cnt - 1, 48);
                for (size_t b = 0; b < max_bigrams; ++b) {
                    std::string bg(urun.substr(offs[b], offs[b + 2] - offs[b]));
                    record(bg, urun.size() > 64);
                    if (urun.size() > 64) ++primary_tokens;
                }
            }
            continue;
        }
        if (!is_alnum_ascii(c)) {
            ++i;
            continue;
        }
        size_t start = i;
        while (i < n && is_ident_char(static_cast<unsigned char>(text[i]))) {
            ++i;
        }
        size_t end = i;
        // Preserve trailing ++ or # for programming tokens like c++, g++, clang++, c#, f#
        while (end > start && !is_alnum_ascii(static_cast<unsigned char>(text[end - 1]))) {
            if (text[end - 1] == '+' && end >= start + 2 && text[end - 2] == '+') break;
            if (text[end - 1] == '#' && end == start + 2 &&
                is_alnum_ascii(static_cast<unsigned char>(text[start]))) {
                break;
            }
            --end;
        }
        std::string_view raw_compound = text.substr(start, end - start);
        std::string compound = ascii_lower(raw_compound);
        if (compound.empty()) continue;

        // Special programming language/compiler tokens (c++, c#, f#, g++, clang++)
        if (compound == "c++" || compound == "c#" || compound == "f#" || compound == "g++" ||
            compound == "clang++") {
            record(compound, true);
            ++primary_tokens;
            continue;
        }

        // Split compound into alphanumeric sub-tokens (preserving case first for camelCase splitting)
        std::vector<std::string_view> raw_parts;
        size_t j = 0;
        while (j < raw_compound.size()) {
            while (j < raw_compound.size() &&
                   !is_alnum_ascii(static_cast<unsigned char>(raw_compound[j]))) {
                ++j;
            }
            size_t ps = j;
            while (j < raw_compound.size() &&
                   is_alnum_ascii(static_cast<unsigned char>(raw_compound[j]))) {
                ++j;
            }
            if (j > ps) {
                raw_parts.push_back(raw_compound.substr(ps, j - ps));
            }
        }

        auto emit_part = [&](std::string_view rp) {
            std::string lower_rp = ascii_lower(rp);
            auto camel_parts = split_camel_case(rp);
            if (camel_parts.size() > 1) {
                record(lower_rp, false);
                for (const auto& cp : camel_parts) {
                    record(cp, true);
                    ++primary_tokens;
                    std::string stem = light_stem(cp);
                    if (stem != cp && stem.size() >= 3) {
                        record(stem, false);
                    }
                }
            } else {
                record(lower_rp, true);
                ++primary_tokens;
                std::string stem = light_stem(lower_rp);
                if (stem != lower_rp && stem.size() >= 3) {
                    record(stem, false);
                }
            }
        };

        if (raw_parts.size() > 1) {
            // Preserve compound form (e.g. "agent-hub" or "memsearch.cpp") without inflating doc_len.
            record(compound, false);
            if (compound.contains('-') || compound.contains('_')) {
                std::string unified = compound;
                for (char& ch : unified) {
                    if (ch == '_') ch = '-';
                }
                if (unified != compound) {
                    record(unified, false);
                }
            }
            for (const auto& rp : raw_parts) {
                emit_part(rp);
            }
        } else if (raw_parts.size() == 1) {
            emit_part(raw_parts[0]);
        }
    }
    return primary_tokens;
}

// Fast bounded Levenshtein distance <= 1 check (for ASCII vocab terms >= 4 chars).
bool edit_distance_le_1(std::string_view a, std::string_view b) {
    const size_t la = a.size();
    const size_t lb = b.size();
    if (la == lb) {
        size_t diff = 0;
        for (size_t i = 0; i < la; ++i) {
            if (a[i] != b[i] && ++diff > 1) return false;
        }
        return diff == 1;
    }
    if (la + 1 == lb) {
        size_t ia = 0, ib = 0, diff = 0;
        while (ia < la && ib < lb) {
            if (a[ia] == b[ib]) {
                ++ia;
                ++ib;
            } else {
                if (++diff > 1) return false;
                ++ib;
            }
        }
        return true;
    }
    if (lb + 1 == la) {
        return edit_distance_le_1(b, a);
    }
    return false;
}

// Extract normalized file path candidates from a line (Files Changed/Touched bullets or backticks).
void extract_files_from_line(std::string_view line, bool in_files_block,
                             std::vector<std::string>& out) {
    auto is_known_extensionless = [](std::string_view base) -> bool {
        return base == "makefile" || base == "dockerfile" || base == "gemfile" ||
               base == "justfile" || base == "procfile" || base == "rakefile" ||
               base == "license" || base == "vagrantfile" || base == "jenkinsfile" ||
               base == "brewfile" || base == "cmakelists";
    };

    auto looks_like_file = [&](std::string_view cand) -> bool {
        if (cand.size() < 3 || cand.size() > 220) return false;
        if (cand.starts_with("http://") || cand.starts_with("https://")) return false;
        if (cand.contains(' ')) return false;
        bool has_sep = cand.contains('/') || cand.contains('\\');
        size_t slash = cand.rfind('/');
        std::string_view base = (slash == std::string_view::npos) ? cand : cand.substr(slash + 1);
        if (is_known_extensionless(base)) return true;
        size_t dot = base.rfind('.');
        bool has_ext = (dot != std::string_view::npos && dot > 0 && dot + 1 < base.size() &&
                        base.size() - dot <= 8);
        if (has_ext) {
            std::string_view ext = base.substr(dot + 1);
            for (unsigned char c : ext) {
                if (!is_alnum_ascii(c)) {
                    has_ext = false;
                    break;
                }
            }
        }
        return has_ext && (has_sep || !cand.starts_with('.'));
    };

    auto clean_candidate = [](std::string_view sv) -> std::string {
        sv = trim_sv(sv);
        while (!sv.empty() &&
               (sv.front() == '`' || sv.front() == '"' || sv.front() == '\'' || sv.front() == '(' ||
                sv.front() == '[')) {
            sv.remove_prefix(1);
        }
        while (!sv.empty() &&
               (sv.back() == '`' || sv.back() == '"' || sv.back() == '\'' || sv.back() == ')' ||
                sv.back() == ']' || sv.back() == ',' || sv.back() == ';' || sv.back() == ':' ||
                sv.back() == '.')) {
            sv.remove_suffix(1);
        }
        return normalize_slashes_lower(sv);
    };

    // 1. Scan backtick spans anywhere in section
    size_t pos = 0;
    while (pos < line.size()) {
        size_t open = line.find('`', pos);
        if (open == std::string_view::npos) break;
        size_t close = line.find('`', open + 1);
        if (close == std::string_view::npos) break;
        std::string cand = clean_candidate(line.substr(open + 1, close - open - 1));
        if (looks_like_file(cand)) {
            append_unique_str(out, std::move(cand));
        }
        pos = close + 1;
    }

    // 1b. Scan plain-text path tokens containing a path separator (e.g. src/auth.py in summaries/pins)
    {
        size_t i = 0;
        while (i < line.size()) {
            while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
            size_t s = i;
            while (i < line.size() && !std::isspace(static_cast<unsigned char>(line[i]))) ++i;
            if (i > s) {
                std::string_view tok = line.substr(s, i - s);
                if ((tok.contains('/') || tok.contains('\\')) && !tok.contains("://")) {
                    std::string cand = clean_candidate(tok);
                    if (cand.contains('/') && looks_like_file(cand)) {
                        append_unique_str(out, std::move(cand));
                    }
                }
            }
        }
    }

    // 2. If inside `- **Files Changed:**` bullet block, also scan first token of bullet
    if (in_files_block) {
        std::string_view sv = trim_sv(line);
        if (sv.starts_with("- ") || sv.starts_with("* ")) {
            sv = trim_sv(sv.substr(2));
            size_t sp = sv.find_first_of(" \t");
            std::string_view first = (sp == std::string_view::npos) ? sv : sv.substr(0, sp);
            std::string cand = clean_candidate(first);
            if (looks_like_file(cand)) {
                append_unique_str(out, std::move(cand));
            }
            // Also check for second path after '&' (e.g. `foo.toml & bar.md`)
            size_t amp = sv.find(" & ");
            if (amp != std::string_view::npos) {
                std::string_view rest = trim_sv(sv.substr(amp + 3));
                size_t sp2 = rest.find_first_of(" \t");
                std::string cand2 =
                    clean_candidate((sp2 == std::string_view::npos) ? rest : rest.substr(0, sp2));
                if (looks_like_file(cand2)) {
                    append_unique_str(out, std::move(cand2));
                }
            }
        }
    }
}

// ------------------------- Query Parsing -------------------------

ParsedQuery parse_query(std::string_view raw) {
    ParsedQuery pq;
    std::vector<QueryTerm> current_branch;
    size_t i = 0;
    const size_t n = raw.size();

    while (i < n) {
        while (i < n && std::isspace(static_cast<unsigned char>(raw[i]))) ++i;
        if (i >= n) break;

        if (raw[i] == '|') {
            if (!current_branch.empty()) {
                pq.or_branches.push_back(std::move(current_branch));
                current_branch.clear();
            }
            ++i;
            continue;
        }

        bool negated = false;
        if (raw[i] == '-' && i + 1 < n && !std::isspace(static_cast<unsigned char>(raw[i + 1]))) {
            negated = true;
            ++i;
        }

        bool is_phrase = false;
        std::string token;
        if (raw[i] == '"') {
            is_phrase = true;
            ++i;
            while (i < n && raw[i] != '"') {
                if (raw[i] == '\\' && i + 1 < n && (raw[i + 1] == '"' || raw[i + 1] == '\\')) {
                    ++i;
                }
                token.push_back(raw[i++]);
            }
            if (i < n && raw[i] == '"') ++i;
        } else {
            while (i < n && !std::isspace(static_cast<unsigned char>(raw[i])) && raw[i] != '|') {
                token.push_back(raw[i++]);
            }
        }

        if (token.empty()) continue;
        if (!negated && !is_phrase && token == "OR") {
            if (!current_branch.empty()) {
                pq.or_branches.push_back(std::move(current_branch));
                current_branch.clear();
            }
            continue;
        }
        if (!negated && !is_phrase && token == "AND") continue;

        QueryTerm qt{ascii_lower(token), is_phrase};
        if (negated) {
            pq.excludes.push_back(std::move(qt));
        } else {
            bool exists = false;
            for (const auto& ex : pq.all_positive) {
                if (ex.text == qt.text && ex.is_phrase == qt.is_phrase) {
                    exists = true;
                    break;
                }
            }
            if (!exists) pq.all_positive.push_back(qt);
            current_branch.push_back(std::move(qt));
        }
    }

    if (!current_branch.empty()) {
        pq.or_branches.push_back(std::move(current_branch));
    }
    pq.empty = pq.or_branches.empty() && pq.excludes.empty();
    return pq;
}

// ------------------------- Markdown Parsing -------------------------

struct FileMeta {
    std::string date;
    std::string project;
    std::vector<std::string> aliases;
    std::vector<std::string> tags;
    DocTier tier = DocTier::Turn;
    Importance importance = Importance::Normal;
};

std::string infer_project_from_relpath(std::string_view rel_path) {
    if (rel_path.starts_with("projects/")) {
        std::string_view rest = rel_path.substr(9);
        size_t slash = rest.find('/');
        if (slash != std::string_view::npos && slash > 0) {
            return ascii_lower(rest.substr(0, slash));
        }
    } else if (rel_path.starts_with("global/")) {
        return "global";
    }
    return {};
}

DocTier infer_tier_from_filename(std::string_view filename) {
    std::string low = ascii_lower(filename);
    if (low == "memory.md") return DocTier::Brief;
    if (low.starts_with("_digest_")) return DocTier::Digest;
    return DocTier::Turn;
}

bool extract_labeled_field(std::string_view line, std::string_view label_lower,
                           std::string& value_out) {
    std::string_view sv = trim_sv(line);
    if (sv.starts_with("- ") || sv.starts_with("* ")) {
        sv = trim_sv(sv.substr(2));
    }
    if (sv.starts_with("**")) {
        sv.remove_prefix(2);
    }
    std::string lower_prefix =
        ascii_lower(sv.substr(0, std::min(sv.size(), label_lower.size() + 4)));
    if (!lower_prefix.starts_with(label_lower)) {
        return false;
    }
    sv.remove_prefix(label_lower.size());
    if (sv.starts_with(":**")) {
        sv.remove_prefix(3);
    } else if (sv.starts_with("**:")) {
        sv.remove_prefix(3);
    } else if (sv.starts_with(":")) {
        sv.remove_prefix(1);
    } else {
        return false;
    }
    value_out = trim(sv);
    return true;
}

void extract_heading_hints(std::string_view heading, DocMeta& meta) {
    std::string_view sv = trim_sv(heading);
    if (sv.starts_with("[")) {
        size_t close = sv.find(']');
        if (close != std::string_view::npos && close > 1) {
            if (meta.timestamp.empty()) {
                meta.timestamp = std::string(sv.substr(1, close - 1));
            }
            sv = trim_sv(sv.substr(close + 1));
        }
    }
    if (sv.starts_with("(")) {
        size_t close = sv.find(')');
        if (close != std::string_view::npos && close > 1) {
            if (meta.agent.empty()) {
                meta.agent = ascii_lower(sv.substr(1, close - 1));
            }
        }
    }
}

bool parse_markdown_file(const fs::path& file_path, const std::string& rel_path, uint32_t file_idx,
                         std::vector<ParsedSection>& sections_out) {
    std::ifstream file(file_path, std::ios::binary);
    if (!file.is_open()) return false;

    std::vector<std::string> raw_lines;
    std::string line;
    bool first_line = true;
    while (std::getline(file, line)) {
        if (first_line) {
            strip_utf8_bom(line);
            first_line = false;
        }
        strip_cr(line);
        raw_lines.push_back(std::move(line));
    }
    if (file.bad()) return false;
    if (raw_lines.empty()) return true;

    const std::string fname = file_path.filename().string();
    FileMeta fmeta;
    fmeta.project = infer_project_from_relpath(rel_path);
    fmeta.date = extract_date_prefix(fname);
    fmeta.tier = infer_tier_from_filename(fname);
    if (fmeta.tier == DocTier::Brief) {
        fmeta.importance = Importance::Critical;
    }

    size_t body_start = 0;
    if (trim_sv(raw_lines[0]) == "---") {
        size_t fm_end = 0;
        for (size_t i = 1; i < raw_lines.size() && i <= 40; ++i) {
            std::string_view t = trim_sv(raw_lines[i]);
            if (t == "---" || t == "...") {
                fm_end = i;
                break;
            }
        }
        if (fm_end > 0) {
            for (size_t i = 1; i < fm_end; ++i) {
                std::string_view t = trim_sv(raw_lines[i]);
                size_t colon = t.find(':');
                if (colon == std::string_view::npos) continue;
                std::string key = ascii_lower(trim_sv(t.substr(0, colon)));
                std::string val = trim(t.substr(colon + 1));
                if (val.size() >= 2 &&
                    ((val.front() == '"' && val.back() == '"') ||
                     (val.front() == '\'' && val.back() == '\''))) {
                    val = val.substr(1, val.size() - 2);
                }
                if (key == "date" && is_valid_date(val)) {
                    fmeta.date = val;
                } else if (key == "updated" && fmeta.date.empty() && val.size() >= 10 &&
                           is_valid_date(val.substr(0, 10))) {
                    fmeta.date = val.substr(0, 10);
                } else if (key == "project" && !val.empty()) {
                    std::string low_p = ascii_lower(val);
                    if (fmeta.project.empty()) {
                        fmeta.project = low_p;
                    } else if (low_p != fmeta.project) {
                        append_unique_str(fmeta.aliases, low_p);
                    }
                } else if (key == "aliases" && !val.empty()) {
                    parse_tag_list(val, fmeta.aliases);
                } else if (key == "tags" && !val.empty()) {
                    parse_tag_list(val, fmeta.tags);
                } else if (key == "tier") {
                    std::string lv = ascii_lower(val);
                    if (lv == "brief") fmeta.tier = DocTier::Brief;
                    else if (lv == "digest") fmeta.tier = DocTier::Digest;
                    else if (lv == "turn") fmeta.tier = DocTier::Turn;
                } else if (key == "importance") {
                    std::string lv = ascii_lower(val);
                    if (lv == "critical") fmeta.importance = Importance::Critical;
                    else if (lv == "ephemeral") fmeta.importance = Importance::Ephemeral;
                }
            }
            body_start = fm_end + 1;
        }
    }

    std::string h1_title;
    FenceTracker fence;
    bool saw_h2 = false;
    bool in_files_block = false;
    ParsedSection current;
    bool has_current = false;

    auto flush_section = [&]() {
        if (!has_current) return;
        while (!current.lines.empty() && trim_sv(current.lines.back()).empty()) {
            current.lines.pop_back();
            if (current.meta.end_line > current.meta.start_line) --current.meta.end_line;
        }
        if (!current.lines.empty()) {
            for (const auto& t : fmeta.tags) {
                append_unique_str(current.meta.tags, t);
            }
            if (current.meta.tier == DocTier::Brief) {
                for (const auto& al : fmeta.aliases) {
                    if (al != current.meta.project) {
                        append_unique_str(current.meta.project_aliases, al);
                    }
                }
            }
            if (current.meta.heading.empty()) {
                current.meta.heading = !h1_title.empty() ? h1_title : fname;
            }
            extract_heading_hints(current.meta.heading, current.meta);
            if (current.meta.id.empty()) {
                current.meta.id =
                    rel_path + "#L" + std::to_string(current.meta.start_line);
            }
            sections_out.push_back(std::move(current));
        }
        current = ParsedSection{};
        has_current = false;
        in_files_block = false;
    };

    auto start_section = [&](uint32_t line_no, std::string heading_text) {
        current = ParsedSection{};
        current.meta.file_idx = file_idx;
        current.meta.rel_path = rel_path;
        current.meta.project = fmeta.project;
        current.meta.date = fmeta.date;
        current.meta.h1_title = h1_title;
        current.meta.heading = std::move(heading_text);
        current.meta.start_line = line_no;
        current.meta.end_line = line_no;
        current.meta.tier = fmeta.tier;
        current.meta.importance = fmeta.importance;
        has_current = true;
        in_files_block = false;
    };

    for (size_t idx = body_start; idx < raw_lines.size(); ++idx) {
        const std::string& l = raw_lines[idx];
        const uint32_t line_no = static_cast<uint32_t>(idx) + 1;
        std::string_view t = trim_sv(l);

        const bool was_in_fence = fence.active;
        fence.update(l);
        const bool in_fence = was_in_fence || fence.active;

        if (!in_fence) {
            if (l.starts_with("# ") && h1_title.empty()) {
                h1_title = trim(std::string_view(l).substr(2));
            }
            if (l.starts_with("## ")) {
                if (!saw_h2 && has_current) {
                    bool preamble_has_body = false;
                    for (const auto& pl : current.lines) {
                        std::string_view psv = trim_sv(pl);
                        if (!psv.empty() && !psv.starts_with("# ")) {
                            preamble_has_body = true;
                            break;
                        }
                    }
                    if (preamble_has_body) {
                        flush_section();
                    } else {
                        current = ParsedSection{};
                        has_current = false;
                    }
                } else {
                    flush_section();
                }
                saw_h2 = true;
                start_section(line_no, trim(std::string_view(l).substr(3)));
            }
        }

        if (!has_current) {
            if (t.empty()) continue;
            start_section(line_no, h1_title);
        }

        if (!in_fence) {
            std::string val;
            if (extract_labeled_field(l, "files changed", val) ||
                extract_labeled_field(l, "files touched", val)) {
                in_files_block = true;
                if (!val.empty()) {
                    extract_files_from_line(val, true, current.meta.files_mentioned);
                }
            } else if (l.starts_with("- **") || l.starts_with("**")) {
                in_files_block = false;
            }

            if (extract_labeled_field(l, "id", val)) {
                if (current.meta.id.empty() && !val.empty()) {
                    current.meta.id = trim(val);
                    if (current.meta.id.size() >= 2 && current.meta.id.front() == '`' &&
                        current.meta.id.back() == '`') {
                        current.meta.id = current.meta.id.substr(1, current.meta.id.size() - 2);
                    }
                }
            } else if (extract_labeled_field(l, "tags", val)) {
                parse_tag_list(val, current.meta.tags);
            } else if (extract_labeled_field(l, "agent", val)) {
                current.meta.agent = ascii_lower(val);
            } else if (extract_labeled_field(l, "timestamp", val)) {
                current.meta.timestamp = val;
                if (current.meta.date.empty() && val.size() >= 10 &&
                    is_valid_date(val.substr(0, 10))) {
                    current.meta.date = val.substr(0, 10);
                }
            } else if (extract_labeled_field(l, "date", val)) {
                if (current.meta.date.empty() && val.size() >= 10 &&
                    is_valid_date(val.substr(0, 10))) {
                    current.meta.date = val.substr(0, 10);
                }
            } else if (extract_labeled_field(l, "project", val)) {
                if (current.meta.project.empty()) {
                    current.meta.project = ascii_lower(val);
                }
            } else if (extract_labeled_field(l, "summary", val)) {
                if (current.meta.summary.empty()) {
                    current.meta.summary = val;
                }
            } else if (extract_labeled_field(l, "importance", val)) {
                std::string lv = ascii_lower(val);
                if (lv == "critical") current.meta.importance = Importance::Critical;
                else if (lv == "ephemeral") current.meta.importance = Importance::Ephemeral;
                else if (lv == "normal") current.meta.importance = Importance::Normal;
            } else if (extract_labeled_field(l, "status", val)) {
                std::string lv = ascii_lower(val);
                if (lv.starts_with("superseded")) {
                    current.meta.is_superseded = true;
                    current.meta.inline_superseded = true;
                }
            } else if (extract_labeled_field(l, "supersedes", val)) {
                parse_id_list(val, current.meta.supersedes);
            } else if (extract_labeled_field(l, "source ids", val)) {
                parse_id_list(val, current.meta.source_ids);
            }

            extract_files_from_line(l, in_files_block, current.meta.files_mentioned);
        }

        current.lines.push_back(l);
        current.meta.end_line = line_no;
    }

    flush_section();
    return true;
}

// Parse lightweight append-only `_supersessions.jsonl` using a proper string-aware JSON scanner
// so keys mentioned inside string values (e.g. "reason") cannot confuse key extraction.
void load_supersessions_file(const fs::path& root_dir,
                             std::unordered_map<std::string, std::string>& out,
                             int64_t& mtime_ns_out, uint64_t& size_out) {
    out.clear();
    mtime_ns_out = 0;
    size_out = 0;
    fs::path sup_path = root_dir / "_supersessions.jsonl";
    if (!stat_fingerprint(sup_path, mtime_ns_out, size_out)) {
        return;
    }
    std::ifstream in(sup_path);
    if (!in.is_open()) return;

    auto read_json_string = [](std::string_view s, size_t& pos, std::string& val_out) -> bool {
        if (pos >= s.size() || s[pos] != '"') return false;
        ++pos;
        val_out.clear();
        while (pos < s.size()) {
            char c = s[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= s.size()) return false;
                char esc = s[pos++];
                switch (esc) {
                    case '"': val_out.push_back('"'); break;
                    case '\\': val_out.push_back('\\'); break;
                    case '/': val_out.push_back('/'); break;
                    case 'b': val_out.push_back('\b'); break;
                    case 'f': val_out.push_back('\f'); break;
                    case 'n': val_out.push_back('\n'); break;
                    case 'r': val_out.push_back('\r'); break;
                    case 't': val_out.push_back('\t'); break;
                    default: val_out.push_back(esc); break;
                }
            } else {
                val_out.push_back(c);
            }
        }
        return false;
    };

    auto skip_ws = [](std::string_view s, size_t& pos) {
        while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) ++pos;
    };

    auto skip_json_value = [&](std::string_view s, size_t& pos) -> bool {
        skip_ws(s, pos);
        if (pos >= s.size()) return false;
        if (s[pos] == '"') {
            std::string dummy;
            return read_json_string(s, pos, dummy);
        }
        if (s[pos] == '{' || s[pos] == '[') {
            char open_ch = s[pos];
            char close_ch = (open_ch == '{') ? '}' : ']';
            int depth = 0;
            while (pos < s.size()) {
                if (s[pos] == '"') {
                    std::string dummy;
                    if (!read_json_string(s, pos, dummy)) return false;
                    continue;
                }
                if (s[pos] == open_ch) ++depth;
                else if (s[pos] == close_ch && --depth == 0) {
                    ++pos;
                    return true;
                }
                ++pos;
            }
            return false;
        }
        while (pos < s.size() && s[pos] != ',' && s[pos] != '}' && s[pos] != ']' &&
               !std::isspace(static_cast<unsigned char>(s[pos]))) {
            ++pos;
        }
        return true;
    };

    std::string line;
    while (std::getline(in, line)) {
        strip_cr(line);
        size_t pos = 0;
        skip_ws(line, pos);
        if (pos >= line.size() || line[pos] != '{') continue;
        ++pos;

        std::string old_id;
        std::string new_id;
        while (pos < line.size()) {
            skip_ws(line, pos);
            if (pos >= line.size() || line[pos] == '}') break;
            if (line[pos] == ',') {
                ++pos;
                continue;
            }
            std::string key;
            if (!read_json_string(line, pos, key)) break;
            skip_ws(line, pos);
            if (pos >= line.size() || line[pos] != ':') break;
            ++pos;
            skip_ws(line, pos);
            if ((key == "old_id" || key == "new_id") && pos < line.size() && line[pos] == '"') {
                std::string val;
                if (!read_json_string(line, pos, val)) break;
                if (key == "old_id") old_id = std::move(val);
                else new_id = std::move(val);
            } else {
                if (!skip_json_value(line, pos)) break;
            }
        }
        if (!old_id.empty() && !new_id.empty() && old_id != new_id) {
            out[old_id] = new_id;
        }
    }
}

void apply_supersessions(IndexData& idx) {
    // External ledger takes precedence over inline declarations; inline declarations fill gaps.
    std::unordered_map<std::string, std::string> sup_map;
    for (const auto& d : idx.docs) {
        for (const auto& old_id : d.supersedes) {
            if (!old_id.empty() && old_id != d.id) {
                sup_map[old_id] = d.id;
            }
        }
    }
    for (const auto& [old_id, new_id] : idx.external_supersessions) {
        if (!old_id.empty() && !new_id.empty() && old_id != new_id) {
            sup_map[old_id] = new_id;
        }
    }
    for (auto& d : idx.docs) {
        d.is_superseded = d.inline_superseded;
        d.superseded_by.clear();
        auto it = sup_map.find(d.id);
        if (it != sup_map.end()) {
            d.is_superseded = true;
            d.superseded_by = it->second;
        }
    }
}

// ------------------------- Binary Index Serialization -------------------------

class BinaryWriter {
   public:
    void write_bytes(const void* data, size_t n) {
        const auto* p = static_cast<const uint8_t*>(data);
        buf_.insert(buf_.end(), p, p + n);
    }
    void write_u8(uint8_t v) { buf_.push_back(v); }
    void write_u16(uint16_t v) { write_bytes(&v, sizeof(v)); }
    void write_u32(uint32_t v) { write_bytes(&v, sizeof(v)); }
    void write_u64(uint64_t v) { write_bytes(&v, sizeof(v)); }
    void write_i64(int64_t v) { write_bytes(&v, sizeof(v)); }
    void write_str(const std::string& s) {
        write_u32(static_cast<uint32_t>(s.size()));
        if (!s.empty()) write_bytes(s.data(), s.size());
    }
    void write_str_vec(const std::vector<std::string>& v) {
        write_u32(static_cast<uint32_t>(v.size()));
        for (const auto& s : v) write_str(s);
    }
    const std::vector<uint8_t>& data() const { return buf_; }

   private:
    std::vector<uint8_t> buf_;
};

class BinaryReader {
   public:
    BinaryReader(const uint8_t* data, size_t len) : data_(data), len_(len) {}
    bool read_bytes(void* out, size_t n) {
        if (pos_ + n > len_) return false;
        std::memcpy(out, data_ + pos_, n);
        pos_ += n;
        return true;
    }
    bool read_u8(uint8_t& v) { return read_bytes(&v, sizeof(v)); }
    bool read_u16(uint16_t& v) { return read_bytes(&v, sizeof(v)); }
    bool read_u32(uint32_t& v) { return read_bytes(&v, sizeof(v)); }
    bool read_u64(uint64_t& v) { return read_bytes(&v, sizeof(v)); }
    bool read_i64(int64_t& v) { return read_bytes(&v, sizeof(v)); }
    bool read_str(std::string& s, uint32_t max_len = 1u << 20) {
        uint32_t sz = 0;
        if (!read_u32(sz) || sz > max_len || pos_ + sz > len_) return false;
        s.assign(reinterpret_cast<const char*>(data_ + pos_), sz);
        pos_ += sz;
        return true;
    }
    bool read_str_vec(std::vector<std::string>& v, uint32_t max_items = 65536) {
        uint32_t cnt = 0;
        if (!read_u32(cnt) || cnt > max_items) return false;
        v.clear();
        v.reserve(cnt);
        for (uint32_t i = 0; i < cnt; ++i) {
            std::string s;
            if (!read_str(s)) return false;
            v.push_back(std::move(s));
        }
        return true;
    }
    size_t remaining() const { return len_ - pos_; }

   private:
    const uint8_t* data_;
    size_t len_;
    size_t pos_ = 0;
};

struct IndexFileHeader {
    char magic[8];
    uint32_t version;
    uint32_t tokenizer_version;
    uint32_t endian_marker;
    uint32_t reserved;
    uint64_t payload_size;
    uint64_t payload_fnv1a64;
};

fs::path resolve_default_index_dir() {
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    if (xdg && xdg[0] != '\0') {
        return fs::path(xdg) / "memsearch";
    }
    const char* home = std::getenv("HOME");
    if (home && home[0] != '\0') {
        return fs::path(home) / ".cache" / "memsearch";
    }
    return fs::path("/tmp/memsearch-cache");
}

fs::path compute_index_path(const fs::path& index_dir, const std::string& canonical_root,
                            bool include_all) {
    std::string key = canonical_root + (include_all ? "|all" : "|std");
    return index_dir / ("idx_" + hex_u64(fnv1a64(key.data(), key.size())) + ".bin");
}

class FileLockGuard {
   public:
    explicit FileLockGuard(const fs::path& lock_path, bool shared = false) {
        fd_ = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
        if (fd_ < 0) return;
        const int op = shared ? LOCK_SH : LOCK_EX;
        while (true) {
            if (::flock(fd_, op) == 0) {
                locked_ = true;
                return;
            }
            if (errno == EINTR) continue;
            ::close(fd_);
            fd_ = -1;
            return;
        }
    }
    ~FileLockGuard() { unlock(); }
    bool is_locked() const { return locked_; }
    void unlock() {
        if (fd_ >= 0) {
            if (locked_) {
                (void)::flock(fd_, LOCK_UN);
                locked_ = false;
            }
            ::close(fd_);
            fd_ = -1;
        }
    }
    FileLockGuard(const FileLockGuard&) = delete;
    FileLockGuard& operator=(const FileLockGuard&) = delete;

   private:
    int fd_ = -1;
    bool locked_ = false;
};

void cleanup_stale_tmp_files(const fs::path& idx_path) {
    std::error_code ec;
    const fs::path parent = idx_path.parent_path();
    const std::string prefix = idx_path.filename().string() + ".tmp.";
    const int64_t now_sec = current_epoch_sec();
    for (const auto& entry : fs::directory_iterator(parent, ec)) {
        if (ec) break;
        std::string name = entry.path().filename().string();
        if (!name.starts_with(prefix)) continue;
        int64_t mtime_ns = 0;
        uint64_t sz = 0;
        if (stat_fingerprint(entry.path(), mtime_ns, sz)) {
            int64_t mtime_sec = mtime_ns / 1000000000LL;
            if (now_sec - mtime_sec > 300) {
                std::error_code rm_ec;
                fs::remove(entry.path(), rm_ec);
            }
        }
    }
}

bool save_index(const fs::path& idx_path, const IndexData& idx) {
    std::error_code ec;
    fs::create_directories(idx_path.parent_path(), ec);
    if (ec) return false;

    cleanup_stale_tmp_files(idx_path);

    BinaryWriter pw;
    pw.write_str(idx.root_canonical);
    pw.write_i64(idx.last_full_sync);
    pw.write_i64(idx.sup_mtime_ns);
    pw.write_u64(idx.sup_size);

    // Files table
    pw.write_u32(static_cast<uint32_t>(idx.files.size()));
    for (const auto& f : idx.files) {
        pw.write_str(f.rel_path);
        pw.write_i64(f.mtime_ns);
        pw.write_u64(f.size);
        pw.write_u64(f.content_hash);
    }

    // Docs table
    pw.write_u32(static_cast<uint32_t>(idx.docs.size()));
    for (const auto& d : idx.docs) {
        pw.write_str(d.id);
        pw.write_str(d.rel_path);
        pw.write_str(d.project);
        pw.write_str(d.date);
        pw.write_str(d.timestamp);
        pw.write_str(d.agent);
        pw.write_str(d.h1_title);
        pw.write_str(d.heading);
        pw.write_str(d.summary);
        pw.write_str(d.superseded_by);
        pw.write_str_vec(d.tags);
        pw.write_str_vec(d.files_mentioned);
        pw.write_str_vec(d.supersedes);
        pw.write_str_vec(d.source_ids);
        pw.write_str_vec(d.project_aliases);
        pw.write_u32(d.file_idx);
        pw.write_u32(d.start_line);
        pw.write_u32(d.end_line);
        pw.write_u32(d.doc_len);
        pw.write_u8(static_cast<uint8_t>(d.tier));
        pw.write_u8(static_cast<uint8_t>(d.importance));
        uint8_t flags = (d.is_superseded ? 1u : 0u) | (d.inline_superseded ? 2u : 0u);
        pw.write_u8(flags);
    }

    // External supersessions table
    pw.write_u32(static_cast<uint32_t>(idx.external_supersessions.size()));
    for (const auto& [old_id, new_id] : idx.external_supersessions) {
        pw.write_str(old_id);
        pw.write_str(new_id);
    }

    // Postings table
    pw.write_u32(static_cast<uint32_t>(idx.postings.size()));
    for (const auto& [term, plist] : idx.postings) {
        pw.write_str(term);
        pw.write_u32(static_cast<uint32_t>(plist.size()));
        for (const auto& p : plist) {
            pw.write_u32(p.doc_id);
            pw.write_u16(p.body_tf);
            pw.write_u16(p.meta_tf);
            pw.write_u8(p.field_mask);
        }
    }

    const auto& payload = pw.data();
    IndexFileHeader hdr{};
    std::memcpy(hdr.magic, kIndexMagic, sizeof(kIndexMagic));
    hdr.version = kIndexVersion;
    hdr.tokenizer_version = kTokenizerVersion;
    hdr.endian_marker = kEndianMarker;
    hdr.reserved = 0;
    hdr.payload_size = static_cast<uint64_t>(payload.size());
    hdr.payload_fnv1a64 = fnv1a64(payload.data(), payload.size());

    const auto ns_nonce = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    fs::path tmp_path;
    int fd = -1;
    for (int attempt = 0; attempt < 8; ++attempt) {
        tmp_path = idx_path;
        tmp_path += ".tmp." + std::to_string(static_cast<long>(::getpid())) + "." +
                    std::to_string(ns_nonce + static_cast<uint64_t>(attempt));
        fd = ::open(tmp_path.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd >= 0) break;
        if (errno != EEXIST) return false;
    }
    if (fd < 0) return false;

    auto write_all = [&](const void* ptr, size_t n) -> bool {
        const auto* b = static_cast<const uint8_t*>(ptr);
        size_t off = 0;
        while (off < n) {
            ssize_t w = ::write(fd, b + off, n - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (w == 0) return false;
            off += static_cast<size_t>(w);
        }
        return true;
    };

    bool ok = write_all(&hdr, sizeof(hdr)) &&
              (payload.empty() || write_all(payload.data(), payload.size()));
    if (ok) ok = (::fsync(fd) == 0);
    if (::close(fd) != 0) ok = false;
    if (!ok) {
        std::error_code rm_ec;
        fs::remove(tmp_path, rm_ec);
        return false;
    }

    if (::rename(tmp_path.c_str(), idx_path.c_str()) != 0) {
        std::error_code rm_ec;
        fs::remove(tmp_path, rm_ec);
        return false;
    }

    int dir_fd = ::open(idx_path.parent_path().c_str(), O_RDONLY | O_DIRECTORY);
    if (dir_fd >= 0) {
        (void)::fsync(dir_fd);
        ::close(dir_fd);
    }
    return true;
}

bool load_index(const fs::path& idx_path, const std::string& expected_root, IndexData& out) {
    std::ifstream in(idx_path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return false;
    const std::streamsize fsize = in.tellg();
    if (fsize < static_cast<std::streamsize>(sizeof(IndexFileHeader))) return false;
    in.seekg(0, std::ios::beg);

    std::vector<uint8_t> raw(static_cast<size_t>(fsize));
    if (!in.read(reinterpret_cast<char*>(raw.data()), fsize)) return false;

    IndexFileHeader hdr{};
    std::memcpy(&hdr, raw.data(), sizeof(hdr));
    if (std::memcmp(hdr.magic, kIndexMagic, sizeof(kIndexMagic)) != 0 ||
        hdr.version != kIndexVersion || hdr.tokenizer_version != kTokenizerVersion ||
        hdr.endian_marker != kEndianMarker) {
        return false;
    }
    if (sizeof(hdr) + hdr.payload_size != raw.size()) return false;
    const uint8_t* payload_ptr = raw.data() + sizeof(hdr);
    if (fnv1a64(payload_ptr, static_cast<size_t>(hdr.payload_size)) != hdr.payload_fnv1a64) {
        return false;
    }

    BinaryReader r(payload_ptr, static_cast<size_t>(hdr.payload_size));
    IndexData tmp;
    if (!r.read_str(tmp.root_canonical) || tmp.root_canonical != expected_root) return false;
    if (!r.read_i64(tmp.last_full_sync) || !r.read_i64(tmp.sup_mtime_ns) ||
        !r.read_u64(tmp.sup_size)) {
        return false;
    }

    uint32_t file_cnt = 0;
    if (!r.read_u32(file_cnt) || file_cnt > 500000) return false;
    tmp.files.resize(file_cnt);
    for (uint32_t i = 0; i < file_cnt; ++i) {
        if (!r.read_str(tmp.files[i].rel_path) || !r.read_i64(tmp.files[i].mtime_ns) ||
            !r.read_u64(tmp.files[i].size) || !r.read_u64(tmp.files[i].content_hash)) {
            return false;
        }
    }

    uint32_t doc_cnt = 0;
    if (!r.read_u32(doc_cnt) || doc_cnt > 2000000) return false;
    tmp.docs.resize(doc_cnt);
    uint64_t total_len = 0;
    for (uint32_t i = 0; i < doc_cnt; ++i) {
        auto& d = tmp.docs[i];
        uint8_t tier_u = 0, imp_u = 0, flags_u = 0;
        if (!r.read_str(d.id) || !r.read_str(d.rel_path) || !r.read_str(d.project) ||
            !r.read_str(d.date) || !r.read_str(d.timestamp) || !r.read_str(d.agent) ||
            !r.read_str(d.h1_title) || !r.read_str(d.heading) || !r.read_str(d.summary) ||
            !r.read_str(d.superseded_by) || !r.read_str_vec(d.tags) ||
            !r.read_str_vec(d.files_mentioned) || !r.read_str_vec(d.supersedes) ||
            !r.read_str_vec(d.source_ids) || !r.read_str_vec(d.project_aliases) ||
            !r.read_u32(d.file_idx) || !r.read_u32(d.start_line) || !r.read_u32(d.end_line) ||
            !r.read_u32(d.doc_len) || !r.read_u8(tier_u) || !r.read_u8(imp_u) ||
            !r.read_u8(flags_u)) {
            return false;
        }
        if (d.file_idx >= file_cnt && file_cnt > 0) return false;
        d.tier = (tier_u <= 2) ? static_cast<DocTier>(tier_u) : DocTier::Turn;
        d.importance = (imp_u <= 2) ? static_cast<Importance>(imp_u) : Importance::Normal;
        d.is_superseded = ((flags_u & 1u) != 0);
        d.inline_superseded = ((flags_u & 2u) != 0);
        total_len += d.doc_len;
    }
    tmp.avg_doc_len =
        (doc_cnt > 0 && total_len > 0) ? (static_cast<double>(total_len) / doc_cnt) : 1.0;

    uint32_t sup_cnt = 0;
    if (!r.read_u32(sup_cnt) || sup_cnt > 500000) return false;
    tmp.external_supersessions.reserve(sup_cnt);
    for (uint32_t i = 0; i < sup_cnt; ++i) {
        std::string oid, nid;
        if (!r.read_str(oid) || !r.read_str(nid)) return false;
        tmp.external_supersessions[std::move(oid)] = std::move(nid);
    }

    uint32_t term_cnt = 0;
    if (!r.read_u32(term_cnt) || term_cnt > 5000000) return false;
    tmp.postings.reserve(term_cnt);
    for (uint32_t i = 0; i < term_cnt; ++i) {
        std::string term;
        uint32_t pcnt = 0;
        if (!r.read_str(term) || !r.read_u32(pcnt) || pcnt > doc_cnt + 1) return false;
        std::vector<Posting> plist(pcnt);
        for (uint32_t j = 0; j < pcnt; ++j) {
            if (!r.read_u32(plist[j].doc_id) || !r.read_u16(plist[j].body_tf) ||
                !r.read_u16(plist[j].meta_tf) || !r.read_u8(plist[j].field_mask)) {
                return false;
            }
            if (plist[j].doc_id >= doc_cnt) return false;
        }
        tmp.postings.emplace(std::move(term), std::move(plist));
    }

    if (r.remaining() != 0) return false;
    out = std::move(tmp);
    return true;
}

// ------------------------- Indexing & Incremental Sync -------------------------

bool should_skip_filename(std::string_view name, bool include_all) {
    if (include_all) return false;
    std::string lower = ascii_lower(name);
    if (lower.starts_with("_digest_")) return false;  // Compaction digests ARE indexed!
    if (!name.empty() && name.front() == '_') return true;
    if (lower == "readme.md" || lower == "memory_rule.md") return true;
    return false;
}

bool is_pure_meta_header_line(std::string_view line) {
    std::string dummy;
    return extract_labeled_field(line, "id", dummy) ||
           extract_labeled_field(line, "timestamp", dummy) ||
           extract_labeled_field(line, "date", dummy) ||
           extract_labeled_field(line, "agent", dummy) ||
           extract_labeled_field(line, "importance", dummy) ||
           extract_labeled_field(line, "tags", dummy) ||
           extract_labeled_field(line, "status", dummy) ||
           extract_labeled_field(line, "supersedes", dummy) ||
           extract_labeled_field(line, "source ids", dummy) ||
           extract_labeled_field(line, "summary", dummy);
}

void index_parsed_section(const ParsedSection& ps, uint32_t doc_id, IndexData& idx) {
    std::unordered_map<std::string, Posting> local;
    uint32_t dlen = 0;
    dlen += tokenize_into_counts(ps.meta.heading, kFieldHeading, true, local);
    for (const auto& t : ps.meta.tags) {
        dlen += tokenize_into_counts(t, kFieldTag, true, local);
    }
    for (const auto& fp : ps.meta.files_mentioned) {
        dlen += tokenize_into_counts(fp, kFieldFile, true, local);
    }
    if (!ps.meta.summary.empty()) {
        dlen += tokenize_into_counts(ps.meta.summary, kFieldSummary, true, local);
    }
    for (size_t i = 0; i < ps.lines.size(); ++i) {
        const auto& l = ps.lines[i];
        // Skip the H2 heading line and pure labeled metadata lines already indexed in weighted fields
        if (i == 0 && l.starts_with("## ")) continue;
        if (is_pure_meta_header_line(l)) continue;
        dlen += tokenize_into_counts(l, kFieldBody, false, local);
    }

    DocMeta m = ps.meta;
    m.doc_len = std::max<uint32_t>(1, dlen);
    idx.docs.push_back(std::move(m));

    for (auto& [term, p] : local) {
        p.doc_id = doc_id;
        idx.postings[term].push_back(p);
    }
}

void recompute_avg_doc_len(IndexData& idx) {
    uint64_t total = 0;
    for (const auto& d : idx.docs) total += d.doc_len;
    idx.avg_doc_len =
        (!idx.docs.empty() && total > 0) ? (static_cast<double>(total) / idx.docs.size()) : 1.0;
}

bool file_matches_prev_fingerprint(const fs::path& full_path, const FileEntry& cur,
                                   const FileEntry& prev, int64_t last_full_sync) {
    if (prev.mtime_ns != cur.mtime_ns || prev.size != cur.size) return false;
    // Guard against coarse-mtime filesystems (e.g. WSL 9P ~1s granularity): if mtime is within
    // 2 seconds of last_full_sync, verify content_hash too so same-second same-size edits re-index.
    const int64_t mtime_sec = cur.mtime_ns / 1000000000LL;
    if (prev.content_hash != 0 && last_full_sync > 0 &&
        std::llabs(mtime_sec - last_full_sync) <= 2) {
        uint64_t cur_hash = 0;
        if (!hash_file_bytes(full_path, cur_hash) || cur_hash != prev.content_hash) {
            return false;
        }
    }
    return true;
}

// Discover indexable .md files contained strictly inside root_canon.
void discover_markdown_files(const fs::path& root_dir, const fs::path& root_canon, bool include_all,
                             std::vector<FileEntry>& discovered, int& walk_errors_out) {
    discovered.clear();
    walk_errors_out = 0;
    std::error_code ec;
    fs::recursive_directory_iterator it(root_dir, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        ++walk_errors_out;
        return;
    }
    fs::recursive_directory_iterator end_it;
    while (it != end_it) {
        const fs::path p = it->path();
        std::error_code type_ec;
        bool is_sym = it->is_symlink(type_ec);
        if (type_ec) {
            ++walk_errors_out;
        } else {
            fs::path resolved;
            if (is_sym && !is_within_root(root_canon, p, resolved)) {
                // Never follow symlinks escaping the memory root
                if (it->is_directory(type_ec)) it.disable_recursion_pending();
            } else {
                bool is_dir = it->is_directory(type_ec);
                if (type_ec) {
                    ++walk_errors_out;
                } else if (is_dir) {
                    std::string dname = p.filename().string();
                    if (!dname.empty() && dname.front() == '.') {
                        it.disable_recursion_pending();
                    }
                } else if (it->is_regular_file(type_ec) && !type_ec) {
                    std::error_code rel_ec;
                    fs::path rel = fs::relative(p, root_dir, rel_ec);
                    const std::string fname = p.filename().string();
                    if (!rel_ec && ascii_lower(p.extension().string()) == ".md" &&
                        !should_skip_filename(fname, include_all)) {
                        if (!is_within_root(root_canon, p, resolved)) {
                            // Contained check failed; skip
                        } else {
                            int64_t mtime_ns = 0;
                            uint64_t fsize = 0;
                            if (stat_fingerprint(p, mtime_ns, fsize)) {
                                discovered.push_back(
                                    FileEntry{rel.generic_string(), mtime_ns, fsize, 0});
                            } else {
                                ++walk_errors_out;
                            }
                        }
                    }
                }
            }
        }
        it.increment(ec);
        if (ec) {
            ++walk_errors_out;
            ec.clear();
        }
    }
    std::sort(discovered.begin(), discovered.end(),
              [](const FileEntry& a, const FileEntry& b) { return a.rel_path < b.rel_path; });
}

// Fast shared-lock staleness probe: returns true if any file or _supersessions.jsonl changed.
bool is_index_stale(const fs::path& root_dir, const fs::path& root_canon, bool include_all,
                    const IndexData& prev) {
    int64_t sup_mtime = 0;
    uint64_t sup_size = 0;
    (void)stat_fingerprint(root_dir / "_supersessions.jsonl", sup_mtime, sup_size);
    if (sup_mtime != prev.sup_mtime_ns || sup_size != prev.sup_size) return true;

    std::vector<FileEntry> discovered;
    int walk_errors = 0;
    discover_markdown_files(root_dir, root_canon, include_all, discovered, walk_errors);
    if (walk_errors > 0 || discovered.size() != prev.files.size()) return true;

    std::unordered_map<std::string, uint32_t> prev_map;
    prev_map.reserve(prev.files.size());
    for (uint32_t i = 0; i < prev.files.size(); ++i) {
        prev_map[prev.files[i].rel_path] = i;
    }
    for (const auto& fe : discovered) {
        auto it = prev_map.find(fe.rel_path);
        if (it == prev_map.end()) return true;
        if (!file_matches_prev_fingerprint(root_dir / fe.rel_path, fe, prev.files[it->second],
                                           prev.last_full_sync)) {
            return true;
        }
    }
    return false;
}

// Rebuild index cleanly by reusing unchanged docs/postings from `prev` (if any) and re-parsing changed files.
// Never poisons out.files with a failed read; preserves prior snapshot on transient errors.
void sync_index(const fs::path& root_dir, const fs::path& root_canon,
                const std::string& canonical_root, bool include_all, const IndexData* prev,
                IndexData& out, int& scanned_files_out, int& skipped_errors_out, bool& dirty_out) {
    out = IndexData{};
    out.root_canonical = canonical_root;
    out.last_full_sync = current_epoch_sec();
    scanned_files_out = 0;
    skipped_errors_out = 0;
    dirty_out = (prev == nullptr);

    std::vector<FileEntry> discovered;
    int walk_errors = 0;
    discover_markdown_files(root_dir, root_canon, include_all, discovered, walk_errors);
    skipped_errors_out += walk_errors;

    // Load _supersessions.jsonl
    load_supersessions_file(root_dir, out.external_supersessions, out.sup_mtime_ns, out.sup_size);
    if (prev && (prev->sup_mtime_ns != out.sup_mtime_ns || prev->sup_size != out.sup_size)) {
        dirty_out = true;
    }

    // Build lookup of previous files
    std::unordered_map<std::string, uint32_t> prev_file_map;
    std::vector<std::vector<uint32_t>> prev_docs_by_file;
    std::vector<int32_t> prev_doc_to_new_doc;
    if (prev) {
        prev_file_map.reserve(prev->files.size());
        prev_docs_by_file.resize(prev->files.size());
        prev_doc_to_new_doc.assign(prev->docs.size(), -1);
        for (uint32_t i = 0; i < prev->files.size(); ++i) {
            prev_file_map[prev->files[i].rel_path] = i;
        }
        for (uint32_t di = 0; di < prev->docs.size(); ++di) {
            if (prev->docs[di].file_idx < prev_docs_by_file.size()) {
                prev_docs_by_file[prev->docs[di].file_idx].push_back(di);
            }
        }
        if (discovered.size() != prev->files.size()) dirty_out = true;
    }

    auto reuse_prev_file = [&](uint32_t prev_fi) {
        uint32_t new_fi = static_cast<uint32_t>(out.files.size());
        out.files.push_back(prev->files[prev_fi]);
        for (uint32_t old_di : prev_docs_by_file[prev_fi]) {
            uint32_t new_di = static_cast<uint32_t>(out.docs.size());
            DocMeta dm = prev->docs[old_di];
            dm.file_idx = new_fi;
            dm.is_superseded = dm.inline_superseded;
            dm.superseded_by.clear();
            out.docs.push_back(std::move(dm));
            prev_doc_to_new_doc[old_di] = static_cast<int32_t>(new_di);
        }
    };

    std::unordered_set<std::string> seen_rel;
    seen_rel.reserve(discovered.size());

    for (const auto& fe : discovered) {
        seen_rel.insert(fe.rel_path);
        fs::path full = root_dir / fe.rel_path;
        bool reused = false;
        uint32_t prev_fi_match = 0;
        bool had_prev_file = false;
        if (prev) {
            auto fit = prev_file_map.find(fe.rel_path);
            if (fit != prev_file_map.end()) {
                had_prev_file = true;
                prev_fi_match = fit->second;
                if (file_matches_prev_fingerprint(full, fe, prev->files[prev_fi_match],
                                                  prev->last_full_sync)) {
                    reuse_prev_file(prev_fi_match);
                    reused = true;
                }
            }
        }
        if (!reused) {
            dirty_out = true;
            std::vector<ParsedSection> secs;
            uint64_t chash = 0;
            uint32_t candidate_fi = static_cast<uint32_t>(out.files.size());
            if (!parse_markdown_file(full, fe.rel_path, candidate_fi, secs) ||
                !hash_file_bytes(full, chash)) {
                ++skipped_errors_out;
                // Do NOT record a poisoned fingerprint; preserve prior valid snapshot if available
                if (prev && had_prev_file) {
                    reuse_prev_file(prev_fi_match);
                }
            } else {
                FileEntry stored = fe;
                stored.content_hash = chash;
                out.files.push_back(std::move(stored));
                ++scanned_files_out;
                for (const auto& ps : secs) {
                    uint32_t new_di = static_cast<uint32_t>(out.docs.size());
                    index_parsed_section(ps, new_di, out);
                }
            }
        }
    }

    // If traversal had errors, preserve previously indexed files that still exist on disk
    if (prev && walk_errors > 0) {
        for (uint32_t pfi = 0; pfi < prev->files.size(); ++pfi) {
            if (seen_rel.contains(prev->files[pfi].rel_path)) continue;
            std::error_code ex_ec;
            if (fs::exists(root_dir / prev->files[pfi].rel_path, ex_ec) && !ex_ec) {
                reuse_prev_file(pfi);
            }
        }
    }

    // Carry over postings for unchanged/preserved docs from prev
    if (prev) {
        for (const auto& [term, plist] : prev->postings) {
            for (const auto& p : plist) {
                if (p.doc_id < prev_doc_to_new_doc.size()) {
                    int32_t mapped = prev_doc_to_new_doc[p.doc_id];
                    if (mapped >= 0) {
                        Posting np = p;
                        np.doc_id = static_cast<uint32_t>(mapped);
                        out.postings[term].push_back(np);
                    }
                }
            }
        }
    }

    if (scanned_files_out == 0) {
        scanned_files_out = static_cast<int>(out.files.size());
    }
    apply_supersessions(out);
    recompute_avg_doc_len(out);
}

// Incrementally update a single relative file path inside an existing IndexData.
// Enforces root containment and exact case-preserving relative path identity.
bool update_single_file_in_index(const fs::path& root_dir, const fs::path& root_canon,
                                 const std::string& rel_path_raw, bool include_all,
                                 IndexData& idx) {
    std::string norm_input = rel_path_raw;
    for (char& ch : norm_input) {
        if (ch == '\\') ch = '/';
    }
    fs::path candidate = root_dir / fs::path(norm_input);
    fs::path resolved;
    if (!is_within_root(root_canon, candidate, resolved)) {
        return false;
    }

    std::error_code ec;
    fs::path actual_rel = fs::relative(resolved, root_canon, ec);
    if (ec) return false;
    std::string clean_rel = actual_rel.generic_string();
    if (clean_rel.empty() || clean_rel == "." || clean_rel.starts_with("..")) {
        return false;
    }

    // Also refresh _supersessions.jsonl whenever updating
    load_supersessions_file(root_dir, idx.external_supersessions, idx.sup_mtime_ns, idx.sup_size);

    // Check if the updated file is _supersessions.jsonl itself
    if (clean_rel == "_supersessions.jsonl") {
        apply_supersessions(idx);
        return true;
    }

    // Rebuild index cleanly keeping all other files untouched, replacing only `clean_rel`.
    IndexData next;
    next.root_canonical = idx.root_canonical;
    next.last_full_sync = idx.last_full_sync;
    next.sup_mtime_ns = idx.sup_mtime_ns;
    next.sup_size = idx.sup_size;
    next.external_supersessions = idx.external_supersessions;

    std::vector<int32_t> old_to_new(idx.docs.size(), -1);
    std::vector<std::vector<uint32_t>> old_docs_by_file(idx.files.size());
    for (uint32_t di = 0; di < idx.docs.size(); ++di) {
        if (idx.docs[di].file_idx < old_docs_by_file.size()) {
            old_docs_by_file[idx.docs[di].file_idx].push_back(di);
        }
    }

    for (uint32_t fi = 0; fi < idx.files.size(); ++fi) {
        if (idx.files[fi].rel_path == clean_rel) {
            continue;  // Will re-add below if it still exists
        }
        uint32_t new_fi = static_cast<uint32_t>(next.files.size());
        next.files.push_back(idx.files[fi]);
        for (uint32_t old_di : old_docs_by_file[fi]) {
            uint32_t new_di = static_cast<uint32_t>(next.docs.size());
            DocMeta dm = idx.docs[old_di];
            dm.file_idx = new_fi;
            dm.is_superseded = dm.inline_superseded;
            dm.superseded_by.clear();
            next.docs.push_back(std::move(dm));
            old_to_new[old_di] = static_cast<int32_t>(new_di);
        }
    }

    // Copy postings for kept docs
    for (const auto& [term, plist] : idx.postings) {
        for (const auto& p : plist) {
            if (p.doc_id < old_to_new.size() && old_to_new[p.doc_id] >= 0) {
                Posting np = p;
                np.doc_id = static_cast<uint32_t>(old_to_new[p.doc_id]);
                next.postings[term].push_back(np);
            }
        }
    }

    // Parse & insert updated file if it exists and is an indexable .md file inside root
    int64_t mtime_ns = 0;
    uint64_t fsize = 0;
    if (fs::is_regular_file(resolved, ec) && !ec &&
        ascii_lower(resolved.extension().string()) == ".md" &&
        !should_skip_filename(resolved.filename().string(), include_all) &&
        stat_fingerprint(resolved, mtime_ns, fsize)) {
        uint64_t chash = 0;
        std::vector<ParsedSection> secs;
        uint32_t new_fi = static_cast<uint32_t>(next.files.size());
        if (!parse_markdown_file(resolved, clean_rel, new_fi, secs) ||
            !hash_file_bytes(resolved, chash)) {
            return false;
        }
        next.files.push_back(FileEntry{clean_rel, mtime_ns, fsize, chash});
        for (const auto& ps : secs) {
            uint32_t new_di = static_cast<uint32_t>(next.docs.size());
            index_parsed_section(ps, new_di, next);
        }
    }

    apply_supersessions(next);
    recompute_avg_doc_len(next);
    idx = std::move(next);
    return true;
}

// ------------------------- Query Execution & BM25 + Decay -------------------------

// Build alias -> canonical project slug map from all Brief docs.
std::unordered_map<std::string, std::string> build_project_alias_map(const IndexData& idx) {
    std::unordered_map<std::string, std::string> aliases;
    for (const auto& d : idx.docs) {
        if (d.tier == DocTier::Brief && !d.project.empty()) {
            for (const auto& al : d.project_aliases) {
                if (!al.empty() && al != d.project) {
                    aliases[al] = d.project;
                }
            }
        }
    }
    return aliases;
}

std::string resolve_project_slug(const std::string& raw,
                                 const std::unordered_map<std::string, std::string>& alias_map) {
    if (raw.empty()) return {};
    auto it = alias_map.find(raw);
    return (it != alias_map.end()) ? it->second : raw;
}

// Path-boundary aware file matching:
// - Basename query ("auth.py") matches exact "auth.py" or ".../auth.py" (never "oauth.py" or "auth.pyi").
// - Relative path query ("src/auth/client.ts") matches on "/" segment boundaries.
bool file_path_matches(std::string_view fp_raw, std::string_view needle_raw) {
    std::string fp = normalize_slashes_lower(fp_raw);
    std::string needle = normalize_slashes_lower(needle_raw);
    while (fp.starts_with("./")) fp.erase(0, 2);
    while (needle.starts_with("./")) needle.erase(0, 2);
    while (!needle.empty() && needle.back() == '/') needle.pop_back();
    if (needle.empty() || fp.empty()) return false;

    if (!needle.contains('/')) {
        if (fp == needle) return true;
        if (fp.size() > needle.size() && fp.ends_with(needle) &&
            fp[fp.size() - needle.size() - 1] == '/') {
            return true;
        }
        return false;
    }

    if (fp == needle) return true;
    if (fp.size() > needle.size() && fp.ends_with(needle) &&
        fp[fp.size() - needle.size() - 1] == '/') {
        return true;
    }
    if (fp.starts_with(needle + "/")) return true;
    if (fp.contains("/" + needle + "/")) return true;
    return false;
}

// Exact-token agent match: "assistant (co-authors: codex)" -> matches "assistant" or "codex",
// never matches arbitrary substrings like "al" or "ex".
bool agent_matches(std::string_view doc_agent, std::string_view filter_lower) {
    if (filter_lower.empty()) return true;
    size_t i = 0;
    const size_t n = doc_agent.size();
    while (i < n) {
        while (i < n && !is_alnum_ascii(static_cast<unsigned char>(doc_agent[i])) &&
               doc_agent[i] != '-' && doc_agent[i] != '_') {
            ++i;
        }
        size_t s = i;
        while (i < n && (is_alnum_ascii(static_cast<unsigned char>(doc_agent[i])) ||
                         doc_agent[i] == '-' || doc_agent[i] == '_')) {
            ++i;
        }
        if (i > s && ascii_lower(doc_agent.substr(s, i - s)) == filter_lower) {
            return true;
        }
    }
    return false;
}

bool doc_matches_filters(const DocMeta& d, const Config& cfg,
                         const std::string& resolved_project_filter) {
    if (!resolved_project_filter.empty() && d.project != resolved_project_filter) return false;
    if (!cfg.from_date.empty() && (d.date.empty() || d.date < cfg.from_date)) return false;
    if (!cfg.to_date.empty() && (d.date.empty() || d.date > cfg.to_date)) return false;
    if (!cfg.agent_filter.empty() && !agent_matches(d.agent, cfg.agent_filter)) return false;
    if (!cfg.tier_filter.empty() && cfg.tier_filter != tier_name(d.tier)) return false;
    if (!cfg.importance_filter.empty() && cfg.importance_filter != importance_name(d.importance)) {
        return false;
    }
    if (cfg.active_only && d.is_superseded) return false;

    for (const auto& req_tag : cfg.tag_filters) {
        if (std::find(d.tags.begin(), d.tags.end(), req_tag) == d.tags.end()) return false;
    }

    if (!cfg.file_filter.empty()) {
        std::string needle = normalize_slashes_lower(cfg.file_filter);
        bool matched_file = false;
        for (const auto& fp : d.files_mentioned) {
            if (file_path_matches(fp, needle)) {
                matched_file = true;
                break;
            }
        }
        // Only match the memory markdown file's own rel_path if caller explicitly asked for a .md file
        if (!matched_file && needle.ends_with(".md") && file_path_matches(d.rel_path, needle)) {
            matched_file = true;
        }
        if (!matched_file) return false;
    }
    return true;
}

// Extract sub-tokens of a query term/phrase for inverted-index lookup
// (matches index tokenizer: camelCase split, CJK bigrams, and c++/c#/g++ preservation).
std::vector<std::string> query_term_tokens(std::string_view raw) {
    std::vector<std::string> toks;
    size_t i = 0;
    const size_t n = raw.size();
    while (i < n) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c >= 0x80) {
            size_t s = i;
            while (i < n && static_cast<unsigned char>(raw[i]) >= 0x80) ++i;
            std::string_view urun = raw.substr(s, i - s);
            auto offs = utf8_codepoint_offsets(urun);
            if (offs.size() >= 3) {
                const size_t cp_cnt = offs.size() - 1;
                const size_t max_bg = std::min<size_t>(cp_cnt - 1, 24);
                for (size_t b = 0; b < max_bg; ++b) {
                    append_unique_str(toks, std::string(urun.substr(offs[b], offs[b + 2] - offs[b])));
                }
            } else if (urun.size() <= 64) {
                append_unique_str(toks, std::string(urun));
            }
            continue;
        }
        if (!is_alnum_ascii(c)) {
            ++i;
            continue;
        }
        size_t s = i;
        while (i < n && is_ident_char(static_cast<unsigned char>(raw[i]))) ++i;
        size_t e = i;
        while (e > s && !is_alnum_ascii(static_cast<unsigned char>(raw[e - 1]))) {
            if (raw[e - 1] == '+' && e >= s + 2 && raw[e - 2] == '+') break;
            if (raw[e - 1] == '#' && e == s + 2 && is_alnum_ascii(static_cast<unsigned char>(raw[s]))) {
                break;
            }
            --e;
        }
        std::string_view raw_comp = raw.substr(s, e - s);
        std::string low_comp = ascii_lower(raw_comp);
        if (low_comp == "c++" || low_comp == "c#" || low_comp == "f#" || low_comp == "g++" ||
            low_comp == "clang++") {
            append_unique_str(toks, std::move(low_comp));
            continue;
        }
        size_t j = 0;
        while (j < raw_comp.size()) {
            while (j < raw_comp.size() && !is_alnum_ascii(static_cast<unsigned char>(raw_comp[j]))) {
                ++j;
            }
            size_t ps = j;
            while (j < raw_comp.size() && is_alnum_ascii(static_cast<unsigned char>(raw_comp[j]))) {
                ++j;
            }
            if (j > ps) {
                auto camel = split_camel_case(raw_comp.substr(ps, j - ps));
                for (auto& cp : camel) {
                    if (cp.size() >= 2) append_unique_str(toks, std::move(cp));
                }
            }
        }
    }
    return toks;
}

struct ExpandedTerm {
    std::string vocab_term;
    double weight = 1.0;
    bool is_fuzzy = false;
};

// Expand a single query token against eligible docs in the index vocabulary:
// exact (1.0) > stem (0.85) > deterministic sorted prefix (>=5 chars, 0.75) > deterministic sorted typo (0.55)
std::vector<ExpandedTerm> expand_token(const std::string& tok, const IndexData& idx,
                                       const std::vector<uint8_t>& eligible) {
    const uint32_t N = static_cast<uint32_t>(eligible.size());
    std::vector<ExpandedTerm> out;

    auto has_eligible_hit = [&](const std::string& vt) -> bool {
        auto it = idx.postings.find(vt);
        if (it == idx.postings.end()) return false;
        for (const auto& p : it->second) {
            if (p.doc_id < N && eligible[p.doc_id]) return true;
        }
        return false;
    };

    auto add_unique = [&](const std::string& vt, double w, bool fuzzy) {
        for (const auto& e : out) {
            if (e.vocab_term == vt) return;
        }
        out.push_back(ExpandedTerm{vt, w, fuzzy});
    };

    if (has_eligible_hit(tok)) {
        add_unique(tok, 1.0, false);
    }

    // Stem match
    std::string stem = light_stem(tok);
    if (stem != tok && stem.size() >= 3 && has_eligible_hit(stem)) {
        add_unique(stem, 0.85, false);
    }

    // Deterministic bounded prefix expansion ONLY if zero eligible exact/stem hits exist (ASCII >= 5 chars)
    if (out.empty() && tok.size() >= 5 && static_cast<unsigned char>(tok[0]) < 0x80) {
        std::vector<std::string> pref_cands;
        for (const auto& [vt, plist] : idx.postings) {
            if (vt.size() > tok.size() && vt.starts_with(tok) && has_eligible_hit(vt)) {
                pref_cands.push_back(vt);
            }
        }
        std::sort(pref_cands.begin(), pref_cands.end(),
                  [](const std::string& a, const std::string& b) {
                      if (a.size() != b.size()) return a.size() < b.size();
                      return a < b;
                  });
        const size_t cap = std::min<size_t>(pref_cands.size(), 6);
        for (size_t i = 0; i < cap; ++i) {
            add_unique(pref_cands[i], 0.75, false);
        }
    }

    // Deterministic bounded edit-distance-1 typo fallback ONLY if zero eligible exact/stem/prefix hits exist
    if (out.empty() && tok.size() >= 4 && static_cast<unsigned char>(tok[0]) < 0x80) {
        std::vector<std::string> fuzzy_cands;
        for (const auto& [vt, plist] : idx.postings) {
            if (vt.size() >= 3 && static_cast<unsigned char>(vt[0]) < 0x80 &&
                edit_distance_le_1(tok, vt) && has_eligible_hit(vt)) {
                fuzzy_cands.push_back(vt);
            }
        }
        std::sort(fuzzy_cands.begin(), fuzzy_cands.end(),
                  [&](const std::string& a, const std::string& b) {
                      const size_t da = (a.size() > tok.size()) ? (a.size() - tok.size()) : (tok.size() - a.size());
                      const size_t db = (b.size() > tok.size()) ? (b.size() - tok.size()) : (tok.size() - b.size());
                      if (da != db) return da < db;
                      if (a.size() != b.size()) return a.size() < b.size();
                      return a < b;
                  });
        const size_t cap = std::min<size_t>(fuzzy_cands.size(), 6);
        for (size_t i = 0; i < cap; ++i) {
            add_unique(fuzzy_cands[i], 0.55, true);
        }
    }
    return out;
}

double compute_decay_and_tier_multiplier(const DocMeta& d, int64_t today_days) {
    double half_life = 45.0;
    double tier_mult = 1.0;

    if (d.tier == DocTier::Brief) {
        half_life = 365.0;
        tier_mult *= 1.20;
    } else if (d.tier == DocTier::Digest) {
        half_life = 120.0;
        tier_mult *= 0.95;  // Primary turns naturally rank above derived digests on mixed queries
    }

    if (d.importance == Importance::Critical) {
        half_life = std::max(half_life, 365.0);
        tier_mult *= 1.15;
    } else if (d.importance == Importance::Ephemeral) {
        half_life = 14.0;
        tier_mult *= 0.85;
    }

    if (d.is_superseded) {
        half_life = 7.0;
        tier_mult *= 0.45;
    }

    double decay_factor = 1.0;
    int64_t d_days = date_to_days(d.date);
    if (d_days > 0 && today_days > 0) {
        // Clamp future dates to age 0 so clock skew cannot inflate scores.
        double age_days = static_cast<double>(std::max<int64_t>(0, today_days - d_days));
        double exp_decay = std::exp(-0.6931471805599453 * age_days / half_life);
        // Bounded decay floor (0.65..1.0) ensures older exact matches stay discoverable.
        decay_factor = 0.65 + 0.35 * exp_decay;
    }

    return tier_mult * decay_factor;
}

// Load lines for a single doc using fstat on the opened fd (zero stat-then-open TOCTOU).
// If file changed externally, re-parses and prioritizes exact ID match before heading fallback.
bool load_doc_lines(const fs::path& root_dir, const IndexData& idx, const DocMeta& d,
                    std::vector<std::string>& lines_out, uint32_t& start_line_out,
                    uint32_t& end_line_out) {
    lines_out.clear();
    start_line_out = d.start_line;
    end_line_out = d.end_line;
    fs::path full = root_dir / d.rel_path;

    int fd = ::open(full.c_str(), O_RDONLY);
    if (fd < 0) return false;

    int64_t cur_mtime = 0;
    uint64_t cur_size = 0;
    bool ok_stat = fstat_fingerprint(fd, cur_mtime, cur_size);
    if (!ok_stat) {
        ::close(fd);
        return false;
    }

    std::string raw_content;
    raw_content.reserve(static_cast<size_t>(cur_size));
    char buf[8192];
    while (true) {
        ssize_t r = ::read(fd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (r == 0) break;
        raw_content.append(buf, static_cast<size_t>(r));
    }
    ::close(fd);

    bool fingerprint_ok = (d.file_idx < idx.files.size() &&
                           idx.files[d.file_idx].mtime_ns == cur_mtime &&
                           idx.files[d.file_idx].size == cur_size);
    if (fingerprint_ok && idx.files[d.file_idx].content_hash != 0) {
        uint64_t live_hash = fnv1a64(raw_content.data(), raw_content.size());
        if (live_hash != idx.files[d.file_idx].content_hash) {
            fingerprint_ok = false;
        }
    }

    if (!fingerprint_ok) {
        // File changed since cached index snapshot: re-parse and prefer exact ID match first!
        std::vector<ParsedSection> fresh;
        if (!parse_markdown_file(full, d.rel_path, d.file_idx, fresh)) return false;
        for (const auto& ps : fresh) {
            if (ps.meta.id == d.id) {
                lines_out = ps.lines;
                start_line_out = ps.meta.start_line;
                end_line_out = ps.meta.end_line;
                return true;
            }
        }
        for (const auto& ps : fresh) {
            if (ps.meta.heading == d.heading) {
                lines_out = ps.lines;
                start_line_out = ps.meta.start_line;
                end_line_out = ps.meta.end_line;
                return true;
            }
        }
        return false;
    }

    std::istringstream in(raw_content);
    std::string line;
    uint32_t ln = 0;
    while (std::getline(in, line)) {
        ++ln;
        if (ln == 1) strip_utf8_bom(line);
        if (ln < d.start_line) continue;
        if (ln > d.end_line) break;
        strip_cr(line);
        lines_out.push_back(std::move(line));
    }
    return !lines_out.empty();
}

void build_snippets_for_result(MatchResult& mr, const std::vector<std::string>& lines,
                               const ParsedQuery& pq, const Config& cfg) {
    std::vector<std::string> lower_lines;
    lower_lines.reserve(lines.size());
    for (const auto& l : lines) lower_lines.push_back(ascii_lower(l));

    // Collect positive match patterns (raw phrases/terms + split tokens + stems)
    std::vector<std::string> needles;
    for (const auto& qt : pq.all_positive) {
        append_unique_str(needles, qt.text);
        if (!qt.is_phrase) {
            for (const auto& sub : query_term_tokens(qt.text)) {
                append_unique_str(needles, sub);
                std::string st = light_stem(sub);
                if (st.size() >= 3) append_unique_str(needles, std::move(st));
            }
        }
    }

    std::vector<int> hit_offsets;
    if (!needles.empty()) {
        for (size_t i = 0; i < lower_lines.size(); ++i) {
            for (const auto& nd : needles) {
                if (lower_lines[i].contains(nd)) {
                    hit_offsets.push_back(static_cast<int>(i));
                    break;
                }
            }
        }
    }
    mr.total_hit_lines = static_cast<int>(hit_offsets.size());

    if (cfg.mode == OutputMode::Snippet) {
        if (hit_offsets.empty()) {
            int count = std::min<int>(static_cast<int>(lines.size()), 6);
            if (count > 0) {
                SnippetWindow w;
                w.start_line = static_cast<int>(mr.meta.start_line);
                w.end_line = static_cast<int>(mr.meta.start_line) + count - 1;
                w.hits = 0;
                for (int k = 0; k < count; ++k) {
                    w.lines.push_back(lines[static_cast<size_t>(k)]);
                }
                mr.snippets.push_back(std::move(w));
            }
        } else {
            const int max_idx = static_cast<int>(lines.size()) - 1;
            struct Range {
                int s;
                int e;
                int hits;
            };
            std::vector<Range> merged;
            for (int off : hit_offsets) {
                int s = std::max(0, off - cfg.context_lines);
                int e = std::min(max_idx, off + cfg.context_lines);
                if (!merged.empty() && s <= merged.back().e + 1) {
                    merged.back().e = std::max(merged.back().e, e);
                    merged.back().hits += 1;
                } else {
                    merged.push_back(Range{s, e, 1});
                }
            }
            for (const auto& r : merged) {
                SnippetWindow w;
                w.start_line = static_cast<int>(mr.meta.start_line) + r.s;
                w.end_line = static_cast<int>(mr.meta.start_line) + r.e;
                w.hits = r.hits;
                for (int k = r.s; k <= r.e; ++k) {
                    w.lines.push_back(lines[static_cast<size_t>(k)]);
                }
                mr.snippets.push_back(std::move(w));
            }
        }
    } else if (cfg.mode == OutputMode::Section) {
        std::string full;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (i > 0) full.push_back('\n');
            full += lines[i];
        }
        mr.full_section = std::move(full);
    }
}

std::vector<MatchResult> execute_query(const IndexData& idx, const ParsedQuery& pq,
                                       const Config& cfg) {
    const uint32_t N = static_cast<uint32_t>(idx.docs.size());
    std::vector<MatchResult> results;
    if (N == 0) return results;

    const auto alias_map = build_project_alias_map(idx);
    const std::string resolved_project = resolve_project_slug(cfg.project_filter, alias_map);

    // 1. Pre-filter eligible docs (applies --project, --from/--to, --tag, --agent, --file, --tier, --active-only)
    std::vector<uint8_t> eligible(N, 0);
    for (uint32_t i = 0; i < N; ++i) {
        if (doc_matches_filters(idx.docs[i], cfg, resolved_project)) {
            eligible[i] = 1;
        }
    }

    // 2. Apply simple single-token excludes directly via index (phrases checked on candidate text)
    std::vector<std::string> phrase_excludes;
    for (const auto& ex : pq.excludes) {
        if (ex.is_phrase || ex.text.contains(' ')) {
            phrase_excludes.push_back(ex.text);
        } else {
            auto ex_toks = query_term_tokens(ex.text);
            if (ex_toks.size() == 1) {
                auto it = idx.postings.find(ex_toks[0]);
                if (it != idx.postings.end()) {
                    for (const auto& p : it->second) {
                        if (p.doc_id < N) eligible[p.doc_id] = 0;
                    }
                }
                if (idx.postings.contains(ex.text)) {
                    for (const auto& p : idx.postings.at(ex.text)) {
                        if (p.doc_id < N) eligible[p.doc_id] = 0;
                    }
                }
            } else {
                phrase_excludes.push_back(ex.text);
            }
        }
    }

    const int64_t today_days = current_utc_days();

    // Cache loaded lowercased doc text during phrase verification to avoid repeated disk reads.
    std::unordered_map<uint32_t, std::string> verified_doc_text_cache;
    auto get_doc_lower_text = [&](uint32_t did, std::string& out_text) -> bool {
        auto it = verified_doc_text_cache.find(did);
        if (it != verified_doc_text_cache.end()) {
            out_text = it->second;
            return true;
        }
        std::vector<std::string> lines;
        uint32_t sl = 0, el = 0;
        if (!load_doc_lines(cfg.root_dir, idx, idx.docs[did], lines, sl, el)) {
            return false;
        }
        std::string joined = ascii_lower(idx.docs[did].heading) + "\n";
        for (const auto& l : lines) joined += ascii_lower(l) + "\n";
        verified_doc_text_cache[did] = joined;
        out_text = std::move(joined);
        return true;
    };

    // Case A: Filter-only browse (no positive query terms)
    if (pq.or_branches.empty()) {
        for (uint32_t i = 0; i < N; ++i) {
            if (!eligible[i]) continue;
            if (!phrase_excludes.empty()) {
                std::string joined;
                if (get_doc_lower_text(i, joined)) {
                    bool excluded = false;
                    for (const auto& pex : phrase_excludes) {
                        if (joined.contains(pex)) {
                            excluded = true;
                            break;
                        }
                    }
                    if (excluded) continue;
                }
            }
            MatchResult mr;
            mr.meta = idx.docs[i];
            mr.doc_idx = i;
            mr.score = compute_decay_and_tier_multiplier(mr.meta, today_days);
            mr.breadcrumb =
                (!mr.meta.h1_title.empty() && mr.meta.h1_title != mr.meta.heading)
                    ? (mr.meta.h1_title + " > " + mr.meta.heading)
                    : mr.meta.heading;
            results.push_back(std::move(mr));
        }
    } else {
        // Case B: BM25 scoring across OR branches
        constexpr double k1 = 1.2;
        constexpr double b = 0.75;
        const double avgdl = std::max(1.0, idx.avg_doc_len);

        // Score a single query term across all eligible docs: doc_id -> (bm25_contrib, fuzzy_flag)
        auto score_query_term = [&](const QueryTerm& qt)
            -> std::unordered_map<uint32_t, std::pair<double, bool>> {
            std::unordered_map<uint32_t, std::pair<double, bool>> acc;

            std::vector<std::string> sub_toks = query_term_tokens(qt.text);
            if (sub_toks.empty()) return acc;

            bool first_sub = true;
            for (const auto& st : sub_toks) {
                std::vector<ExpandedTerm> exps;
                if (qt.is_phrase) {
                    if (idx.postings.contains(st)) {
                        exps.push_back(ExpandedTerm{st, 1.0, false});
                    }
                } else {
                    exps = expand_token(st, idx, eligible);
                }

                std::unordered_map<uint32_t, std::pair<double, bool>> sub_scores;
                for (const auto& et : exps) {
                    auto pit = idx.postings.find(et.vocab_term);
                    if (pit == idx.postings.end()) continue;
                    const auto& plist = pit->second;
                    const double df = static_cast<double>(plist.size());
                    const double idf =
                        std::log(1.0 + (static_cast<double>(N) - df + 0.5) / (df + 0.5));
                    for (const auto& p : plist) {
                        if (p.doc_id >= N || !eligible[p.doc_id]) continue;
                        const double tf_w =
                            static_cast<double>(p.body_tf) + 2.5 * static_cast<double>(p.meta_tf);
                        const double dl = static_cast<double>(idx.docs[p.doc_id].doc_len);
                        double bm25 =
                            idf * (tf_w * (k1 + 1.0)) / (tf_w + k1 * (1.0 - b + b * dl / avgdl));
                        if (p.field_mask & kFieldHeading) bm25 *= 1.25;
                        if (p.field_mask & kFieldTag) bm25 *= 1.15;
                        if (p.field_mask & kFieldFile) bm25 *= 1.15;
                        bm25 *= et.weight;

                        auto sit = sub_scores.find(p.doc_id);
                        if (sit == sub_scores.end() || bm25 > sit->second.first) {
                            sub_scores[p.doc_id] = {bm25, et.is_fuzzy};
                        }
                    }
                }

                if (first_sub) {
                    acc = std::move(sub_scores);
                    first_sub = false;
                } else {
                    for (auto ait = acc.begin(); ait != acc.end();) {
                        auto sit = sub_scores.find(ait->first);
                        if (sit == sub_scores.end()) {
                            ait = acc.erase(ait);
                        } else {
                            ait->second.first += sit->second.first;
                            ait->second.second = ait->second.second || sit->second.second;
                            ++ait;
                        }
                    }
                }
                if (acc.empty()) break;
            }

            if (qt.is_phrase) {
                for (auto& [did, pair_val] : acc) {
                    pair_val.first *= 1.30;
                }
            }
            return acc;
        };

        // Evaluate each OR branch (AND of its terms), verifying phrases PER BRANCH before
        // updating best_doc_scores so a failed phrase branch NEVER clobbers a valid OR branch!
        std::unordered_map<uint32_t, std::pair<double, bool>> best_doc_scores;

        for (const auto& branch : pq.or_branches) {
            if (branch.empty()) continue;
            std::unordered_map<uint32_t, std::pair<double, bool>> branch_acc;
            std::vector<std::string> branch_phrases;
            bool first_term = true;

            for (const auto& qt : branch) {
                if (qt.is_phrase) branch_phrases.push_back(qt.text);
                auto tscores = score_query_term(qt);
                if (first_term) {
                    branch_acc = std::move(tscores);
                    first_term = false;
                } else {
                    for (auto bit = branch_acc.begin(); bit != branch_acc.end();) {
                        auto tit = tscores.find(bit->first);
                        if (tit == tscores.end()) {
                            bit = branch_acc.erase(bit);
                        } else {
                            bit->second.first += tit->second.first;
                            bit->second.second = bit->second.second || tit->second.second;
                            ++bit;
                        }
                    }
                }
                if (branch_acc.empty()) break;
            }

            for (const auto& [did, sc] : branch_acc) {
                if (!branch_phrases.empty()) {
                    std::string joined;
                    if (!get_doc_lower_text(did, joined)) continue;
                    bool phrase_ok = true;
                    for (const auto& ph : branch_phrases) {
                        if (!joined.contains(ph)) {
                            phrase_ok = false;
                            break;
                        }
                    }
                    if (!phrase_ok) continue;
                }
                auto it = best_doc_scores.find(did);
                if (it == best_doc_scores.end() || sc.first > it->second.first) {
                    best_doc_scores[did] = sc;
                }
            }
        }

        // Apply global phrase-excludes on surviving matches
        for (const auto& [did, sc] : best_doc_scores) {
            if (!phrase_excludes.empty()) {
                std::string joined;
                if (!get_doc_lower_text(did, joined)) continue;
                bool excluded = false;
                for (const auto& pex : phrase_excludes) {
                    if (joined.contains(pex)) {
                        excluded = true;
                        break;
                    }
                }
                if (excluded) continue;
            }

            MatchResult mr;
            mr.meta = idx.docs[did];
            mr.doc_idx = did;
            mr.fuzzy_matched = sc.second;
            mr.score = sc.first * compute_decay_and_tier_multiplier(mr.meta, today_days);
            mr.breadcrumb =
                (!mr.meta.h1_title.empty() && mr.meta.h1_title != mr.meta.heading)
                    ? (mr.meta.h1_title + " > " + mr.meta.heading)
                    : mr.meta.heading;
            results.push_back(std::move(mr));
        }
    }

    // Strict total ordering (quantized score key avoids epsilon strict-weak-ordering UB)
    SortMode eff_sort = pq.empty ? SortMode::Newest : cfg.sort;
    std::sort(results.begin(), results.end(), [&](const MatchResult& a, const MatchResult& b) {
        if (eff_sort == SortMode::Relevance) {
            const int64_t sa = std::llround(a.score * 10000.0);
            const int64_t sb = std::llround(b.score * 10000.0);
            if (sa != sb) return sa > sb;
        }
        if (a.meta.date != b.meta.date) return a.meta.date > b.meta.date;
        if (a.meta.timestamp != b.meta.timestamp) return a.meta.timestamp > b.meta.timestamp;
        if (a.meta.rel_path != b.meta.rel_path) return a.meta.rel_path < b.meta.rel_path;
        return a.meta.start_line < b.meta.start_line;
    });

    // Primary-first, page-aware digest deduplication:
    // Suppress a derived digest on mixed queries if any of its source_ids already appeared
    // among the primary hits emitted before it (within the returned page), OR if all of its
    // source_ids matched in the top primary page. Never suppresses digests when --tier digest.
    std::unordered_set<std::string> top_primary_ids;
    {
        size_t seen_non_digest = 0;
        for (const auto& r : results) {
            if (r.meta.tier != DocTier::Digest) {
                top_primary_ids.insert(r.meta.id);
                if (++seen_non_digest >= static_cast<size_t>(cfg.limit)) break;
            }
        }
    }

    std::unordered_set<std::string> seen_ids;
    std::vector<MatchResult> deduped;
    deduped.reserve(results.size());
    for (auto& r : results) {
        if (r.meta.tier == DocTier::Digest && !r.meta.source_ids.empty() &&
            cfg.tier_filter != "digest") {
            bool any_shown = false;
            for (const auto& sid : r.meta.source_ids) {
                if (top_primary_ids.contains(sid)) {
                    any_shown = true;
                    break;
                }
            }
            if (any_shown) continue;
        }
        if (seen_ids.contains(r.meta.id)) continue;
        seen_ids.insert(r.meta.id);
        deduped.push_back(std::move(r));
    }

    // Hydrate snippets/sections ONLY for the top `cfg.limit` winners (zero disk reads in index mode!)
    if (cfg.mode != OutputMode::Index) {
        const size_t hydrate_n = std::min<size_t>(deduped.size(), static_cast<size_t>(cfg.limit));
        for (size_t i = 0; i < hydrate_n; ++i) {
            std::vector<std::string> lines;
            uint32_t sl = 0, el = 0;
            if (load_doc_lines(cfg.root_dir, idx, deduped[i].meta, lines, sl, el)) {
                deduped[i].meta.start_line = sl;
                deduped[i].meta.end_line = el;
                build_snippets_for_result(deduped[i], lines, pq, cfg);
            }
        }
    }

    return deduped;
}

// ------------------------- Serialization -------------------------

const char* mode_name(OutputMode m) {
    switch (m) {
        case OutputMode::Index:
            return "index";
        case OutputMode::Snippet:
            return "snippet";
        case OutputMode::Section:
            return "section";
    }
    return "snippet";
}

std::string format_result_text(const MatchResult& r, OutputMode mode) {
    std::ostringstream oss;
    oss << "[" << r.meta.rel_path << " : L" << r.meta.start_line << "-L" << r.meta.end_line << "]";
    oss << " (" << tier_name(r.meta.tier);
    if (!r.meta.date.empty()) oss << " | " << r.meta.date;
    if (!r.meta.agent.empty()) oss << " | " << r.meta.agent;
    if (r.meta.importance != Importance::Normal) oss << " | " << importance_name(r.meta.importance);
    if (r.meta.is_superseded) oss << " | SUPERSEDED";
    oss << ")";
    if (r.total_hit_lines > 0) oss << " [hits: " << r.total_hit_lines << "]";
    oss << "\n";

    if (!r.meta.id.empty()) oss << "  ID: " << r.meta.id << "\n";
    if (!r.breadcrumb.empty()) oss << "  Heading: " << r.breadcrumb << "\n";
    if (!r.meta.tags.empty()) {
        oss << "  Tags:";
        for (const auto& t : r.meta.tags) oss << " #" << t;
        oss << "\n";
    }
    if (r.meta.is_superseded && !r.meta.superseded_by.empty()) {
        oss << "  Superseded-By: " << r.meta.superseded_by << "\n";
    }

    if (mode == OutputMode::Index) {
        if (!r.meta.summary.empty()) oss << "  Summary: " << r.meta.summary << "\n";
    } else if (mode == OutputMode::Snippet) {
        for (size_t i = 0; i < r.snippets.size(); ++i) {
            const auto& w = r.snippets[i];
            if (i > 0) oss << "  ...\n";
            oss << "  -- L" << w.start_line << "-L" << w.end_line;
            if (w.hits > 0) oss << " (" << w.hits << (w.hits == 1 ? " hit)" : " hits)");
            oss << " --\n";
            for (const auto& l : w.lines) oss << "  " << l << "\n";
        }
    } else if (mode == OutputMode::Section) {
        oss << r.full_section << "\n";
    }

    oss << "\n";
    return oss.str();
}

std::string serialize_result_json(const MatchResult& r, OutputMode mode,
                                  size_t content_budget = std::numeric_limits<size_t>::max()) {
    std::ostringstream oss;
    oss << "{";
    oss << "\"id\":\"" << json_escape(r.meta.id) << "\",";
    oss << "\"path\":\"" << json_escape(r.meta.rel_path) << "\",";
    oss << "\"project\":\"" << json_escape(r.meta.project) << "\",";
    oss << "\"tier\":\"" << tier_name(r.meta.tier) << "\",";
    oss << "\"importance\":\"" << importance_name(r.meta.importance) << "\",";
    oss << "\"status\":\"" << (r.meta.is_superseded ? "superseded" : "active") << "\",";
    if (r.meta.is_superseded && !r.meta.superseded_by.empty()) {
        oss << "\"superseded_by\":\"" << json_escape(r.meta.superseded_by) << "\",";
    }
    oss << "\"date\":\"" << json_escape(r.meta.date) << "\",";
    oss << "\"timestamp\":\"" << json_escape(r.meta.timestamp) << "\",";
    oss << "\"agent\":\"" << json_escape(r.meta.agent) << "\",";
    oss << "\"heading\":\"" << json_escape(r.meta.heading) << "\",";
    oss << "\"start_line\":" << r.meta.start_line << ",";
    oss << "\"end_line\":" << r.meta.end_line << ",";
    oss << "\"hits\":" << r.total_hit_lines << ",";
    char score_buf[32];
    std::snprintf(score_buf, sizeof(score_buf), "%.2f", r.score);
    oss << "\"score\":" << score_buf << ",";
    if (r.fuzzy_matched) {
        oss << "\"fuzzy\":true,";
    }
    oss << "\"tags\":[";
    for (size_t i = 0; i < r.meta.tags.size(); ++i) {
        if (i > 0) oss << ",";
        oss << "\"" << json_escape(r.meta.tags[i]) << "\"";
    }
    oss << "]";

    if (!r.meta.files_mentioned.empty() && content_budget == std::numeric_limits<size_t>::max()) {
        oss << ",\"files\":[";
        for (size_t i = 0; i < r.meta.files_mentioned.size(); ++i) {
            if (i > 0) oss << ",";
            oss << "\"" << json_escape(r.meta.files_mentioned[i]) << "\"";
        }
        oss << "]";
    }

    if (mode == OutputMode::Index) {
        std::string sum = (content_budget < r.meta.summary.size())
                              ? truncate_utf8(r.meta.summary, content_budget, "...")
                              : r.meta.summary;
        oss << ",\"summary\":\"" << json_escape(sum) << "\"";
    } else if (mode == OutputMode::Snippet) {
        oss << ",\"snippets\":[";
        size_t used = 0;
        for (size_t i = 0; i < r.snippets.size(); ++i) {
            const auto& w = r.snippets[i];
            std::string body;
            for (size_t j = 0; j < w.lines.size(); ++j) {
                if (j > 0) body.push_back('\n');
                body += w.lines[j];
            }
            if (used >= content_budget && i > 0) break;
            if (used + body.size() > content_budget) {
                size_t rem = (content_budget > used) ? (content_budget - used) : 0;
                body = truncate_utf8(body, rem, "\n...[truncated]");
            }
            used += body.size();
            if (i > 0) oss << ",";
            oss << "{\"start_line\":" << w.start_line << ",\"end_line\":" << w.end_line
                << ",\"hits\":" << w.hits << ",\"text\":\"" << json_escape(body) << "\"}";
        }
        oss << "]";
    } else if (mode == OutputMode::Section) {
        std::string sec_text =
            (r.full_section.size() > content_budget)
                ? truncate_utf8(r.full_section, content_budget, "\n...[truncated]")
                : r.full_section;
        oss << ",\"section\":\"" << json_escape(sec_text) << "\"";
    }

    oss << "}";
    return oss.str();
}

void emit_output(const Config& cfg, const std::vector<MatchResult>& all_matches, int scanned_files,
                 int skipped_errors, const std::string& index_status, int64_t last_full_sync,
                 bool index_persisted) {
    const size_t total_matches = all_matches.size();
    const size_t cap_count = std::min<size_t>(total_matches, static_cast<size_t>(cfg.limit));

    if (cfg.format == OutputFormat::Text) {
        std::string body;
        size_t returned = 0;
        bool truncated = (total_matches > cap_count);
        const size_t footer_reserve = 160;
        const size_t effective_cap =
            (cfg.max_chars > footer_reserve) ? (cfg.max_chars - footer_reserve) : cfg.max_chars;

        for (size_t i = 0; i < cap_count; ++i) {
            std::string item = format_result_text(all_matches[i], cfg.mode);
            if (body.size() + item.size() > effective_cap) {
                if (returned == 0) {
                    body = truncate_utf8(item, effective_cap, "\n...[truncated]\n\n");
                    returned = 1;
                }
                truncated = true;
                break;
            }
            body += item;
            ++returned;
        }

        std::cout << body;
        std::cout << "--- Showing " << returned << "/" << total_matches << " matches"
                  << " (index: " << index_status << ", files: " << scanned_files;
        if (skipped_errors > 0) std::cout << ", " << skipped_errors << " skipped errors";
        if (!index_persisted) std::cout << ", index_not_persisted";
        if (truncated) std::cout << ", truncated";
        std::cout << ") ---\n";
        return;
    }

    if (cfg.format == OutputFormat::Json) {
        auto build_envelope = [&](const std::vector<std::string>& items, bool truncated_flag) {
            std::ostringstream oss;
            oss << "{\"query\":\"" << json_escape(cfg.query) << "\","
                << "\"mode\":\"" << mode_name(cfg.mode) << "\","
                << "\"index_status\":\"" << json_escape(index_status) << "\","
                << "\"index_persisted\":" << (index_persisted ? "true" : "false") << ","
                << "\"last_full_sync\":" << last_full_sync << ","
                << "\"scanned_files\":" << scanned_files << ","
                << "\"skipped_errors\":" << skipped_errors << ","
                << "\"total_matches\":" << total_matches << ","
                << "\"returned\":" << items.size() << ","
                << "\"truncated\":" << (truncated_flag ? "true" : "false") << ","
                << "\"results\":[";
            for (size_t i = 0; i < items.size(); ++i) {
                if (i > 0) oss << ",";
                oss << items[i];
            }
            oss << "]}\n";
            return oss.str();
        };

        std::vector<std::string> items;
        bool truncated = (total_matches > cap_count);
        const size_t base_overhead = build_envelope({}, true).size();
        size_t used = base_overhead;

        for (size_t i = 0; i < cap_count; ++i) {
            std::string item = serialize_result_json(all_matches[i], cfg.mode);
            size_t extra = item.size() + (items.empty() ? 0 : 1);
            if (used + extra > cfg.max_chars) {
                if (items.empty() && cfg.max_chars > base_overhead + 32) {
                    size_t budget = cfg.max_chars - base_overhead;
                    while (true) {
                        std::string trimmed =
                            serialize_result_json(all_matches[i], cfg.mode, budget);
                        if (base_overhead + trimmed.size() <= cfg.max_chars) {
                            items.push_back(std::move(trimmed));
                            break;
                        }
                        if (budget == 0) break;
                        budget = (budget <= 16) ? 0 : (budget * 2) / 3;
                    }
                }
                truncated = true;
                break;
            }
            used += extra;
            items.push_back(std::move(item));
        }

        std::cout << build_envelope(items, truncated);
        return;
    }

    // Jsonl
    size_t used = 0;
    size_t returned = 0;
    bool truncated = (total_matches > cap_count);
    const size_t meta_reserve = 200;
    const size_t budget_cap =
        (cfg.max_chars > meta_reserve) ? (cfg.max_chars - meta_reserve) : cfg.max_chars;

    for (size_t i = 0; i < cap_count; ++i) {
        std::string line = serialize_result_json(all_matches[i], cfg.mode);
        line.push_back('\n');
        if (used + line.size() > budget_cap) {
            if (returned == 0 && budget_cap > 200) {
                size_t cb = budget_cap / 2;
                while (cb >= 32) {
                    std::string trimmed = serialize_result_json(all_matches[i], cfg.mode, cb);
                    trimmed.push_back('\n');
                    if (trimmed.size() <= budget_cap) {
                        std::cout << trimmed;
                        used += trimmed.size();
                        returned = 1;
                        break;
                    }
                    cb /= 2;
                }
            }
            truncated = true;
            break;
        }
        std::cout << line;
        used += line.size();
        ++returned;
    }
    std::cout << "{\"_meta\":true,\"index_status\":\"" << json_escape(index_status)
              << "\",\"index_persisted\":" << (index_persisted ? "true" : "false")
              << ",\"last_full_sync\":" << last_full_sync
              << ",\"scanned_files\":" << scanned_files
              << ",\"skipped_errors\":" << skipped_errors
              << ",\"total_matches\":" << total_matches << ",\"returned\":" << returned
              << ",\"truncated\":" << (truncated ? "true" : "false") << "}\n";
}

// ------------------------- Project Discovery & Session Manifest -------------------------

struct ProjectSummary {
    std::string slug;
    std::vector<std::string> aliases;
    bool has_brief = false;
    int pin_count = 0;
    int active_turns = 0;
    int superseded_turns = 0;
    int digests = 0;
    std::string latest_date;
    std::vector<std::string> pinned_titles;
    std::unordered_map<std::string, int> file_counts;
};

std::map<std::string, ProjectSummary> build_project_summaries(const IndexData& idx) {
    std::map<std::string, ProjectSummary> summaries;
    for (const auto& d : idx.docs) {
        if (d.project.empty()) continue;
        auto& ps = summaries[d.project];
        if (ps.slug.empty()) ps.slug = d.project;
        if (!d.date.empty() && d.date > ps.latest_date) {
            ps.latest_date = d.date;
        }
        if (d.tier == DocTier::Brief) {
            ps.has_brief = true;
            for (const auto& al : d.project_aliases) {
                append_unique_str(ps.aliases, al);
            }
            if (!d.is_superseded) {
                ++ps.pin_count;
                std::string clean_title = d.heading;
                if (clean_title.starts_with("[PINNED]")) {
                    clean_title = trim(std::string_view(clean_title).substr(8));
                }
                append_unique_str(ps.pinned_titles, std::move(clean_title));
            }
        } else if (d.tier == DocTier::Digest) {
            ++ps.digests;
        } else {
            if (d.is_superseded) {
                ++ps.superseded_turns;
            } else {
                ++ps.active_turns;
            }
        }
        if (!d.is_superseded && d.tier != DocTier::Digest) {
            for (const auto& fp : d.files_mentioned) {
                size_t slash = fp.rfind('/');
                std::string short_fp = (slash == std::string::npos) ? fp : fp.substr(slash + 1);
                if (!short_fp.empty()) {
                    ps.file_counts[short_fp] += 1;
                }
            }
        }
    }
    return summaries;
}

std::vector<std::string> top_tracked_files(const ProjectSummary& ps, size_t max_files = 16) {
    std::vector<std::pair<std::string, int>> items(ps.file_counts.begin(), ps.file_counts.end());
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    std::vector<std::string> out;
    const size_t n = std::min(items.size(), max_files);
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) out.push_back(items[i].first);
    return out;
}

void emit_projects_list(const IndexData& idx, const Config& cfg, const std::string& index_status) {
    auto summaries = build_project_summaries(idx);
    if (cfg.format == OutputFormat::Json || cfg.format == OutputFormat::Jsonl) {
        std::ostringstream oss;
        oss << "{\"index_status\":\"" << json_escape(index_status) << "\",\"projects\":[";
        bool first = true;
        for (const auto& [slug, ps] : summaries) {
            if (!first) oss << ",";
            first = false;
            auto files = top_tracked_files(ps, 12);
            oss << "{\"slug\":\"" << json_escape(ps.slug) << "\","
                << "\"has_brief\":" << (ps.has_brief ? "true" : "false") << ","
                << "\"pin_count\":" << ps.pin_count << ","
                << "\"active_turns\":" << ps.active_turns << ","
                << "\"superseded_turns\":" << ps.superseded_turns << ","
                << "\"digests\":" << ps.digests << ","
                << "\"latest_date\":\"" << json_escape(ps.latest_date) << "\","
                << "\"aliases\":[";
            for (size_t i = 0; i < ps.aliases.size(); ++i) {
                if (i > 0) oss << ",";
                oss << "\"" << json_escape(ps.aliases[i]) << "\"";
            }
            oss << "],\"pinned_titles\":[";
            for (size_t i = 0; i < ps.pinned_titles.size(); ++i) {
                if (i > 0) oss << ",";
                oss << "\"" << json_escape(ps.pinned_titles[i]) << "\"";
            }
            oss << "],\"tracked_files\":[";
            for (size_t i = 0; i < files.size(); ++i) {
                if (i > 0) oss << ",";
                oss << "\"" << json_escape(files[i]) << "\"";
            }
            oss << "]}";
        }
        oss << "]}\n";
        std::cout << oss.str();
        return;
    }

    for (const auto& [slug, ps] : summaries) {
        std::cout << ps.slug << " (pins=" << ps.pin_count << ", active_turns=" << ps.active_turns
                  << ", latest=" << (ps.latest_date.empty() ? "none" : ps.latest_date) << ")\n";
    }
}

void emit_manifest(const IndexData& idx, const Config& cfg, const std::string& index_status) {
    auto summaries = build_project_summaries(idx);
    auto alias_map = build_project_alias_map(idx);
    const size_t cap = cfg.max_chars_explicit ? cfg.max_chars : 800;

    std::string target = resolve_project_slug(cfg.project_filter, alias_map);
    std::vector<const ProjectSummary*> chosen;
    if (!target.empty()) {
        auto it = summaries.find(target);
        if (it != summaries.end() && (it->second.pin_count > 0 || it->second.active_turns > 0)) {
            chosen.push_back(&it->second);
        }
    } else {
        for (const auto& [slug, ps] : summaries) {
            if (ps.pin_count > 0 || ps.active_turns > 0) {
                chosen.push_back(&ps);
            }
        }
    }

    if (chosen.empty()) {
        if (cfg.format == OutputFormat::Json || cfg.format == OutputFormat::Jsonl) {
            std::ostringstream oss;
            oss << "{\"has_memory\":false,\"index_status\":\"" << json_escape(index_status) << "\"";
            if (!cfg.project_filter.empty()) {
                oss << ",\"requested_project\":\"" << json_escape(cfg.project_filter) << "\"";
            }
            oss << ",\"available_projects\":[";
            bool first = true;
            for (const auto& [slug, ps] : summaries) {
                if (!first) oss << ",";
                first = false;
                oss << "\"" << json_escape(slug) << "\"";
            }
            oss << "]}\n";
            std::cout << oss.str();
        }
        // In text mode, emit 0 bytes when empty so hooks add literally 0 tokens!
        return;
    }

    // Build compact human/agent TOC string within budget
    std::ostringstream text_oss;
    for (size_t idx_p = 0; idx_p < chosen.size(); ++idx_p) {
        const auto& ps = *chosen[idx_p];
        if (idx_p > 0) text_oss << "\n";
        text_oss << "[memsearch] project=" << ps.slug << " (pins=" << ps.pin_count
                 << ", active_turns=" << ps.active_turns;
        if (!ps.latest_date.empty()) text_oss << ", latest=" << ps.latest_date;
        text_oss << ")";
        if (!ps.pinned_titles.empty()) {
            text_oss << "\nPinned: ";
            for (size_t i = 0; i < ps.pinned_titles.size() && i < 8; ++i) {
                if (i > 0) text_oss << " | ";
                text_oss << ps.pinned_titles[i];
            }
        }
        auto files = top_tracked_files(ps, 12);
        if (!files.empty()) {
            text_oss << "\nFiles with history: ";
            for (size_t i = 0; i < files.size(); ++i) {
                if (i > 0) text_oss << ", ";
                text_oss << files[i];
            }
        }
        text_oss << "\nCall get_project_brief(\"" << ps.slug
                 << "\") or search_memory(file=\"<name>\", mode=\"index\") before editing tracked files.";
    }
    std::string manifest_text = truncate_utf8(text_oss.str(), cap, "...");

    if (cfg.format == OutputFormat::Json || cfg.format == OutputFormat::Jsonl) {
        const auto& ps = *chosen[0];
        auto files = top_tracked_files(ps, 16);
        std::ostringstream oss;
        oss << "{\"has_memory\":true,\"index_status\":\"" << json_escape(index_status) << "\","
            << "\"project\":\"" << json_escape(ps.slug) << "\","
            << "\"pin_count\":" << ps.pin_count << ","
            << "\"active_turns\":" << ps.active_turns << ","
            << "\"latest_date\":\"" << json_escape(ps.latest_date) << "\","
            << "\"pinned_titles\":[";
        for (size_t i = 0; i < ps.pinned_titles.size(); ++i) {
            if (i > 0) oss << ",";
            oss << "\"" << json_escape(ps.pinned_titles[i]) << "\"";
        }
        oss << "],\"tracked_files\":[";
        for (size_t i = 0; i < files.size(); ++i) {
            if (i > 0) oss << ",";
            oss << "\"" << json_escape(files[i]) << "\"";
        }
        oss << "],\"manifest_text\":\"" << json_escape(manifest_text) << "\"}\n";
        std::cout << oss.str();
        return;
    }

    std::cout << manifest_text << "\n";
}

// ------------------------- CLI Parsing -------------------------

void print_usage(std::ostream& os) {
    os << "memsearch v3.1 — Persistent Markdown Memory Search Engine\n\n"
       << "Usage:\n"
       << "  memsearch <folder_path> [query] [options]\n\n"
       << "Options:\n"
       << "  -q, --query <text>          Boolean query (AND default, OR / |, \"phrase\", -exclude)\n"
       << "  -p, --project <slug>        Filter by project slug or alias (or 'global')\n"
       << "  -t, --tag <tag>             Require tag (repeatable; # optional)\n"
       << "  -a, --agent <name>          Exact-token agent filter (claude, codex, grok, neon)\n"
       << "      --file <path-fragment>  Path-boundary filter for entries touching a file\n"
       << "      --tier <tier>           Filter by tier: brief | turn | digest\n"
       << "      --importance <imp>      Filter by importance: critical | normal | ephemeral\n"
       << "      --active-only           Exclude superseded entries\n"
       << "      --from <YYYY-MM-DD>     Inclusive start date\n"
       << "      --to <YYYY-MM-DD>       Inclusive end date\n"
       << "  -m, --mode <mode>           index | snippet (default) | section\n"
       << "  -C, --context <n>           Context lines in snippet mode (0..20, default 2)\n"
       << "  -f, --format <fmt>          text (default) | json | jsonl\n"
       << "  -l, --limit <n>             Max results (1..100, default 8)\n"
       << "      --max-chars <n>         Output character cap (200..200000, default 4000)\n"
       << "      --sort <mode>           relevance (default) | newest\n"
       << "      --sync <mode>           Index sync: auto (default) | none | rebuild\n"
       << "      --update-file <rel>     Incrementally re-index one relative file and save\n"
       << "      --index-dir <dir>       Cache dir (default ~/.cache/memsearch)\n"
       << "      --no-index              Bypass persistent binary index\n"
       << "      --stats                 Print index health stats + projects and exit\n"
       << "      --list-projects         List indexed projects, aliases, and counts and exit\n"
       << "      --manifest              Emit compact SessionStart TOC manifest (0 bytes if empty)\n"
       << "      --all                   Include _TEMPLATE.md / README.md / MEMORY_RULE.md\n"
       << "  -h, --help                  Show this help\n";
}

bool parse_int_arg(const char* s, int min_val, int max_val, int& out) {
    char* end = nullptr;
    long v = std::strtol(s, &end, 10);
    if (!end || *end != '\0' || v < min_val || v > max_val) return false;
    out = static_cast<int>(v);
    return true;
}

bool parse_args(int argc, char* argv[], Config& cfg, std::string& err_out) {
    std::vector<std::string> positional;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        auto need_val = [&](std::string_view flag) -> const char* {
            if (i + 1 >= argc) {
                err_out = "Missing value for " + std::string(flag);
                return nullptr;
            }
            return argv[++i];
        };

        if (arg == "-h" || arg == "--help") {
            cfg.show_help = true;
            return true;
        } else if (arg == "--all") {
            cfg.include_all = true;
        } else if (arg == "--active-only") {
            cfg.active_only = true;
        } else if (arg == "--no-index") {
            cfg.no_index = true;
        } else if (arg == "--stats") {
            cfg.show_stats = true;
        } else if (arg == "--list-projects") {
            cfg.list_projects = true;
        } else if (arg == "--manifest") {
            cfg.show_manifest = true;
        } else if (arg == "-q" || arg == "--query") {
            const char* v = need_val(arg);
            if (!v) return false;
            cfg.query = v;
        } else if (arg == "-p" || arg == "--project") {
            const char* v = need_val(arg);
            if (!v) return false;
            cfg.project_filter = ascii_lower(trim_sv(v));
        } else if (arg == "-t" || arg == "--tag") {
            const char* v = need_val(arg);
            if (!v) return false;
            parse_tag_list(v, cfg.tag_filters);
        } else if (arg == "-a" || arg == "--agent") {
            const char* v = need_val(arg);
            if (!v) return false;
            cfg.agent_filter = ascii_lower(trim_sv(v));
        } else if (arg == "--file") {
            const char* v = need_val(arg);
            if (!v) return false;
            cfg.file_filter = trim(v);
        } else if (arg == "--tier") {
            const char* v = need_val(arg);
            if (!v) return false;
            std::string tv = ascii_lower(v);
            if (tv != "brief" && tv != "turn" && tv != "digest") {
                err_out = "Invalid --tier (expected brief|turn|digest): " + std::string(v);
                return false;
            }
            cfg.tier_filter = tv;
        } else if (arg == "--importance") {
            const char* v = need_val(arg);
            if (!v) return false;
            std::string iv = ascii_lower(v);
            if (iv != "critical" && iv != "normal" && iv != "ephemeral") {
                err_out = "Invalid --importance (expected critical|normal|ephemeral): " +
                          std::string(v);
                return false;
            }
            cfg.importance_filter = iv;
        } else if (arg == "--from") {
            const char* v = need_val(arg);
            if (!v) return false;
            if (!is_valid_date(v)) {
                err_out = "Invalid --from date (expected YYYY-MM-DD): " + std::string(v);
                return false;
            }
            cfg.from_date = v;
        } else if (arg == "--to") {
            const char* v = need_val(arg);
            if (!v) return false;
            if (!is_valid_date(v)) {
                err_out = "Invalid --to date (expected YYYY-MM-DD): " + std::string(v);
                return false;
            }
            cfg.to_date = v;
        } else if (arg == "-m" || arg == "--mode") {
            const char* v = need_val(arg);
            if (!v) return false;
            std::string m = ascii_lower(v);
            if (m == "index") cfg.mode = OutputMode::Index;
            else if (m == "snippet") cfg.mode = OutputMode::Snippet;
            else if (m == "section") cfg.mode = OutputMode::Section;
            else {
                err_out = "Invalid --mode (expected index|snippet|section): " + std::string(v);
                return false;
            }
        } else if (arg == "-f" || arg == "--format") {
            const char* v = need_val(arg);
            if (!v) return false;
            std::string f = ascii_lower(v);
            if (f == "text") cfg.format = OutputFormat::Text;
            else if (f == "json") cfg.format = OutputFormat::Json;
            else if (f == "jsonl") cfg.format = OutputFormat::Jsonl;
            else {
                err_out = "Invalid --format (expected text|json|jsonl): " + std::string(v);
                return false;
            }
        } else if (arg == "--sort") {
            const char* v = need_val(arg);
            if (!v) return false;
            std::string s = ascii_lower(v);
            if (s == "relevance") cfg.sort = SortMode::Relevance;
            else if (s == "newest") cfg.sort = SortMode::Newest;
            else {
                err_out = "Invalid --sort (expected relevance|newest): " + std::string(v);
                return false;
            }
        } else if (arg == "--sync") {
            const char* v = need_val(arg);
            if (!v) return false;
            std::string s = ascii_lower(v);
            if (s == "auto") cfg.sync = SyncMode::Auto;
            else if (s == "none") cfg.sync = SyncMode::None;
            else if (s == "rebuild") cfg.sync = SyncMode::Rebuild;
            else {
                err_out = "Invalid --sync (expected auto|none|rebuild): " + std::string(v);
                return false;
            }
        } else if (arg == "--update-file") {
            const char* v = need_val(arg);
            if (!v) return false;
            cfg.update_file = v;
        } else if (arg == "--index-dir") {
            const char* v = need_val(arg);
            if (!v) return false;
            cfg.index_dir = v;
        } else if (arg == "-C" || arg == "--context") {
            const char* v = need_val(arg);
            if (!v) return false;
            if (!parse_int_arg(v, 0, 20, cfg.context_lines)) {
                err_out = "Invalid --context (expected 0..20): " + std::string(v);
                return false;
            }
        } else if (arg == "-l" || arg == "--limit") {
            const char* v = need_val(arg);
            if (!v) return false;
            if (!parse_int_arg(v, 1, 100, cfg.limit)) {
                err_out = "Invalid --limit (expected 1..100): " + std::string(v);
                return false;
            }
        } else if (arg == "--max-chars") {
            const char* v = need_val(arg);
            if (!v) return false;
            int mc = 0;
            if (!parse_int_arg(v, 200, 200000, mc)) {
                err_out = "Invalid --max-chars (expected 200..200000): " + std::string(v);
                return false;
            }
            cfg.max_chars = static_cast<size_t>(mc);
            cfg.max_chars_explicit = true;
        } else if (arg == "--") {
            for (int j = i + 1; j < argc; ++j) positional.emplace_back(argv[j]);
            break;
        } else if (arg.starts_with("-") && arg.size() > 1 && positional.size() < 2) {
            err_out = "Unknown option: " + std::string(arg);
            return false;
        } else {
            positional.emplace_back(arg);
        }
    }

    if (positional.empty()) {
        err_out = "Missing <folder_path>.";
        return false;
    }

    cfg.root_dir = positional[0];
    if (cfg.query.empty() && positional.size() >= 2) {
        std::string joined;
        for (size_t i = 1; i < positional.size(); ++i) {
            if (i > 1) joined.push_back(' ');
            joined += positional[i];
        }
        cfg.query = std::move(joined);
    }

    if (!cfg.from_date.empty() && !cfg.to_date.empty() && cfg.from_date > cfg.to_date) {
        err_out = "--from date must be <= --to date.";
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char* argv[]) {
    Config cfg;
    std::string err;
    if (!parse_args(argc, argv, cfg, err)) {
        std::cerr << "Error: " << err << "\n\n";
        print_usage(std::cerr);
        return 1;
    }
    if (cfg.show_help) {
        print_usage(std::cout);
        return 0;
    }

    std::error_code ec;
    if (!fs::exists(cfg.root_dir, ec) || ec) {
        std::cerr << "Error: Folder not found: " << cfg.root_dir << "\n";
        return 1;
    }
    if (!fs::is_directory(cfg.root_dir, ec) || ec) {
        std::cerr << "Error: Path is not a directory: " << cfg.root_dir << "\n";
        return 1;
    }

    fs::path canon = fs::weakly_canonical(cfg.root_dir, ec);
    const fs::path root_canon = ec ? cfg.root_dir : canon;
    const std::string canonical_root = root_canon.generic_string();
    const fs::path idx_dir = cfg.index_dir.empty() ? resolve_default_index_dir() : cfg.index_dir;
    const fs::path idx_path = compute_index_path(idx_dir, canonical_root, cfg.include_all);
    fs::path lock_path = idx_path;
    lock_path += ".lock";

    IndexData idx;
    int scanned_files = 0;
    int skipped_errors = 0;
    std::string index_status = "direct";
    bool index_persisted = true;

    if (cfg.no_index) {
        bool dirty = false;
        sync_index(cfg.root_dir, root_canon, canonical_root, cfg.include_all, nullptr, idx,
                   scanned_files, skipped_errors, dirty);
        index_status = "direct";
        index_persisted = false;
    } else if (!cfg.update_file.empty()) {
        fs::create_directories(idx_dir, ec);
        FileLockGuard lock(lock_path, false);
        if (!lock.is_locked()) {
            std::cerr << "Error: Failed to acquire exclusive index lock: " << lock_path << "\n";
            return 1;
        }
        IndexData existing;
        bool loaded = load_index(idx_path, canonical_root, existing);
        if (!loaded) {
            bool dirty = false;
            sync_index(cfg.root_dir, root_canon, canonical_root, cfg.include_all, nullptr, idx,
                       scanned_files, skipped_errors, dirty);
            index_status = "rebuilt";
        } else {
            idx = std::move(existing);
            if (!update_single_file_in_index(cfg.root_dir, root_canon, cfg.update_file,
                                             cfg.include_all, idx)) {
                std::cerr << "Error: Failed to update file in index: " << cfg.update_file << "\n";
                return 1;
            }
            scanned_files = 1;
            index_status = "updated";
        }
        index_persisted = save_index(idx_path, idx);
        if (!index_persisted) {
            std::cerr << "Error: Failed to persist binary index: " << idx_path << "\n";
            return 1;
        }

        if (cfg.query.empty() && !cfg.show_stats && !cfg.list_projects && !cfg.show_manifest &&
            cfg.project_filter.empty() && cfg.tag_filters.empty() && cfg.agent_filter.empty() &&
            cfg.file_filter.empty()) {
            std::cout << "{\"ok\":true,\"index_status\":\"" << index_status
                      << "\",\"index_persisted\":true,\"files\":" << idx.files.size()
                      << ",\"docs\":" << idx.docs.size()
                      << ",\"vocab\":" << idx.postings.size() << "}\n";
            return 0;
        }
    } else if (cfg.sync == SyncMode::None) {
        IndexData cached;
        if (load_index(idx_path, canonical_root, cached)) {
            idx = std::move(cached);
            scanned_files = static_cast<int>(idx.files.size());
            index_status = "cached";
        } else {
            fs::create_directories(idx_dir, ec);
            FileLockGuard lock(lock_path, false);
            if (!lock.is_locked()) {
                std::cerr << "Error: Failed to acquire exclusive index lock: " << lock_path << "\n";
                return 1;
            }
            // Double-checked load under LOCK_EX so simultaneous cold readers don't both rebuild
            if (load_index(idx_path, canonical_root, cached)) {
                idx = std::move(cached);
                scanned_files = static_cast<int>(idx.files.size());
                index_status = "cached";
            } else {
                bool dirty = false;
                sync_index(cfg.root_dir, root_canon, canonical_root, cfg.include_all, nullptr, idx,
                           scanned_files, skipped_errors, dirty);
                index_persisted = save_index(idx_path, idx);
                index_status = "rebuilt";
            }
        }
    } else if (cfg.sync == SyncMode::Auto) {
        fs::create_directories(idx_dir, ec);
        bool served_shared = false;
        {
            // Fast concurrent reader path: shared lock (LOCK_SH) when index is already up-to-date
            FileLockGuard sh_lock(lock_path, true);
            IndexData prev;
            if (sh_lock.is_locked() && load_index(idx_path, canonical_root, prev) &&
                !is_index_stale(cfg.root_dir, root_canon, cfg.include_all, prev)) {
                idx = std::move(prev);
                scanned_files = static_cast<int>(idx.files.size());
                index_status = "cached";
                served_shared = true;
            }
        }
        if (!served_shared) {
            FileLockGuard ex_lock(lock_path, false);
            if (!ex_lock.is_locked()) {
                std::cerr << "Error: Failed to acquire exclusive index lock: " << lock_path << "\n";
                return 1;
            }
            IndexData prev;
            bool has_prev = load_index(idx_path, canonical_root, prev);
            bool dirty = false;
            sync_index(cfg.root_dir, root_canon, canonical_root, cfg.include_all,
                       has_prev ? &prev : nullptr, idx, scanned_files, skipped_errors, dirty);
            if (dirty || !has_prev) {
                index_persisted = save_index(idx_path, idx);
                index_status = has_prev ? "synced" : "rebuilt";
            } else {
                index_status = "cached";
            }
        }
    } else {
        // SyncMode::Rebuild
        fs::create_directories(idx_dir, ec);
        FileLockGuard lock(lock_path, false);
        if (!lock.is_locked()) {
            std::cerr << "Error: Failed to acquire exclusive index lock: " << lock_path << "\n";
            return 1;
        }
        bool dirty = false;
        sync_index(cfg.root_dir, root_canon, canonical_root, cfg.include_all, nullptr, idx,
                   scanned_files, skipped_errors, dirty);
        index_persisted = save_index(idx_path, idx);
        index_status = "rebuilt";
    }

    if (cfg.list_projects) {
        emit_projects_list(idx, cfg, index_status);
        return 0;
    }

    if (cfg.show_manifest) {
        emit_manifest(idx, cfg, index_status);
        return 0;
    }

    if (cfg.show_stats) {
        uint64_t idx_bytes = 0;
        int64_t mtime = 0;
        (void)stat_fingerprint(idx_path, mtime, idx_bytes);
        int sup_docs = 0, briefs = 0, digests = 0;
        for (const auto& d : idx.docs) {
            if (d.is_superseded) ++sup_docs;
            if (d.tier == DocTier::Brief) ++briefs;
            if (d.tier == DocTier::Digest) ++digests;
        }
        auto summaries = build_project_summaries(idx);
        if (cfg.format == OutputFormat::Json || cfg.format == OutputFormat::Jsonl) {
            std::ostringstream proj_oss;
            proj_oss << "[";
            bool first = true;
            for (const auto& [slug, ps] : summaries) {
                if (!first) proj_oss << ",";
                first = false;
                proj_oss << "\"" << json_escape(slug) << "\"";
            }
            proj_oss << "]";
            std::cout << "{\"index_path\":\"" << json_escape(idx_path.generic_string())
                      << "\",\"index_status\":\"" << index_status
                      << "\",\"index_persisted\":" << (index_persisted ? "true" : "false")
                      << ",\"index_bytes\":" << idx_bytes
                      << ",\"last_full_sync\":" << idx.last_full_sync
                      << ",\"files\":" << idx.files.size()
                      << ",\"docs\":" << idx.docs.size()
                      << ",\"briefs\":" << briefs
                      << ",\"digests\":" << digests
                      << ",\"superseded_docs\":" << sup_docs
                      << ",\"vocab_terms\":" << idx.postings.size()
                      << ",\"avg_doc_len\":" << idx.avg_doc_len
                      << ",\"projects\":" << proj_oss.str() << "}\n";
        } else {
            std::cout << "Index Path:     " << idx_path.generic_string() << "\n"
                      << "Index Status:   " << index_status << "\n"
                      << "Index Size:     " << idx_bytes << " bytes\n"
                      << "Last Full Sync: " << idx.last_full_sync << "\n"
                      << "Indexed Files:  " << idx.files.size() << "\n"
                      << "Indexed Docs:   " << idx.docs.size()
                      << " (briefs: " << briefs << ", digests: " << digests
                      << ", superseded: " << sup_docs << ")\n"
                      << "Vocab Terms:    " << idx.postings.size() << "\n"
                      << "Projects:       " << summaries.size() << "\n";
        }
        return 0;
    }

    const ParsedQuery pq = parse_query(cfg.query);
    auto matches = execute_query(idx, pq, cfg);
    emit_output(cfg, matches, scanned_files, skipped_errors, index_status, idx.last_full_sync,
                index_persisted);
    return 0;
}
