#include "mpvx/player.hpp"
#include "mpvx/remote_uri.hpp"
#include "mpvx/watch_history.hpp"

#include <mpv/client.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <print>
#include <utility>

namespace mpvx {

namespace {
// reply_userdata of mpv's replies to the player's own `pause` set and the read that follows.
constexpr uint64_t kPauseSetReply = 0x70617573;  // "paus"
constexpr uint64_t kPauseGetReply = 0x70617567;  // "paug"
// Replies to loadfile: the marker and the number of the load request.
constexpr uint64_t kReplyMask = 0xffff'0000'0000'0000;
constexpr uint64_t kLoadReply = 0x6c64'0000'0000'0000;  // "ld"
} // namespace

std::vector<MediaTrack> parse_track_list_node(const mpv_node& root) {
    std::vector<MediaTrack> result;
    if (root.format != MPV_FORMAT_NODE_ARRAY || !root.u.list) {
        return result;
    }

    const mpv_node_list* list = root.u.list;
    result.reserve(static_cast<size_t>(std::max(0, list->num)));

    for (int i = 0; i < list->num; ++i) {
        const mpv_node& entry = list->values[i];
        if (entry.format != MPV_FORMAT_NODE_MAP || !entry.u.list) {
            continue;
        }

        MediaTrack track;
        const mpv_node_list* map = entry.u.list;
        for (int k = 0; k < map->num; ++k) {
            if (!map->keys || !map->keys[k]) continue;
            std::string_view key(map->keys[k]);
            const mpv_node& val = map->values[k];

            if (key == "id" && val.format == MPV_FORMAT_INT64) {
                track.id = static_cast<int>(val.u.int64);
            } else if (key == "type" && val.format == MPV_FORMAT_STRING && val.u.string) {
                track.type = val.u.string;
            } else if (key == "title" && val.format == MPV_FORMAT_STRING && val.u.string) {
                track.title = val.u.string;
            } else if (key == "lang" && val.format == MPV_FORMAT_STRING && val.u.string) {
                track.lang = val.u.string;
            } else if ((key == "codec" || key == "decoder-desc") && val.format == MPV_FORMAT_STRING && val.u.string) {
                if (track.codec.empty() || key == "codec") {
                    track.codec = val.u.string;
                }
            } else if (key == "selected" && val.format == MPV_FORMAT_FLAG) {
                track.selected = (val.u.flag != 0);
            } else if (key == "external" && val.format == MPV_FORMAT_FLAG) {
                track.external = (val.u.flag != 0);
            }
        }

        if (!track.type.empty()) {
            result.push_back(std::move(track));
        }
    }

    return result;
}

VideoDisplaySize parse_video_out_params_node(const mpv_node& root) {
    if (root.format != MPV_FORMAT_NODE_MAP || !root.u.list) {
        return {};
    }

    int64_t dw = 0;
    int64_t dh = 0;
    int64_t rotate = 0;
    const mpv_node_list* map = root.u.list;
    for (int k = 0; k < map->num; ++k) {
        if (!map->keys || !map->keys[k]) continue;
        std::string_view key(map->keys[k]);
        const mpv_node& val = map->values[k];
        if (val.format != MPV_FORMAT_INT64) continue;
        if (key == "dw") {
            dw = val.u.int64;
        } else if (key == "dh") {
            dh = val.u.int64;
        } else if (key == "rotate") {
            rotate = val.u.int64;
        }
    }

    constexpr int64_t kMaxSide = 1 << 16;
    if (dw <= 0 || dh <= 0 || dw > kMaxSide || dh > kMaxSide) {
        return {};
    }
    if (((rotate % 360) + 360) % 180 == 90) {
        std::swap(dw, dh);
    }
    return VideoDisplaySize{static_cast<int>(dw), static_cast<int>(dh)};
}

std::vector<Chapter> parse_chapter_list_node(const mpv_node& root) {
    std::vector<Chapter> result;
    if (root.format != MPV_FORMAT_NODE_ARRAY || !root.u.list) {
        return result;
    }

    const mpv_node_list* list = root.u.list;
    result.reserve(static_cast<size_t>(std::max(0, list->num)));

    for (int i = 0; i < list->num; ++i) {
        const mpv_node& entry = list->values[i];
        if (entry.format != MPV_FORMAT_NODE_MAP || !entry.u.list) {
            continue;
        }

        Chapter ch;
        ch.index = i;
        const mpv_node_list* map = entry.u.list;
        for (int k = 0; k < map->num; ++k) {
            if (!map->keys || !map->keys[k]) continue;
            std::string_view key(map->keys[k]);
            const mpv_node& val = map->values[k];

            if (key == "title" && val.format == MPV_FORMAT_STRING && val.u.string) {
                ch.title = val.u.string;
            } else if (key == "time" && val.format == MPV_FORMAT_DOUBLE) {
                ch.time = val.u.double_;
            } else if (key == "time" && val.format == MPV_FORMAT_INT64) {
                ch.time = static_cast<double>(val.u.int64);
            }
        }

        ch.named = !ch.title.empty();
        if (!ch.named) {
            ch.title = std::format("Chapter {}", i + 1);
        }
        result.push_back(std::move(ch));
    }

    return result;
}

Player::Player() = default;

Player::~Player() {
    shutdown();
}

Result<void> Player::initialize() { return initialize(PlayerOptions{}); }

Result<void> Player::initialize(const PlayerOptions& options) {
    if (mpv_ != nullptr) {
        return {};
    }

    mpv_ = mpv_create();
    if (!mpv_) {
        return std::unexpected(PlayerError{-1, "Failed to create mpv instance"});
    }

    // Configure sensible default options for frontend integration
    mpv_set_option_string(mpv_, "vo", "libmpv");
    if (options.terminal_log) {
        mpv_set_option_string(mpv_, "terminal", "yes");
        mpv_set_option_string(mpv_, "msg-level", "all=v");
    } else {
        mpv_set_option_string(mpv_, "terminal", "no");
    }
    mpv_set_option_string(mpv_, "ytdl", options.ytdl ? "yes" : "no");
    mpv_set_option_string(mpv_, "keep-open", "yes");
    mpv_set_option_string(mpv_, "idle", "yes");
    mpv_set_option_string(mpv_, "hwdec", options.hwdec.c_str());
    if (!options.aspect.empty() && options.aspect != "auto") {
        mpv_set_option_string(mpv_, "video-aspect-override", options.aspect.c_str());
    }
    if (!options.alang.empty()) mpv_set_option_string(mpv_, "alang", options.alang.c_str());
    if (!options.slang.empty()) mpv_set_option_string(mpv_, "slang", options.slang.c_str());
    mpv_set_option_string(mpv_, "sub-auto", options.sub_auto.c_str());
    mpv_set_option_string(mpv_, "sub-visibility", options.sub_visible ? "yes" : "no");
    sub_visibility_.store(options.sub_visible, std::memory_order_release);
    const double max_vol = std::isfinite(options.volume_max) ? std::max(0.0, options.volume_max) : 150.0;
    volume_max_.store(max_vol, std::memory_order_release);
    const std::string speed = std::format("{}", options.speed);
    const std::string volume = std::format("{}", options.volume);
    const std::string volume_max = std::format("{}", max_vol);
    mpv_set_option_string(mpv_, "speed", speed.c_str());
    mpv_set_option_string(mpv_, "volume-max", volume_max.c_str());
    mpv_set_option_string(mpv_, "volume", volume.c_str());

    for (const auto& [name, value] : options.extra_options) {
        if (mpv_set_option_string(mpv_, name.c_str(), value.c_str()) < 0) {
            std::println(stderr, "[mpvx] mpv option {}={} rejected", name, value);
        }
    }
    if (!options.log_level.empty()) {
        mpv_request_log_messages(mpv_, options.log_level.c_str());
    }

    int status = mpv_initialize(mpv_);
    if (status < 0) {
        std::string err = mpv_error_string(status);
        mpv_terminate_destroy(mpv_);
        mpv_ = nullptr;
        return std::unexpected(PlayerError{status, std::format("Failed to initialize mpv: {}", err)});
    }
    if (options.on_handle_created) options.on_handle_created(mpv_);

    observe_properties();

    running_.store(true);
    event_thread_ = std::thread(&Player::event_loop, this);

    std::println("[mpvx] libmpv initialized successfully (API version: {})", mpv_client_api_version());
    return {};
}

void Player::observe_properties() {
    if (!mpv_) return;
    mpv_observe_property(mpv_, 0, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv_, 0, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv_, 0, "pause", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 0, "eof-reached", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 0, "volume", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv_, 0, "mute", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 0, "media-title", MPV_FORMAT_STRING);
    mpv_observe_property(mpv_, 0, "idle-active", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 0, "paused-for-cache", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 0, "seeking", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 0, "core-idle", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 0, "track-list", MPV_FORMAT_NODE);
    mpv_observe_property(mpv_, 0, "chapter-list", MPV_FORMAT_NODE);
    mpv_observe_property(mpv_, 0, "chapter", MPV_FORMAT_INT64);
    mpv_observe_property(mpv_, 0, "ab-loop-a", MPV_FORMAT_NODE);
    mpv_observe_property(mpv_, 0, "ab-loop-b", MPV_FORMAT_NODE);
    mpv_observe_property(mpv_, 0, "loop-file", MPV_FORMAT_NODE);
    mpv_observe_property(mpv_, 0, "loop-playlist", MPV_FORMAT_NODE);
    mpv_observe_property(mpv_, 0, "speed", MPV_FORMAT_DOUBLE);
    mpv_observe_property(mpv_, 0, "playlist-pos", MPV_FORMAT_INT64);
    mpv_observe_property(mpv_, 0, "playlist-count", MPV_FORMAT_INT64);
    mpv_observe_property(mpv_, 0, "path", MPV_FORMAT_STRING);
    mpv_observe_property(mpv_, 0, "video-out-params", MPV_FORMAT_NODE);
    mpv_observe_property(mpv_, 0, "sub-visibility", MPV_FORMAT_FLAG);
    mpv_observe_property(mpv_, 0, "osd-level", MPV_FORMAT_INT64);
}

void Player::shutdown() {
    if (running_.exchange(false)) {
        if (mpv_) {
            mpv_wakeup(mpv_);
        }
        if (event_thread_.joinable()) {
            event_thread_.join();
        }
    }

    if (mpv_) {
        mpv_terminate_destroy(mpv_);
        mpv_ = nullptr;
    }
    std::lock_guard lock(mutex_);
    current_path_.clear();
    current_history_key_.clear();
    effective_path_.clear();
    effective_history_key_.clear();
    snap_time_pos_ = 0.0;
    snap_duration_ = 0.0;
    snap_file_loaded_ = false;
    snap_opening_ = false;
    snap_resume_in_flight_ = false;
}

Result<void> Player::load_file(std::string_view path) {
    if (!mpv_) {
        return std::unexpected(PlayerError{-1, "Player not initialized"});
    }

    // Pre-compute canonical history key once outside mutex_ (spec §4.1, §5.2).
    std::string canonical_key = history_key_for(path);

    (void)clear_ab_loop();
    const double resume_sec = pending_resume_sec_.exchange(-1.0, std::memory_order_acq_rel);
    const bool resuming = resume_sec > 0.0;

    file_loaded_.store(false, std::memory_order_release);
    eof_reached_.store(false, std::memory_order_release);
    paused_for_cache_.store(false);
    seeking_.store(false);
    opening_.store(true, std::memory_order_release);
    resume_in_flight_.store(resuming, std::memory_order_release);
    // The previous file's position must not be saved as the new file's progress (e.g. going
    // back to the library while a Drive file is still opening).
    time_pos_.store(0.0, std::memory_order_release);
    duration_.store(0.0, std::memory_order_release);

    uint64_t next_gen = 0;
    {
        std::lock_guard lock(mutex_);
        next_gen = load_requests_.fetch_add(1, std::memory_order_acq_rel) + 1;
        current_path_ = std::string(path);
        current_history_key_ = std::move(canonical_key);
        effective_path_.clear();
        effective_history_key_.clear();
        snap_time_pos_ = 0.0;
        snap_duration_ = 0.0;
        snap_load_gen_ = next_gen;
        snap_file_loaded_ = false;
        snap_opening_ = true;
        snap_resume_in_flight_ = resuming;
    }
    recompute_buffering_state();

    (void)request_pause(false);

    std::string path_str(path);
    // A stream_cb stream isn't flagged as a network stream, so cache=auto would leave the
    // demuxer cache off for remote files (docs/google-drive-spec.md §5.2, P0-V3). Per-file option.
    // Pass start=<sec> directly so mpv seeks during open instead of downloading/playing from 0:00.
    std::string opts;
    if (is_remote_uri(path)) opts = "cache=yes";
    if (resuming) {
        if (!opts.empty()) opts += ',';
        opts += std::format("start={:.2f}", resume_sec);
    }
    const char* cmd_plain[] = {"loadfile", path_str.c_str(), "replace", nullptr};
    const char* cmd_opts[] = {"loadfile", path_str.c_str(), "replace", "-1", opts.c_str(), nullptr};
    int status = mpv_command_async(mpv_, kLoadReply | next_gen, opts.empty() ? cmd_plain : cmd_opts);
    if (status < 0) {
        opening_.store(false, std::memory_order_release);
        resume_in_flight_.store(false, std::memory_order_release);
        {
            std::lock_guard lock(mutex_);
            if (snap_load_gen_ == next_gen) {
                snap_opening_ = false;
                snap_resume_in_flight_ = false;
                current_path_.clear();
                current_history_key_.clear();
            }
        }
        recompute_buffering_state();
        return std::unexpected(PlayerError{status, mpv_error_string(status)});
    }
    return {};
}

Result<void> Player::play() {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    if (file_loaded_.load(std::memory_order_acquire)
        && eof_reached_.load(std::memory_order_acquire)
        && paused_.load(std::memory_order_acquire)) {
        eof_reached_.store(false, std::memory_order_release);
        (void)seek(0.0, true);
    }
    return request_pause(false);
}

Result<void> Player::pause() {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    return request_pause(true);
}

// Every write to mpv's `pause` goes through here. mpv applies them in order, but its reports of
// `pause` reach the event thread later: one describing an older request may arrive after a
// newer request (a quick pause then play). So while any request is in flight, reports don't
// touch paused_/state_; when the last reply is in, one read of `pause` settles both (on_pause_reply).
Result<void> Player::request_pause(bool paused) {
    {
        std::lock_guard lock(pause_mutex_);
        ++pause_requests_in_flight_;
        paused_.store(paused, std::memory_order_release);
    }
    int pause_val = paused ? 1 : 0;
    int status = mpv_set_property_async(mpv_, kPauseSetReply, "pause", MPV_FORMAT_FLAG, &pause_val);
    if (status < 0) {
        std::lock_guard lock(pause_mutex_);
        --pause_requests_in_flight_;
        return std::unexpected(PlayerError{status, mpv_error_string(status)});
    }
    return {};
}

void Player::on_pause_reply() {
    bool last = false;
    {
        std::lock_guard lock(pause_mutex_);
        last = --pause_requests_in_flight_ == 0;
    }
    // Queued behind every request sent so far, so it returns mpv's value after all of them.
    if (last) (void)mpv_get_property_async(mpv_, kPauseGetReply, "pause", MPV_FORMAT_FLAG);
}

void Player::adopt_observed_pause(bool paused) {
    {
        std::lock_guard lock(pause_mutex_);
        if (pause_requests_in_flight_ > 0) return;  // a newer request decides; its reply re-reads
        paused_.store(paused, std::memory_order_release);
    }
    if (file_loaded_.load(std::memory_order_acquire)) {
        update_playback_state(paused ? PlaybackState::Paused : PlaybackState::Playing);
    }
}

Result<void> Player::toggle_pause() {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    if (paused_.load(std::memory_order_acquire)) {
        return play();
    }
    return pause();
}

Result<void> Player::stop() {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    file_loaded_.store(false, std::memory_order_release);
    eof_reached_.store(false, std::memory_order_release);
    opening_.store(false, std::memory_order_release);
    seeking_.store(false);
    resume_in_flight_.store(false, std::memory_order_release);
    core_idle_.store(false);
    paused_for_cache_.store(false);
    count_media_end(MediaEnd::Stopped);
    {
        std::lock_guard lock(mutex_);
        current_path_.clear();
        current_history_key_.clear();
        effective_path_.clear();
        effective_history_key_.clear();
        snap_file_loaded_ = false;
        snap_opening_ = false;
        snap_resume_in_flight_ = false;
        snap_time_pos_ = 0.0;
        snap_duration_ = 0.0;
    }
    update_playback_state(PlaybackState::Idle);
    set_buffering_state(false);
    const char* cmd[] = {"stop", nullptr};
    int status = mpv_command_async(mpv_, 0, cmd);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    return {};
}

Result<void> Player::seek(double seconds, bool exact) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    if (state_.load() != PlaybackState::Idle) {
        seeking_.store(true);
        recompute_buffering_state();
    }
    std::string sec_str = std::format("{:.2f}", std::max(0.0, seconds));
    const char* mode = exact ? "absolute+exact" : "absolute";
    const char* cmd[] = {"seek", sec_str.c_str(), mode, nullptr};
    int status = mpv_command_async(mpv_, 0, cmd);
    if (status < 0) {
        seeking_.store(false);
        recompute_buffering_state();
        return std::unexpected(PlayerError{status, mpv_error_string(status)});
    }
    return {};
}

