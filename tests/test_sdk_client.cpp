// What the SDK gives to plugins written in C++: the connection, and files
// (docs/plugin-system-spec.md §5, §13.5).
#include "sdk/client.hpp"
#include "sdk/files.hpp"
#include "sdk/transport.hpp"
#include "support/test_util.hpp"

#include <catch2/catch_test_macros.hpp>

#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace mpvx;
using namespace std::chrono_literals;
using plugin::ErrorCode;
using plugin::Json;
using sdk::Client;

namespace {

// Two clients that talk to each other: the protocol is the same in both directions.
struct Pair {
    std::unique_ptr<sdk::Transport> a_end, b_end;
    std::mutex mu;
    std::vector<std::string> heard;  // by b, under mu
    std::vector<plugin::RequestId> open;
    Client a, b;
    std::thread run_a, run_b;

    explicit Pair(std::pair<int, int> fds = connect())
        : a_end(sdk::in_process_transport(fds.first)),
          b_end(sdk::in_process_transport(fds.second)),
          a(*a_end, {.on_request = [this](const plugin::Request& r) { a.reply(r.id, Json("\"a\"")); }, .on_notification = [](const plugin::Notification&) {}}),
          b(*b_end, {.on_request =
                         [this](const plugin::Request& r) {
                             note("? " + r.method + " " + r.params);
                             if (r.method == "echo") b.reply(r.id, r.params);
                             if (r.method == "refuse") b.reply(r.id, plugin::fail(ErrorCode::NotFound, "no", "Not here."));
                             if (r.method == "wait") {
                                 std::lock_guard lock(mu);
                                 open.push_back(r.id);
                             }
                         },
                     .on_notification = [this](const plugin::Notification& n) { note("! " + n.method + " " + n.params); },
                     .on_cancel = [this](const plugin::RequestId&) { note("cancel"); }}),
          run_a([this] { a.run(); }),
          run_b([this] { b.run(); }) {}
    ~Pair() {
        a.stop();
        b.stop();
        run_a.join();
        run_b.join();
    }
    static std::pair<int, int> connect() {
        int fds[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0);
        return {fds[0], fds[1]};
    }
    void note(std::string s) {
        std::lock_guard lock(mu);
        heard.push_back(std::move(s));
    }
    std::vector<std::string> all() {
        std::lock_guard lock(mu);
        return heard;
    }
};

} // namespace

TEST_CASE("SDK client: requests, refusals and notifications, in order", "[sdk][client]") {
    Pair p;
    REQUIRE(p.a.call("echo", R"({"x":1})") == R"({"x":1})");
    const auto r = p.a.call("refuse", "{}");
    REQUIRE(r.error().code == ErrorCode::NotFound);
    REQUIRE(r.error().user_message == "Not here.");
    REQUIRE(p.b.call("anything", "{}") == "\"a\"");
    p.a.notify("n", R"({"i":1})");
    REQUIRE(p.a.call("echo", R"({"i":2})") == R"({"i":2})");
    p.a.notify("n", R"({"i":3})");
    REQUIRE(p.a.call("echo", R"({"i":4})") == R"({"i":4})");
    REQUIRE(p.all() == std::vector<std::string>{R"(? echo {"x":1})", "? refuse {}", R"(! n {"i":1})", R"(? echo {"i":2})", R"(! n {"i":3})", R"(? echo {"i":4})"});
}

TEST_CASE("SDK client: many threads at once", "[sdk][client]") {
    Pair p;
    std::atomic<int> right{0}, answers{0};
    std::vector<std::thread> threads;
    const std::string big(20'000, 'x');
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 100; ++i) {
                const std::string mine = std::format("{{\"x\":\"{}-{}-{}\"}}", t, i, i % 10 == 0 ? big : "");
                right += p.a.call("echo", mine) == mine ? 1 : 0;
                p.a.send("echo", mine, [&answers, mine](const Client::Outcome& o) { answers += o == mine ? 1 : 0; });
            }
        });
    }
    for (std::thread& t : threads) t.join();
    REQUIRE(right == 800);
    REQUIRE(test::wait_until([&] { return answers == 800; }));
}

