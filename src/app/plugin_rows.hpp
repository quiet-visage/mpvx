#pragma once

// Rows for the parts of the UI that show what plugins send (docs/plugin-system-spec.md §12).

#include "app-window.h"
#include "mpvx/plugin.hpp"

#include <algorithm>
#include <memory>
#include <string_view>
#include <vector>

namespace mpvx::app {

[[nodiscard]] inline slint::SharedString shared(std::string_view s) { return slint::SharedString(s); }

// Rows that stay are updated in place, so a control keeps its focus and animation.
template <typename Row>
void update_rows(slint::VectorModel<Row>& model, std::vector<Row> rows) {
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (i >= model.row_count()) {
            model.push_back(rows[i]);
        } else if (*model.row_data(i) != rows[i]) {
            model.set_row_data(i, rows[i]);
        }
    }
    while (model.row_count() > rows.size()) model.erase(model.row_count() - 1);
}

template <typename Row>
[[nodiscard]] bool same_rows(const std::shared_ptr<slint::Model<Row>>& a, const std::shared_ptr<slint::Model<Row>>& b) {
    bool same = a && b && a->row_count() == b->row_count();
    for (std::size_t i = 0; same && i < a->row_count(); ++i) same = *a->row_data(i) == *b->row_data(i);
    return same;
}

// `old` if it has the same rows, so that what shows them stays and a click on it isn't lost.
template <typename Row>
[[nodiscard]] std::shared_ptr<slint::Model<Row>> keep_rows(const std::shared_ptr<slint::Model<Row>>& old, std::vector<Row> rows) {
    const std::shared_ptr<slint::Model<Row>> made = std::make_shared<slint::VectorModel<Row>>(std::move(rows));
    return same_rows(old, made) ? old : made;
}

[[nodiscard]] std::vector<PluginButton> button_rows(const std::vector<plugin::ErrorAction>& actions);

// The same row as for mpvx's own settings (docs/plugin-system-spec.md §10.3).
[[nodiscard]] SettingRow setting_row(int index, const plugin::SettingView& view);

} // namespace mpvx::app
