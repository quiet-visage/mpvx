#include "plugin/outbox.hpp"

#include <algorithm>
#include <utility>

namespace mpvx::plugin {

void Outbox::refresh(Time now) {
    if (lines_.empty() || !full()) {
        refused_ = 0;
        full_since_.reset();
    } else if (!full_since_) {
        full_since_ = now;
    }
}

void Outbox::add(Line line, Time now) {
    if (line.text.empty()) return;
    line.counted ? counted_ += line.text.size() : ++uncounted_;
    lines_.push_back(std::move(line));
    refresh(now);
}

bool Outbox::push(std::string line, Time now) {
    if (!lines_.empty() && counted_ + line.size() > kMaxOutbox) {
        refused_ = line.size();
        refresh(now);
        return false;
    }
    add({std::move(line), {}, true}, now);
    return true;
}

void Outbox::push_state(std::string_view kind, std::string line, Time now) {
    const auto first = lines_.begin() + (offset_ > 0 ? 1 : 0);
    if (const auto old = std::find_if(first, lines_.end(), [&](const Line& l) { return l.kind == kind; }); old != lines_.end()) {
        counted_ -= old->text.size();
        lines_.erase(old);
    }
    add({std::move(line), std::string(kind), true}, now);
}

void Outbox::push_reply(std::string line, bool counted, Time now) { add({std::move(line), {}, counted}, now); }

std::string_view Outbox::front() const noexcept {
    return lines_.empty() ? std::string_view{} : std::string_view(lines_.front().text).substr(offset_);
}

void Outbox::written(std::size_t bytes, Time now) {
    offset_ += bytes;
    if (lines_.empty() || offset_ < lines_.front().text.size()) return;
    lines_.front().counted ? counted_ -= lines_.front().text.size() : --uncounted_;
    lines_.pop_front();
    offset_ = 0;
    refresh(now);
}

} // namespace mpvx::plugin