Result<void> Player::seek_relative(double delta_seconds) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    if (state_.load() != PlaybackState::Idle) {
        seeking_.store(true);
        recompute_buffering_state();
    }
    std::string sec_str = std::format("{:.2f}", delta_seconds);
    const char* cmd[] = {"seek", sec_str.c_str(), "relative", nullptr};
    int status = mpv_command_async(mpv_, 0, cmd);
    if (status < 0) {
        seeking_.store(false);
        recompute_buffering_state();
        return std::unexpected(PlayerError{status, mpv_error_string(status)});
    }
    return {};
}

Result<void> Player::playlist_prev() {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    int64_t playlist_pos = playlist_pos_.load(std::memory_order_acquire);
    if (playlist_pos <= 0 || time_pos_.load(std::memory_order_acquire) > 3.0) {
        return seek(0.0, true);
    }
    const char* cmd[] = {"playlist-prev", "weak", nullptr};
    int status = mpv_command_async(mpv_, 0, cmd);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    return {};
}

Result<void> Player::playlist_next() {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    const char* cmd[] = {"playlist-next", "weak", nullptr};
    int status = mpv_command_async(mpv_, 0, cmd);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    return {};
}

Result<void> Player::set_volume(double volume) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    const double max_vol = std::max(0.0, volume_max_.load(std::memory_order_acquire));
    double clamped = std::clamp(volume, 0.0, max_vol);
    int status = mpv_set_property_async(mpv_, 0, "volume", MPV_FORMAT_DOUBLE, &clamped);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    volume_.store(clamped, std::memory_order_release);
    return {};
}

