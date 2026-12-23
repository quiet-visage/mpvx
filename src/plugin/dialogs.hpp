#pragma once

// The open dialogs of plugins (docs/plugin-system-spec.md §10.4): one for each plugin, and only
// while the user waits for a command of it. On T9, except list().

#include "mpvx/plugin.hpp"
#include "sdk/channel.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

class Dialogs {
public:
    // The user's answer, or Cancelled if the dialog was closed for another reason. Called once.
    using OnAnswer = std::function<void(Result<PromptAnswer>)>;
    explicit Dialogs(std::function<void()> changed) : changed_(std::move(changed)) {}

    [[nodiscard]] bool open(std::string_view plugin) const;
    // `request` is the one that the plugin can cancel. Gives the ticket.
    std::uint64_t show(Prompt p, std::optional<RequestId> request, OnAnswer on_answer);
    void answer(std::uint64_t ticket, PromptAnswer a);
    // Leaves it open, for another answer.
    void refuse(std::uint64_t ticket, std::string problem);
    // Without an answer: what it was about is over.
    void withdraw(std::uint64_t ticket);
    void cancel(std::string_view plugin, const RequestId& request);
    void close(std::string_view plugin);  // it stopped
    [[nodiscard]] const Prompt* find(std::uint64_t ticket) const;

    [[nodiscard]] std::vector<Prompt> list() const;  // any thread

private:
    struct Open {
        Prompt prompt;
        std::optional<RequestId> request;
        OnAnswer on_answer;
    };
    using Entry = std::map<std::uint64_t, Open>::iterator;
    void finish(Entry it, Result<PromptAnswer> a);

    const std::function<void()> changed_;
    mutable std::mutex mutex_;  // T9 holds it to write, and needs no lock to read
    std::map<std::uint64_t, Open> open_;
    std::uint64_t last_{0};
};

// Why the form can't be sent like this; "" = it can. Missing values are filled in from the fields.
[[nodiscard]] std::string complete_form(const std::vector<FormField>& fields, PromptAnswer& a);

} // namespace mpvx::plugin
