#include "mpvx/queue.hpp"

#include "mpvx/thread_check.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

namespace mpvx {

std::size_t clamp_queue_window(std::vector<QueueItem>& items, std::size_t start) {
    if (items.empty()) return 0;
    start = std::min(start, items.size() - 1);
    if (items.size() <= kMaxQueueItems) return start;
    // Keep the start roughly centred, shifted when it sits near either end.
    std::size_t first = start > kMaxQueueItems / 2 ? start - kMaxQueueItems / 2 : 0;
    first = std::min(first, items.size() - kMaxQueueItems);
    items.erase(items.begin() + static_cast<std::ptrdiff_t>(first + kMaxQueueItems), items.end());
    items.erase(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(first));
    return start - first;
}

uint64_t PlaybackQueue::replace(QueueSource src, std::vector<QueueItem> items, std::size_t start,
                                bool provisional) {
    MPVX_ASSERT_GUI_THREAD();
    pos_ = clamp_queue_window(items, start);
    items_ = std::move(items);
    source_ = std::move(src);
    provisional_ = provisional && !items_.empty();
    return ++generation_;
}

std::string video_display_title(std::string_view title, std::string_view episode_code) {
    std::string out(title);
    if (!episode_code.empty() && out.find(episode_code) == std::string::npos) {
        if (!out.empty()) out += " \u00B7 ";
        out += episode_code;
    }
    return out;
}

bool PlaybackQueue::resolve(uint64_t generation, std::vector<QueueItem> items,
                            std::optional<QueueSource> source) {
    MPVX_ASSERT_GUI_THREAD();
    if (generation != generation_ || !provisional_ || items_.empty()) return false;
    const std::string& path = items_[pos_].path;
    const auto it = std::ranges::find(items, path, &QueueItem::path);
    if (it == items.end()) return false;
    const auto idx = static_cast<std::size_t>(std::distance(items.begin(), it));
    pos_ = clamp_queue_window(items, idx);
    items_ = std::move(items);
    if (source) source_ = std::move(*source);
    provisional_ = false;
    return true;
}

void PlaybackQueue::clear() {
    MPVX_ASSERT_GUI_THREAD();
    items_.clear();
    source_ = {};
    pos_ = 0;
    provisional_ = false;
    ++generation_;
}

bool PlaybackQueue::jump_to(std::size_t index) {
    MPVX_ASSERT_GUI_THREAD();
    if (index >= items_.size()) return false;
    pos_ = index;
    provisional_ = false;
    return true;
}

bool PlaybackQueue::insert_next(QueueItem item) {
    MPVX_ASSERT_GUI_THREAD();
    if (items_.size() >= kMaxQueueItems) return false;
    if (items_.empty()) {
        items_.push_back(std::move(item));
        pos_ = 0;
    } else {
        items_.insert(items_.begin() + static_cast<std::ptrdiff_t>(pos_ + 1), std::move(item));
    }
    provisional_ = false;
    return true;
}

bool PlaybackQueue::append(QueueItem item) {
    MPVX_ASSERT_GUI_THREAD();
    if (items_.size() >= kMaxQueueItems) return false;
    items_.push_back(std::move(item));
    provisional_ = false;
    return true;
}

bool PlaybackQueue::remove_at(std::size_t index) {
    MPVX_ASSERT_GUI_THREAD();
    if (index >= items_.size() || index == pos_) return false;
    items_.erase(items_.begin() + static_cast<std::ptrdiff_t>(index));
    if (index < pos_) --pos_;
    provisional_ = false;
    return true;
}

void PlaybackQueue::keep_current() {
    MPVX_ASSERT_GUI_THREAD();
    if (items_.empty()) return;
    QueueItem kept = std::move(items_[pos_]);
    items_.clear();
    items_.push_back(std::move(kept));
    pos_ = 0;
    provisional_ = false;
}

const QueueItem* PlaybackQueue::current() const {
    return pos_ < items_.size() ? &items_[pos_] : nullptr;
}

const QueueItem* PlaybackQueue::peek_next(bool wrap) const {
    if (items_.empty()) return nullptr;
    if (pos_ + 1 < items_.size()) return &items_[pos_ + 1];
    return wrap ? &items_.front() : nullptr;
}

const QueueItem* PlaybackQueue::peek_prev() const {
    if (items_.empty() || pos_ == 0) return nullptr;
    return &items_[pos_ - 1];
}

const QueueItem* PlaybackQueue::advance(bool wrap) {
    MPVX_ASSERT_GUI_THREAD();
    if (items_.empty()) return nullptr;
    if (pos_ + 1 < items_.size()) {
        ++pos_;
    } else if (wrap) {
        pos_ = 0;
    } else {
        return nullptr;
    }
    return &items_[pos_];
}

const QueueItem* PlaybackQueue::back() {
    MPVX_ASSERT_GUI_THREAD();
    if (items_.empty() || pos_ == 0) return nullptr;
    --pos_;
    return &items_[pos_];
}

} // namespace mpvx
