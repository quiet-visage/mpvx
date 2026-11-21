// Must NOT compile: a malformed default chord is a compile error (spec §8.1).
#include "mpvx/keymap.hpp"

enum class Demo { A [[=mpvx::bind("Crtl+B")]] };

int main() { return 0; }