Result<void> Player::set_mute(bool muted) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    int mute_val = muted ? 1 : 0;
    int status = mpv_set_property_async(mpv_, 0, "mute", MPV_FORMAT_FLAG, &mute_val);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    muted_.store(muted, std::memory_order_release);
    return {};
}

Result<void> Player::set_subtitle_track(int sid) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    std::string val = (sid <= 0) ? "no" : std::to_string(sid);
    const char* cstr = val.c_str();
    int status = mpv_set_property_async(mpv_, 0, "sid", MPV_FORMAT_STRING, &cstr);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    return {};
}

Result<void> Player::add_subtitle_file(std::string_view path, bool select, std::string_view title, std::string_view language) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    const std::string path_str(path), title_str(title), language_str(language);
    // mpv treats "" as not given.
    const char* cmd[] = {"sub-add", path_str.c_str(), select ? "select" : "auto", title_str.c_str(), language_str.c_str(), nullptr};
    int status = mpv_command_async(mpv_, 0, cmd);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    return {};
}

Result<void> Player::set_audio_track(int aid) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    std::string val = (aid <= 0) ? "no" : std::to_string(aid);
    const char* cstr = val.c_str();
    int status = mpv_set_property_async(mpv_, 0, "aid", MPV_FORMAT_STRING, &cstr);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    return {};
}

std::vector<MediaTrack> Player::tracks() const {
    std::lock_guard lock(mutex_);
    return tracks_;
}

Result<void> Player::set_chapter(int chapter_index) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    current_chapter_.store(chapter_index);
    double target_time = -1.0;
    {
        std::lock_guard lock(mutex_);
        for (const auto& ch : chapters_) {
            if (ch.index == chapter_index) {
                target_time = ch.time;
                break;
            }
        }
    }
    if (target_time >= 0.0) {
        return seek(target_time, true);
    }
    int64_t idx = static_cast<int64_t>(chapter_index);
    int status = mpv_set_property_async(mpv_, 0, "chapter", MPV_FORMAT_INT64, &idx);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    return {};
}

std::vector<Chapter> Player::chapters() const {
    std::lock_guard lock(mutex_);
    return chapters_;
}

int Player::current_chapter() const noexcept {
    return current_chapter_.load();
}

Result<void> Player::apply_loop_properties(LoopMode mode) {
    const char* loop_file_val = "no";
    const char* loop_playlist_val = "no";
    switch (mode) {
        case LoopMode::Off:
            break;
        case LoopMode::File:
            loop_file_val = "inf";
            break;
        case LoopMode::Playlist:
            // mpvx owns the queue and mpv holds one file, where loop-playlist=inf would reload
            // that file at its end: no EOF, so "Loop queue" would act like "Loop file". Only a
            // URL mpv expanded itself loops in mpv (docs/playlists-queue-spec.md §3.5, R1).
            if (playlist_count_.load(std::memory_order_acquire) > 1) loop_playlist_val = "inf";
            break;
    }
    int s1 = mpv_set_property_async(mpv_, 0, "loop-file", MPV_FORMAT_STRING, &loop_file_val);
    int s2 = mpv_set_property_async(mpv_, 0, "loop-playlist", MPV_FORMAT_STRING, &loop_playlist_val);
    if (s1 < 0) return std::unexpected(PlayerError{s1, mpv_error_string(s1)});
    if (s2 < 0) return std::unexpected(PlayerError{s2, mpv_error_string(s2)});
    return {};
}

void Player::clear_start_option_after_resume() {
    if (!mpv_) return;
    const char* none = "none";
    (void)mpv_set_property_async(mpv_, 0, "start", MPV_FORMAT_STRING, &none);
}

void Player::sync_effective_playlist_item(std::string_view item_path) {
    if (playlist_count_.load(std::memory_order_acquire) > 1 && !item_path.empty()) {
        std::string key = history_key_for(item_path);
        std::lock_guard lock(mutex_);
        if (snap_load_gen_ == started_request_) {
            effective_path_ = std::string(item_path);
            effective_history_key_ = std::move(key);
        }
    } else {
        std::lock_guard lock(mutex_);
        effective_path_.clear();
        effective_history_key_.clear();
    }
}

// Edge detection on observed mpv values, not eof_reached_ / paused_, which other code changes
// without an mpv event (§3.3). A file a newer load_file() superseded never reports (the same
// guard END_FILE uses).
void Player::maybe_report_eof() {
    if (eof_notified_ || !eof_observed_ || !pause_observed_) return;
    if (!file_loaded_.load(std::memory_order_acquire) || load_requests_.load() != started_request_) return;
    eof_notified_ = true;
    count_media_end(MediaEnd::Eof);
    std::function<void()> cb;
    {
        std::lock_guard lock(mutex_);
        cb = callbacks_.on_eof_reached;
    }
    if (cb) cb();
}

int64_t Player::playlist_count() const noexcept { return playlist_count_.load(std::memory_order_acquire); }

Result<void> Player::set_loop_mode(LoopMode mode) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    // Stored first: the loop-playlist observer must not mistake our own "no" for a change.
    loop_mode_.store(mode);
    if (auto r = apply_loop_properties(mode); !r) return std::unexpected(std::move(r.error()));

    std::function<void(LoopMode)> cb;
    {
        std::lock_guard lock(mutex_);
        cb = callbacks_.on_loop_mode_changed;
    }
    if (cb) {
        cb(mode);
    }
    return {};
}

LoopMode Player::loop_mode() const noexcept {
    return loop_mode_.load();
}

