#pragma once

// Small media files for tests that play something with the real libmpv.

#include "mpvx/player.hpp"
#include "support/test_util.hpp"

#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace mpvx::test {

// 8 kHz mono, 8 bits: 8 KB per second.
inline std::filesystem::path write_wav(const std::filesystem::path& file, double seconds) {
    const auto samples = static_cast<std::uint32_t>(seconds * 8000);
    std::string out = "RIFF";
    const auto u32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) out += static_cast<char>((v >> (8 * i)) & 0xff);
    };
    const auto u16 = [&](std::uint32_t v) {
        for (int i = 0; i < 2; ++i) out += static_cast<char>((v >> (8 * i)) & 0xff);
    };
    u32(36 + samples);
    out += "WAVEfmt ";
    u32(16);
    u16(1);
    u16(1);
    u32(8000);
    u32(8000);
    u16(1);
    u16(8);
    out += "data";
    u32(samples);
    out.append(samples, '\x80');
    std::ofstream(file, std::ios::binary | std::ios::trunc) << out;
    return file;
}

// A file for mpv's --chapters-file: each chapter's start in seconds and its title.
inline std::filesystem::path write_chapters(const std::filesystem::path& file, const std::vector<std::pair<double, std::string>>& chapters,
                                            double end) {
    std::ofstream out(file, std::ios::trunc);
    out << ";FFMETADATA1\n";
    for (std::size_t i = 0; i < chapters.size(); ++i) {
        const double to = i + 1 < chapters.size() ? chapters[i + 1].first : end;
        out << std::format("[CHAPTER]\nTIMEBASE=1/1000\nSTART={}\nEND={}\n", static_cast<long>(chapters[i].first * 1000), static_cast<long>(to * 1000));
        if (!chapters[i].second.empty()) out << "title=" << chapters[i].second << "\n";
    }
    return file;
}

// A player without a window or sound.
inline PlayerOptions silent_options() {
    PlayerOptions options;
    options.terminal_log = false;
    options.extra_options = {{"vo", "null"}, {"ao", "null"}};
    return options;
}
inline bool start_silent_player(Player& player) { return player.initialize(silent_options()).has_value(); }

} // namespace mpvx::test
