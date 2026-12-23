#pragma once

// Reflection-driven configuration schema (docs/configuration-ui-spec.md §6, §7).
//
// Every setting is declared once, below, as an annotated member. The file reader and writer,
// validation, Settings rows and the field table are generated from these declarations
// (src/schema.hpp, src/config.cpp). Adding a setting means adding one member here.

#include "mpvx/config_problem.hpp"
#include "mpvx/keymap.hpp"
#include "mpvx/reflect.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mpvx {

inline constexpr int64_t kConfigSchemaVersion = 1;

// Settings categories that hold fields (the rail also has Overview, Keybinds and About).
enum class Category : uint8_t { General, Playback, Video, Audio, Subtitles, Library, Cloud, Plugins, MiniPlayer };

enum class SettingKind : uint8_t { Toggle, Segmented, Dropdown, Slider, LanguageList, Folder, Button, Text, RootList };

inline constexpr std::size_t kMaxLibraryRoots = 32;

// --- Enumerations stored in the file ------------------------------------------------------

enum class VolumeMax : uint8_t {
    Normal [[=cfg::name("normal"), =cfg::label("100%")]],
    Boost  [[=cfg::name("boost"),  =cfg::label("150%")]],
};

// Same enumerator names as mpvx::LoopMode, so enum_cast converts between them.
enum class LoopModeSetting : uint8_t {
    Off      [[=cfg::name("off"),      =cfg::label("Off")]],
    File     [[=cfg::name("file"),     =cfg::label("File")]],
    Playlist [[=cfg::name("playlist"), =cfg::label("Playlist")]],
};

enum class HwdecMode : uint8_t {
    AutoSafe [[=cfg::name("auto-safe"), =cfg::label("Auto (safe)")]],
    No       [[=cfg::name("no"),        =cfg::label("Off")]],
    Vaapi    [[=cfg::name("vaapi"),     =cfg::label("VA-API")]],
    Nvdec    [[=cfg::name("nvdec"),     =cfg::label("NVDEC")]],
};

enum class AspectMode : uint8_t {
    Auto  [[=cfg::name("auto"),   =cfg::label("Auto")]],
    R16_9 [[=cfg::name("16:9"),   =cfg::label("16:9")]],
    R4_3  [[=cfg::name("4:3"),    =cfg::label("4:3")]],
    R2_35 [[=cfg::name("2.35:1"), =cfg::label("2.35:1")]],
};

enum class SubAuto : uint8_t {
    No    [[=cfg::name("no"),    =cfg::label("Off")]],
    Exact [[=cfg::name("exact"), =cfg::label("Exact name")]],
    Fuzzy [[=cfg::name("fuzzy"), =cfg::label("Fuzzy")]],
};

enum class FpsCap : uint8_t {
    FullRate [[=cfg::name("full-rate"), =cfg::label("Full rate")]],
    Fps30    [[=cfg::name("30"),        =cfg::label("30 fps")]],
};

// Same enumerator names as the Slint MiniCorner enum.
enum class Corner : uint8_t {
    BottomRight [[=cfg::name("bottom-right"), =cfg::label("Bottom right")]],
    BottomLeft  [[=cfg::name("bottom-left"),  =cfg::label("Bottom left")]],
    TopRight    [[=cfg::name("top-right"),    =cfg::label("Top right")]],
    TopLeft     [[=cfg::name("top-left"),     =cfg::label("Top left")]],
};

// Same order as Theme.appearance in ui/theme.slint (docs/glass-visual-language-ui-spec.md §4.1).
enum class Appearance : uint8_t {
    System [[=cfg::name("system"), =cfg::label("Match system")]],
    Dark   [[=cfg::name("dark"),   =cfg::label("Dark")]],
    Light  [[=cfg::name("light"),  =cfg::label("Light")]],
};

