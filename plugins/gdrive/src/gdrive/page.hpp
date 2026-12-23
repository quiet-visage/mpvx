#pragma once

// The plugin's page in Settings (docs/plugin-system-spec.md §10.4).

#include "cloud/types.hpp"
#include "gdrive/saving.hpp"
#include "sdk/wire/ui.hpp"

#include <optional>
#include <string>
#include <vector>

namespace mpvx::gdrive {

struct PageState {
    std::vector<cloud::Account> accounts;
    std::vector<cloud::OAuthClient> clients;
    std::optional<cloud::SaveTarget> target;
    Tools tools;
    bool other_window{false};  // which has the transfers
};

[[nodiscard]] plugin::wire::PageUiParams make_page(const PageState& s);

// The page of Google's that a setup step is about: 1 to 5, or "".
[[nodiscard]] std::string setup_page(int step);

} // namespace mpvx::gdrive
