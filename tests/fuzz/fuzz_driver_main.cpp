// Built-in mutation driver (docs/configuration-ui-spec.md §7.2.2).
//
// GCC has no libFuzzer, so this driver gives every ctest run deterministic smoke fuzzing:
// it replays the seed corpus and every committed regression, then applies seeded random
// mutations. It is not coverage-guided; long campaigns use AFL++ (scripts/fuzz/run-afl.sh).
//
//   mpvx_fuzz_config --corpus DIR [--corpus DIR...] [--regressions DIR] [--dict FILE]
//                    [--iterations N] [--seed S] [--max-len BYTES]

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <print>
#include <random>
#include <string>
#include <string_view>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);

namespace {

using Bytes = std::vector<uint8_t>;

// The input being executed, saved by the crash handler.
const Bytes* g_current = nullptr;
char g_crash_path[256] = "fuzz-crash.bin";

extern "C" void on_crash(int sig) {
    if (g_current != nullptr) {
        const int fd = ::open(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            (void)!::write(fd, g_current->data(), g_current->size());
            ::close(fd);
        }
        constexpr char msg[] = "\n[fuzz] crashing input saved; see the path above\n";
        (void)!::write(2, msg, sizeof msg - 1);
        (void)!::write(2, g_crash_path, std::strlen(g_crash_path));
        (void)!::write(2, "\n", 1);
    }
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

void install_crash_handlers() {
    for (int sig : {SIGILL, SIGTRAP, SIGSEGV, SIGBUS, SIGFPE, SIGABRT}) ::signal(sig, on_crash);
}

Bytes read_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void load_dir(const std::filesystem::path& dir, std::vector<Bytes>& out, std::vector<std::string>& names) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return;
    std::vector<std::filesystem::path> files;
    for (const auto& e : std::filesystem::recursive_directory_iterator(dir, ec)) {
        if (!e.is_regular_file()) continue;
        const auto name = e.path().filename().string();
        if (name.starts_with('.') || e.path().extension() == ".md") continue;
        files.push_back(e.path());
    }
    std::ranges::sort(files);
    for (const auto& f : files) {
        out.push_back(read_file(f));
        names.push_back(f.string());
    }
}

// AFL dictionary format: name="value" with \", \\ and \xNN escapes; # comments.
std::vector<Bytes> load_dict(const std::filesystem::path& p) {
    std::vector<Bytes> out;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
        const auto q = line.find('"');
        const auto e = line.rfind('"');
        if (line.empty() || line[0] == '#' || q == std::string::npos || e <= q) continue;
        Bytes tok;
        for (std::size_t i = q + 1; i < e; ++i) {
            if (line[i] == '\\' && i + 1 < e) {
                if (line[i + 1] == 'x' && i + 3 < e) {
                    tok.push_back(static_cast<uint8_t>(std::stoi(line.substr(i + 2, 2), nullptr, 16)));
                    i += 3;
                } else {
                    tok.push_back(static_cast<uint8_t>(line[i + 1]));
                    ++i;
                }
            } else {
                tok.push_back(static_cast<uint8_t>(line[i]));
            }
        }
        if (!tok.empty()) out.push_back(std::move(tok));
    }
    return out;
}

class Mutator {
public:
    Mutator(uint64_t seed, std::size_t max_len, std::vector<Bytes> dict)
        : rng_(seed)
        , max_len_(max_len)
        , dict_(std::move(dict)) {}

    Bytes mutate(const Bytes& base, const std::vector<Bytes>& corpus) {
        Bytes b = base;
        const int rounds = 1 + static_cast<int>(below(4));
        for (int r = 0; r < rounds; ++r) apply_one(b, corpus);
        if (b.size() > max_len_) b.resize(max_len_);
        return b;
    }

    std::size_t below(std::size_t n) { return n == 0 ? 0 : std::uniform_int_distribution<std::size_t>(0, n - 1)(rng_); }

private:
    static constexpr uint8_t kInteresting[] = {0x00, 0x7f, 0x80, 0xff, '"', '\\', '\n', '\r', '[', ']', '=', '#', ','};