// Same order as ThemePresets.dark-palette() in ui/themes.slint.
enum class DarkTheme : uint8_t {
    Obsidian        [[=cfg::name("obsidian"),         =cfg::label("Obsidian")]],
    CatppuccinMocha [[=cfg::name("catppuccin-mocha"), =cfg::label("Catppuccin Mocha")]],
    Nord            [[=cfg::name("nord"),             =cfg::label("Nord")]],
    Gruvbox         [[=cfg::name("gruvbox"),          =cfg::label("Gruvbox")]],
    RosePine        [[=cfg::name("rose-pine"),        =cfg::label("Rosé Pine")]],
};

// Same order as ThemePresets.light-palette() in ui/themes.slint.
enum class LightTheme : uint8_t {
    Alabaster       [[=cfg::name("alabaster"),        =cfg::label("Alabaster")]],
    CatppuccinLatte [[=cfg::name("catppuccin-latte"), =cfg::label("Catppuccin Latte")]],
    NordSnow        [[=cfg::name("nord-snow"),        =cfg::label("Nord Snow")]],
    SolarizedLight  [[=cfg::name("solarized-light"),  =cfg::label("Solarized Light")]],
    RosePineDawn    [[=cfg::name("rose-pine-dawn"),   =cfg::label("Rosé Pine Dawn")]],
};

// Google Drive save options (docs/google-drive-spec.md §8.1).
enum class SaveContainer : uint8_t {
    Mkv [[=cfg::name("mkv"), =cfg::label("MKV")]],
    Mp4 [[=cfg::name("mp4"), =cfg::label("MP4")]],
};

// yt-dlp --cookies-from-browser values.
enum class CookieBrowser : uint8_t {
    None     [[=cfg::name("none"),     =cfg::label("None")]],
    Firefox  [[=cfg::name("firefox"),  =cfg::label("Firefox")]],
    Chromium [[=cfg::name("chromium"), =cfg::label("Chromium")]],
    Chrome   [[=cfg::name("chrome"),   =cfg::label("Chrome")]],
    Brave    [[=cfg::name("brave"),    =cfg::label("Brave")]],
    Edge     [[=cfg::name("edge"),     =cfg::label("Edge")]],
    Vivaldi  [[=cfg::name("vivaldi"),  =cfg::label("Vivaldi")]],
    Opera    [[=cfg::name("opera"),    =cfg::label("Opera")]],
};

// cfg::validate checks for Text fields.
bool validate_ytdlp_path(std::string_view value, std::string& msg);

// --- config.toml sections ------------------------------------------------------------------

struct InterfaceConfig {
    [[=cfg::label("Appearance"), =cfg::help("Dark or light polarity. Match system follows your desktop.")]]
    Appearance appearance = Appearance::System;

    [[=cfg::label("Dark theme"), =cfg::help("Color palette used when dark appearance is active.")]]
    DarkTheme dark_theme = DarkTheme::Obsidian;

    [[=cfg::label("Light theme"), =cfg::help("Color palette used when light appearance is active.")]]
    LightTheme light_theme = LightTheme::Alabaster;

    [[=cfg::label("Ambient glow"), =cfg::help("Tint the library background with colors from the video you're looking at.")]]
    bool ambient_glow = true;

    [[=cfg::label("Reduce transparency"), =cfg::help("Use solid panels instead of frosted glass.")]]
    bool reduce_transparency = false;

    [[=cfg::label("Hide controls after"), =cfg::help("Player controls fade out after this much pointer inactivity."),
      =cfg::range{1000, 10000, 500}, =cfg::unit("ms")]]
    int hud_hide_delay_ms = 2500;

    [[=cfg::label("Remember sidebar"), =cfg::help("Restore the library sidebar as you left it.")]]
    bool remember_sidebar = true;

    friend bool operator==(const InterfaceConfig&, const InterfaceConfig&) = default;
};

struct PlaybackConfig {
    [[=cfg::label("Default speed"), =cfg::help("Each session starts at this speed. The player popover changes it for the current session only."),
      =cfg::range{0.25, 4.0, 0.05}, =cfg::unit("×")]]
    double speed = 1.0;

