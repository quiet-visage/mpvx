#include "sdk/channel.hpp"

#include "sdk/json.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <format>
#include <utility>

// JSON shapes. Not in an unnamed namespace: clang can't reflect on types without linkage.
namespace mpvx::plugin::channel_json {

// raw_json, not std::optional: `"result": null` is a value, and glaze reads null as "no value".
struct Envelope {
    glz::raw_json jsonrpc, id, method, params, result, error;
};
struct WireError {
    glz::raw_json code, message, data;
};
struct WireErrorData {
    glz::raw_json user_message, permission, action;
};
struct WireAction {
    std::string label, command;
    glz::raw_json args;
};
struct CancelParams {
    glz::raw_json id;
};

} // namespace mpvx::plugin::channel_json

namespace mpvx::plugin {

using namespace channel_json;

namespace {

namespace json = sdk::json;

constexpr std::string_view kBlank = " \t\r";

[[nodiscard]] bool is_blank(std::string_view s) noexcept { return s.find_first_not_of(kBlank) == std::string_view::npos; }

[[nodiscard]] std::string_view trimmed(std::string_view s) noexcept {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string_view::npos) return {};
    return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

// Length of the valid UTF-8 character at the start of `s`, or 0.
[[nodiscard]] std::size_t utf8_length(std::string_view s) noexcept {
    const auto at = [&](std::size_t i) { return static_cast<unsigned char>(s[i]); };
    const unsigned char c = at(0);
    if (c < 0x80) return 1;
    std::size_t n = 0;
    unsigned char lo = 0x80;  // range of the second byte: no overlong forms, no surrogates, ≤ U+10FFFF
    unsigned char hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) {
        n = 2;
    } else if (c >= 0xE0 && c <= 0xEF) {
        n = 3;
        if (c == 0xE0) lo = 0xA0;
        if (c == 0xED) hi = 0x9F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        n = 4;
        if (c == 0xF0) lo = 0x90;
        if (c == 0xF4) hi = 0x8F;
    } else {
        return 0;
    }
    if (s.size() < n || at(1) < lo || at(1) > hi) return 0;
    for (std::size_t i = 2; i < n; ++i) {
        if (at(i) < 0x80 || at(i) > 0xBF) return 0;
    }
    return n;
}

// A JSON string without U+0000, or nullopt.
[[nodiscard]] std::optional<std::string> read_string(std::string_view raw) {
    std::string s;
    if (json::read_into<json::kStrictRead>(s, raw) || s.contains('\0')) return std::nullopt;
    return s;
}

[[nodiscard]] std::optional<RequestId> read_id(std::string_view raw) {
    raw = trimmed(raw);
    if (raw.starts_with('"')) {
        auto s = read_string(raw);
        if (!s || s->empty() || s->size() > kMaxStringId) return std::nullopt;
        return RequestId{std::move(*s)};
    }
    std::int64_t n = 0;
    const auto [end, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), n);
    // "-1" and "-0" parse but aren't allowed; "1.5" and "1e3" leave text behind.
    if (ec != std::errc{} || end != raw.data() + raw.size() || raw.starts_with('-') || n > kMaxIntegerId) return std::nullopt;
    return RequestId{n};
}

// Always gives an error: the reply did carry "error", so the request has failed.
[[nodiscard]] Error read_error(std::string_view raw) {
    Error e;
    WireError w;
    if (json::read_into<json::kStrictRead>(w, raw)) {
        e.message = "malformed error";
        return e;
    }
    int code = 0;
    if (!json::read_into<json::kStrictRead>(code, w.code.str)) e.code = static_cast<ErrorCode>(code);
    e.message = read_string(w.message.str).value_or("no message");

    WireErrorData d;
    if (w.data.str.empty() || json::read_into<json::kStrictRead>(d, w.data.str)) return e;
    if (auto s = read_string(d.user_message.str)) e.user_message = truncate_chars(*s, kMaxUserMessage);
    if (auto s = read_string(d.permission.str)) e.permission = std::move(*s);
    WireAction a;
    if (!d.action.str.empty() && !json::read_into<json::kStrictRead>(a, d.action.str) && !a.label.empty() && !a.command.empty()) {
        e.action = ErrorAction{std::move(a.label), std::move(a.command), std::string(trimmed(a.args.str))};
    }
    return e;
}

