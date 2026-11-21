// Must NOT compile: enum_cast between enums whose enumerator names differ (spec §7.5).
#include "mpvx/reflect.hpp"

enum class A { Off, File, Playlist };
enum class B { Off, File, Shuffle };

int main() {
    return static_cast<int>(mpvx::enum_cast<B>(A::File));
}