    [[=cfg::label("Seek step"), =cfg::help("Left / Right arrows seek by this amount."),
      =cfg::range{1, 60, 1}, =cfg::unit("s")]]
    int seek_step_s = 5;

    [[=cfg::label("Volume step"), =cfg::help("Up / Down arrows change the volume by this amount."),
      =cfg::range{1, 20, 1}, =cfg::unit("%")]]
    int volume_step = 5;

    [[=cfg::label("Maximum volume"), =cfg::help("Boost allows amplification up to 150%.")]]
    VolumeMax volume_max = VolumeMax::Boost;

    [[=cfg::label("Remember volume"), =cfg::help("Start at the volume you last used.")]]
    bool remember_volume = true;

    [[=cfg::label("Loop mode"), =cfg::help("Default loop behaviour for new sessions.")]]
    LoopModeSetting loop_mode = LoopModeSetting::Off;

    // docs/playlists-queue-spec.md §3.4, §7.7
    [[=cfg::label("Autoplay"), =cfg::help("Play the next video in the queue when one ends.")]]
    bool autoplay = false;

    [[=cfg::label("Autoplay countdown"),
      =cfg::help("Seconds to show the next video before it starts. 0 starts it right away."),
      =cfg::range{0, 10, 1}, =cfg::unit("s")]]
    int autoplay_delay = 0;

    // docs/android-port-spec.md §5.4. Off: the player's headphones button does it on demand.
    [[=cfg::label("Background audio"),
      =cfg::help("Keep playing the sound when the screen locks or you leave the app."),
      =cfg::android_only]]
    bool background_audio = false;

    // docs/watch-history-resume-spec.md §3.4
    [[=cfg::label("Resume where you left off"),
      =cfg::help("Continue partly watched videos from the last position."),
      =cfg::group("Resume")]]
    bool resume = true;

    [[=cfg::label("Resume rewind"),
      =cfg::help("Seconds subtracted from the saved position when resuming."),
      =cfg::range{0, 15, 1}, =cfg::unit("s"), =cfg::group("Resume")]]
    int resume_rewind_s = 0;

    [[=cfg::label("Start saving progress at"),
      =cfg::help("Percentage watched before playback progress is saved."),
      =cfg::range{0, 25, 1}, =cfg::unit("%"), =cfg::group("Resume")]]
    int resume_start_pct = 5;

    [[=cfg::label("Maximum start threshold"),
      =cfg::help("Cap on the start threshold in seconds. 0 disables the cap."),
      =cfg::range{0, 300, 5}, =cfg::unit("s"), =cfg::group("Resume")]]
    int resume_start_cap_s = 60;

    [[=cfg::label("Mark watched near end"),
      =cfg::help("Remaining percentage at which a video is automatically marked watched."),
      =cfg::range{1, 25, 1}, =cfg::unit("%"), =cfg::group("Resume")]]
    int watched_end_pct = 5;

    [[=cfg::label("Maximum end threshold"),
      =cfg::help("Cap on remaining seconds for automatic completion. 0 disables the cap."),
      =cfg::range{0, 600, 10}, =cfg::unit("s"), =cfg::group("Resume")]]
    int watched_end_cap_s = 120;

    friend bool operator==(const PlaybackConfig&, const PlaybackConfig&) = default;
};

struct VideoConfig {
    [[=cfg::label("Hardware decoding"), =cfg::help("Auto (safe) uses the GPU only for codecs mpv considers stable.")]]
    HwdecMode hwdec = HwdecMode::AutoSafe;

    [[=cfg::label("Aspect ratio"), =cfg::help("Override the video's aspect ratio. Auto uses the file's own.")]]
    AspectMode aspect = AspectMode::Auto;

    friend bool operator==(const VideoConfig&, const VideoConfig&) = default;
};

struct AudioConfig {
    [[=cfg::label("Preferred languages"), =cfg::help("ISO 639 codes in order of preference, e.g. jpn, eng."),
      =cfg::languages{}]]
    std::vector<std::string> languages;

