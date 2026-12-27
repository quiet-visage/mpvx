#pragma once
// Slint's testing backend can be installed once per process. One shared guard (an inline
// function's static is shared across translation units) lets every UI test file call this, also
// when all test cases run in a single process, as `task android:test` does on the device.
#include <slint.h>
#include <private/slint_testing_internal.h>

// Set by a test that has installed a platform of its own, in a process of its own.
inline bool slint_has_other_platform = false;

inline void ensure_slint_testing_backend() {
    static const bool initialized = [] {
        if (!slint_has_other_platform) slint::cbindgen_private::slint_testing_init_backend();
        return true;
    }();
    (void)initialized;
}
