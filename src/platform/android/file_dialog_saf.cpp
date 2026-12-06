// Android FilePicker backend (docs/android-port-spec.md §6.3). Phase 2 implements it with
// ACTION_OPEN_DOCUMENT(_TREE) through MpvxActivity; until then no picker can be shown.
#include "android_platform.hpp"

#include "mpvx/file_dialog.hpp"

namespace mpvx {

DialogResult run_file_dialog_blocking(const DialogRequest& /*request*/, std::stop_token /*stop*/) {
    return DialogResult{.status = DialogStatus::Unavailable, .path = {}};
}

} // namespace mpvx
