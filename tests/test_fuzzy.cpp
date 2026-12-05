#include "mpvx/fuzzy.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using mpvx::FuzzyQuery;
using mpvx::fuzzy_score_token;

namespace {

int score_of(std::string_view token, std::string_view text) {
    const auto s = fuzzy_score_token(token, text);
    REQUIRE(s.has_value());
    return *s;
}

// --- Brute-force reference: every alignment, scored by the same rules -------------------------

enum class Cls { White, NonWord, Delimiter, Lower, Upper, Letter, Number };

Cls cls(unsigned char c) {
    if (c >= 'a' && c <= 'z') return Cls::Lower;
    if (c >= 'A' && c <= 'Z') return Cls::Upper;
    if (c >= '0' && c <= '9') return Cls::Number;
    if (c >= 0x80) return Cls::Letter;
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f') return Cls::White;
    if (std::string_view("/_-.,:;|").find(static_cast<char>(c)) != std::string_view::npos) return Cls::Delimiter;
    return Cls::NonWord;
}

int bonus_at(std::string_view text, std::size_t j) {
    using namespace mpvx::fuzzy;
    const Cls prev = j == 0 ? Cls::White : cls(static_cast<unsigned char>(text[j - 1]));
    const Cls cur = cls(static_cast<unsigned char>(text[j]));
    const bool word = cur > Cls::Delimiter;
    if (word && prev == Cls::White) return kBonusBoundaryWhite;
    if (word && prev == Cls::Delimiter) return kBonusBoundaryDelimiter;
    if (word && prev == Cls::NonWord) return kBonusBoundary;
    if ((prev == Cls::Lower && cur == Cls::Upper) || (prev != Cls::Number && cur == Cls::Number)) return kBonusCamel123;
    if (cur == Cls::NonWord || cur == Cls::Delimiter) return kBonusNonWord;
    if (cur == Cls::White) return kBonusBoundaryWhite;
    return 0;
}

char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c | 0x20) : c; }
bool cont(char c) { return (static_cast<unsigned char>(c) & 0xC0) == 0x80; }

void brute(std::string_view tok, std::string_view text, std::size_t i, std::size_t from, int score, int prev_pos,
           int chunk, int& best) {
    using namespace mpvx::fuzzy;
    if (i == tok.size()) {
        best = std::max(best, score);
        return;
    }
    for (std::size_t j = from; j < text.size(); ++j) {
        if (lower(text[j]) != tok[i]) continue;
        const int b = bonus_at(text, j);
        if (i == 0) {
            brute(tok, text, 1, j + 1, kScoreMatch + b * kBonusFirstCharMultiplier, static_cast<int>(j), b, best);
            continue;
        }
        const bool consecutive = static_cast<int>(j) == prev_pos + 1;
        if (cont(tok[i])) {
            if (consecutive) brute(tok, text, i + 1, j + 1, score, static_cast<int>(j), chunk, best);
            continue;
        }
        if (consecutive) {
            const int add = kScoreMatch + std::max({b, chunk, kBonusConsecutive});
            const int nc = (b >= kBonusBoundary && b > chunk) ? b : chunk;
            brute(tok, text, i + 1, j + 1, score + add, static_cast<int>(j), nc, best);
        } else {
            const int gap = static_cast<int>(j) - prev_pos - 1;
            const int pen = kGapStart + (gap - 1) * kGapExtension;
            brute(tok, text, i + 1, j + 1, score + pen + kScoreMatch + b, static_cast<int>(j), b, best);
        }
    }
}

std::optional<int> reference(std::string_view tok, std::string_view text) {
    int best = INT_MIN;
    brute(tok, text, 0, 0, 0, -1, 0, best);
    if (best == INT_MIN) return std::nullopt;
    return best;
}

int floor_of(std::string_view tok) {
    int chars = 0;
    for (char c : tok) chars += cont(c) ? 0 : 1;
    return chars >= 2 ? chars * mpvx::fuzzy::kScoreMatch : INT_MIN;
}

} // namespace

TEST_CASE("Fuzzy: a token matches when its characters appear in order", "[fuzzy]") {
    REQUIRE(fuzzy_score_token("intrstlr", "Interstellar.2014.1080p.mkv"));
    REQUIRE(fuzzy_score_token("mtx", "The Matrix.mkv"));
    REQUIRE(fuzzy_score_token("s01e05", "Show.S01E05.mkv"));
    REQUIRE_FALSE(fuzzy_score_token("xyz", "The Matrix.mkv"));
    REQUIRE_FALSE(fuzzy_score_token("matrixx", "The Matrix.mkv"));
    REQUIRE_FALSE(fuzzy_score_token("abc", "ab"));
    REQUIRE(fuzzy_score_token("", "anything") == 0);
}

TEST_CASE("Fuzzy: matching ignores ASCII case in the text", "[fuzzy]") {
    REQUIRE(score_of("dune", "DUNE") == score_of("dune", "dune"));
    REQUIRE(score_of("dune", "Dune Part Two") > 0);
}

TEST_CASE("Fuzzy: word starts, runs and early matches outrank scattered ones", "[fuzzy]") {
    // Word start beats mid-word.
    REQUIRE(score_of("matrix", "Zz Matrix") > score_of("matrix", "Animatrix"));
    // After a delimiter beats mid-word.
    REQUIRE(score_of("max", "mad.max") > score_of("max", "madmaxx"));
    // A consecutive run beats the same letters spread out.
    REQUIRE(score_of("dune", "dune part two") > score_of("dune", "d u n e"));
    // Acronyms of word starts score well.
    REQUIRE(score_of("bbs", "Breaking Bad S01") > score_of("bbs", "bubbles"));
    // camelCase humps count as word starts.
    REQUIRE(score_of("ms", "myShow") > score_of("ms", "mishow"));
}

