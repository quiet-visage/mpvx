#include "app-window.h"
#include "mpvx/library.hpp"
#include "mpvx/player.hpp"
#include "mpvx/reflect.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string_view>

namespace {

enum class Fruit : uint8_t {
    Apple,
    BloodOrange [[=mpvx::cfg::name("blood-orange")]],
    Kiwi,
};

} // namespace

TEST_CASE("enum_name and enum_from_name use cfg::name or the identifier", "[reflect]") {
    STATIC_REQUIRE(mpvx::enum_count<Fruit>() == 3);
    STATIC_REQUIRE(mpvx::enum_name(Fruit::Apple) == "Apple");
    STATIC_REQUIRE(mpvx::enum_name(Fruit::BloodOrange) == "blood-orange");
    STATIC_REQUIRE(mpvx::enum_from_name<Fruit>("blood-orange") == Fruit::BloodOrange);
    STATIC_REQUIRE(mpvx::enum_from_name<Fruit>("BloodOrange") == Fruit::BloodOrange);
    STATIC_REQUIRE(!mpvx::enum_from_name<Fruit>("blood_orange").has_value());
    STATIC_REQUIRE(mpvx::enum_index(Fruit::Kiwi) == 2);
    STATIC_REQUIRE(mpvx::enum_from_index<Fruit>(1) == Fruit::BloodOrange);
    STATIC_REQUIRE(!mpvx::enum_valid(static_cast<Fruit>(7)));
    STATIC_REQUIRE(std::string_view(mpvx::snake_case("CycleAudioTrack")) == "cycle_audio_track");
    STATIC_REQUIRE(std::string_view(mpvx::snake_case("R16_9")) == "r16_9");
}

TEST_CASE("enum_cast parity", "[reflect]") {
    REQUIRE(mpvx::enum_cast<LoopMode>(mpvx::LoopMode::File) == LoopMode::File);
    REQUIRE(mpvx::enum_cast<LoopMode>(mpvx::LoopMode::Playlist) == LoopMode::Playlist);
    REQUIRE(mpvx::enum_cast<AbLoopState>(mpvx::AbLoopState::SetA) == AbLoopState::SetA);
    REQUIRE(mpvx::enum_cast<PickerNavKind>(mpvx::LibraryNavKind::ContinueWatching) ==
            PickerNavKind::ContinueWatching);
    REQUIRE(mpvx::enum_cast<mpvx::LibraryNavKind>(PickerNavKind::Folder) == mpvx::LibraryNavKind::Folder);
    REQUIRE(mpvx::enum_cast<mpvx::LibrarySortMode>(PickerSortMode::Progress) ==
            mpvx::LibrarySortMode::Progress);
}
