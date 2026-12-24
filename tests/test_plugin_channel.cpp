// The plugin protocol's lines and messages (docs/plugin-system-spec.md §5.1–§5.5, §19.1).
#include "sdk/channel.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace mpvx::plugin;
using namespace std::chrono_literals;

namespace {

std::optional<Message> message_of(std::string_view line) {
    auto d = decode_line(line);
    if (auto* m = std::get_if<Message>(&d)) return std::move(*m);
    return std::nullopt;
}

struct Bad {
    ErrorCode code;
    std::optional<RequestId> id;
    bool operator==(const Bad&) const = default;
};
std::optional<Bad> bad_of(std::string_view line) {
    auto d = decode_line(line);
    if (auto* b = std::get_if<BadLine>(&d)) return Bad{b->code, b->id};
    return std::nullopt;
}
bool is_log(std::string_view line) { return std::holds_alternative<LogLine>(decode_line(line)); }

// A channel whose traffic is recorded.
struct Peer {
    std::vector<std::string> sent, log, faults;
    std::vector<Request> requests;
    std::vector<Notification> notifications;
    std::vector<RequestId> cancelled;
    Channel::Time now{};
    Channel ch{Channel::Handlers{
        .send = [this](std::string l) { sent.push_back(std::move(l)); },
        .on_request = [this](Request r) { requests.push_back(std::move(r)); },
        .on_notification = [this](Notification n) { notifications.push_back(std::move(n)); },
        .on_cancel = [this](const RequestId& id) { cancelled.push_back(id); },
        .on_log = [this](std::string_view t) { log.emplace_back(t); },
        .on_invalid = [this](std::string_view t) { log.push_back("invalid message: " + std::string(t)); },
        .on_fault = [this](std::string_view r) { faults.emplace_back(r); },
    }};
    void feed(std::string_view bytes) { ch.feed(bytes, now); }
};

std::string request_line(std::string_view id, std::string_view method = "a") {
    return std::string(R"({"jsonrpc":"2.0","id":)").append(id).append(R"(,"method":")").append(method).append("\"}\n");
}

} // namespace

TEST_CASE("Lines: split and joined at any byte", "[plugin][channel]") {
    const std::string stream = "{\"a\":1}\nhello\n\n  \t\r\n{\"b\":\"\xc3\xa9\"}\r\nlast";
    const std::vector<std::string> want{"{\"a\":1}", "hello", "{\"b\":\"\xc3\xa9\"}\r", "last"};
    for (std::size_t cut = 0; cut <= stream.size(); ++cut) {
        for (std::size_t step : {std::size_t{1}, std::size_t{3}, stream.size()}) {
            LineSplitter s;
            std::vector<std::string> got;
            REQUIRE(s.feed(std::string_view(stream).substr(0, cut), got));
            for (std::size_t i = cut; i < stream.size(); i += step) {
                REQUIRE(s.feed(std::string_view(stream).substr(i, step), got));
            }
            REQUIRE(s.finish(got));
            REQUIRE(got == want);
        }
    }
}

TEST_CASE("Lines: 4 MiB is accepted, one byte more is not", "[plugin][channel]") {  // E-01, E-02
    const std::string max(kMaxLineBytes, 'x');
    {
        LineSplitter s;
        std::vector<std::string> got;
        REQUIRE(s.feed(max, got));
        REQUIRE(s.feed("\n", got));
        REQUIRE(got.size() == 1);
        REQUIRE(got[0].size() == kMaxLineBytes);
        REQUIRE(s.feed("{}\n", got));
        REQUIRE(got.size() == 2);
    }
    {
        LineSplitter s;
        std::vector<std::string> got;
        REQUIRE(s.feed(max, got));
        REQUIRE_FALSE(s.feed("x", got));  // without waiting for a newline
        REQUIRE_FALSE(s.feed("\n{}\n", got));
        REQUIRE(got.empty());
    }
    Peer p;
    p.feed(max);
    REQUIRE(p.faults.empty());
    p.feed("xx");
    REQUIRE(p.faults.size() == 1);
}

