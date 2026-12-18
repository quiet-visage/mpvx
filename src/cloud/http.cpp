#include "cloud/http.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>
#include <mutex>
#include <print>
#include <random>
#include <thread>

namespace mpvx::cloud {

namespace {

void global_init() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

// One easy handle per thread, reused so connections stay alive between requests.
struct ThreadEasy {
    CURL* h{nullptr};
    ThreadEasy() {
        global_init();
        h = curl_easy_init();
    }
    ~ThreadEasy() {
        if (h) curl_easy_cleanup(h);
    }
};

CURL* thread_easy() {
    thread_local ThreadEasy e;
    return e.h;
}

struct Ctx {
    const HttpRequest* req;
    HttpResponse* resp;
    bool aborted_by_sink{false};
    bool head_seen{false};
};

std::size_t on_write(char* data, std::size_t size, std::size_t n, void* user) {
    auto* c = static_cast<Ctx*>(user);
    const std::size_t len = size * n;
    if (c->req->cancel && c->req->cancel->load(std::memory_order_relaxed)) return 0;
    if (c->req->on_data) {
        // Only success bodies stream to the sink; error bodies are kept for api_error_from.
        if (c->resp->status == 0) curl_easy_getinfo(thread_easy(), CURLINFO_RESPONSE_CODE, &c->resp->status);
        if (c->resp->status >= 200 && c->resp->status < 300) {
            if (!c->head_seen) {
                c->head_seen = true;
                if (c->req->on_head && !c->req->on_head(*c->resp)) {
                    c->aborted_by_sink = true;
                    return 0;
                }
            }
            if (!c->req->on_data(std::string_view(data, len))) {
                c->aborted_by_sink = true;
                return 0;
            }
            return len;
        }
    }
    if (c->resp->body.size() + len > (64u << 20)) return 0;  // 64 MiB cap on buffered bodies
    c->resp->body.append(data, len);
    return len;
}

std::size_t on_header(char* data, std::size_t size, std::size_t n, void* user) {
    auto* c = static_cast<Ctx*>(user);
    const std::size_t len = size * n;
    std::string_view line(data, len);
    if (line.starts_with("HTTP/")) {
        c->resp->headers.clear();  // a new response (redirect, 100-continue)
        c->resp->status = 0;
        return len;
    }
    const auto colon = line.find(':');
    if (colon == std::string_view::npos) return len;
    std::string name(line.substr(0, colon));
    std::ranges::transform(name, name.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    std::string_view value = line.substr(colon + 1);
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' ')) value.remove_suffix(1);
    c->resp->headers.emplace_back(std::move(name), std::string(value));
    return len;
}

std::size_t on_read(char* buf, std::size_t size, std::size_t n, void* user) {
    auto* c = static_cast<Ctx*>(user);
    if (c->req->cancel && c->req->cancel->load(std::memory_order_relaxed)) return CURL_READFUNC_ABORT;
    return c->req->read_body(buf, size * n);
}

int on_progress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* c = static_cast<Ctx*>(user);
    return (c->req->cancel && c->req->cancel->load(std::memory_order_relaxed)) ? 1 : 0;
}

} // namespace

std::string_view HttpResponse::header(std::string_view lower_name) const noexcept {
    for (const auto& [k, v] : headers) {
        if (k == lower_name) return v;
    }
    return {};
}

Result<HttpResponse> http_perform(const HttpRequest& req) {
    CURL* h = thread_easy();
    if (!h) return fail(ErrorCode::Network, "Could not start a network request.");
    curl_easy_reset(h);

    HttpResponse resp;
    Ctx ctx{&req, &resp};
    curl_slist* hdrs = nullptr;
    for (const std::string& hd : req.headers) hdrs = curl_slist_append(hdrs, hd.c_str());
    // libcurl adds "Expect: 100-continue" to large uploads; Google doesn't need the round trip.
    hdrs = curl_slist_append(hdrs, "Expect:");

    curl_easy_setopt(h, CURLOPT_URL, req.url.c_str());
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, &on_write);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, &on_header);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, &on_progress);
    curl_easy_setopt(h, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 1L);  // never turned off (§10.3)
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(h, CURLOPT_USERAGENT, "mpvx");
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, req.connect_timeout_ms);
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, req.timeout_ms);
    if (req.low_speed_seconds > 0) {
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, req.low_speed_seconds);
    }
    curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);  // thumbnailLink and alt=media may redirect
    curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(h, CURLOPT_MAXREDIRS, 5L);

    if (req.method == "GET") {
        curl_easy_setopt(h, CURLOPT_HTTPGET, 1L);
    } else if (req.method == "HEAD") {
        curl_easy_setopt(h, CURLOPT_NOBODY, 1L);
    } else {
        if (req.method == "POST") {
            curl_easy_setopt(h, CURLOPT_POST, 1L);
        } else if (req.method == "PUT") {
            curl_easy_setopt(h, CURLOPT_UPLOAD, 1L);
        } else {
            curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, req.method.c_str());
        }
        if (req.read_body) {
            curl_easy_setopt(h, CURLOPT_READFUNCTION, &on_read);
            curl_easy_setopt(h, CURLOPT_READDATA, &ctx);
            if (req.method == "PUT") {
                curl_easy_setopt(h, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(req.body_size));
            } else {
                curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(req.body_size));
            }
        } else if (req.method == "PUT") {
            // PUT with an in-memory body (possibly empty, for upload status queries).
            struct Mem {
                const std::string* s;
                std::size_t off{0};
            };
            thread_local Mem mem{nullptr};
            mem = Mem{&req.body, 0};
            curl_easy_setopt(h, CURLOPT_READFUNCTION, +[](char* buf, std::size_t sz, std::size_t n, void* u) -> std::size_t {
                auto* m = static_cast<Mem*>(u);
                const std::size_t take = std::min(sz * n, m->s->size() - m->off);
                std::copy_n(m->s->data() + m->off, take, buf);
                m->off += take;
                return take;
            });
            curl_easy_setopt(h, CURLOPT_READDATA, &mem);
            curl_easy_setopt(h, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(req.body.size()));
        } else {
            curl_easy_setopt(h, CURLOPT_POSTFIELDS, req.body.c_str());
            curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(req.body.size()));
        }
    }

    const CURLcode rc = curl_easy_perform(h);
    curl_slist_free_all(hdrs);
    long status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    resp.status = status;
    debug_log(std::format("{} {} -> {} ({})", req.method, req.url, status, curl_easy_strerror(rc)));

    if (rc != CURLE_OK) {
        if (req.cancel && req.cancel->load()) return fail(ErrorCode::Cancelled, "Cancelled.");
        if (ctx.aborted_by_sink) return fail(ErrorCode::Cancelled, "Cancelled.");
        if (rc == CURLE_OPERATION_TIMEDOUT) return fail(ErrorCode::Timeout, "The connection timed out.");
        return fail(ErrorCode::Network, std::format("Network error: {}", curl_easy_strerror(rc)));
    }
    return resp;
}