[[nodiscard]] std::string json_string(std::string_view s) { return json::write(std::string(s)); }

[[nodiscard]] std::string id_text(const RequestId& id) {
    if (const auto* n = std::get_if<std::int64_t>(&id)) return std::to_string(*n);
    return json_string(std::get<std::string>(id));
}

// Appends a raw value. A newline can only stand between tokens there, so a space means the same.
void append_raw(std::string& out, std::string_view raw) {
    for (const char c : raw) out += c == '\n' || c == '\r' ? ' ' : c;
}

void append_error(std::string& out, const Error& e) {
    out += std::format("\"error\":{{\"code\":{},\"message\":{}", static_cast<int>(e.code), json_string(e.message));
    std::string data;
    const auto member = [&](std::string_view name, std::string_view raw) {
        data += data.empty() ? '{' : ',';
        data += std::format("\"{}\":", name);
        append_raw(data, raw);
    };
    if (!e.user_message.empty()) member("user_message", json_string(truncate_chars(e.user_message, kMaxUserMessage)));
    if (!e.permission.empty()) member("permission", json_string(e.permission));
    if (e.action) {
        std::string a = std::format("{{\"label\":{},\"command\":{}", json_string(e.action->label), json_string(e.action->command));
        if (!e.action->args.empty()) a += ",\"args\":" + e.action->args;
        member("action", a + '}');
    }
    if (!data.empty()) out += ",\"data\":" + data + '}';
    out += '}';
}

[[nodiscard]] std::string finish_line(std::string line) {
    line += "}\n";
    return to_valid_utf8(line);  // titles come from file names, which can be any bytes
}

} // namespace

std::string to_valid_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    while (!s.empty()) {
        const std::size_t n = utf8_length(s);
        if (n == 0) {
            out += "\xEF\xBF\xBD";
            s.remove_prefix(1);
        } else {
            out.append(s.substr(0, n));
            s.remove_prefix(n);
        }
    }
    return out;
}

std::string truncate_chars(std::string_view s, std::size_t max) {
    std::size_t chars = 0;
    std::size_t cut = 0;  // where the last character that fits next to "…" ends
    for (std::size_t i = 0; i < s.size(); i += std::max<std::size_t>(1, utf8_length(s.substr(i)))) {
        if (chars + 1 == max) cut = i;
        if (++chars > max) return std::string(s.substr(0, cut)) + "…";
    }
    return std::string(s);
}

Decoded decode_line(std::string_view line) {
    const auto first = line.find_first_not_of(kBlank);
    if (first == std::string_view::npos || line[first] != '{') return LogLine{to_valid_utf8(line)};

    Envelope e;
    if (const auto ec = json::read_into<json::kStrictRead>(e, line)) {
        return BadLine{ErrorCode::ParseError, std::nullopt, std::format("{} at byte {}", glz::format_error(ec.ec), ec.count)};
    }
    std::optional<RequestId> id;
    if (!e.id.str.empty()) id = read_id(e.id.str);
    const auto invalid = [&](std::string why) -> Decoded { return BadLine{ErrorCode::InvalidRequest, id, std::move(why)}; };

    const bool has_result = !e.result.str.empty();
    const bool has_error = !e.error.str.empty();
    if (e.method.str.empty()) {
        if (e.id.str.empty()) return invalid("neither a request nor a reply");
        // A reply. One that can't be matched or read is ignored: nothing waits for it (§5.2).
        if (!id || has_result == has_error) return LogLine{"ignored a reply without a usable id, or without exactly one of result and error"};
        if (has_result) return Message{Reply{std::move(*id), std::string(trimmed(e.result.str))}};
        return Message{Reply{std::move(*id), std::unexpected(read_error(e.error.str))}};
    }

    if (read_string(e.jsonrpc.str) != "2.0") return invalid("\"jsonrpc\" must be \"2.0\"");
    if (!e.id.str.empty() && !id) return invalid("\"id\" must be an integer from 0, or a string of 1 to 64 bytes");
    auto method = read_string(e.method.str);
    if (!method || method->empty()) return invalid("\"method\" must be a string");
    if (has_result || has_error) return invalid("both a request and a reply");
    const std::string_view params = trimmed(e.params.str);
    if (params.starts_with('[')) return BadLine{ErrorCode::InvalidParams, id, "\"params\" must be an object"};
    if (!params.empty() && !params.starts_with('{')) return invalid("\"params\" must be an object");
    if (id) return Message{Request{std::move(*id), std::move(*method), std::string(params)}};
    return Message{Notification{std::move(*method), std::string(params)}};
}