    friend bool operator==(const AudioConfig&, const AudioConfig&) = default;
};

struct SubtitlesConfig {
    [[=cfg::label("Preferred languages"), =cfg::help("ISO 639 codes in order of preference, e.g. eng, jpn."),
      =cfg::languages{}]]
    std::vector<std::string> languages;

    [[=cfg::label("Show subtitles"), =cfg::help("Display the selected subtitle track when a file starts.")]]
    bool visible = true;

    [[=cfg::label("Load external files"), =cfg::help("Load subtitle files next to the video: exact name match, or fuzzy.")]]
    SubAuto auto_load = SubAuto::Exact;

    friend bool operator==(const SubtitlesConfig&, const SubtitlesConfig&) = default;
};

struct LibraryConfig {
    // URIs: absolute local paths or gdrive://… (docs/google-drive-spec.md §6.1). Replaces the
    // legacy single `root` key, which is migrated on load (src/config.cpp).
    [[=cfg::label("Library folders"),
      =cfg::help("Folders the library scans. Empty uses the system Videos folder."),
      =cfg::roots{}]]
    std::vector<std::string> roots;  // empty = resolve_xdg_videos_dir(); at most kMaxLibraryRoots

    [[=cfg::label("Thumbnails"), =cfg::help("Generate preview images for videos.")]]
    bool thumbnails = true;

    [[=cfg::label("Clear thumbnail cache"), =cfg::help("Delete generated thumbnails. They are rebuilt as needed.")]]
    cfg::action clear_thumbnail_cache;

    // docs/watch-history-resume-spec.md §3.4, §7.2
    [[=cfg::label("Save watch history"),
      =cfg::help("Record playback positions and completed videos. Turning off pauses tracking without deleting history."),
      =cfg::group("Watch history")]]
    bool record_watch_history = true;

    [[=cfg::label("Update thumbnails during playback"),
      =cfg::help("Capture a live frame for in-progress videos that do not have cover artwork."),
      =cfg::group("Watch history")]]
    bool capture_playback_frames = true;

    [[=cfg::label("History limit"),
      =cfg::help("Maximum entries kept in watch history. Oldest finished items are evicted first."),
      =cfg::range{100, 50000, 100}, =cfg::group("Watch history")]]
    int max_history_entries = 10000;

    [[=cfg::label("Progress save interval"),
      =cfg::help("How often playback progress is flushed to disk while watching."),
      =cfg::range{5, 60, 5}, =cfg::unit("s"), =cfg::group("Watch history")]]
    int history_flush_interval_s = 10;

    [[=cfg::label("Prune missing history"),
      =cfg::help("Remove watch history entries whose local video file no longer exists."),
      =cfg::group("Watch history")]]
    cfg::action prune_missing_watch_history;

    [[=cfg::label("Clear watch history"), =cfg::help("Forget positions and watched marks for every video."),
      =cfg::danger{}, =cfg::group("Watch history")]]
    cfg::action clear_watch_history;

    friend bool operator==(const LibraryConfig&, const LibraryConfig&) = default;
};

struct CloudConfig {
    [[=cfg::label("Google Drive"), =cfg::help("Show Drive folders, play Drive videos and save to Drive.")]]
    bool enabled = true;

    [[=cfg::label("Save format"), =cfg::help("yt-dlp format for saving. Empty follows what mpv plays (bv*+ba/b)."),
      =cfg::placeholder("bv*+ba/b"), =cfg::group("Saving")]]
    std::string save_format;

    [[=cfg::label("Container"), =cfg::help("Used when video and audio are merged."), =cfg::group("Saving")]]
    SaveContainer save_container = SaveContainer::Mkv;

    [[=cfg::label("Save subtitles"), =cfg::help("Embed subtitles in your preferred languages in the saved video."), =cfg::group("Saving")]]
    bool save_subtitles = true;