TEST_CASE("Messages: requests, notifications and replies", "[plugin][channel]") {
    REQUIRE(message_of(R"({"jsonrpc":"2.0","id":4,"method":"a","params":{"x":[1]}})") ==
            Message{Request{std::int64_t{4}, "a", R"({"x":[1]})"}});
    REQUIRE(message_of(R"(  {"id":"q-1","method":"a","jsonrpc":"2.0"}  )") == Message{Request{std::string("q-1"), "a", ""}});
    REQUIRE(message_of(R"({"jsonrpc":"2.0","method":"a","extra":{"b":2}})") == Message{Notification{"a", ""}});
    REQUIRE(message_of(R"({"jsonrpc":"2.0","id":0,"result":null})") == Message{Reply{std::int64_t{0}, "null"}});  // E-11
    REQUIRE(message_of(R"({"jsonrpc":"2.0","id":4,"result":{"a":1}})") == Message{Reply{std::int64_t{4}, R"({"a":1})"}});
    REQUIRE(message_of(R"({"jsonrpc":"2.0","method":"a","method":"b"})") == Message{Notification{"b", ""}});  // E-12

    const auto m = message_of(R"({"jsonrpc":"2.0","id":4,"error":{"code":-32001,"message":"no","data":{"user_message":"Sorry",)"
                              R"("permission":"network","action":{"label":"Play anyway","command":"force","args":{"id":1}}}}})");
    REQUIRE(m);
    const Error& e = std::get<Reply>(*m).outcome.error();
    REQUIRE(e.code == ErrorCode::PermissionDenied);
    REQUIRE(e.message == "no");
    REQUIRE(e.user_message == "Sorry");
    REQUIRE(e.permission == "network");
    REQUIRE(e.action == ErrorAction{"Play anyway", "force", R"({"id":1})"});

    // The reply failed, whatever shape its error has.
    for (const char* text : {R"("oops")", "[]", "{}", R"({"code":"x"})", R"({"code":1,"message":2,"data":3})"}) {
        INFO(text);
        const auto r = message_of(std::string(R"({"jsonrpc":"2.0","id":4,"error":)") + text + "}");
        REQUIRE(r);
        REQUIRE_FALSE(std::get<Reply>(*r).outcome);
    }
}

TEST_CASE("Messages: broken ones and log output", "[plugin][channel]") {
    const std::optional<RequestId> none;
    // E-03: exactly one object per line.
    for (const char* text : {R"({"method":"a"} x)", R"({"jsonrpc":"2.0","id":1,"method":"a"}{"jsonrpc":"2.0","id":2,"method":"b"})",
                             "{", "{a}", R"({"jsonrpc":"2.0","method":"a","params":{"b":}})", "{\"method\":\"\xff\"}",
                             R"({"jsonrpc":"2.0","method":"a","params":{"b":NaN}})", R"({"jsonrpc":"2.0","method":"a","zz":[1,]})"}) {
        INFO(text);
        REQUIRE(bad_of(text) == Bad{ErrorCode::ParseError, none});
    }
    REQUIRE(bad_of("{\"a\":" + std::string(100'000, '[') + std::string(100'000, ']') + "}") == Bad{ErrorCode::ParseError, none});

    REQUIRE(bad_of("{}") == Bad{ErrorCode::InvalidRequest, none});  // E-08
    REQUIRE(bad_of(R"({"id":3,"method":"a"})") == Bad{ErrorCode::InvalidRequest, RequestId{std::int64_t{3}}});
    REQUIRE(bad_of(R"({"jsonrpc":"1.0","id":3,"method":"a"})") == Bad{ErrorCode::InvalidRequest, RequestId{std::int64_t{3}}});
    // E-09
    const std::string long_id = '"' + std::string(65, 'x') + '"';
    for (const std::string& id : {std::string("null"), std::string("1.5"), std::string("1e3"), std::string("true"), std::string("-1"),
                                  std::string("-0"), std::string("9007199254740992"), std::string("99999999999999999999"),
                                  std::string("\"\""), std::string("{}"), long_id}) {
        INFO(id);
        REQUIRE(bad_of(R"({"jsonrpc":"2.0","method":"a","id":)" + id + "}") == Bad{ErrorCode::InvalidRequest, none});
    }
    REQUIRE(message_of(R"({"jsonrpc":"2.0","method":"a","id":9007199254740991})") == Message{Request{kMaxIntegerId, "a", ""}});
    REQUIRE(message_of(R"({"jsonrpc":"2.0","method":"a","id":")" + std::string(64, 'x') + "\"}"));
    // E-10
    REQUIRE(bad_of(R"({"jsonrpc":"2.0","id":1,"method":"a","params":null})") == Bad{ErrorCode::InvalidRequest, RequestId{std::int64_t{1}}});
    REQUIRE(bad_of(R"({"jsonrpc":"2.0","id":1,"method":"a","params":5})") == Bad{ErrorCode::InvalidRequest, RequestId{std::int64_t{1}}});
    REQUIRE(bad_of(R"({"jsonrpc":"2.0","id":1,"method":"a","params":[]})") == Bad{ErrorCode::InvalidParams, RequestId{std::int64_t{1}}});
    REQUIRE(bad_of(R"({"jsonrpc":"2.0","id":1,"method":"a","result":1})") == Bad{ErrorCode::InvalidRequest, RequestId{std::int64_t{1}}});
    REQUIRE(bad_of(R"({"jsonrpc":"2.0","id":1,"method":""})") == Bad{ErrorCode::InvalidRequest, RequestId{std::int64_t{1}}});
    REQUIRE(bad_of(R"({"jsonrpc":"2.0","id":1,"method":"a\u0000b"})") == Bad{ErrorCode::InvalidRequest, RequestId{std::int64_t{1}}});

    // E-07, and replies that answer nothing.
    for (const char* text : {"[1]", "hello", "\xEF\xBB\xBF{}", "5", "", R"({"jsonrpc":"2.0","id":1})",
                             R"({"jsonrpc":"2.0","id":1,"result":1,"error":{}})", R"({"jsonrpc":"2.0","id":null,"error":{"code":1}})"}) {
        INFO(text);
        REQUIRE(is_log(text));
    }
    REQUIRE(std::get<LogLine>(decode_line("caf\xe9 \xc3\xa9")).text == "caf\xEF\xBF\xBD \xc3\xa9");
}

