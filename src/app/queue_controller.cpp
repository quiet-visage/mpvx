#include "app/queue_controller.hpp"

#include "app/playlist_picker.hpp"
#include "mpvx/thread_check.hpp"

#include <algorithm>
#include <format>
#include <utility>

namespace mpvx::app {

std::shared_ptr<QueueController> QueueController::install(const slint::ComponentHandle<MainWindow>& ui,
                                                          std::shared_ptr<PlaybackQueue> queue, Hooks hooks) {
    std::shared_ptr<QueueController> self(
        new QueueController(slint::ComponentWeakHandle(ui), std::move(queue), std::move(hooks)));
    if (auto locked = self->ui_.lock()) self->wire(**locked);  // non-const access for the setters
    return self;
}

QueueController::QueueController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<PlaybackQueue> queue,
                                 Hooks hooks)
    : ui_(std::move(ui)), queue_(std::move(queue)), hooks_(std::move(hooks)) {}

void QueueController::wire(MainWindow& ui) {
    std::weak_ptr<QueueController> weak = shared_from_this();
    ui.on_queue_popover_requested([weak] {
        if (auto s = weak.lock()) s->toggle();
    });
    ui.on_queue_jump([weak](int i) {
        if (auto s = weak.lock()) s->jump(i);
    });
    ui.on_queue_remove([weak](int i) {
        if (auto s = weak.lock()) s->remove(i);
    });
    ui.on_queue_move([weak](int d) {
        if (auto s = weak.lock()) s->move_highlight(d);
    });
    ui.on_picker_queue_action([weak](slint::SharedString path, slint::SharedString verb, slint::SharedString section) {
        if (auto s = weak.lock()) s->queue_action(std::string_view(path), std::string_view(verb), std::string_view(section));
    });
}

bool QueueController::open() const {
    auto ui = ui_.lock();
    return ui && (*ui)->get_active_popover() == ActivePopover::Queue;
}

void QueueController::toggle() {
    MPVX_ASSERT_GUI_THREAD();
    auto ui = ui_.lock();
    if (!ui) return;
    if ((*ui)->get_active_popover() == ActivePopover::Queue) {
        (*ui)->set_active_popover(ActivePopover::None);
        return;
    }
    highlight_ = queue_->empty() ? -1 : static_cast<int>(queue_->position());  // starts at the current entry
    publish();
    (*ui)->set_active_popover(ActivePopover::Queue);
}

void QueueController::refresh() {
    MPVX_ASSERT_GUI_THREAD();
    if (!open()) return;
    const int n = static_cast<int>(queue_->size());
    highlight_ = n == 0 ? -1 : std::clamp(highlight_, 0, n - 1);
    publish();
}

void QueueController::publish() {
    auto ui = ui_.lock();
    if (!ui) return;
    std::vector<QueueRow> rows;
    const auto items = queue_->items();
    rows.reserve(items.size());
    const std::size_t pos = queue_->position();
    for (std::size_t i = 0; i < items.size(); ++i) {
        rows.push_back(QueueRow{slint::SharedString(items[i].title.empty() ? items[i].path : items[i].title), i == pos,
                                i < pos});
    }
    (*ui)->set_queue_rows(std::make_shared<slint::VectorModel<QueueRow>>(std::move(rows)));
    (*ui)->set_queue_highlight(highlight_);
    const std::string& name = queue_->source().name;
    const std::string count = format_video_count(items.size());
    (*ui)->set_queue_header(slint::SharedString(name.empty() ? count : std::format("{} · {}", name, count)));
    (*ui)->set_queue_loading(queue_->provisional());
    (*ui)->set_queue_loop(hooks_.loop_on && hooks_.loop_on());
}

void QueueController::jump(int index) {
    MPVX_ASSERT_GUI_THREAD();
    if (index < 0 || static_cast<std::size_t>(index) == queue_->position()) return;  // current: nothing
    if (!queue_->jump_to(static_cast<std::size_t>(index))) return;
    highlight_ = index;
    const std::string path = queue_->current()->path;
    if (hooks_.play_entry) hooks_.play_entry(path);  // refreshes through queue_edited / sync
    refresh();
}

void QueueController::remove(int index) {
    MPVX_ASSERT_GUI_THREAD();
    if (index < 0 || !queue_->remove_at(static_cast<std::size_t>(index))) return;  // never the current one
    if (highlight_ > index) --highlight_;
    if (hooks_.queue_edited) hooks_.queue_edited();
    refresh();
}

void QueueController::move_highlight(int delta) {
    MPVX_ASSERT_GUI_THREAD();
    const int n = static_cast<int>(queue_->size());
    if (n == 0) return;
    highlight_ = std::clamp((highlight_ < 0 ? static_cast<int>(queue_->position()) : highlight_) + delta, 0, n - 1);
    if (auto ui = ui_.lock()) (*ui)->set_queue_highlight(highlight_);
}

void QueueController::queue_action(std::string_view path, std::string_view verb, std::string_view section) {
    MPVX_ASSERT_GUI_THREAD();
    if (path.empty()) return;
    // Nothing loaded: both simply play the video (§3.9.3).
    if (queue_->empty()) {
        if (hooks_.play_new) hooks_.play_new(std::string(path), std::string(section));
        return;
    }
    QueueItem item{std::string(path), hooks_.title_for ? hooks_.title_for(path) : std::string()};
    const std::string title = item.title.empty() ? std::string(path) : item.title;
    const bool next = verb == "next";
    const bool ok = next ? queue_->insert_next(std::move(item)) : queue_->append(std::move(item));
    if (!ok) {
        if (hooks_.notice) hooks_.notice("The queue is full");
        return;
    }
    if (hooks_.queue_edited) hooks_.queue_edited();
    refresh();
    if (hooks_.notice) hooks_.notice(next ? "Playing next: " + title : std::string("Added to queue"));
}

} // namespace mpvx::app