    [[=cfg::label("Simultaneous transfers"), =cfg::range{1, 3, 1}, =cfg::group("Saving")]]
    int max_active_transfers = 1;

    [[=cfg::label("Resume transfers at startup"), =cfg::group("Saving")]]
    bool resume_transfers_on_start = true;

    [[=cfg::label("Staging folder"), =cfg::help("Where videos are prepared before upload. Empty uses the cache folder."),
      =cfg::group("Saving")]]
    std::filesystem::path staging_dir;  // empty = $XDG_CACHE_HOME/mpvx/staging

    [[=cfg::label("yt-dlp"), =cfg::help("Path to yt-dlp. Empty searches PATH."), =cfg::placeholder("yt-dlp"),
      =cfg::validate{&validate_ytdlp_path}, =cfg::group("yt-dlp")]]
    std::string ytdlp_path;

    [[=cfg::label("Browser cookies"), =cfg::help("Let yt-dlp use a browser's sign-ins for videos that require them."),
      =cfg::group("yt-dlp")]]
    CookieBrowser cookies_from_browser = CookieBrowser::None;

    [[=cfg::label("Drive thumbnails from video frames"),
      =cfg::help("When Drive has no preview image, grab a frame. Uses some bandwidth."), =cfg::group("Library")]]
    bool frame_thumbnails = true;

    friend bool operator==(const CloudConfig&, const CloudConfig&) = default;
};

struct PluginsConfig {
    [[=cfg::label("Check for updates"), =cfg::help("Once a day, and when you open this page. Updates are only installed when you click them.")]]
    bool check_updates = true;
    friend bool operator==(const PluginsConfig&, const PluginsConfig&) = default;
};

// The names that yt-dlp has for browsers; the last two need a profile (docs/plugin-system-spec.md §10.9).
enum class SignInBrowser : uint8_t {
    None          [[=cfg::name("none"),           =cfg::label("None")]],
    Firefox       [[=cfg::name("firefox"),        =cfg::label("Firefox")]],
    Chromium      [[=cfg::name("chromium"),       =cfg::label("Chromium")]],
    Chrome        [[=cfg::name("chrome"),         =cfg::label("Chrome")]],
    Brave         [[=cfg::name("brave"),          =cfg::label("Brave")]],
    Edge          [[=cfg::name("edge"),           =cfg::label("Edge")]],
    Vivaldi       [[=cfg::name("vivaldi"),        =cfg::label("Vivaldi")]],
    Opera         [[=cfg::name("opera"),          =cfg::label("Opera")]],
    Whale         [[=cfg::name("whale"),          =cfg::label("Whale")]],
    OtherFirefox  [[=cfg::name("other_firefox"),  =cfg::label("Other (Firefox)")]],
    OtherChromium [[=cfg::name("other_chromium"), =cfg::label("Other (Chromium)")]],
};

struct BrowserSignInConfig {
    [[=cfg::label("Browser"), =cfg::help("For videos that you can only save when signed in. A plugin must ask you for each site."),
      =cfg::group("Browser sign-ins")]]
    SignInBrowser browser = SignInBrowser::None;

    [[=cfg::label("Profile folder"), =cfg::help("The browser's own if empty. Needed for \"Other\"."), =cfg::group("Browser sign-ins")]]
    std::filesystem::path profile;

    friend bool operator==(const BrowserSignInConfig&, const BrowserSignInConfig&) = default;
};

struct MiniConfig {
    [[=cfg::label("Frame rate"), =cfg::help("Cap the mini player at 30 fps to save power. The player popover changes it for the current session only.")]]
    FpsCap fps_cap = FpsCap::FullRate;

    [[=cfg::label("Corner"), =cfg::help("Where the mini player docks.")]]
    Corner corner = Corner::BottomRight;

    [[=cfg::label("Remember last corner"), =cfg::help("Dock where you last dropped the mini player.")]]
    bool corner_follows_last = true;

    friend bool operator==(const MiniConfig&, const MiniConfig&) = default;
};