TEST_CASE("Messages: what is written can be read back", "[plugin][channel]") {
    Error full;
    full.code = ErrorCode::NotNow;
    full.message = "line\nbreak \"quoted\" \x01 \x7f";
    full.user_message = "Later";
    full.permission = "secrets";
    full.action = ErrorAction{"Do it", "go", R"({"a":"b"})"};
    const std::vector<Message> all{
        Request{std::int64_t{1}, "player.seek", R"({"to":1.5})"},
        Request{std::string("a\"b"), "x", ""},
        Notification{"player.file", R"({"load":null})"},
        Reply{std::int64_t{7}, "null"},
        Reply{std::string("k"), R"({"a":[1,2]})"},
        Reply{std::int64_t{7}, std::unexpected(full)},
    };
    for (const Message& m : all) {
        const std::string line = encode(m);
        INFO(line);
        REQUIRE(line.ends_with('\n'));
        REQUIRE(line.find('\n') == line.size() - 1);
        REQUIRE(message_of(std::string_view(line).substr(0, line.size() - 1)) == m);
    }
    // Raw values may be written over several lines; a message may not.
    const std::string line = encode(Notification{"a", "{\n  \"b\": 1,\r\n  \"c\": \"x\\ny\"\n}"});
    REQUIRE(line.find('\n') == line.size() - 1);
    REQUIRE(message_of(std::string_view(line).substr(0, line.size() - 1)));
    // File names can be any bytes; the line is still valid.
    Error bytes;
    bytes.message = "caf\xe9";
    const std::string bad_name = encode_error(std::nullopt, bytes);
    REQUIRE(bad_name.contains("\"id\":null"));
    REQUIRE(bad_name.contains("caf\xEF\xBF\xBD"));
}

TEST_CASE("Messages: user messages are cut at 300 characters", "[plugin][channel]") {
    REQUIRE(truncate_chars("abc", 3) == "abc");
    REQUIRE(truncate_chars("abcd", 3) == "ab…");
    REQUIRE(truncate_chars("ééé", 3) == "ééé");
    REQUIRE(truncate_chars("éééé", 3) == "éé…");
    REQUIRE(truncate_chars("", 3).empty());
    std::string longer;
    for (int i = 0; i < 301; ++i) longer += "é";
    const auto m = message_of(R"({"jsonrpc":"2.0","id":1,"error":{"code":1,"message":"m","data":{"user_message":")" + longer + "\"}}}");
    REQUIRE(m);
    const std::string& text = std::get<Reply>(*m).outcome.error().user_message;
    REQUIRE(text.size() == 299 * 2 + std::string_view("…").size());
    REQUIRE(text.ends_with("…"));
}