std::string url_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() * 3);
    constexpr char hex[] = "0123456789ABCDEF";
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out.push_back(ch);
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

std::string form_encode(std::initializer_list<std::pair<std::string_view, std::string_view>> fields) {
    std::string out;
    for (const auto& [k, v] : fields) {
        if (!out.empty()) out += '&';
        out += url_escape(k);
        out += '=';
        out += url_escape(v);
    }
    return out;
}

std::string redact_for_log(std::string_view text) {
    // Values of sensitive query/form fields and headers become «redacted» (§10.1).
    static constexpr std::string_view kKeys[] = {"access_token", "refresh_token", "code",  "code_verifier",
                                                 "client_secret", "token",        "upload_id"};
    std::string s(text);
    auto redact_after = [&](std::size_t start, std::string_view stops) {
        std::size_t end = s.find_first_of(stops, start);
        if (end == std::string::npos) end = s.size();
        s.replace(start, end - start, "«redacted»");
    };
    for (std::string_view key : kKeys) {
        for (std::size_t pos = 0; (pos = s.find(key, pos)) != std::string::npos;) {
            const std::size_t after = pos + key.size();
            const bool boundary = pos == 0 || s[pos - 1] == '?' || s[pos - 1] == '&' || s[pos - 1] == '"' ||
                                  s[pos - 1] == ' ' || s[pos - 1] == '\n';
            if (boundary && after < s.size() && s[after] == '=') {
                redact_after(after + 1, "& \"\n");
            } else if (boundary && after + 2 < s.size() && s[after] == '"' && s[after + 1] == ':') {
                std::size_t v = after + 2;
                while (v < s.size() && (s[v] == ' ' || s[v] == '"')) ++v;
                redact_after(v, "\",}\n");
            }
            pos = after;
        }
    }
    for (std::string_view hdr : {std::string_view("Authorization:"), std::string_view("authorization:"),
                                 std::string_view("Location:"), std::string_view("location:")}) {
        for (std::size_t pos = 0; (pos = s.find(hdr, pos)) != std::string::npos;) {
            redact_after(pos + hdr.size(), "\r\n");
            pos += hdr.size();
        }
    }
    return s;
}

void debug_log(std::string_view what) {
    static const bool enabled = std::getenv("MPVX_CLOUD_DEBUG") != nullptr;
    if (!enabled) return;
    std::println(stderr, "[mpvx cloud] {}", redact_for_log(what));
}

std::chrono::milliseconds backoff_delay(int attempt, std::chrono::milliseconds base, std::chrono::milliseconds cap,
                                        double scale) {
    thread_local std::mt19937_64 rng{std::random_device{}()};
    const double max_ms = std::min<double>(static_cast<double>(cap.count()),
                                           static_cast<double>(base.count()) * std::pow(2.0, std::min(attempt, 20)));
    std::uniform_real_distribution<double> dist(0.0, max_ms);
    return std::chrono::milliseconds(static_cast<int64_t>(dist(rng) * scale));
}

bool sleep_cancellable(std::chrono::milliseconds d, const std::atomic<bool>* cancel) {
    const auto until = std::chrono::steady_clock::now() + d;
    while (std::chrono::steady_clock::now() < until) {
        if (cancel && cancel->load()) return false;
        std::this_thread::sleep_for(std::min<std::chrono::milliseconds>(
            std::chrono::milliseconds(20),
            std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()) +
                std::chrono::milliseconds(1)));
    }
    return !(cancel && cancel->load());
}

} // namespace mpvx::cloud