struct Config {
    [[=cfg::label("General"), =Category::General]]       InterfaceConfig interface;
    [[=cfg::label("Playback"), =Category::Playback]]     PlaybackConfig playback;
    [[=cfg::label("Video"), =Category::Video]]           VideoConfig video;
    [[=cfg::label("Audio"), =Category::Audio]]           AudioConfig audio;
    [[=cfg::label("Subtitles"), =Category::Subtitles]]   SubtitlesConfig subtitles;
    [[=cfg::label("Library"), =Category::Library]]       LibraryConfig library;
    [[=cfg::label("Cloud"), =Category::Cloud]]           CloudConfig cloud;
    [[=cfg::label("Plugins"), =Category::Plugins]]       PluginsConfig plugins;
    [[=cfg::label("Browser sign-ins"), =Category::Plugins]] BrowserSignInConfig browser_sign_in;
    [[=cfg::label("Mini Player"), =Category::MiniPlayer]] MiniConfig mini;
    [[=cfg::custom{}]]                                    Keymap keybinds;  // [keybinds], own codec (§7.2, §8)

    friend bool operator==(const Config&, const Config&) = default;
};

// --- state.toml: remembered UI state, never shown in Settings (spec §7.1) ------------------

enum class SettingsPage : uint8_t {
    Overview, General, Playback, Video, Audio, Subtitles, Library, Cloud, Plugins, MiniPlayer, Keybinds, About,
};

struct PlayerState {
    [[=cfg::range{0, 150, 0}]] double volume = 100.0;
    friend bool operator==(const PlayerState&, const PlayerState&) = default;
};
struct InterfaceState {
    bool sidebar_open = true;
    friend bool operator==(const InterfaceState&, const InterfaceState&) = default;
};
struct MiniPlayerState {
    Corner corner = Corner::BottomRight;
    friend bool operator==(const MiniPlayerState&, const MiniPlayerState&) = default;
};
struct WindowState {
    [[=cfg::range{0, 16384, 1}]] int width = 0;   // 0 = not recorded
    [[=cfg::range{0, 16384, 1}]] int height = 0;
    bool maximized = false;
    friend bool operator==(const WindowState&, const WindowState&) = default;
};

// Renderer policy (docs/glass-visual-language-ui-spec.md §3.2): Skia → FemtoVG → software.
// `pending` is the crash sentinel: it names the renderer being tried and is cleared once its
// first frame is confirmed. Finding it set at start-up means that attempt crashed.
enum class RendererChoice : uint8_t {
    None     [[=cfg::name("none"),     =cfg::label("None")]],
    Skia     [[=cfg::name("skia"),     =cfg::label("Skia")]],
    Femtovg  [[=cfg::name("femtovg"),  =cfg::label("FemtoVG")]],
    Software [[=cfg::name("software"), =cfg::label("Software")]],
};
struct RendererState {
    RendererChoice pending = RendererChoice::None;
    // Process that wrote `pending`. If it is still running, the sentinel belongs to a concurrent
    // instance, not a crash, so it must not demote.
    [[=cfg::range{0, 2147483647, 1}]] int pending_pid = 0;
    RendererChoice confirmed = RendererChoice::Skia;
    // mpvx + Slint version; a change resets the policy to Skia (an update may fix a crash).
    [[=cfg::range{0, 2000000000, 1}]] int version_key = 0;
    friend bool operator==(const RendererState&, const RendererState&) = default;
};

struct State {
    [[=cfg::state{}]] PlayerState player;
    [[=cfg::state{}]] InterfaceState interface;
    [[=cfg::state{}]] MiniPlayerState mini;
    [[=cfg::state{}]] WindowState window;
    [[=cfg::state{}]] RendererState renderer;
    friend bool operator==(const State&, const State&) = default;
};

// --- Field table (generated) ---------------------------------------------------------------

using FieldId = uint16_t;