TEST_CASE("Channel: replies are matched to requests in any order", "[plugin][channel]") {
    Peer p;
    std::vector<std::string> got;
    const auto keep = [&](std::string tag) {
        return [&got, tag](const Channel::Outcome& o) { got.push_back(tag + "=" + (o ? *o : "error " + o.error().message)); };
    };
    const auto a = p.ch.request("a", "", keep("a"));
    const auto b = p.ch.request("b", "{}", keep("b"));
    REQUIRE(a == 1);
    REQUIRE(b == 2);
    REQUIRE(p.sent.size() == 2);
    p.feed("{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":\"B\"}\n{\"jsonrpc\":\"2.0\",\"id\":1,\"error\":{\"code\":1,\"message\":\"no\"}}\n");
    REQUIRE(got == std::vector<std::string>{"b=\"B\"", "a=error no"});
    // A second reply, an unknown id and a string id change nothing.
    p.feed("{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":1}\n{\"jsonrpc\":\"2.0\",\"id\":9,\"result\":1}\n{\"jsonrpc\":\"2.0\",\"id\":\"1\",\"result\":1}\n");
    REQUIRE(got.size() == 2);
    REQUIRE(p.log.size() == 3);
    REQUIRE(p.faults.empty());
}

TEST_CASE("Channel: the same id in both directions", "[plugin][channel]") {
    Peer p;
    std::string got;
    REQUIRE(p.ch.request("mine", "", [&](const Channel::Outcome& o) { got = o.value(); }) == 1);
    p.feed(request_line("1", "theirs"));
    REQUIRE(p.requests.size() == 1);
    REQUIRE(got.empty());
    p.ch.reply(std::int64_t{1}, "\"T\"");
    REQUIRE(message_of(p.sent.back().substr(0, p.sent.back().size() - 1)) == Message{Reply{std::int64_t{1}, "\"T\""}});
    p.feed("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":\"M\"}\n");
    REQUIRE(got == "\"M\"");
}

TEST_CASE("Channel: every request gets exactly one reply", "[plugin][channel]") {
    Peer p;
    p.feed(request_line("1") + request_line("\"s\""));
    REQUIRE(p.requests.size() == 2);
    // Still unanswered: the id can't be reused, and the first request goes on.
    p.feed(request_line("1"));
    REQUIRE(p.requests.size() == 2);
    REQUIRE(p.sent.size() == 1);
    REQUIRE(p.sent[0].contains("-32600"));
    p.ch.reply(std::int64_t{1}, "{}");
    p.ch.reply(std::int64_t{1}, "{}");  // E-16
    p.ch.reply(std::int64_t{5}, "{}");
    REQUIRE(p.sent.size() == 2);
    p.feed(request_line("1"));  // answered, so it can be used again
    REQUIRE(p.requests.size() == 3);

    // 64 may wait; the 65th is refused at once.
    Peer q;
    for (std::size_t i = 0; i < kMaxUnanswered; ++i) q.feed(request_line(std::to_string(i)));
    REQUIRE(q.requests.size() == 64);
    REQUIRE(q.sent.empty());
    q.feed(request_line("64"));
    REQUIRE(q.requests.size() == 64);
    REQUIRE(q.sent.size() == 1);
    REQUIRE(q.sent[0].contains("-32004"));
    q.ch.reply(std::int64_t{0}, "{}");
    q.feed(request_line("64"));
    REQUIRE(q.requests.size() == 65);
}

TEST_CASE("Channel: cancelling", "[plugin][channel]") {
    Peer p;
    p.feed(request_line("4") + request_line("\"s\""));
    p.feed("{\"jsonrpc\":\"2.0\",\"method\":\"cancel\",\"params\":{\"id\":4}}\n");
    REQUIRE(p.cancelled == std::vector<RequestId>{std::int64_t{4}});
    p.feed("{\"jsonrpc\":\"2.0\",\"method\":\"cancel\",\"params\":{\"id\":\"s\"}}\n");
    REQUIRE(p.cancelled.size() == 2);
    // E-15: unknown, finished, or without a usable id
    p.ch.reply(std::int64_t{4}, "{}");
    for (const char* params : {"{\"id\":4}", "{\"id\":99}", "{\"id\":null}", "{}"}) {
        p.feed(std::string("{\"jsonrpc\":\"2.0\",\"method\":\"cancel\",\"params\":") + params + "}\n");
    }
    REQUIRE(p.cancelled.size() == 2);
    REQUIRE(p.notifications.empty());

    // Ours: the reply that crosses the cancellation still counts.
    std::vector<std::string> got;
    const auto id = p.ch.request("a", "", [&](const Channel::Outcome& o) { got.push_back(o.value()); });
    p.ch.cancel(id);
    REQUIRE(p.sent.back() == "{\"jsonrpc\":\"2.0\",\"method\":\"cancel\",\"params\":{\"id\":1}}\n");
    p.feed("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":5}\n");
    REQUIRE(got == std::vector<std::string>{"5"});
    const auto n = p.sent.size();
    p.ch.cancel(id);  // finished: nothing to cancel
    REQUIRE(p.sent.size() == n);
}

