// The part of Host for dialogs, pages and jobs (docs/plugin-system-spec.md §10.4, §10.5).
#include "plugin/dialogs.hpp"
#include "plugin/host.hpp"
#include "plugin/jobs.hpp"
#include "sdk/wire/codec.hpp"
#include "sdk/wire/source.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <format>
#include <utility>

namespace mpvx::plugin {

namespace {

using namespace std::chrono_literals;

constexpr std::size_t kMaxPicked = 1u << 20;  // of ui.pick_file
constexpr std::size_t kMaxFolders = 1000;     // in one answer
constexpr auto kBrowseDeadline = 10s;

// The error is for the user.
[[nodiscard]] std::expected<std::string, std::string> read_picked(const std::filesystem::path& file) {
    std::expected<std::string, std::string> out;
    const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        out = std::unexpected("This file can't be read.");
    } else if (static_cast<std::uint64_t>(st.st_size) > kMaxPicked) {
        out = std::unexpected("This file is larger than 1 MiB.");
    } else {
        std::array<char, 16384> bytes{};
        ssize_t n = 0;
        while (out->size() <= kMaxPicked && ((n = ::read(fd, bytes.data(), bytes.size())) > 0 || (n < 0 && errno == EINTR))) {
            if (n > 0) out->append(bytes.data(), static_cast<std::size_t>(n));
        }
        if (n < 0) {
            out = std::unexpected("This file can't be read.");
        } else if (out->size() > kMaxPicked) {  // it grew
            out = std::unexpected("This file is larger than 1 MiB.");
        }
    }
    if (fd >= 0) ::close(fd);
    return out;
}

[[nodiscard]] RemoteFolder folder_from(const wire::BrowseEntry& e) {
    return {e.space, e.folder, truncate_chars(e.name, 200), truncate_chars(e.detail.value_or(""), 200), e.selectable};
}

} // namespace

std::vector<Prompt> Host::prompts() const { return dialogs_.list(); }
std::vector<JobView> Host::jobs() const { return jobs_.list(); }

void Host::answer_prompt(std::uint64_t ticket, PromptAnswer answer) {
    loop_.post([this, ticket, a = std::move(answer)]() mutable {
        const Prompt* const p = dialogs_.find(ticket);
        if (!p) return;
        user_answered(p->plugin, a.accepted);
        a.contents.clear();
        if (!a.accepted || p->kind != Prompt::Kind::PickFile) return dialogs_.answer(ticket, std::move(a));
        reader_.post([this, ticket, a = std::move(a)]() mutable {
            auto contents = read_picked(a.file);
            loop_.post([this, ticket, a = std::move(a), contents = std::move(contents)]() mutable {
                if (!contents) return dialogs_.refuse(ticket, contents.error());
                a.contents = std::move(*contents);
                dialogs_.answer(ticket, std::move(a));
            });
        });
    });
}

// Asks the plugin whose PickFolder dialog this is.
void Host::ask_folders(std::uint64_t ticket, std::string method, Json params, OnReply reply) {
    const Prompt* const p = dialogs_.find(ticket);
    const auto it = p && p->kind == Prompt::Kind::PickFolder ? sessions_.find(p->plugin) : sessions_.end();
    if (it == sessions_.end() || !it->second->run || !it->second->run->ready) return reply(fail(ErrorCode::NotFound, "the dialog is closed"));
    ask(*it->second->run, std::move(method), std::move(params),
        [name = p->plugin_name, reply = std::move(reply)](Result<Json> r) {
            if (!r && r.error().user_message.empty()) r.error().user_message = std::format("{} can't show its folders now.", name);
            reply(std::move(r));
        },
        scaled(kBrowseDeadline));
}

void Host::browse(std::uint64_t ticket, std::string space, std::string folder, std::string cursor, FoldersAnswer answer) {
    loop_.post([this, ticket, space = std::move(space), folder = std::move(folder), cursor = std::move(cursor), answer = std::move(answer)] {
        if (quitting_) return answer(std::unexpected(closing()));
        const auto given = [](const std::string& s) { return s.empty() ? std::nullopt : std::optional(s); };
        const Prompt* const p = dialogs_.find(ticket);
        ask_folders(ticket, "source.browse", wire::encode(wire::BrowseParams{given(space), given(folder), given(cursor), p ? p->purpose : std::string()}), [answer](const Result<Json>& r) {
            if (!r) return answer(std::unexpected(r.error()));
            const auto page = wire::decode<wire::BrowseResult>(*r);
            if (!page || page->entries.size() > kMaxFolders) return answer(fail(ErrorCode::Internal, "\"source.browse\" has an answer that isn't valid", "The folders can't be shown."));
            RemoteFolders out;
            for (const wire::BrowseEntry& e : page->entries) out.folders.push_back(folder_from(e));
            out.cursor = page->cursor.value_or("");
            out.can_create = page->can_create;
            answer(std::move(out));
        });
    });
}

void Host::create_folder(std::uint64_t ticket, std::string space, std::string parent, std::string name, FolderAnswer answer) {
    loop_.post([this, ticket, p = wire::CreateFolderParams{std::move(space), std::move(parent), std::move(name)}, answer = std::move(answer)] {
        if (quitting_) return answer(std::unexpected(closing()));
        ask_folders(ticket, "source.create_folder", wire::encode(p), [answer](const Result<Json>& r) {
            if (!r) return answer(std::unexpected(r.error()));
            const auto made = wire::decode<wire::BrowseEntry>(*r);
            if (!made) return answer(fail(ErrorCode::Internal, "\"source.create_folder\" has an answer that isn't valid", "The folder wasn't created."));
            answer(folder_from(*made));
        });
    });
}

void Host::set_page(const std::string& id, std::vector<PageSection> page) {
    {
        std::lock_guard lock(views_mutex_);
        published_[id].page = std::move(page);
    }
    changed_soon();
}

// Tells the app soon, but not for every line or job.
void Host::changed_soon() {
    if (changed_soon_ != 0) return;
    changed_soon_ = loop_.at(Loop::Clock::now() + kChangedInterval, [this] {
        changed_soon_ = 0;
        changed();
    });
}

} // namespace mpvx::plugin