struct FieldMeta {
    FieldId id;
    SettingKind kind;
    Category category;
    uint64_t key_hash;           // FNV-1a 64 of "section.key"
    const char* section;         // "playback"
    const char* key;             // "seek_step_s"
    const char* section_label;   // "Playback"
    const char* label;
    const char* help;            // "" if none
    const char* unit;            // "" if none
    const char* was;             // migration alias "old_section.old_key", or "" if none
    const char* placeholder;     // Text: hint shown when empty, or "" if none
    const char* group;           // sub-heading on the category page, or "" if none
    double min, max, step;       // cfg::range (0 for non-numbers)
    bool has_range;
    bool is_integer;
    bool danger;
    std::span<const char* const> choice_names;   // enums: file spellings
    std::span<const char* const> choice_labels;  // enums: display labels
};

// monostate: Button. bool: Toggle. double: Slider. size_t: enum index. string: Folder (UTF-8
// path) or Text. vector<string>: LanguageList or RootList.
using FieldValue = std::variant<std::monostate, bool, double, std::size_t, std::string, std::vector<std::string>>;

enum class SetStatus : uint8_t { Ok, Adjusted, Invalid };
struct SetResult {
    SetStatus status{SetStatus::Ok};
    std::string message;  // why the value was adjusted or rejected
};

[[nodiscard]] std::span<const FieldMeta> config_fields() noexcept;
[[nodiscard]] std::optional<FieldId> find_config_field(std::string_view section, std::string_view key) noexcept;
[[nodiscard]] FieldValue get_field(const Config&, FieldId);
SetResult set_field(Config&, FieldId, const FieldValue&);
[[nodiscard]] bool field_is_default(const Config&, FieldId);
void reset_field(Config&, FieldId);
[[nodiscard]] std::string format_field_value(const Config&, FieldId);  // display text with unit
[[nodiscard]] const Config& default_config();

// Every field inside its declared domain: ranges and steps for numbers, a declared enumerator
// for enums, ISO 639 codes for language lists, canonical and conflict-free keybinds. Used by
// the fuzzers and tests.
[[nodiscard]] bool all_fields_valid(const Config&);
[[nodiscard]] bool is_language_code(std::string_view) noexcept;
[[nodiscard]] bool keymap_valid(const Keymap&);

// Library roots (docs/google-drive-spec.md §6.1). normalize_library_roots trims each entry,
// lexically normalizes local paths, drops empties, duplicates and roots nested inside another
// root of the same kind (and account), drops entries that are neither an absolute path nor a
// gdrive:// library-root URI, and caps the list at kMaxLibraryRoots. One bad entry never
// discards the others, so it always returns true; `msg` describes any adjustment ("" if none).
[[nodiscard]] bool is_valid_library_root(std::string_view uri) noexcept;
[[nodiscard]] bool normalize_library_roots(std::vector<std::string>& roots, std::string& msg);
// The existing root that `candidate` duplicates or is nested in, or nullopt.
[[nodiscard]] std::optional<std::string> library_root_container(std::span<const std::string> roots,
                                                                std::string_view candidate);
// No ASCII control characters (Text fields).
[[nodiscard]] bool has_control_chars(std::string_view s) noexcept;

// --- Load / save (spec §7.4) ------------------------------------------------------------------

struct PassthroughEntry {
    std::string section;  // "" for root keys
    std::string key;
    std::string raw;      // value source text, verbatim
    friend bool operator==(const PassthroughEntry&, const PassthroughEntry&) = default;
};

struct WriteMode {
    bool read_only{false};
    std::string reason;  // shown in the read-only banner
    friend bool operator==(const WriteMode&, const WriteMode&) = default;
};

struct LoadResult {
    Config config;                              // always usable: defaults + every valid value
    std::vector<ConfigProblem> problems;
    std::vector<PassthroughEntry> passthrough;  // unknown tables/keys, written back unchanged
    WriteMode mode;
    bool file_existed{false};
    std::string original;  // original bytes, set when the file had problems (for config.toml.bak)
};