TEST_CASE("Channel: the tenth broken message within a minute is a fault", "[plugin][channel]") {
    Peer p;  // E-05
    for (int i = 0; i < 9; ++i) p.feed("{oops\n");
    REQUIRE(p.sent.size() == 9);
    REQUIRE(p.faults.empty());
    p.now += 60s;
    p.feed("{oops\n");
    REQUIRE(p.faults.size() == 1);
    p.feed(request_line("1") + "{oops\n");  // no longer listened to
    REQUIRE(p.requests.empty());
    REQUIRE(p.faults.size() == 1);

    Peer q;  // E-06
    q.feed("{oops\n");
    q.now += 1s;
    for (int i = 0; i < 8; ++i) q.feed("{oops\n");
    q.now += 59s + 1ms;
    q.feed("{oops\n");
    REQUIRE(q.faults.empty());
    q.feed(request_line("1"));
    REQUIRE(q.requests.size() == 1);
    for (int i = 0; i < 50; ++i) q.feed("log output\n[1]\n");
    REQUIRE(q.faults.empty());
}

TEST_CASE("Channel: deadlines", "[plugin][channel]") {
    Peer p;
    std::vector<Error> errors;
    int replies = 0;
    const auto cb = [&](const Channel::Outcome& o) {
        if (o) ++replies;
        else errors.push_back(o.error());
    };
    REQUIRE_FALSE(p.ch.next_deadline());
    p.ch.request("slow", "", cb, p.now + 10s);
    p.ch.request("fast", "", cb, p.now + 5s);
    p.ch.request("forever", "", cb);
    REQUIRE(p.ch.next_deadline() == p.now + 5s);
    p.ch.tick(p.now + 5s - 1ms);
    REQUIRE(errors.empty());
    p.ch.tick(p.now + 5s);
    REQUIRE(errors.size() == 1);
    REQUIRE(errors[0].code == ErrorCode::Unavailable);
    REQUIRE(p.sent.back().contains("\"cancel\""));
    REQUIRE(p.ch.missed_deadlines() == 1);
    p.ch.tick(p.now + 10s);
    REQUIRE(errors.size() == 2);
    REQUIRE(p.ch.missed_deadlines() == 1);  // it waited next to the other one
    p.ch.request("next", "", cb, p.now + 15s);
    p.ch.tick(p.now + 15s);
    REQUIRE(p.ch.missed_deadlines() == 2);
    p.feed("{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":1}\n");
    REQUIRE(replies == 1);
    REQUIRE(p.ch.missed_deadlines() == 0);  // only misses in a row count
    p.ch.request("last", "", cb, p.now + 20s);
    p.ch.tick(p.now + 20s);
    REQUIRE(p.ch.missed_deadlines() == 1);
    p.feed("{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":1}\n");  // too late, but a sign of life
    REQUIRE(replies == 1);
    REQUIRE(p.ch.missed_deadlines() == 0);
    REQUIRE_FALSE(p.ch.next_deadline());
}

TEST_CASE("Channel: closing fails what still waits", "[plugin][channel]") {
    Peer p;
    std::vector<ErrorCode> got;
    const auto cb = [&](const Channel::Outcome& o) { got.push_back(o.error().code); };
    p.ch.request("a", "", cb);
    p.ch.request("b", "", cb, p.now + 1s);
    p.feed(request_line("1"));
    const auto sent = p.sent.size();
    p.ch.close(fail(ErrorCode::Unavailable, "exited").error());
    REQUIRE(got == std::vector{ErrorCode::Unavailable, ErrorCode::Unavailable});
    p.ch.reply(std::int64_t{1}, "{}");
    p.ch.notify("x", "");
    p.ch.tick(p.now + 1h);
    p.feed(request_line("2"));
    REQUIRE(p.requests.size() == 1);
    REQUIRE(p.sent.size() == sent);
    p.ch.request("c", "", cb);  // fails at once
    REQUIRE(got.size() == 3);
}

TEST_CASE("Channel: a last line without a newline is processed", "[plugin][channel]") {  // H-11
    Peer p;
    std::string line = request_line("1");
    line.pop_back();
    p.feed(line);
    REQUIRE(p.requests.empty());
    p.ch.finish(p.now);
    REQUIRE(p.requests.size() == 1);
}