std::string encode_error(const std::optional<RequestId>& id, const Error& e) {
    std::string out = std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},", id ? id_text(*id) : "null");
    append_error(out, e);
    return finish_line(std::move(out));
}

std::string encode(const Message& m) {
    if (const auto* r = std::get_if<Reply>(&m)) {
        if (!r->outcome) return encode_error(r->id, r->outcome.error());
        std::string out = std::format("{{\"jsonrpc\":\"2.0\",\"id\":{},\"result\":", id_text(r->id));
        append_raw(out, r->outcome->empty() ? std::string_view("null") : std::string_view(*r->outcome));
        return finish_line(std::move(out));
    }
    std::string out = "{\"jsonrpc\":\"2.0\",";
    const auto call = [&](const std::string& method, const Json& params) {
        out += "\"method\":" + json_string(method);
        if (!params.empty()) {
            out += ",\"params\":";
            append_raw(out, params);
        }
    };
    if (const auto* q = std::get_if<Request>(&m)) {
        out += "\"id\":" + id_text(q->id) + ',';
        call(q->method, q->params);
    } else {
        const auto& n = std::get<Notification>(m);
        call(n.method, n.params);
    }
    return finish_line(std::move(out));
}

// --- LineSplitter -----------------------------------------------------------------------------

bool LineSplitter::feed(std::string_view bytes, std::vector<std::string>& lines) {
    while (!broken_ && !bytes.empty()) {
        const auto nl = bytes.find('\n');
        const std::string_view piece = bytes.substr(0, nl);
        if (partial_.size() + piece.size() > kMaxLineBytes) {
            broken_ = true;
            partial_ = {};
            break;
        }
        partial_ += piece;
        if (nl == std::string_view::npos) break;
        if (!is_blank(partial_)) lines.push_back(std::move(partial_));
        partial_.clear();
        bytes.remove_prefix(nl + 1);
    }
    return !broken_;
}

bool LineSplitter::finish(std::vector<std::string>& lines) {
    if (!is_blank(partial_)) lines.push_back(std::move(partial_));
    partial_.clear();
    return !broken_;
}

// --- Channel ----------------------------------------------------------------------------------

std::int64_t Channel::request(std::string method, Json params, OnReply on_reply, std::optional<Time> deadline) {
    const std::int64_t id = next_id_++;
    if (closed_) {
        on_reply(fail(ErrorCode::Unavailable, "the other side is gone"));
        return id;
    }
    pending_.emplace(id, Pending{std::move(on_reply), deadline});
    h_.send(encode(Request{id, std::move(method), std::move(params)}));
    return id;
}

void Channel::notify(std::string method, Json params) {
    if (!closed_) h_.send(encode(Notification{std::move(method), std::move(params)}));
}

void Channel::cancel(std::int64_t id) {
    if (pending_.contains(id)) notify("cancel", std::format("{{\"id\":{}}}", id));
}

void Channel::reply(const RequestId& id, const Outcome& outcome) {
    if (incoming_.erase(id) == 0 || closed_) return;
    h_.send(encode(Reply{id, outcome}));
}

void Channel::fault(std::string_view reason) {
    if (faulted_) return;
    faulted_ = true;
    h_.on_fault(reason);
}