[[nodiscard]] bool has_errors_or_warnings(std::span<const ConfigProblem>) noexcept;
[[nodiscard]] std::size_t count_errors_or_warnings(std::span<const ConfigProblem>) noexcept;

[[nodiscard]] LoadResult parse_config(std::string_view content) noexcept;            // pure
[[nodiscard]] LoadResult load_config(const std::filesystem::path& path) noexcept;    // read + parse
[[nodiscard]] std::string serialize_config(const Config&, std::span<const PassthroughEntry> passthrough);

struct StateLoadResult {
    State state;
    std::vector<ConfigProblem> problems;
};
[[nodiscard]] StateLoadResult parse_state(std::string_view content) noexcept;
[[nodiscard]] StateLoadResult load_state(const std::filesystem::path& path) noexcept;
[[nodiscard]] std::string serialize_state(const State&);

// Reason the directory that will hold `file` cannot be written, or "" if it can.
[[nodiscard]] std::string unwritable_reason(const std::filesystem::path& file);

// --- ConfigStore: the live, validated config (GUI thread) ----------------------------------

class ConfigStore {
public:
    ConfigStore() = default;
    ConfigStore(LoadResult loaded, std::filesystem::path path);

    [[nodiscard]] const Config& config() const noexcept { return config_; }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    [[nodiscard]] const WriteMode& mode() const noexcept { return mode_; }
    [[nodiscard]] const std::vector<ConfigProblem>& problems() const noexcept { return problems_; }

    // Validate, apply, notify on_changed and mark dirty. Invalid values change nothing.
    SetResult set(FieldId id, const FieldValue& value);
    void reset(FieldId id);
    void reset_all();
    // Keybinds are edited as a whole keymap; the caller resolves conflicts first (§4.5).
    void set_keymap(Keymap keymap);
    // `enabled` of the [plugin-<id>] tables (docs/plugin-system-spec.md §10.3), by plugin ID. Not
    // part of Config: replace() and reset_all() leave them alone.
    [[nodiscard]] std::map<std::string, bool> plugin_switches() const;
    void set_plugin_enabled(std::string_view id, bool on);
    // The other values in them, by plugin ID and key. Lists are left out: no setting has one.
    using PluginValue = std::variant<bool, double, std::string>;
    using PluginValues = std::map<std::string, PluginValue>;
    [[nodiscard]] std::map<std::string, PluginValues> plugin_values() const;
    void set_plugin_value(std::string_view id, std::string_view key, const std::optional<PluginValue>& value);  // nullopt removes it
    // Shortcuts of plugins' commands, in [keybinds] as "plugin-<id>_<command>". nullopt = not set.
    [[nodiscard]] std::optional<Bindings> plugin_keybind(std::string_view key) const;
    void set_plugin_keybind(std::string_view key, const std::optional<Bindings>& chords);
    // Replace the whole config (Undo, Reload from disk). Notifies on_changed for every field.
    void replace(Config next);
    void reload(LoadResult loaded);

    [[nodiscard]] bool dirty() const noexcept { return dirty_; }
    // Serialized file content; clears the dirty flag.
    [[nodiscard]] std::string take_serialized();
    // Original bytes of a file that had problems, returned once (the first save keeps a .bak).
    [[nodiscard]] std::optional<std::string> take_backup();

    std::function<void(FieldId)> on_changed;  // after a field's value changed
    std::function<void()> on_dirty;           // the config needs saving (arm the debounce)
    std::function<void()> on_replaced;        // after replace()/reload(): refresh everything
    std::function<void()> on_keymap_changed;  // after the keymap changed (any cause)

private:
    void mark_dirty();
    void set_raw(std::string_view section, std::string_view key, std::optional<std::string> raw);

    Config config_;
    std::filesystem::path path_;
    std::vector<PassthroughEntry> passthrough_;
    std::vector<ConfigProblem> problems_;
    WriteMode mode_;
    std::optional<std::string> backup_;
    bool dirty_{false};
};

} // namespace mpvx
