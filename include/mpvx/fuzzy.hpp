#pragma once

// Fuzzy matching for the library search (docs/video-picker-ui-spec.md §8.5).
//
// The scorer follows fzf's "v2" algorithm: a token matches when its characters appear in the
// text in order (case-insensitive), and the score rewards matches that start words, follow
// separators or camelCase humps, and run consecutively, while gaps cost points. An optimal
// alignment is found with an affine-gap dynamic program, restricted to the window between the
// earliest and latest positions each token character can occupy, so typical filenames score in
// a few hundred operations and non-matches are rejected by one linear scan.

#include <array>
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx {

namespace fuzzy {
inline constexpr int kScoreMatch = 16;
inline constexpr int kGapStart = -3;
inline constexpr int kGapExtension = -1;
inline constexpr int kBonusBoundary = kScoreMatch / 2;           // after punctuation
inline constexpr int kBonusBoundaryWhite = kBonusBoundary + 2;   // after whitespace / at start
inline constexpr int kBonusBoundaryDelimiter = kBonusBoundary + 1;  // after / _ - . , : ; |
inline constexpr int kBonusNonWord = kScoreMatch / 2;
inline constexpr int kBonusCamel123 = kBonusBoundary - 1;        // aB, a1
inline constexpr int kBonusConsecutive = -(kGapStart + kGapExtension);
inline constexpr int kBonusFirstCharMultiplier = 2;
// Tokens longer than this are cut (the DP is O(token × window)).
inline constexpr std::size_t kMaxTokenBytes = 64;
// Context fields (where an item lives) count for less than its own names.
inline constexpr int kContextDivisor = 2;
} // namespace fuzzy

// Scores one token against `text`. `token` must already be lowercase (FuzzyQuery does this);
// `text` is matched case-insensitively (ASCII; other bytes exactly, a UTF-8 character only as a
// whole). nullopt if the token is not a subsequence of the text, or if the best alignment is
// so scattered that it averages under one plain match per character.
[[nodiscard]] std::optional<int> fuzzy_score_token(std::string_view token, std::string_view text) noexcept;

// A search query: whitespace-separated tokens, all of which must match (fzf's extended mode).
class FuzzyQuery {
public:
    FuzzyQuery() = default;
    explicit FuzzyQuery(std::string_view query);

    [[nodiscard]] bool empty() const noexcept { return tokens_.empty(); }
    [[nodiscard]] std::span<const std::string> tokens() const noexcept { return tokens_; }

    // Scores an item: each token takes its best score over the item's own names (`primary`) and,
    // at a discount, over `context` (e.g. the folders it sits in). Every token must match
    // somewhere, and at least one must match a primary name, so a folder's name alone never
    // makes all of its files "match". nullopt if the item doesn't match; an empty query
    // matches everything with score 0.
    [[nodiscard]] std::optional<int> match(std::span<const std::string_view> primary,
                                           std::string_view context = {}) const noexcept;
    [[nodiscard]] std::optional<int> match(std::initializer_list<std::string_view> primary,
                                           std::string_view context = {}) const noexcept {
        return match(std::span<const std::string_view>(primary.begin(), primary.size()), context);
    }

private:
    std::vector<std::string> tokens_;
};

} // namespace mpvx