void Channel::feed(std::string_view bytes, Time now) {
    if (closed_ || faulted_) return;
    std::vector<std::string> lines;
    const bool ok = splitter_.feed(bytes, lines);
    handle_lines(lines, now);
    if (!ok) fault("a line is longer than 4 MiB");
}

void Channel::finish(Time now) {
    if (closed_ || faulted_) return;
    std::vector<std::string> lines;
    (void)splitter_.finish(lines);
    handle_lines(lines, now);
}

void Channel::handle_lines(std::vector<std::string>& lines, Time now) {
    for (std::string& line : lines) {
        if (closed_ || faulted_) return;  // a handler may have closed the channel
        Decoded d = decode_line(line);
        if (auto* m = std::get_if<Message>(&d)) {
            handle(std::move(*m));
        } else if (const auto* log = std::get_if<LogLine>(&d)) {
            h_.on_log(log->text);
        } else {
            const auto& bad = std::get<BadLine>(d);
            Error e;
            e.code = bad.code;
            e.message = bad.message;
            h_.send(encode_error(bad.id, e));
            h_.on_invalid(bad.message);
            broken_.push_back(now);
            while (now - broken_.front() > kBrokenMessageWindow) broken_.pop_front();
            if (broken_.size() >= kMaxBrokenMessages) fault("10 invalid messages within a minute");
        }
    }
}

void Channel::handle(Message m) {
    if (auto* r = std::get_if<Reply>(&m)) {
        missed_ = 0;  // also if it comes too late: the other side is slow, but it doesn't hang
        const auto* id = std::get_if<std::int64_t>(&r->id);
        const auto it = id ? pending_.find(*id) : pending_.end();
        if (it == pending_.end()) {
            h_.on_log("ignored a reply to an unknown or finished request");
            return;
        }
        const OnReply on_reply = std::move(it->second.on_reply);
        pending_.erase(it);
        on_reply(std::move(r->outcome));
        return;
    }
    if (auto* q = std::get_if<Request>(&m)) {
        if (incoming_.contains(q->id)) {
            h_.send(encode_error(q->id, fail(ErrorCode::InvalidRequest, "this id is still waiting for its reply").error()));
        } else if (incoming_.size() >= kMaxUnanswered) {
            h_.send(encode_error(q->id, fail(ErrorCode::NotNow, "64 requests are waiting already").error()));
        } else {
            incoming_.insert(q->id);
            h_.on_request(std::move(*q));
        }
        return;
    }
    auto& n = std::get<Notification>(m);
    if (n.method != "cancel") {
        h_.on_notification(std::move(n));
        return;
    }
    CancelParams p;
    if (json::read_into<json::kStrictRead>(p, n.params)) return;
    const auto id = read_id(p.id.str);
    if (id && incoming_.contains(*id)) h_.on_cancel(*id);
}

void Channel::close(const Error& reason) {
    if (closed_) return;
    closed_ = true;
    incoming_.clear();
    const auto pending = std::exchange(pending_, {});
    for (const auto& [id, p] : pending) p.on_reply(std::unexpected(reason));
}

std::optional<Channel::Time> Channel::next_deadline() const {
    std::optional<Time> next;
    for (const auto& [id, p] : pending_) {
        if (p.deadline && (!next || *p.deadline < *next)) next = p.deadline;
    }
    return next;
}

void Channel::tick(Time now) {
    std::vector<std::int64_t> overdue;
    for (const auto& [id, p] : pending_) {
        if (p.deadline && *p.deadline <= now) overdue.push_back(id);
    }
    for (const std::int64_t id : overdue) {
        const auto it = pending_.find(id);
        if (it == pending_.end()) continue;  // a handler closed the channel
        cancel(id);
        const OnReply on_reply = std::move(it->second.on_reply);
        pending_.erase(it);
        // Requests that waited side by side are one miss: something slow can hold up all of them.
        if (id >= next_miss_) {
            ++missed_;
            next_miss_ = next_id_;
        }
        on_reply(fail(ErrorCode::Unavailable, "no reply in time"));
    }
}

} // namespace mpvx::plugin