void Player::update_ab_loop_state_locked() {
    AbLoopState next_state = AbLoopState::Off;
    if (ab_loop_a_.has_value() && ab_loop_b_.has_value()) {
        next_state = AbLoopState::Active;
    } else if (ab_loop_a_.has_value()) {
        next_state = AbLoopState::SetA;
    }
    ab_loop_state_.store(next_state);
}

Result<void> Player::cycle_ab_loop() {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});

    AbLoopState current = ab_loop_state_.load();
    double now = std::max(0.0, time_pos_.load());

    if (current == AbLoopState::Off) {
        const char* no_str = "no";
        int s1 = mpv_set_property_async(mpv_, 0, "ab-loop-a", MPV_FORMAT_DOUBLE, &now);
        int s2 = mpv_set_property_async(mpv_, 0, "ab-loop-b", MPV_FORMAT_STRING, &no_str);
        if (s1 < 0) return std::unexpected(PlayerError{s1, mpv_error_string(s1)});
        if (s2 < 0) return std::unexpected(PlayerError{s2, mpv_error_string(s2)});

        std::function<void(AbLoopState, std::optional<double>, std::optional<double>)> cb;
        AbLoopState st;
        std::optional<double> a_opt;
        std::optional<double> b_opt;
        {
            std::lock_guard lock(mutex_);
            ab_loop_a_ = now;
            ab_loop_b_ = std::nullopt;
            update_ab_loop_state_locked();
            st = ab_loop_state_.load();
            a_opt = ab_loop_a_;
            b_opt = ab_loop_b_;
            cb = callbacks_.on_ab_loop_changed;
        }
        if (cb) cb(st, a_opt, b_opt);
        return {};
    }

    if (current == AbLoopState::SetA) {
        double a_val = 0.0;
        {
            std::lock_guard lock(mutex_);
            a_val = ab_loop_a_.value_or(0.0);
        }

        double new_a = a_val;
        double new_b = now;
        if (new_b < new_a) {
            std::swap(new_a, new_b);
        } else if (std::abs(new_b - new_a) < 0.05) {
            double dur = duration_.load();
            new_b = (dur > new_a + 0.1) ? std::min(dur, new_a + 5.0) : (new_a + 5.0);
        }

        int s1 = mpv_set_property_async(mpv_, 0, "ab-loop-a", MPV_FORMAT_DOUBLE, &new_a);
        int s2 = mpv_set_property_async(mpv_, 0, "ab-loop-b", MPV_FORMAT_DOUBLE, &new_b);
        if (s1 < 0) return std::unexpected(PlayerError{s1, mpv_error_string(s1)});
        if (s2 < 0) return std::unexpected(PlayerError{s2, mpv_error_string(s2)});

        std::function<void(AbLoopState, std::optional<double>, std::optional<double>)> cb;
        AbLoopState st;
        std::optional<double> a_opt;
        std::optional<double> b_opt;
        {
            std::lock_guard lock(mutex_);
            ab_loop_a_ = new_a;
            ab_loop_b_ = new_b;
            update_ab_loop_state_locked();
            st = ab_loop_state_.load();
            a_opt = ab_loop_a_;
            b_opt = ab_loop_b_;
            cb = callbacks_.on_ab_loop_changed;
        }
        if (cb) cb(st, a_opt, b_opt);
        return {};
    }

    return clear_ab_loop();
}

Result<void> Player::clear_ab_loop() {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    const char* no_str = "no";
    int s1 = mpv_set_property_async(mpv_, 0, "ab-loop-a", MPV_FORMAT_STRING, &no_str);
    int s2 = mpv_set_property_async(mpv_, 0, "ab-loop-b", MPV_FORMAT_STRING, &no_str);
    if (s1 < 0) return std::unexpected(PlayerError{s1, mpv_error_string(s1)});
    if (s2 < 0) return std::unexpected(PlayerError{s2, mpv_error_string(s2)});

    std::function<void(AbLoopState, std::optional<double>, std::optional<double>)> cb;
    AbLoopState st;
    std::optional<double> a_opt;
    std::optional<double> b_opt;
    {
        std::lock_guard lock(mutex_);
        ab_loop_a_ = std::nullopt;
        ab_loop_b_ = std::nullopt;
        update_ab_loop_state_locked();
        st = ab_loop_state_.load();
        a_opt = ab_loop_a_;
        b_opt = ab_loop_b_;
        cb = callbacks_.on_ab_loop_changed;
    }
    if (cb) cb(st, a_opt, b_opt);
    return {};
}

AbLoopState Player::ab_loop_state() const noexcept {
    return ab_loop_state_.load();
}

std::optional<double> Player::ab_loop_a() const noexcept {
    std::lock_guard lock(mutex_);
    return ab_loop_a_;
}

std::optional<double> Player::ab_loop_b() const noexcept {
    std::lock_guard lock(mutex_);
    return ab_loop_b_;
}

Result<void> Player::set_speed(double speed) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    double clamped = std::clamp(speed, 0.1, 4.0);
    int status = mpv_set_property_async(mpv_, 0, "speed", MPV_FORMAT_DOUBLE, &clamped);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    speed_.store(clamped);
    std::function<void(double)> cb;
    {
        std::lock_guard lock(mutex_);
        cb = callbacks_.on_speed_changed;
    }
    if (cb) {
        cb(clamped);
    }
    return {};
}

double Player::speed() const noexcept {
    return speed_.load();
}

Result<void> Player::set_hwdec(std::string_view mode) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    std::string mode_str(mode.empty() ? "auto-safe" : mode);
    const char* cstr = mode_str.c_str();
    int status = mpv_set_property_async(mpv_, 0, "hwdec", MPV_FORMAT_STRING, &cstr);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    return {};
}

Result<void> Player::set_aspect_override(std::string_view aspect) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    std::string val = (aspect.empty() || aspect == "auto") ? "-1" : std::string(aspect);
    const char* cstr = val.c_str();
    int status = mpv_set_property_async(mpv_, 0, "video-aspect-override", MPV_FORMAT_STRING, &cstr);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    return {};
}

Result<void> Player::set_property_async(std::string_view name, std::string_view value) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    const std::string name_str(name);
    const std::string val(value);
    const char* cstr = val.c_str();
    int status = mpv_set_property_async(mpv_, 0, name_str.c_str(), MPV_FORMAT_STRING, &cstr);
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    if (name == "volume-max" && !value.empty()) {
        double parsed = 0.0;
        const char* const begin = value.data();
        const char* const end = begin + value.size();
        const auto [ptr, ec] = std::from_chars(begin, end, parsed);
        if (ec == std::errc{} && ptr == end && std::isfinite(parsed) && parsed >= 0.0) {
            volume_max_.store(parsed, std::memory_order_release);
        }
    }
    return {};
}

Result<void> Player::set_mini_profile(bool mini) {
    if (!mpv_) return std::unexpected(PlayerError{-1, "Player not initialized"});
    if (mini_profile_.exchange(mini, std::memory_order_acq_rel) == mini) {
        return {}; // already in the requested profile; keep the saved values intact
    }

    int sub_vis = 0;
    int64_t osd = 0;
    if (mini) {
        saved_sub_visibility_.store(sub_visibility_.load(std::memory_order_acquire), std::memory_order_release);
        saved_osd_level_.store(osd_level_.load(std::memory_order_acquire), std::memory_order_release);
    } else {
        sub_vis = saved_sub_visibility_.load(std::memory_order_acquire) ? 1 : 0;
        osd = saved_osd_level_.load(std::memory_order_acquire);
    }

    const int s1 = mpv_set_property_async(mpv_, 0, "sub-visibility", MPV_FORMAT_FLAG, &sub_vis);
    const int s2 = mpv_set_property_async(mpv_, 0, "osd-level", MPV_FORMAT_INT64, &osd);
    const int status = s1 < 0 ? s1 : s2;
    if (status < 0) return std::unexpected(PlayerError{status, mpv_error_string(status)});
    return {};
}

void Player::set_pending_resume(double seconds) noexcept {
    pending_resume_sec_.store(seconds, std::memory_order_release);
}

void Player::clear_pending_resume() noexcept {
    pending_resume_sec_.store(-1.0, std::memory_order_release);
}

bool Player::is_file_loaded() const noexcept {
    return file_loaded_.load(std::memory_order_acquire);
}

