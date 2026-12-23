#pragma once

// The browser part of an OAuth sign-in, which a plugin can't do itself (docs/plugin-system-spec.md
// §10.2): mpvx opens the page, and receives the redirect on 127.0.0.1. On T9.

#include "mpvx/plugin.hpp"
#include "plugin/loop.hpp"

#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mpvx::plugin {

inline constexpr std::chrono::minutes kSignInTime{5};    // for the user, from auth.open on
inline constexpr std::chrono::minutes kSignInSession{10};  // from auth.begin on
inline constexpr std::size_t kMinStateLength = 22;

// Whether the browser may open this sign-in page. Gives its `state`.
[[nodiscard]] Result<std::string> check_sign_in_url(std::string_view url, const std::vector<std::string>& auth_hosts, std::string_view redirect_uri);

using QueryParams = std::map<std::string, std::string>;
struct Incomplete {};  // more bytes are needed
struct Rejected {};    // not the redirect: something else on this computer, or a page in the browser
// One HTTP request that arrived at 127.0.0.1:<port>.
[[nodiscard]] std::variant<Incomplete, Rejected, QueryParams> parse_redirect(std::string_view request, int port);

class SignIn {
public:
    using Reply = std::function<void(Result<QueryParams>)>;
    SignIn(Loop& loop, double time_scale) : loop_(loop), time_scale_(time_scale) {}
    ~SignIn() { end(); }
    SignIn(const SignIn&) = delete;
    SignIn& operator=(const SignIn&) = delete;

    struct Begun {
        std::string session, redirect_uri;
    };
    // NotNow if a sign-in is running, also one of another plugin.
    [[nodiscard]] Result<Begun> begin(const std::string& plugin);
    // Calls `open_url`, then waits for the redirect. `reply` is called once, now or later.
    void open(const std::string& plugin, std::string_view session, const std::string& url, const std::vector<std::string>& auth_hosts,
              const std::function<void(std::string)>& open_url, Reply reply);
    // The plugin gave up, or stopped.
    void cancel(const std::string& plugin);

private:
    struct Connection {
        std::string received;
        Loop::TimerId timer{0};
    };
    [[nodiscard]] Loop::Time in(std::chrono::milliseconds d) const { return Loop::Clock::now() + std::chrono::duration_cast<std::chrono::milliseconds>(d * time_scale_); }
    void accept();
    void read(int fd);
    void close(int fd);
    void end();
    void finish(Result<QueryParams> r);

    Loop& loop_;
    const double time_scale_;
    std::string plugin_, session_, state_;  // session_ is "" if there is none
    int listener_{-1};
    int port_{0};
    Loop::TimerId timer_{0};
    std::map<int, Connection> connections_;
    Reply reply_;
};

} // namespace mpvx::plugin
