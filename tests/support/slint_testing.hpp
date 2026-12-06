#pragma once
// Slint's testing backend can be installed once per process. One shared guard (an inline
// function's static is shared across translation units) lets every UI test file call this, also
// when all test cases run in a single process, as `task android:test` does on the device.
#include <slint.h>
#include <private/slint_testing_internal.h>

inline void ensure_slint_testing_backend() {
    static const bool initialized = [] {
        slint::cbindgen_private::slint_testing_init_backend();
        return true;
    }();
    (void)initialized;
}