bool Player::is_opening() const noexcept {
    return opening_.load();
}

bool Player::can_record_progress() const noexcept {
    std::lock_guard lock(mutex_);
    const bool use_effective = playlist_count_.load(std::memory_order_acquire) > 1 && !effective_history_key_.empty();
    const std::string& active_key = use_effective ? effective_history_key_ : current_history_key_;
    return snap_file_loaded_ && !snap_opening_ && !snap_resume_in_flight_
        && !active_key.empty() && (snap_started_gen_ == snap_load_gen_);
}

PlaybackProgressSnapshot Player::progress_snapshot() const {
    std::lock_guard lock(mutex_);
    const bool use_effective = playlist_count_.load(std::memory_order_acquire) > 1 && !effective_path_.empty();
    const std::string& active_path = use_effective ? effective_path_ : current_path_;
    const std::string& active_key = use_effective ? effective_history_key_ : current_history_key_;
    const bool recordable = snap_file_loaded_ && !snap_opening_ && !snap_resume_in_flight_
                         && !active_key.empty() && (snap_started_gen_ == snap_load_gen_);
    return PlaybackProgressSnapshot{
        .path = active_path,
        .canonical_key = active_key,
        .position_sec = snap_time_pos_,
        .duration_sec = snap_duration_,
        .load_gen = snap_load_gen_,
        .can_record = recordable,
    };
}

std::string Player::current_path() const {
    std::lock_guard lock(mutex_);
    if (playlist_count_.load(std::memory_order_acquire) > 1 && !effective_path_.empty()) {
        return effective_path_;
    }
    return current_path_;
}

double Player::duration() const noexcept {
    return duration_.load();
}

double Player::time_pos() const noexcept {
    return time_pos_.load();
}

double Player::volume() const noexcept {
    return volume_.load();
}

bool Player::is_muted() const noexcept {
    return muted_.load();
}

bool Player::is_buffering() const noexcept {
    return buffering_.load();
}

void Player::update_playback_state(PlaybackState next_state, bool force_notify) {
    const PlaybackState prev = state_.exchange(next_state, std::memory_order_acq_rel);
    recompute_buffering_state();
    if (prev == next_state && !force_notify) {
        return;
    }
    std::function<void(PlaybackState)> cb;
    {
        std::lock_guard lock(mutex_);
        cb = callbacks_.on_state_changed;
    }
    if (cb) {
        cb(next_state);
    }
}

void Player::set_buffering_state(bool buffering) {
    if (buffering_.exchange(buffering) == buffering) {
        return;
    }
    std::function<void(bool)> cb;
    {
        std::lock_guard lock(mutex_);
        cb = callbacks_.on_buffering_changed;
    }
    if (cb) {
        cb(buffering);
    }
}

void Player::recompute_buffering_state() {
    PlaybackState st = state_.load();
    bool next = opening_.load()
             || (st != PlaybackState::Idle && (
                    seeking_.load()
                 || paused_for_cache_.load()
                 || (st == PlaybackState::Playing && core_idle_.load())
                ));
    set_buffering_state(next);
}

PlaybackState Player::state() const noexcept {
    return state_.load();
}

bool Player::is_paused() const noexcept {
    return paused_.load(std::memory_order_acquire);
}

bool Player::wants_playing() const noexcept {
    return !paused_.load(std::memory_order_acquire)
        && (file_loaded_.load(std::memory_order_acquire) || opening_.load(std::memory_order_acquire));
}

bool Player::is_idle_active() const noexcept {
    return idle_active_.load(std::memory_order_acquire);
}

VideoDisplaySize Player::video_display_size() const noexcept {
    const uint64_t packed = video_size_.load(std::memory_order_acquire);
    return VideoDisplaySize{static_cast<int>(packed >> 32), static_cast<int>(packed & 0xFFFFFFFFu)};
}

void Player::publish_video_size(VideoDisplaySize size, bool notify_if_unchanged) {
    const uint64_t packed = (static_cast<uint64_t>(static_cast<uint32_t>(size.width)) << 32) |
                            static_cast<uint32_t>(size.height);
    const bool changed = video_size_.exchange(packed, std::memory_order_acq_rel) != packed;
    if (!changed && !notify_if_unchanged) return;
    std::function<void(VideoDisplaySize)> cb;
    {
        std::lock_guard lock(mutex_);
        cb = callbacks_.on_video_size;
    }
    if (cb) cb(size);
}

void Player::set_callbacks(PlayerCallbacks callbacks) {
    std::lock_guard lock(mutex_);
    callbacks_ = std::move(callbacks);
}

void Player::event_loop() {
    while (running_.load()) {
        mpv_event* event = mpv_wait_event(mpv_, 0.05);
        if (!event || event->event_id == MPV_EVENT_NONE) {
            continue;
        }

        if (event->event_id == MPV_EVENT_SHUTDOWN) {
            break;
        }
        if (event->event_id == MPV_EVENT_LOG_MESSAGE) {
            const auto* msg = static_cast<const mpv_event_log_message*>(event->data);
            std::string_view text = msg->text ? msg->text : "";
            if (text.ends_with('\n')) text.remove_suffix(1);
            std::println("[mpv/{}] {}: {}", msg->prefix ? msg->prefix : "", msg->level ? msg->level : "", text);
            continue;
        }

        handle_mpv_event(event);
    }
}

