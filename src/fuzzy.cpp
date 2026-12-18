#include "mpvx/fuzzy.hpp"

#include <algorithm>
#include <climits>
#include <cstdint>

namespace mpvx {

namespace {

using namespace fuzzy;

enum class CharClass : uint8_t { White, NonWord, Delimiter, Lower, Upper, Letter, Number };

[[nodiscard]] constexpr std::array<uint8_t, 256> make_lower_table() noexcept {
    std::array<uint8_t, 256> t{};
    for (std::size_t i = 0; i < 256; ++i) {
        t[i] = static_cast<uint8_t>((i >= 'A' && i <= 'Z') ? (i | 0x20) : i);
    }
    return t;
}

[[nodiscard]] constexpr std::array<CharClass, 256> make_class_table() noexcept {
    std::array<CharClass, 256> t{};
    for (std::size_t i = 0; i < 256; ++i) {
        const auto c = static_cast<unsigned char>(i);
        if (c >= 'a' && c <= 'z') t[i] = CharClass::Lower;
        else if (c >= 'A' && c <= 'Z') t[i] = CharClass::Upper;
        else if (c >= '0' && c <= '9') t[i] = CharClass::Number;
        else if (c >= 0x80) t[i] = CharClass::Letter;  // UTF-8 bytes: part of some word
        else if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f') t[i] = CharClass::White;
        else if (c == '/' || c == '_' || c == '-' || c == '.' || c == ',' || c == ':' || c == ';' || c == '|')
            t[i] = CharClass::Delimiter;
        else t[i] = CharClass::NonWord;
    }
    return t;
}

constexpr std::array<uint8_t, 256> kLower = make_lower_table();
constexpr std::array<CharClass, 256> kClass = make_class_table();

[[nodiscard]] constexpr bool is_word(CharClass c) noexcept { return c > CharClass::Delimiter; }

// Bonus for matching a character of class `cur` that follows one of class `prev` (fzf).
[[nodiscard]] constexpr int bonus_for(CharClass prev, CharClass cur) noexcept {
    if (is_word(cur)) {
        switch (prev) {
        case CharClass::White: return kBonusBoundaryWhite;
        case CharClass::Delimiter: return kBonusBoundaryDelimiter;
        case CharClass::NonWord: return kBonusBoundary;
        case CharClass::Lower:
        case CharClass::Upper:
        case CharClass::Letter:
        case CharClass::Number:
            break;
        }
    }
    if ((prev == CharClass::Lower && cur == CharClass::Upper) ||
        (prev != CharClass::Number && cur == CharClass::Number)) {
        return kBonusCamel123;
    }
    if (cur == CharClass::NonWord || cur == CharClass::Delimiter) return kBonusNonWord;
    if (cur == CharClass::White) return kBonusBoundaryWhite;
    return 0;
}

[[nodiscard]] constexpr std::array<std::array<int8_t, 7>, 7> make_bonus_matrix() noexcept {
    std::array<std::array<int8_t, 7>, 7> m{};
    for (std::size_t p = 0; p < 7; ++p) {
        for (std::size_t c = 0; c < 7; ++c) {
            m[p][c] = static_cast<int8_t>(bonus_for(static_cast<CharClass>(p), static_cast<CharClass>(c)));
        }
    }
    return m;
}

constexpr auto kBonusMatrix = make_bonus_matrix();

[[nodiscard]] constexpr bool is_continuation(unsigned char c) noexcept { return (c & 0xC0) == 0x80; }

constexpr int kNeg = INT_MIN / 4;

// Reused DP rows; scoring runs on the library worker, one call at a time per thread.
struct Scratch {
    std::vector<int> prev_score, cur_score;
    std::vector<int16_t> prev_chunk, cur_chunk;
    std::vector<int8_t> bonus;
    std::array<std::size_t, kMaxTokenBytes> first{};
    std::array<std::size_t, kMaxTokenBytes> last{};
};

Scratch& scratch() {
    thread_local Scratch s;
    return s;
}

} // namespace

std::optional<int> fuzzy_score_token(std::string_view token, std::string_view text) noexcept {
    if (token.size() > kMaxTokenBytes) token = token.substr(0, kMaxTokenBytes);
    const std::size_t m = token.size();
    const std::size_t n = text.size();
    if (m == 0) return 0;
    if (m > n) return std::nullopt;
    const auto* t = reinterpret_cast<const unsigned char*>(text.data());
    const auto* p = reinterpret_cast<const unsigned char*>(token.data());
    Scratch& s = scratch();

    // Forward greedy pass: the earliest position each token byte can take. Rejects non-matches
    // in one scan, before any allocation.
    {
        std::size_t j = 0;
        for (std::size_t i = 0; i < m; ++i) {
            while (j < n && kLower[t[j]] != p[i]) ++j;
            if (j == n) return std::nullopt;
            s.first[i] = j++;
        }
    }
    // Backward greedy pass: the latest position each token byte can take.
    {
        std::size_t j = n;
        for (std::size_t i = m; i-- > 0;) {
            do {
                --j;
            } while (kLower[t[j]] != p[i]);  // the forward pass proved a match exists
            s.last[i] = j;
        }
    }

    // The DP works on [lo, hi]; index k = position - lo.
    const std::size_t lo = s.first[0];
    const std::size_t hi = s.last[m - 1];
    const std::size_t w = hi - lo + 1;
    if (s.prev_score.size() < w + 1) {
        s.prev_score.resize(w + 1);
        s.cur_score.resize(w + 1);
        s.prev_chunk.resize(w + 1);
        s.cur_chunk.resize(w + 1);
        s.bonus.resize(w + 1);
    }
    CharClass prev_class = lo == 0 ? CharClass::White : kClass[t[lo - 1]];
    for (std::size_t k = 0; k < w; ++k) {
        const CharClass c = kClass[t[lo + k]];
        s.bonus[k] = kBonusMatrix[static_cast<std::size_t>(prev_class)][static_cast<std::size_t>(c)];
        prev_class = c;
    }

    int* prev = s.prev_score.data();
    int* cur = s.cur_score.data();
    int16_t* prev_cb = s.prev_chunk.data();
    int16_t* cur_cb = s.cur_chunk.data();

    // Row 0: the first token byte anywhere in its range; no leading-gap penalty.
    std::size_t prev_lo = s.first[0] - lo;
    std::size_t prev_hi = s.last[0] - lo;
    for (std::size_t k = prev_lo; k <= prev_hi; ++k) {
        if (kLower[t[lo + k]] == p[0]) {
            const int b = s.bonus[k];
            prev[k] = kScoreMatch + b * kBonusFirstCharMultiplier;
            prev_cb[k] = static_cast<int16_t>(b);
        } else {
            prev[k] = kNeg;
        }
    }

    for (std::size_t i = 1; i < m; ++i) {
        const std::size_t row_lo = s.first[i] - lo;
        const std::size_t row_hi = s.last[i] - lo;
        const unsigned char pc = p[i];
        const bool cont = is_continuation(pc);
        auto prev_at = [&](std::size_t k) { return (k >= prev_lo && k <= prev_hi) ? prev[k] : kNeg; };
        // gap(k) = best prev[q] + penalty(k - q - 1) over q <= k - 2 (at least one skipped
        // byte), kept incrementally: gap(k) = max(prev[k-2] + start, gap(k-1) + extension).
        // row_lo > prev_lo, so starting at min(row_lo, prev_lo + 2) covers every q.
        int gap = kNeg;
        for (std::size_t k = std::min(row_lo, prev_lo + 2); k <= row_hi; ++k) {
            if (k >= prev_lo + 2) {
                const int from = prev_at(k - 2);
                gap = std::max(from > kNeg ? from + kGapStart : kNeg, gap > kNeg ? gap + kGapExtension : kNeg);
            }
            if (k < row_lo) continue;
            if (kLower[t[lo + k]] != pc) {
                cur[k] = kNeg;
                continue;
            }
            const int diag = k >= 1 ? prev_at(k - 1) : kNeg;
            if (cont) {
                // A UTF-8 continuation byte only extends its lead byte's match; it scores nothing.
                cur[k] = diag;
                cur_cb[k] = diag > kNeg ? prev_cb[k - 1] : int16_t{0};
                continue;
            }
            const int b = s.bonus[k];
            int best = kNeg;
            int16_t best_cb = 0;
            if (diag > kNeg) {
                const int16_t cb = prev_cb[k - 1];
                best = diag + kScoreMatch + std::max({b, static_cast<int>(cb), kBonusConsecutive});
                best_cb = (b >= kBonusBoundary && b > cb) ? static_cast<int16_t>(b) : cb;
            }
            if (gap > kNeg) {
                const int via_gap = gap + kScoreMatch + b;
                if (via_gap > best) {
                    best = via_gap;
                    best_cb = static_cast<int16_t>(b);
                }
            }
            cur[k] = best;
            cur_cb[k] = best_cb;
        }
        std::swap(prev, cur);
        std::swap(prev_cb, cur_cb);
        prev_lo = row_lo;
        prev_hi = row_hi;
    }

    int best = kNeg;
    for (std::size_t k = prev_lo; k <= prev_hi; ++k) best = std::max(best, prev[k]);
    if (best <= kNeg) return std::nullopt;

    // Quality floor: a scattered alignment (gaps eating the per-character score) is noise.
    std::size_t chars = 0;
    for (std::size_t i = 0; i < m; ++i) {
        if (!is_continuation(p[i])) ++chars;
    }
    if (chars >= 2 && best < static_cast<int>(chars) * kScoreMatch) return std::nullopt;
    return best;
}

FuzzyQuery::FuzzyQuery(std::string_view query) {
    std::size_t i = 0;
    while (i < query.size()) {
        while (i < query.size() && kClass[static_cast<unsigned char>(query[i])] == CharClass::White) ++i;
        const std::size_t start = i;
        while (i < query.size() && kClass[static_cast<unsigned char>(query[i])] != CharClass::White) ++i;
        if (i == start) continue;
        std::string tok(query.substr(start, std::min(i - start, kMaxTokenBytes)));
        // Don't cut a UTF-8 character in half at the length cap.
        while (!tok.empty() && i - start > kMaxTokenBytes && is_continuation(static_cast<unsigned char>(tok.back()))) {
            tok.pop_back();
        }
        if (!tok.empty() && i - start > kMaxTokenBytes && static_cast<unsigned char>(tok.back()) >= 0xC0) tok.pop_back();
        for (char& c : tok) c = static_cast<char>(kLower[static_cast<unsigned char>(c)]);
        if (!tok.empty()) tokens_.push_back(std::move(tok));
    }
}

std::optional<int> FuzzyQuery::match(std::span<const std::string_view> primary, std::string_view context) const noexcept {
    if (tokens_.empty()) return 0;
    int total = 0;
    bool primary_hit = false;
    for (const std::string& tok : tokens_) {
        std::optional<int> best;
        for (const std::string_view field : primary) {
            if (auto sc = fuzzy_score_token(tok, field); sc && (!best || *sc > *best)) best = sc;
        }
        if (best) primary_hit = true;
        if (!context.empty()) {
            if (auto sc = fuzzy_score_token(tok, context)) {
                const int discounted = *sc / kContextDivisor;
                if (!best || discounted > *best) best = discounted;
            }
        }
        if (!best) return std::nullopt;
        total += *best;
    }
    if (!primary_hit) return std::nullopt;
    return total;
}

} // namespace mpvx