TEST_CASE("SDK client: an answer that doesn't come, and the end of the connection", "[sdk][client]") {
    auto p = std::make_unique<Pair>();
    const auto late = p->a.call("wait", "{}", 50ms);
    REQUIRE(late.error().code == ErrorCode::Unavailable);
    REQUIRE(test::wait_until([&] { return p->all().back() == "cancel"; }));  // the other side can stop working on it
    p->b.reply(p->open.at(0), Json("1"));                                      // too late: ignored
    REQUIRE(p->a.call("echo", R"({"i":5})") == R"({"i":5})");

    std::atomic<int> failed{0};
    std::thread waiting([&] { failed += p->a.call("wait", "{}", 20s).error().code == ErrorCode::Unavailable ? 1 : 0; });
    p->a.send("wait", "{}", [&](const Client::Outcome& o) { failed += !o && o.error().code == ErrorCode::Unavailable ? 1 : 0; });
    REQUIRE(test::wait_until([&] {
        std::lock_guard lock(p->mu);
        return p->open.size() == 3;
    }));
    p->a.stop();
    waiting.join();
    REQUIRE(test::wait_until([&] { return failed == 2; }));
    REQUIRE(p->a.call("echo", "6").error().code == ErrorCode::Unavailable);
    bool told = false;
    p->a.send("echo", "7", [&](const Client::Outcome& o) { told = !o; });
    REQUIRE(told);
}

TEST_CASE("SDK transport: a side that is gone", "[sdk][client]") {
    const auto [one, other] = Pair::connect();
    const auto t = sdk::in_process_transport(one);
    ::close(other);
    REQUIRE_FALSE(t->read());
    // SIGPIPE would end the test here.
    REQUIRE_FALSE(t->write("hello\n"));
}

TEST_CASE("SDK files: private, whole or not at all", "[sdk][files]") {
    const test::TempDir tmp("sdk-files");
    const auto file = tmp.path / "a/b/state.json";
    REQUIRE(sdk::write_private_file(file, "one"));
    REQUIRE(sdk::read_file(file) == "one");
    struct stat st{};
    REQUIRE(::stat(file.c_str(), &st) == 0);
    REQUIRE((st.st_mode & 0777) == 0600);
    REQUIRE(sdk::write_private_file(file, "two"));
    // Names that are taken: in a sandbox, every process has the same number as the one before it.
    const auto taken = [&](int i) { return std::format("{}.{}-{}.tmp", file.string(), ::getpid(), i); };
    for (int i = 1; i <= 40; ++i) std::ofstream(taken(i)) << "of another";
    REQUIRE(sdk::write_private_file(file, "three"));
    REQUIRE(sdk::read_file(file) == "three");
    for (int i = 1; i <= 40; ++i) {
        REQUIRE(sdk::read_file(taken(i)) == "of another");
        std::filesystem::remove(taken(i));
    }
    REQUIRE(sdk::write_private_file(file, "two"));
    REQUIRE(sdk::read_file(file) == "two");
    REQUIRE(std::ranges::distance(std::filesystem::directory_iterator(file.parent_path())) == 1);  // nothing left behind
    REQUIRE_FALSE(sdk::read_file(tmp.path / "nothing"));
    REQUIRE_FALSE(sdk::read_file(tmp.path));
    REQUIRE_FALSE(sdk::read_file(file, 2));  // too large
    std::ofstream(tmp.path / "file") << "x";
    REQUIRE_FALSE(sdk::write_private_file(tmp.path / "file/x", "one"));
}

TEST_CASE("SDK client: what it can't use doesn't end it", "[sdk]") {
    int fds[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0);
    const auto transport = sdk::in_process_transport(fds[0]);
    std::atomic<int> requests{0};
    Client* self = nullptr;
    Client client(*transport, {.on_request =
                                   [&](const plugin::Request& r) {
                                       ++requests;
                                       self->reply(r.id, Json("null"));
                                   },
                               .on_notification = [](const plugin::Notification&) {}});
    self = &client;
    std::thread run([&] { client.run(); });
    const auto say = [&](const std::string& text) { REQUIRE(::write(fds[1], text.data(), text.size()) == static_cast<ssize_t>(text.size())); };

    // An answer that comes too late, and one to a question that nobody asked.
    REQUIRE(client.call("slow", "{}", 20ms).error().code == ErrorCode::Unavailable);
    say("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":null}\n{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":null}\n{\"jsonrpc\":\"2.0\",\"id\":77,\"result\":null}\n");
    say("not JSON\n[]\n{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"x\",\"params\":[]}\n");
    say("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"x\"}\n");
    REQUIRE(test::wait_until([&] { return requests == 1; }));

    say(std::string((4u << 20) + 1000, 'x'));  // no line is that long: the end
    run.join();
    ::close(fds[1]);
}