    void apply_one(Bytes& b, const std::vector<Bytes>& corpus) {
        switch (below(9)) {
            case 0:  // bit flip
                if (!b.empty()) b[below(b.size())] ^= static_cast<uint8_t>(1u << below(8));
                break;
            case 1:  // interesting byte
                if (!b.empty()) b[below(b.size())] = kInteresting[below(sizeof kInteresting)];
                else b.push_back(kInteresting[below(sizeof kInteresting)]);
                break;
            case 2:  // insert a dictionary token
                if (!dict_.empty()) {
                    const Bytes& t = dict_[below(dict_.size())];
                    b.insert(b.begin() + static_cast<std::ptrdiff_t>(below(b.size() + 1)), t.begin(), t.end());
                }
                break;
            case 3: {  // delete a range
                if (b.empty()) break;
                const std::size_t at = below(b.size());
                const std::size_t len = 1 + below(std::min<std::size_t>(64, b.size() - at));
                b.erase(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + len));
                break;
            }
            case 4: {  // duplicate a range
                if (b.empty()) break;
                const std::size_t at = below(b.size());
                const std::size_t len = 1 + below(std::min<std::size_t>(128, b.size() - at));
                const Bytes chunk(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + len));
                b.insert(b.begin() + static_cast<std::ptrdiff_t>(below(b.size() + 1)), chunk.begin(), chunk.end());
                break;
            }
            case 5: {  // swap two bytes
                if (b.size() < 2) break;
                std::swap(b[below(b.size())], b[below(b.size())]);
                break;
            }
            case 6: {  // splice with another corpus file
                if (corpus.empty()) break;
                const Bytes& o = corpus[below(corpus.size())];
                const std::size_t cut = below(b.size() + 1);
                const std::size_t from = below(o.size() + 1);
                b.resize(cut);
                b.insert(b.end(), o.begin() + static_cast<std::ptrdiff_t>(from), o.end());
                break;
            }
            case 7:  // truncate
                if (!b.empty()) b.resize(below(b.size()));
                break;
            case 8: {  // repeat a range to push sizes toward the 256 KiB limit
                if (b.empty()) break;
                const std::size_t at = below(b.size());
                const std::size_t len = 1 + below(std::min<std::size_t>(256, b.size() - at));
                const Bytes chunk(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + len));
                const std::size_t times = 1 + below(below(48) == 0 ? 4096 : 16);  // rarely near the limit
                for (std::size_t t = 0; t < times && b.size() < max_len_; ++t) b.insert(b.end(), chunk.begin(), chunk.end());
                break;
            }
        }
    }

    std::mt19937_64 rng_;
    std::size_t max_len_;
    std::vector<Bytes> dict_;
};

void run(const Bytes& b) {
    g_current = &b;
    LLVMFuzzerTestOneInput(b.data(), b.size());
    g_current = nullptr;
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::filesystem::path> corpus_dirs;
    std::filesystem::path regressions;
    std::filesystem::path dict_path;
    uint64_t iterations = 10000;
    uint64_t seed = 1;
    std::size_t max_len = 300 * 1024;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::println(stderr, "missing value for {}", a);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--corpus") corpus_dirs.emplace_back(next());
        else if (a == "--regressions") regressions = next();
        else if (a == "--dict") dict_path = next();
        else if (a == "--iterations") iterations = std::stoull(next());
        else if (a == "--seed") seed = std::stoull(next());
        else if (a == "--max-len") max_len = std::stoull(next());
        else {
            std::println(stderr, "unknown argument {}", a);
            return 2;
        }
    }

    install_crash_handlers();
    std::snprintf(g_crash_path, sizeof g_crash_path, "fuzz-crash-seed%llu.bin", static_cast<unsigned long long>(seed));

    std::vector<Bytes> corpus;
    std::vector<std::string> names;
    for (const auto& d : corpus_dirs) load_dir(d, corpus, names);
    const std::size_t seeds = corpus.size();
    std::vector<Bytes> replay;
    std::vector<std::string> replay_names;
    load_dir(regressions, replay, replay_names);

    const auto t0 = std::chrono::steady_clock::now();
    for (const Bytes& b : corpus) run(b);
    for (const Bytes& b : replay) run(b);
    if (corpus.empty()) corpus.push_back({});

    Mutator mutator(seed, max_len, dict_path.empty() ? std::vector<Bytes>{} : load_dict(dict_path));
    uint64_t bytes = 0;
    for (uint64_t it = 0; it < iterations; ++it) {
        const Bytes input = mutator.mutate(corpus[mutator.below(corpus.size())], corpus);
        bytes += input.size();
        run(input);
        // Keep a few mutants as new bases, so mutations compound across iterations.
        if (it % 64 == 0 && corpus.size() < seeds + 256 && input.size() < 4 * 1024) corpus.push_back(input);
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::println("[fuzz] {} seeds, {} regressions, {} mutations in {:.2f} s ({:.0f} inputs/s, avg {} B)", seeds,
                 replay.size(), iterations, secs, static_cast<double>(iterations) / std::max(secs, 1e-9),
                 iterations ? bytes / iterations : 0);
    return 0;
}
