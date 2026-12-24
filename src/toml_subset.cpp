#include "toml_subset.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <system_error>

// Single forward pass, no backtracking, no recursion (docs/configuration-ui-spec.md §7.2.1).
// Only Cursor::advance() moves the cursor; lookahead never moves it.

namespace mpvx::toml_subset {

namespace {

constexpr bool is_digit(int c) noexcept { return c >= '0' && c <= '9'; }
constexpr bool is_hex(int c) noexcept {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
constexpr bool is_bare(int c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || is_digit(c) || c == '_' || c == '-';
}
constexpr bool is_blank(int c) noexcept { return c == ' ' || c == '\t'; }
// TOML forbids U+0000..U+0008, U+000A..U+001F and U+007F in strings and comments.
constexpr bool is_forbidden_control(int c) noexcept { return (c >= 0 && c < 0x20 && c != '\t') || c == 0x7f; }

constexpr uint64_t fnv1a(uint64_t h, std::string_view s) noexcept {
    for (char ch : s) {
        h ^= static_cast<unsigned char>(ch);
        h *= 1099511628211ULL;
    }
    return h;
}

constexpr uint64_t key_hash(std::string_view section, std::string_view key) noexcept {
    return fnv1a(fnv1a(fnv1a(14695981039346656037ULL, section), "\x1f"), key);
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

Pos pos_of_offset(std::string_view in, std::size_t off) noexcept {
    Pos p;
    for (std::size_t i = 0; i < off && i < in.size(); ++i) {
        const auto c = static_cast<unsigned char>(in[i]);
        if (c == '\n') {
            ++p.line;
            p.column = 1;
        } else if ((c & 0xC0) != 0x80) {
            ++p.column;
        }
    }
    return p;
}

struct Cursor {
    const char* p;
    const char* end;
    const char* line_start;
    Pos pos;
    uint64_t steps{0};

    [[nodiscard]] bool eof() const noexcept { return p >= end; }
    [[nodiscard]] int peek(std::size_t off = 0) const noexcept {
        return off < static_cast<std::size_t>(end - p) ? static_cast<unsigned char>(p[off]) : -1;
    }
    void advance() noexcept {
        if (p >= end) return;
        const auto c = static_cast<unsigned char>(*p);
        ++steps;
        ++p;
        if (c == '\n') {
            ++pos.line;
            pos.column = 1;
            line_start = p;
        } else if ((c & 0xC0) != 0x80) {
            ++pos.column;
        }
    }
};

class Parser {
public:
    Parser(std::string_view in, Scratch& sc, SinkFn sink, void* ctx, std::vector<ConfigProblem>& probs,
           const Limits& lim)
        : c_{in.data(), in.data() + in.size(), in.data(), {}, 0}
        , sc_(sc)
        , sink_(sink)
        , ctx_(ctx)
        , probs_(probs)
        , lim_(lim)
        , first_problem_(probs.size()) {}

    void run() {
        while (!c_.eof() && !stopped_) {
            skip_blank();
            const int ch = c_.peek();
            if (ch < 0) break;
            if (ch == '\n') {
                c_.advance();
                continue;
            }
            if (ch == '\r') {
                if (c_.peek(1) == '\n') {
                    c_.advance();
                    c_.advance();
                } else {
                    fail(c_.pos, "bare carriage return");
                    recover();
                }
                continue;
            }
            if (ch == '#') {
                stmt_line_ = c_.pos.line;
                if (!skip_comment()) recover();
                continue;
            }
            stmt_line_ = c_.pos.line;
            sc_.clear();
            bool ok = false;
            if (ch == '[') {
                ok = table_header();
            } else if (is_bare(ch)) {
                ok = key_value();
            } else if (ch == '"' || ch == '\'') {
                fail(c_.pos, "quoted keys are not supported");
            } else {
                fail(c_.pos, "expected a key or a [table] header");
            }
            if (!ok) recover();
        }
        if (!stopped_) check_duplicates();
        std::stable_sort(probs_.begin() + static_cast<std::ptrdiff_t>(first_problem_), probs_.end(),
                         [](const ConfigProblem& a, const ConfigProblem& b) {
                             return a.line != b.line ? a.line < b.line : a.column < b.column;
                         });
    }

    [[nodiscard]] uint64_t steps() const noexcept { return c_.steps; }

private:
    struct Seen {
        uint64_t hash;
        std::string_view section;
        std::string_view key;
        Pos pos;
        bool is_table;
    };

    // --- Problems & recovery ---

    bool fail(Pos p, std::string message, std::string key = {}) {
        if (stopped_) return false;
        if (probs_.size() - first_problem_ >= lim_.max_problems) {
            probs_.push_back({p.line, p.column, {}, "too many problems; the rest of the file was ignored",
                              Severity::Error});
            stopped_ = true;
            return false;
        }
        probs_.push_back({p.line, p.column, std::move(key), std::move(message), Severity::Error});
        return false;
    }

    // Lookahead (cursor does not move): does a statement start here?
    [[nodiscard]] bool looks_like_statement() {
        const int ch = c_.peek();
        if (ch == '[') return true;
        if (!is_bare(ch)) return false;
        std::size_t i = 0;
        while (is_bare(c_.peek(i))) ++i;
        while (is_blank(c_.peek(i))) ++i;
        c_.steps += i;
        return c_.peek(i) == '=';
    }

    [[nodiscard]] bool at_first_nonblank_of_line() {
        for (const char* q = c_.line_start; q < c_.p; ++q) {
            ++c_.steps;
            if (!is_blank(static_cast<unsigned char>(*q))) return false;
        }
        return true;
    }

    // Panic mode: skip to the next line whose first non-blank byte starts a statement. Lines
    // skipped here produce no further problems, so an unterminated array or string yields one
    // problem, and every valid statement after it still loads.
    void recover() {
        if (stopped_) return;
        if (c_.pos.line > stmt_line_ && at_first_nonblank_of_line() && looks_like_statement()) return;
        for (;;) {
            while (!c_.eof() && c_.peek() != '\n') c_.advance();
            if (c_.eof()) return;
            c_.advance();  // '\n'
            skip_blank();
            if (looks_like_statement()) return;
        }
    }

    // --- Lexical helpers ---

    void skip_blank() noexcept {
        while (is_blank(c_.peek())) c_.advance();
    }

    // At '#'. Leaves the cursor at the newline or EOF.
    bool skip_comment() {
        c_.advance();
        for (;;) {
            const int ch = c_.peek();
            if (ch < 0 || ch == '\n') return true;
            if (ch == '\r' && c_.peek(1) == '\n') return true;
            if (is_forbidden_control(ch)) return fail(c_.pos, "control character in comment");
            c_.advance();
        }
    }

    // After a statement: blanks, an optional comment, then a newline or EOF (not consumed).
    bool end_of_line() {
        skip_blank();
        if (c_.peek() == '#' && !skip_comment()) return false;
        const int ch = c_.peek();
        if (ch < 0 || ch == '\n' || (ch == '\r' && c_.peek(1) == '\n')) return true;
        return fail(c_.pos, "expected the end of the line");
    }

    // Inside arrays: blanks, newlines and comments.
    bool skip_array_space() {
        for (;;) {
            const int ch = c_.peek();
            if (is_blank(ch) || ch == '\n') {
                c_.advance();
            } else if (ch == '\r') {
                if (c_.peek(1) != '\n') return fail(c_.pos, "bare carriage return");
                c_.advance();
            } else if (ch == '#') {
                if (!skip_comment()) return false;
            } else {
                return true;
            }
        }
    }

    std::string_view bare_key() noexcept {
        const char* start = c_.p;
        while (is_bare(c_.peek())) c_.advance();
        return {start, static_cast<std::size_t>(c_.p - start)};
    }

    // --- Statements ---

    bool table_header() {
        const Pos p = c_.pos;
        c_.advance();  // '['
        if (c_.peek() == '[') return fail(p, "arrays of tables are not supported");
        skip_blank();
        const Pos np = c_.pos;
        const std::string_view name = bare_key();
        if (name.empty()) {
            if (c_.peek() == '"' || c_.peek() == '\'') return fail(c_.pos, "quoted keys are not supported");
            return fail(c_.pos, "expected a table name");
        }
        if (name.size() > lim_.max_key_bytes) return fail(np, "table name is too long");
        skip_blank();
        if (c_.peek() == '.') return fail(c_.pos, "dotted keys are not supported");
        if (c_.peek() != ']') return fail(c_.pos, "expected ']'");
        c_.advance();
        section_ = name;
        if (!end_of_line()) return false;
        seen_.push_back({key_hash({}, name), {}, name, p, true});
        return true;
    }

    bool key_value() {
        const Pos kp = c_.pos;
        const std::string_view key = bare_key();
        if (key.size() > lim_.max_key_bytes) return fail(kp, "key is too long");
        skip_blank();
        if (c_.peek() == '.') return fail(c_.pos, "dotted keys are not supported");
        if (c_.peek() != '=') return fail(c_.pos, "expected '=' after the key");
        c_.advance();
        skip_blank();
        const char* vstart = c_.p;
        Value v{false};
        if (!value(v)) return false;
        const std::string_view raw{vstart, static_cast<std::size_t>(c_.p - vstart)};
        if (!end_of_line()) return false;
        seen_.push_back({key_hash(section_, key), section_, key, kp, false});
        sink_(ctx_, Entry{section_, key, raw, v, kp});
        return true;
    }

    // --- Values ---

    bool value(Value& out) {
        const int ch = c_.peek();
        if (ch == '"') {
            StrRef r;
            if (!basic_string(r)) return false;
            out = r;
            return true;
        }
        if (ch == '[') return array(out);
        if (ch == 't' || ch == 'f') return boolean(out);
        if (ch == '+' || ch == '-' || is_digit(ch)) return number(out);
        if (ch == '\'') return fail(c_.pos, "literal strings are not supported; use \"...\"");
        if (ch == '{') return fail(c_.pos, "inline tables are not supported");
        if (ch < 0 || ch == '\n' || ch == '\r' || ch == '#') return fail(c_.pos, "expected a value");
        return fail(c_.pos, "invalid value");
    }

    bool basic_string(StrRef& out) {
        const Pos sp = c_.pos;
        c_.advance();  // opening quote
        if (c_.peek() == '"' && c_.peek(1) == '"') return fail(sp, "multi-line strings are not supported");
        const auto off = static_cast<uint32_t>(sc_.text.size());
        for (;;) {
            const int ch = c_.peek();
            if (ch < 0 || ch == '\n' || ch == '\r') return fail(sp, "unterminated string");
            if (ch == '"') {
                c_.advance();
                break;
            }
            if (ch == '\\') {
                const Pos ep = c_.pos;
                c_.advance();
                const int e = c_.peek();
                if (e == '"' || e == '\\') {
                    sc_.text.push_back(static_cast<char>(e));
                    c_.advance();
                } else if (e == 'n') {
                    sc_.text.push_back('\n');
                    c_.advance();
                } else if (e == 't') {
                    sc_.text.push_back('\t');
                    c_.advance();
                } else if (e == 'u') {
                    c_.advance();
                    uint32_t cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        const int h = c_.peek();
                        if (!is_hex(h)) return fail(ep, "invalid \\u escape: expected 4 hex digits");
                        cp = cp * 16 + static_cast<uint32_t>(is_digit(h) ? h - '0' : (h | 0x20) - 'a' + 10);
                        c_.advance();
                    }
                    if (cp >= 0xD800 && cp <= 0xDFFF) return fail(ep, "invalid \\u escape: surrogate code point");
                    append_utf8(sc_.text, cp);
                } else {
                    return fail(ep, "unsupported escape sequence");
                }
            } else if (is_forbidden_control(ch)) {
                return fail(c_.pos, "control character in string");
            } else {
                sc_.text.push_back(static_cast<char>(ch));
                c_.advance();
            }
            if (sc_.text.size() - off > lim_.max_string_bytes) return fail(sp, "string is too long");
        }
        out = {off, static_cast<uint32_t>(sc_.text.size() - off)};
        return true;
    }

    bool array(Value& out) {
        const Pos ap = c_.pos;
        c_.advance();  // '['
        const auto first = static_cast<uint32_t>(sc_.list.size());
        uint32_t count = 0;
        for (;;) {
            if (!skip_array_space()) return false;
            int ch = c_.peek();
            if (ch == ']') {
                c_.advance();
                break;
            }
            if (ch < 0) return fail(ap, "unterminated array");
            if (ch != '"') {
                if (ch == '[') return fail(c_.pos, "nested arrays are not supported");
                return fail(c_.pos, "arrays may only contain strings");
            }
            StrRef r;
            if (!basic_string(r)) return false;
            if (count == lim_.max_array_items) return fail(ap, "array has too many items");
            sc_.list.push_back(r);
            ++count;
            if (!skip_array_space()) return false;
            ch = c_.peek();
            if (ch == ',') {
                c_.advance();
                continue;
            }
            if (ch == ']') {
                c_.advance();
                break;
            }
            if (ch < 0) return fail(ap, "unterminated array");
            return fail(c_.pos, "expected ',' or ']'");
        }
        out = StrList{first, count};
        return true;
    }

    bool boolean(Value& out) {
        const std::string_view rest{c_.p, static_cast<std::size_t>(c_.end - c_.p)};
        const Pos p = c_.pos;
        std::size_t n = 0;
        if (rest.starts_with("true")) {
            out = true;
            n = 4;
        } else if (rest.starts_with("false")) {
            out = false;
            n = 5;
        } else {
            return fail(p, "invalid value");
        }
        if (n < rest.size() && is_bare(static_cast<unsigned char>(rest[n]))) return fail(p, "invalid value");
        for (std::size_t i = 0; i < n; ++i) c_.advance();
        return true;
    }

    // TOML number grammar (subset: decimal integers and floats only).
    static bool scan_digits(std::string_view t, std::size_t& i) noexcept {
        if (i >= t.size() || !is_digit(t[i])) return false;
        ++i;
        while (i < t.size()) {
            if (is_digit(t[i])) {
                ++i;
            } else if (t[i] == '_' && i + 1 < t.size() && is_digit(t[i + 1])) {
                i += 2;
            } else {
                break;
            }
        }
        return true;
    }

    bool number(Value& out) {
        const Pos np = c_.pos;
        const char* start = c_.p;
        for (;;) {
            const int ch = c_.peek();
            if (ch < 0 || is_blank(ch) || ch == ',' || ch == ']' || ch == '#' || ch == '\n' || ch == '\r') break;
            c_.advance();
        }
        const std::string_view t{start, static_cast<std::size_t>(c_.p - start)};
        std::size_t i = 0;
        if (i < t.size() && (t[i] == '+' || t[i] == '-')) ++i;
        if (i >= t.size()) return fail(np, "invalid number");
        if (t[i] == '0') {
            ++i;
            if (i < t.size() && (is_digit(t[i]) || t[i] == '_')) return fail(np, "leading zeros are not allowed");
            if (i < t.size() && (t[i] == 'x' || t[i] == 'o' || t[i] == 'b'))
                return fail(np, "hexadecimal, octal and binary numbers are not supported");
        } else if (!scan_digits(t, i)) {
            return fail(np, "invalid value");
        }
        bool is_float = false;
        if (i < t.size() && t[i] == '.') {
            is_float = true;
            ++i;
            if (!scan_digits(t, i)) return fail(np, "invalid number: expected digits after '.'");
        }
        if (i < t.size() && (t[i] == 'e' || t[i] == 'E')) {
            is_float = true;
            ++i;
            if (i < t.size() && (t[i] == '+' || t[i] == '-')) ++i;
            if (!scan_digits(t, i)) return fail(np, "invalid number: expected an exponent");
        }
        if (i != t.size()) return fail(np, "invalid number");

        std::array<char, 64> buf{};
        std::size_t n = 0;
        for (const char ch : t) {
            if (ch == '_' || (n == 0 && ch == '+')) continue;
            if (n == buf.size()) return fail(np, "number is too long");
            buf[n++] = ch;
        }
        if (is_float) {
            double d = 0.0;
            const auto [ptr, ec] = std::from_chars(buf.data(), buf.data() + n, d, std::chars_format::general);
            if (ec != std::errc{} || ptr != buf.data() + n) return fail(np, "float is out of range");
            out = d;
        } else {
            int64_t v = 0;
            const auto [ptr, ec] = std::from_chars(buf.data(), buf.data() + n, v);
            if (ec != std::errc{} || ptr != buf.data() + n) return fail(np, "integer is out of range");
            out = v;
        }
        return true;
    }

    // A second definition of a table or of a section.key pair is invalid TOML. Reported as an
    // Error at the later definition; the later value still wins (the binder applied it last).
    void check_duplicates() {
        std::vector<uint32_t> order(seen_.size());
        for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
        std::ranges::sort(order, [&](uint32_t a, uint32_t b) {
            return seen_[a].hash != seen_[b].hash ? seen_[a].hash < seen_[b].hash : a < b;
        });
        for (std::size_t i = 1; i < order.size(); ++i) {
            const Seen& cur = seen_[order[i]];
            for (std::size_t j = i; j-- > 0;) {
                const Seen& prev = seen_[order[j]];
                if (prev.hash != cur.hash) break;
                if (prev.section == cur.section && prev.key == cur.key) {
                    const std::string full =
                        cur.section.empty() ? std::string(cur.key) : std::format("{}.{}", cur.section, cur.key);
                    fail(cur.pos,
                         cur.is_table ? std::format("table [{}] is defined twice (first on line {})", cur.key, prev.pos.line)
                                      : std::format("'{}' is defined twice (first on line {})", cur.key, prev.pos.line),
                         cur.is_table ? std::string(cur.key) : full);
                    break;
                }
            }
        }
    }

    Cursor c_;
    Scratch& sc_;
    SinkFn sink_;
    void* ctx_;
    std::vector<ConfigProblem>& probs_;
    const Limits& lim_;
    std::size_t first_problem_;
    std::string_view section_;
    uint32_t stmt_line_{1};
    bool stopped_{false};
    std::vector<Seen> seen_;
};

} // namespace

std::size_t first_invalid_utf8(std::string_view in) noexcept {
    const auto* s = reinterpret_cast<const unsigned char*>(in.data());
    const std::size_t n = in.size();
    std::size_t i = 0;
    while (i < n) {
        const unsigned char c = s[i];
        if (c < 0x80) {
            ++i;
            continue;
        }
        std::size_t len = 0;
        uint32_t cp = 0;
        uint32_t min = 0;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
            cp = c & 0x1F;
            min = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0F;
            min = 0x800;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            cp = c & 0x07;
            min = 0x10000;
        } else {
            return i;
        }
        if (i + len > n) return i;
        for (std::size_t k = 1; k < len; ++k) {
            if ((s[i + k] & 0xC0) != 0x80) return i;
            cp = (cp << 6) | (s[i + k] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return i;
        i += len;
    }
    return n;
}

// The reader refuses the whole file for one byte that isn't UTF-8, such as in the name of an old folder. Written like
// this, only that value is wrong.
void append_basic_string(std::string& out, std::string_view s) {
    out.push_back('"');
    std::size_t bad = first_invalid_utf8(s);
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char ch = s[i];
        if (i == bad) {
            out += "\xEF\xBF\xBD";
            bad = i + 1 + first_invalid_utf8(s.substr(i + 1));
            continue;
        }
        const auto c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (is_forbidden_control(c)) {
                    out += std::format("\\u{:04X}", static_cast<unsigned>(c));
                } else {
                    out.push_back(ch);
                }
        }
    }
    out.push_back('"');
}

void parse_raw(std::string_view input, Scratch& scratch, SinkFn sink, void* ctx, std::vector<ConfigProblem>& problems,
               const Limits& limits, Stats* stats) {
    scratch.clear();
    if (input.size() > limits.max_input_bytes) {
        problems.push_back({1, 1, {}, std::format("file is larger than {} KiB; defaults used", limits.max_input_bytes / 1024),
                            Severity::Error});
        return;
    }
    if (input.starts_with("\xEF\xBB\xBF")) input.remove_prefix(3);
    if (const std::size_t bad = first_invalid_utf8(input); bad != input.size()) {
        const Pos p = pos_of_offset(input, bad);
        problems.push_back({p.line, p.column, {}, "invalid UTF-8; defaults used", Severity::Error});
        return;
    }
    Parser parser(input, scratch, sink, ctx, problems, limits);
    parser.run();
    if (stats) stats->steps = parser.steps();
}

} // namespace mpvx::toml_subset