TEST_CASE("Fuzzy: badly scattered alignments are rejected", "[fuzzy]") {
    REQUIRE_FALSE(fuzzy_score_token("bbs", "abcbxyzsq"));
    REQUIRE_FALSE(fuzzy_score_token("movie", "mxxxxxxxoxxxxxxxvxxxxxxxixxxxxxxe"));
    // A single character always matches when present.
    REQUIRE(fuzzy_score_token("q", "abcbxyzsq"));
}

TEST_CASE("Fuzzy: UTF-8 characters match only as a whole", "[fuzzy]") {
    const std::string e_acute = "\xC3\xA9";          // é
    const std::string a_grave = "\xC3\xA0";          // à
    REQUIRE(fuzzy_score_token(e_acute, "Am" + e_acute + "lie"));
    REQUIRE_FALSE(fuzzy_score_token("e", e_acute));
    // The lead byte of à followed later by the trail byte of é is not "é".
    REQUIRE_FALSE(fuzzy_score_token(e_acute, a_grave + "x" + e_acute.substr(1)));
    REQUIRE(fuzzy_score_token("am" + e_acute + "l", "Am" + e_acute + "lie"));
}

TEST_CASE("Fuzzy: long texts and tokens are handled", "[fuzzy]") {
    std::string text(5000, 'x');
    text += "needle";
    REQUIRE(fuzzy_score_token("needle", text));
    const std::string long_tok(200, 'x');
    REQUIRE(fuzzy_score_token(long_tok, text));  // cut to kMaxTokenBytes
    REQUIRE_FALSE(fuzzy_score_token("needlez", text));
}

TEST_CASE("Fuzzy: the DP never beats the best alignment and stays close to it", "[fuzzy]") {
    // Small random texts over an alphabet that exercises every character class and UTF-8.
    const std::vector<std::string> alphabet{"a", "b", "A", "B", "1", " ", "_", ".", "(", "\xC3\xA9"};
    std::mt19937 rng(12345);
    auto random_text = [&](std::size_t n) {
        std::string s;
        for (std::size_t i = 0; i < n; ++i) s += alphabet[rng() % alphabet.size()];
        return s;
    };
    int exact = 0;
    int total = 0;
    for (int iter = 0; iter < 4000; ++iter) {
        const std::string text = random_text(1 + rng() % 9);
        std::string tok = random_text(1 + rng() % 3);
        for (char& c : tok) c = lower(c);
        const auto got = fuzzy_score_token(tok, text);
        const auto want = reference(tok, text);
        INFO("token=" << tok << " text=" << text);
        if (!want) {
            REQUIRE_FALSE(got);
            continue;
        }
        const int floor = floor_of(tok);
        const int slack = 3 * static_cast<int>(tok.size());
        if (got) {
            REQUIRE(*got <= *want);
            REQUIRE(*got >= *want - slack);
            REQUIRE(*got >= floor);
            ++total;
            if (*got == *want) ++exact;
        } else {
            REQUIRE(*want - slack < floor);
        }
    }
    UNSCOPED_INFO("exact " << exact << " of " << total);
    // The chunk-bonus approximation (shared with fzf) rarely matters.
    REQUIRE(total > 500);
    REQUIRE(exact * 100 >= total * 95);
}

TEST_CASE("FuzzyQuery: whitespace splits tokens, all of which must match", "[fuzzy]") {
    const FuzzyQuery q("  Breaking   bad ");
    REQUIRE(q.tokens().size() == 2);
    REQUIRE(q.tokens()[0] == "breaking");
    REQUIRE(q.tokens()[1] == "bad");
    REQUIRE(q.match({"Breaking.Bad.S01E01.mkv"}));
    REQUIRE_FALSE(q.match({"Breaking.News.mkv"}));
    REQUIRE(FuzzyQuery("   ").empty());
    REQUIRE(FuzzyQuery().match({"x"}) == 0);
}

TEST_CASE("FuzzyQuery: tokens may match different fields", "[fuzzy]") {
    const FuzzyQuery q("frieren 05");
    REQUIRE(q.match({"Frieren", "05"}));
    REQUIRE(q.match({"Frieren - 05.mkv"}));
}

TEST_CASE("FuzzyQuery: context helps but can't match an item on its own", "[fuzzy]") {
    // A file "05.mkv" in folder "Frieren": "frieren 05" matches through the folder...
    REQUIRE(FuzzyQuery("frieren 05").match({"05.mkv"}, "Anime/Frieren"));
    // ...but the folder's name alone doesn't make every file in it a match.
    REQUIRE_FALSE(FuzzyQuery("frieren").match({"05.mkv"}, "Anime/Frieren"));
    // A context match counts for less than the same match on the item's own name.
    const auto own = FuzzyQuery("frieren 05").match({"Frieren 05.mkv"});
    const auto via_ctx = FuzzyQuery("frieren 05").match({"05.mkv"}, "Frieren");
    REQUIRE(own);
    REQUIRE(via_ctx);
    REQUIRE(*own > *via_ctx);
}