namespace {
constexpr uint64_t kYtdlJsonReply = 0x7974646a;    // "ytdj"

// Replies for media_state(): the marker, the load request they belong to, and which one it is.
enum class MediaReply : uint64_t { Title, Duration, Tracks, Chapters, Chapter, Position };
constexpr uint64_t kMediaReply = 0x6d73'0000'0000'0000;  // "ms"
constexpr uint64_t media_reply_id(uint64_t request, MediaReply which) noexcept {
    return kMediaReply | ((request & 0xffff'ffff) << 8) | std::to_underlying(which);
}
constexpr uint64_t kYtdlFormatReply = 0x79746466;  // "ytdf"
} // namespace

std::string Player::ytdl_json() const {
    std::lock_guard lock(mutex_);
    return ytdl_json_;
}

std::string Player::ytdl_format() const {
    std::lock_guard lock(mutex_);
    return ytdl_format_;
}

void Player::handle_mpv_event(void* event_ptr) {
    auto* event = static_cast<mpv_event*>(event_ptr);
    switch (std::to_underlying(event->event_id)) {
        case MPV_EVENT_PROPERTY_CHANGE: {
            auto* prop = static_cast<mpv_event_property*>(event->data);
            if (!prop || !prop->name) break;

            std::string_view name(prop->name);

            if (name == "time-pos") {
                if (prop->format == MPV_FORMAT_DOUBLE && prop->data) {
                    double val = *static_cast<double*>(prop->data);
                    time_pos_.store(val, std::memory_order_release);
                    std::function<void(double)> cb;
                    {
                        std::lock_guard lock(mutex_);
                        if (snap_load_gen_ == started_request_) {
                            snap_time_pos_ = val;
                        }
                        cb = callbacks_.on_time_pos;
                    }
                    if (cb) cb(val);
                }
            } else if (name == "duration") {
                if (prop->format == MPV_FORMAT_DOUBLE && prop->data) {
                    double val = *static_cast<double*>(prop->data);
                    duration_.store(val, std::memory_order_release);
                    std::function<void(double)> cb;
                    {
                        std::lock_guard lock(mutex_);
                        if (snap_load_gen_ == started_request_) {
                            snap_duration_ = val;
                        }
                        cb = callbacks_.on_duration;
                    }
                    if (cb) cb(val);
                }
            } else if (name == "pause") {
                if (prop->format == MPV_FORMAT_FLAG && prop->data) {
                    bool is_paused = *static_cast<int*>(prop->data) != 0;
                    pause_observed_ = is_paused;  // end-of-file detection uses mpv's raw value
                    maybe_report_eof();
                    adopt_observed_pause(is_paused);
                }
            } else if (name == "eof-reached") {
                if (prop->format == MPV_FORMAT_FLAG && prop->data) {
                    bool eof = *static_cast<int*>(prop->data) != 0;
                    eof_reached_.store(eof, std::memory_order_release);
                    eof_observed_ = eof;
                    if (!eof) eof_notified_ = false;  // re-arm: seek back, replay, new file
                    maybe_report_eof();
                }
            } else if (name == "volume") {
                if (prop->format == MPV_FORMAT_DOUBLE && prop->data) {
                    double val = *static_cast<double*>(prop->data);
                    volume_.store(val);
                    std::function<void(double)> cb;
                    {
                        std::lock_guard lock(mutex_);
                        cb = callbacks_.on_volume;
                    }
                    if (cb) cb(val);
                }
            } else if (name == "mute") {
                if (prop->format == MPV_FORMAT_FLAG && prop->data) {
                    bool val = *static_cast<int*>(prop->data) != 0;
                    muted_.store(val);
                    std::function<void(bool)> cb;
                    {
                        std::lock_guard lock(mutex_);
                        cb = callbacks_.on_mute;
                    }
                    if (cb) cb(val);
                }
            } else if (name == "media-title") {
                if (prop->format == MPV_FORMAT_STRING && prop->data) {
                    std::string title = *static_cast<char**>(prop->data);
                    std::function<void(const std::string&)> cb;
                    {
                        std::lock_guard lock(mutex_);
                        media_title_ = title;
                        cb = callbacks_.on_media_title;
                    }
                    if (cb) cb(title);
                }
            } else if (name == "idle-active") {
                if (prop->format == MPV_FORMAT_FLAG && prop->data) {
                    bool is_idle = *static_cast<int*>(prop->data) != 0;
                    idle_active_.store(is_idle, std::memory_order_release);
                    if (is_idle && load_requests_.load(std::memory_order_acquire) == started_request_) {
                        file_loaded_.store(false, std::memory_order_release);
                        eof_reached_.store(false, std::memory_order_release);
                        opening_.store(false, std::memory_order_release);
                        seeking_.store(false);
                        resume_in_flight_.store(false, std::memory_order_release);
                        resume_fallback_seek_ = false;
                        core_idle_.store(false);
                        paused_for_cache_.store(false);
                        {
                            std::lock_guard lock(mutex_);
                            if (snap_load_gen_ == started_request_) {
                                snap_file_loaded_ = false;
                                snap_opening_ = false;
                                snap_resume_in_flight_ = false;
                            }
                        }
                        // Force a notification: END_FILE usually reported Idle already, and
                        // listeners need this second one to tell "playlist over" (is_idle_active())
                        // from "between playlist entries".
                        update_playback_state(PlaybackState::Idle, /*force_notify=*/true);
                        set_buffering_state(false);
                    }
                }
            } else if (name == "paused-for-cache") {
                if (prop->format == MPV_FORMAT_FLAG && prop->data) {
                    bool caching = *static_cast<int*>(prop->data) != 0;
                    paused_for_cache_.store(caching);
                    recompute_buffering_state();
                }
            } else if (name == "seeking") {
                if (prop->format == MPV_FORMAT_FLAG && prop->data) {
                    bool is_seeking = *static_cast<int*>(prop->data) != 0;
                    seeking_.store(is_seeking);
                    recompute_buffering_state();
                }
            } else if (name == "core-idle") {
                if (prop->format == MPV_FORMAT_FLAG && prop->data) {
                    bool idle = *static_cast<int*>(prop->data) != 0;
                    core_idle_.store(idle);
                    recompute_buffering_state();
                }
            } else if (name == "track-list") {
                if (prop->format == MPV_FORMAT_NODE && prop->data) {
                    auto parsed = parse_track_list_node(*static_cast<mpv_node*>(prop->data));
                    std::function<void(const std::vector<MediaTrack>&)> cb;
                    {
                        std::lock_guard lock(mutex_);
                        tracks_ = parsed;
                        cb = callbacks_.on_tracks_changed;
                    }
                    if (cb) cb(parsed);
                }
            } else if (name == "chapter-list") {
                if (prop->format == MPV_FORMAT_NODE && prop->data) {
                    auto parsed = parse_chapter_list_node(*static_cast<mpv_node*>(prop->data));
                    std::function<void(const std::vector<Chapter>&)> cb;
                    {
                        std::lock_guard lock(mutex_);
                        chapters_ = parsed;
                        cb = callbacks_.on_chapters_changed;
                    }
                    if (cb) cb(parsed);
                }
            } else if (name == "chapter") {
                if (prop->format == MPV_FORMAT_INT64 && prop->data) {
                    int idx = static_cast<int>(*static_cast<int64_t*>(prop->data));
                    current_chapter_.store(idx);
                    std::function<void(int)> cb;
                    {
                        std::lock_guard lock(mutex_);
                        cb = callbacks_.on_chapter_changed;
                    }
                    if (cb) cb(idx);
                }
            } else if (name == "loop-file") {
                if (prop->format == MPV_FORMAT_NODE && prop->data) {
                    const auto* node = static_cast<mpv_node*>(prop->data);
                    bool active = (node->format == MPV_FORMAT_STRING && node->u.string && std::string_view(node->u.string) == "inf")
                               || (node->format == MPV_FORMAT_FLAG && node->u.flag != 0);
                    if (active && loop_mode_.load() != LoopMode::File) {
                        loop_mode_.store(LoopMode::File);
                        std::function<void(LoopMode)> cb;
                        {
                            std::lock_guard lock(mutex_);
                            cb = callbacks_.on_loop_mode_changed;
                        }
                        if (cb) cb(LoopMode::File);
                    }
                }
            } else if (name == "loop-playlist") {
                if (prop->format == MPV_FORMAT_NODE && prop->data) {
                    const auto* node = static_cast<mpv_node*>(prop->data);
                    bool active = (node->format == MPV_FORMAT_STRING && node->u.string && std::string_view(node->u.string) == "inf")
                               || (node->format == MPV_FORMAT_FLAG && node->u.flag != 0);
                    if (active && loop_mode_.load() != LoopMode::Playlist) {
                        loop_mode_.store(LoopMode::Playlist);
                        std::function<void(LoopMode)> cb;
                        {
                            std::lock_guard lock(mutex_);
                            cb = callbacks_.on_loop_mode_changed;
                        }
                        if (cb) cb(LoopMode::Playlist);
                    }
                }
            } else if (name == "ab-loop-a") {
                if (prop->format == MPV_FORMAT_NODE && prop->data) {
                    const auto* node = static_cast<mpv_node*>(prop->data);
                    std::function<void(AbLoopState, std::optional<double>, std::optional<double>)> cb;
                    AbLoopState st;
                    std::optional<double> a_opt;
                    std::optional<double> b_opt;
                    {
                        std::lock_guard lock(mutex_);
                        if (node->format == MPV_FORMAT_DOUBLE) {
                            ab_loop_a_ = node->u.double_;
                        } else {
                            ab_loop_a_ = std::nullopt;
                        }
                        update_ab_loop_state_locked();
                        st = ab_loop_state_.load();
                        a_opt = ab_loop_a_;
                        b_opt = ab_loop_b_;
                        cb = callbacks_.on_ab_loop_changed;
                    }
                    if (cb) cb(st, a_opt, b_opt);
                }
            } else if (name == "ab-loop-b") {
                if (prop->format == MPV_FORMAT_NODE && prop->data) {
                    const auto* node = static_cast<mpv_node*>(prop->data);
                    std::function<void(AbLoopState, std::optional<double>, std::optional<double>)> cb;
                    AbLoopState st;
                    std::optional<double> a_opt;
                    std::optional<double> b_opt;
                    {
                        std::lock_guard lock(mutex_);
                        if (node->format == MPV_FORMAT_DOUBLE) {
                            ab_loop_b_ = node->u.double_;
                        } else {
                            ab_loop_b_ = std::nullopt;
                        }
                        update_ab_loop_state_locked();
                        st = ab_loop_state_.load();
                        a_opt = ab_loop_a_;
                        b_opt = ab_loop_b_;
                        cb = callbacks_.on_ab_loop_changed;
                    }
                    if (cb) cb(st, a_opt, b_opt);
                }
            } else if (name == "sub-visibility") {
                if (prop->format == MPV_FORMAT_FLAG && prop->data) {
                    sub_visibility_.store(*static_cast<int*>(prop->data) != 0, std::memory_order_release);
                }
            } else if (name == "osd-level") {
                if (prop->format == MPV_FORMAT_INT64 && prop->data) {
                    osd_level_.store(*static_cast<int64_t*>(prop->data), std::memory_order_release);
                }
            } else if (name == "speed") {
                if (prop->format == MPV_FORMAT_DOUBLE && prop->data) {
                    double s = *static_cast<double*>(prop->data);
                    speed_.store(s);
                    std::function<void(double)> cb;
                    {
                        std::lock_guard lock(mutex_);
                        cb = callbacks_.on_speed_changed;
                    }
                    if (cb) cb(s);
                }
            } else if (name == "playlist-pos") {
                if (prop->format == MPV_FORMAT_INT64 && prop->data) {
                    playlist_pos_.store(*static_cast<int64_t*>(prop->data), std::memory_order_release);
                }
            } else if (name == "playlist-count") {
                if (prop->format == MPV_FORMAT_INT64 && prop->data) {
                    const int64_t count = *static_cast<int64_t*>(prop->data);
                    const int64_t prev = playlist_count_.exchange(count, std::memory_order_acq_rel);
                    // Crossing 1 <-> 2 changes whether Loop queue belongs to mpv (§3.5) and
                    // whether yt-dlp multi-item playlist paths override current_path_ (§4.4).
                    if ((prev > 1) != (count > 1)) {
                        if (loop_mode_.load() == LoopMode::Playlist) {
                            (void)apply_loop_properties(LoopMode::Playlist);
                        }
                        sync_effective_playlist_item(observed_path_);
                    }
                }
            } else if (name == "path") {
                if (prop->format == MPV_FORMAT_STRING && prop->data && *static_cast<char**>(prop->data)) {
                    observed_path_ = *static_cast<char**>(prop->data);
                } else {
                    observed_path_.clear();
                }
                sync_effective_playlist_item(observed_path_);
            } else if (name == "video-out-params") {
                // MPV_FORMAT_NONE (no video) maps to {0, 0}.
                VideoDisplaySize size{};
                if (prop->format == MPV_FORMAT_NODE && prop->data) {
                    size = parse_video_out_params_node(*static_cast<mpv_node*>(prop->data));
                }
                publish_video_size(size, /*notify_if_unchanged=*/false);
            }
            break;
        }

        case MPV_EVENT_COMMAND_REPLY: {
            // loadfile's reply comes before its file starts, and names the playlist entry.
            const auto* reply = static_cast<const mpv_event_command*>(event->data);
            if ((event->reply_userdata & kReplyMask) != kLoadReply || event->error < 0 || !reply || reply->result.format != MPV_FORMAT_NODE_MAP) break;
            const mpv_node_list* map = reply->result.u.list;
            for (int i = 0; i < map->num; ++i) {
                if (std::string_view(map->keys[i]) == "playlist_entry_id" && map->values[i].format == MPV_FORMAT_INT64) {
                    requested_entry_ = map->values[i].u.int64;
                    requested_entry_load_ = event->reply_userdata & ~kReplyMask;
                }
            }
            break;
        }

        case MPV_EVENT_START_FILE: {
            // Not simply the newest request: with two quick ones, the first file may start after
            // the second was made. Entries mpv added itself (a playlist's) belong to the request
            // that is playing.
            const auto* start = static_cast<const mpv_event_start_file*>(event->data);
            if (start && requested_entry_load_ != 0) {
                if (start->playlist_entry_id == requested_entry_) started_request_ = requested_entry_load_;
            } else {
                started_request_ = load_requests_.load(std::memory_order_acquire);
            }
            {
                std::lock_guard lock(mutex_);
                ytdl_json_.clear();
                ytdl_format_.clear();
                described_gen_ = 0;
                media_ended_ = false;
                if (snap_load_gen_ == started_request_) {
                    snap_started_gen_ = started_request_;
                    snap_file_loaded_ = false;
                    snap_opening_ = true;
                    snap_time_pos_ = 0.0;
                    snap_duration_ = 0.0;
                    effective_path_.clear();
                    effective_history_key_.clear();
                }
            }
            eof_notified_ = false;
            eof_observed_ = false;
            resume_fallback_seek_ = false;
            file_loaded_.store(false, std::memory_order_release);
            eof_reached_.store(false, std::memory_order_release);
            paused_for_cache_.store(false);
            seeking_.store(false);
            opening_.store(true, std::memory_order_release);
            recompute_buffering_state();
            break;
        }

        case MPV_EVENT_FILE_LOADED: {
            if (load_requests_.load(std::memory_order_acquire) != started_request_) {
                break;  // superseded by a newer load_file() (spec §4.2, B2)
            }
            const double resume_target = pending_resume_sec_.exchange(-1.0, std::memory_order_acq_rel);
            if (resume_target > 0.0) {
                resume_in_flight_.store(true, std::memory_order_release);
                resume_fallback_seek_ = true;
                {
                    std::lock_guard lock(mutex_);
                    if (snap_load_gen_ == started_request_) {
                        snap_resume_in_flight_ = true;
                    }
                }
                (void)seek(resume_target, true);
            }
            sync_effective_playlist_item(observed_path_);
            file_loaded_.store(true, std::memory_order_release);
            eof_reached_.store(false, std::memory_order_release);
            {
                std::lock_guard lock(mutex_);
                if (snap_load_gen_ == started_request_) {
                    snap_file_loaded_ = true;
                }
            }
            const PlaybackState loaded_state =
                paused_.load(std::memory_order_acquire) ? PlaybackState::Paused : PlaybackState::Playing;
            update_playback_state(loaded_state, /*force_notify=*/true);
            std::function<void(const std::string&)> loaded_cb;
            std::string title;
            {
                std::lock_guard lock(mutex_);
                loaded_cb = callbacks_.on_file_loaded;
                title = media_title_;
            }
            if (loaded_cb) loaded_cb(title);
            // Read asynchronously: the ytdl hook's result and the format choice (§7.2, §7.3).
            mpv_get_property_async(mpv_, kYtdlJsonReply, "user-data/mpv/ytdl/json-subprocess-result", MPV_FORMAT_NODE);
            mpv_get_property_async(mpv_, kYtdlFormatReply, "ytdl-format", MPV_FORMAT_STRING);
            request_media_details();
            break;
        }

        case MPV_EVENT_SET_PROPERTY_REPLY: {
            if (event->reply_userdata == kPauseSetReply) on_pause_reply();
            break;
        }

        case MPV_EVENT_GET_PROPERTY_REPLY: {
            if ((event->reply_userdata & kReplyMask) == kMediaReply) {
                on_media_reply(event);
                break;
            }
            auto* prop = static_cast<mpv_event_property*>(event->data);
            if (event->error < 0 || !prop || !prop->data) break;
            if (event->reply_userdata == kPauseGetReply && prop->format == MPV_FORMAT_FLAG) {
                adopt_observed_pause(*static_cast<int*>(prop->data) != 0);
            } else if (event->reply_userdata == kYtdlJsonReply && prop->format == MPV_FORMAT_NODE) {
                const auto* node = static_cast<const mpv_node*>(prop->data);
                if (node->format != MPV_FORMAT_NODE_MAP) break;
                for (int i = 0; i < node->u.list->num; ++i) {
                    const mpv_node& v = node->u.list->values[i];
                    if (std::string_view(node->u.list->keys[i]) == "stdout" && v.format == MPV_FORMAT_STRING && v.u.string) {
                        std::lock_guard lock(mutex_);
                        ytdl_json_ = v.u.string;
                    }
                }
            } else if (event->reply_userdata == kYtdlFormatReply && prop->format == MPV_FORMAT_STRING) {
                std::lock_guard lock(mutex_);
                ytdl_format_ = *static_cast<char**>(prop->data);
            }
            break;
        }

        case MPV_EVENT_SEEK: {
            resume_fallback_seek_ = false;
            seeking_.store(true);
            recompute_buffering_state();
            break;
        }

        case MPV_EVENT_PLAYBACK_RESTART: {
            if (load_requests_.load(std::memory_order_acquire) != started_request_) {
                break;  // belongs to a superseded file; preserve new file's opening/resume flags (spec §4.2, B2)
            }
            opening_.store(false, std::memory_order_release);
            seeking_.store(false);
            bool cleared_resume = false;
            if (!resume_fallback_seek_) {
                cleared_resume = resume_in_flight_.exchange(false, std::memory_order_acq_rel);
            }
            {
                std::lock_guard lock(mutex_);
                if (snap_load_gen_ == started_request_) {
                    snap_opening_ = false;
                    if (!resume_fallback_seek_) {
                        snap_resume_in_flight_ = false;
                    }
                }
            }
            if (cleared_resume) {
                clear_start_option_after_resume();  // spec §4.3, B8
            }
            // The observed time-pos may still be the one from before the seek.
            mpv_get_property_async(mpv_, media_reply_id(started_request_, MediaReply::Position), "time-pos", MPV_FORMAT_DOUBLE);
            recompute_buffering_state();
            break;
        }

        case MPV_EVENT_END_FILE: {
            // Replaced by a newer load_file(): that file is opening now (load_file set opening_).
            const bool superseded = load_requests_.load(std::memory_order_acquire) != started_request_;
            {
                const auto* ef = static_cast<const mpv_event_end_file*>(event->data);
                const auto reason = ef ? ef->reason : MPV_END_FILE_REASON_STOP;
                count_media_end(superseded                               ? MediaEnd::Replaced
                                : reason == MPV_END_FILE_REASON_EOF      ? MediaEnd::Eof
                                : reason == MPV_END_FILE_REASON_ERROR    ? MediaEnd::Error
                                                                         : MediaEnd::Stopped);
                std::lock_guard lock(mutex_);
                described_gen_ = 0;
            }
            file_loaded_.store(false, std::memory_order_release);
            eof_reached_.store(false, std::memory_order_release);
            if (!superseded) {
                time_pos_.store(0.0, std::memory_order_release);
                opening_.store(false, std::memory_order_release);
                resume_in_flight_.store(false, std::memory_order_release);
                std::lock_guard lock(mutex_);
                if (snap_load_gen_ == started_request_) {
                    current_path_.clear();
                    current_history_key_.clear();
                    effective_path_.clear();
                    effective_history_key_.clear();
                    snap_file_loaded_ = false;
                    snap_opening_ = false;
                    snap_resume_in_flight_ = false;
                    snap_time_pos_ = 0.0;
                    snap_duration_ = 0.0;
                }
            }
            resume_fallback_seek_ = false;
            seeking_.store(false);
            core_idle_.store(false);
            paused_for_cache_.store(false);
            update_playback_state(PlaybackState::Idle);
            set_buffering_state(false);
            std::function<void(double)> pos_cb;
            {
                std::lock_guard lock(mutex_);
                pos_cb = callbacks_.on_time_pos;
            }
            if (pos_cb) pos_cb(0.0);
            // A failed open (e.g. a remote stream's open_fn refusing) only shows up here (§5.1). Reported
            // after the state above, so the handler already sees an idle, not-opening player.
            // A replaced file's failure (e.g. a Drive open cancelled by the next click) isn't
            // reported: the user has moved on, and the message would name the new file.
            if (const auto* ef = static_cast<mpv_event_end_file*>(event->data);
                !superseded && ef && ef->reason == MPV_END_FILE_REASON_ERROR) {
                std::function<void(const std::string&)> err_cb;
                {
                    std::lock_guard lock(mutex_);
                    err_cb = callbacks_.on_error;
                }
                if (err_cb) err_cb(mpv_error_string(ef->error));
            }
            break;
        }

        default:
            break;
    }

    // Observers compare states themselves, so this only leaves out what changes all the time or
    // isn't in media_state().
    if (event->event_id == MPV_EVENT_PROPERTY_CHANGE) {
        const auto* prop = static_cast<const mpv_event_property*>(event->data);
        static constexpr std::string_view kNames[] = {"duration", "pause", "eof-reached", "volume", "mute", "media-title", "paused-for-cache",
                                                      "seeking", "core-idle", "track-list", "chapter-list", "chapter", "speed", "path"};
        if (prop && prop->name && std::ranges::contains(kNames, std::string_view(prop->name))) notify_media_observer();
    } else if (event->event_id == MPV_EVENT_END_FILE) {
        notify_media_observer();
    }
}

// --- media_state() ---------------------------------------------------------------------------

void Player::set_media_observer(std::function<void()> observer) {
    std::lock_guard lock(mutex_);
    media_observer_ = std::move(observer);
}

void Player::notify_media_observer() {
    std::function<void()> observer;
    {
        std::lock_guard lock(mutex_);
        observer = media_observer_;
    }
    if (observer) observer();
}

// The observed values aren't enough: mpv doesn't report a property again if the next file has the
// same value, so what is stored could be of either file.
void Player::request_media_details() {
    const auto ask = [this](MediaReply which, const char* name, mpv_format format) {
        if (mpv_get_property_async(mpv_, media_reply_id(started_request_, which), name, format) >= 0) ++details_missing_;
    };
    details_missing_ = 0;
    ask(MediaReply::Title, "media-title", MPV_FORMAT_STRING);
    ask(MediaReply::Duration, "duration", MPV_FORMAT_DOUBLE);
    ask(MediaReply::Tracks, "track-list", MPV_FORMAT_NODE);
    ask(MediaReply::Chapters, "chapter-list", MPV_FORMAT_NODE);
    ask(MediaReply::Chapter, "chapter", MPV_FORMAT_INT64);
}

void Player::on_media_reply(const void* event_ptr) {
    const auto* event = static_cast<const mpv_event*>(event_ptr);
    if (((event->reply_userdata & ~kReplyMask) >> 8) != (started_request_ & 0xffff'ffff) ||
        load_requests_.load(std::memory_order_acquire) != started_request_) {
        return;  // of an earlier file
    }
    const auto* prop = static_cast<const mpv_event_property*>(event->data);
    // Without a value the property isn't available: no duration, no chapters.
    const void* data = event->error >= 0 && prop && prop->format != MPV_FORMAT_NONE ? prop->data : nullptr;
    const auto which = static_cast<MediaReply>(event->reply_userdata & 0xff);
    {
        std::lock_guard lock(mutex_);
        if (which == MediaReply::Title) {
            if (data) media_title_ = *static_cast<char* const*>(data);
        } else if (which == MediaReply::Duration) {
            snap_duration_ = data ? *static_cast<const double*>(data) : 0.0;
        } else if (which == MediaReply::Tracks) {
            tracks_ = data ? parse_track_list_node(*static_cast<const mpv_node*>(data)) : std::vector<MediaTrack>{};
        } else if (which == MediaReply::Chapters) {
            chapters_ = data ? parse_chapter_list_node(*static_cast<const mpv_node*>(data)) : std::vector<Chapter>{};
        } else if (which == MediaReply::Chapter) {
            current_chapter_.store(data ? static_cast<int>(*static_cast<const int64_t*>(data)) : -1);
        } else {
            if (data) snap_time_pos_ = *static_cast<const double*>(data);
            ++media_seeks_;
        }
        if (which != MediaReply::Position && --details_missing_ == 0) described_gen_ = started_request_;
    }
    if (which == MediaReply::Position || details_missing_ == 0) notify_media_observer();
}

void Player::count_media_end(MediaEnd reason) {
    std::lock_guard lock(mutex_);
    if (std::exchange(media_ended_, true)) return;
    ++media_ends_;
    media_end_ = reason;
}

MediaState Player::media_state() const {
    MediaState s;
    s.speed = speed_.load();
    s.paused = is_paused();
    s.buffering = is_buffering();
    s.volume = volume_.load();
    s.volume_max = volume_max_.load();
    s.muted = muted_.load();
    std::lock_guard lock(mutex_);
    s.seeks = media_seeks_;
    s.ends = media_ends_;
    s.ended = media_end_;
    if (described_gen_ == 0) return s;
    if (described_gen_ != snap_load_gen_) {  // load_file() was called; mpv is about to end this one
        if (!media_ended_) {
            ++s.ends;
            s.ended = MediaEnd::Replaced;
        }
        return s;
    }
    if (!snap_file_loaded_) return s;  // stop() was called
    s.load = described_gen_;
    s.path = playlist_count_.load(std::memory_order_acquire) > 1 && !effective_path_.empty() ? effective_path_ : current_path_;
    s.title = media_title_;
    s.duration = snap_duration_;
    s.position = snap_time_pos_;
    s.tracks = tracks_;
    s.chapters = chapters_;
    s.chapter = current_chapter_.load();
    return s;
}

} // namespace mpvx
