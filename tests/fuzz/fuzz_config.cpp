// Fuzz target: the config file reader and writer (docs/configuration-ui-spec.md §7.2.2).
// Uses the libFuzzer signature so AFL++ (libAFLDriver.a) and the built-in driver can call it.

#include "fuzz_support.hpp"
#include "mpvx/config.hpp"
#include "toml_subset.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view in(reinterpret_cast<const char*>(data), size);

    // 0. Linear time, deterministically: cursor steps are bounded by the input size.
    {
        mpvx::toml_subset::Scratch scratch;
        std::vector<mpvx::ConfigProblem> problems;
        mpvx::toml_subset::Stats stats;
        mpvx::toml_subset::parse(in, scratch, [](const mpvx::toml_subset::Entry&) {}, problems, {}, &stats);
        FUZZ_ASSERT(stats.steps <= 4 * static_cast<uint64_t>(size) + 64);
    }

    // 1. Totality: never crashes, never throws; always yields a usable Config.
    const auto r1 = mpvx::parse_config(in);

    // 2. Validity: every field is inside its declared domain.
    FUZZ_ASSERT(mpvx::all_fields_valid(r1.config));

    // 3. Problems point into the input.
    for (const auto& p : r1.problems) FUZZ_ASSERT(mpvx::fuzz::pos_in_bounds(in, p));

    // 4. Canonical fixed point: what we write, we read back identically, without errors.
    const std::string s1 = mpvx::serialize_config(r1.config, r1.passthrough);
    const auto r2 = mpvx::parse_config(s1);
    FUZZ_ASSERT(!mpvx::has_errors_or_warnings(r2.problems));
    FUZZ_ASSERT(r2.config == r1.config);
    FUZZ_ASSERT(mpvx::serialize_config(r2.config, r2.passthrough) == s1);
    return 0;
}
