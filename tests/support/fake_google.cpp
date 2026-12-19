#include "support/fake_google.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstring>
#include <format>
#include <thread>

namespace mpvx::test {

namespace {

std::string esc(std::string_view s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    o += std::format("\\u{:04x}", c);
                } else {
                    o += c;
                }
        }
    }
    return o;
}

std::string pct_decode(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int v = 0;
            std::from_chars(s.data() + i + 1, s.data() + i + 3, v, 16);
            out += static_cast<char>(v);
            i += 2;
        } else if (s[i] == '+') {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}

std::map<std::string, std::string> parse_query(std::string_view q) {
    std::map<std::string, std::string> m;
    while (!q.empty()) {
        const auto amp = q.find('&');
        const std::string_view kv = q.substr(0, amp);
        q = amp == std::string_view::npos ? std::string_view{} : q.substr(amp + 1);
        const auto eq = kv.find('=');
        m[pct_decode(kv.substr(0, eq))] = eq == std::string_view::npos ? std::string() : pct_decode(kv.substr(eq + 1));
    }
    return m;
}

bool send_all(int fd, std::string_view d) {
    while (!d.empty()) {
        const ssize_t n = ::send(fd, d.data(), d.size(), MSG_NOSIGNAL);
        if (n <= 0) return false;
        d.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

std::string http(int status, std::string_view body, std::string_view ctype = "application/json",
                 const std::vector<std::string>& extra = {}) {
    std::string r = std::format("HTTP/1.1 {} X\r\nContent-Type: {}\r\nContent-Length: {}\r\nConnection: close\r\n", status, ctype,
                                body.size());
    for (const auto& h : extra) r += h + "\r\n";
    r += "\r\n";
    r += body;
    return r;
}

std::string api_error(int status, std::string_view reason) {
    return http(status, std::format(R"({{"error":{{"code":{},"message":"{}","errors":[{{"reason":"{}","message":"x"}}]}}}})",
                                    status, esc(reason), esc(reason)));
}

std::string json_field(std::string_view body, std::string_view key) {
    // Tiny extractor for "key":"value" in request bodies.
    std::string out;
    const std::string pat = std::format("\"{}\":\"", key);
    const auto p = body.find(pat);
    if (p == std::string_view::npos) return out;
    const auto start = p + pat.size();
    for (std::size_t i = start; i < body.size() && body[i] != '"'; ++i) {
        if (body[i] == '\\' && i + 1 < body.size()) ++i;
        out += body[i];
    }
    return out;
}

std::vector<std::string> json_array(std::string_view body, std::string_view key) {
    std::vector<std::string> out;
    const std::string pat = std::format("\"{}\":[", key);
    const auto p = body.find(pat);
    if (p == std::string_view::npos) return out;
    std::size_t i = p + pat.size();
    while (i < body.size() && body[i] != ']') {
        if (body[i] == '"') {
            const auto e = body.find('"', i + 1);
            out.emplace_back(body.substr(i + 1, e - i - 1));
            i = e + 1;
        } else {
            ++i;
        }
    }
    return out;
}

} // namespace

FakeGoogle::FakeGoogle() {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(a);
    ::bind(listen_fd_, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    ::listen(listen_fd_, 64);
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&a), &len);
    port_ = ntohs(a.sin_port);
    scope_ = "https://www.googleapis.com/auth/drive.readonly https://www.googleapis.com/auth/drive.file";
    thread_ = std::jthread([this](std::stop_token st) { serve(st); });
}

FakeGoogle::~FakeGoogle() {
    thread_.request_stop();
    thread_ = {};
    // A client can still have a request open: wake its handler, then wait, since it uses this object.
    for (auto& h : handlers_) ::shutdown(h.fd, SHUT_RDWR);
    for (auto& h : handlers_) {
        h.thread.join();
        ::close(h.fd);
    }
    ::close(listen_fd_);
}

std::string FakeGoogle::base() const { return std::format("http://127.0.0.1:{}", port_); }

cloud::Endpoints FakeGoogle::endpoints() const {
    cloud::Endpoints e;
    e.auth = base() + "/auth";
    e.token = base() + "/token";
    e.revoke = base() + "/revoke";
    e.api = base() + "/drive/v3";
    e.upload = base() + "/upload/drive/v3";
    return e;
}

void FakeGoogle::add_file(FakeFile f) {
    std::lock_guard lock(mu_);
    files_[f.id] = std::move(f);
}
void FakeGoogle::update_file(FakeFile f) {
    std::lock_guard lock(mu_);
    changes_.emplace_back(change_seq_++, f.id);
    files_[f.id] = std::move(f);
}
void FakeGoogle::remove_file(const std::string& id) {
    std::lock_guard lock(mu_);
    files_.erase(id);
    changes_.emplace_back(change_seq_++, "-" + id);
}
void FakeGoogle::add_drive(std::string id, std::string name) {
    std::lock_guard lock(mu_);
    drives_.emplace_back(std::move(id), std::move(name));
}
void FakeGoogle::set_user(std::string pid, std::string email, std::string name) {
    std::lock_guard lock(mu_);
    permission_id_ = std::move(pid);
    email_ = std::move(email);
    display_name_ = std::move(name);
}
void FakeGoogle::set_root_id(std::string id) {
    std::lock_guard lock(mu_);
    root_id_ = std::move(id);
}
void FakeGoogle::set_granted_scope(std::string s) {
    std::lock_guard lock(mu_);
    scope_ = std::move(s);
}
void FakeGoogle::set_quota(uint64_t l, uint64_t u) {
    std::lock_guard lock(mu_);
    quota_limit_ = l;
    quota_usage_ = u;
}
void FakeGoogle::fail(Fault f) {
    std::lock_guard lock(mu_);
    faults_.push_back(std::move(f));
}
void FakeGoogle::fail_token(std::string error, int count) {
    std::lock_guard lock(mu_);
    token_faults_.emplace_back(std::move(error), count);
}
void FakeGoogle::set_access_ttl(int64_t s) {
    std::lock_guard lock(mu_);
    access_ttl_ = s;
}
void FakeGoogle::set_trickle_ms(int ms) {
    std::lock_guard lock(mu_);
    trickle_ms_ = ms;
}
void FakeGoogle::accept_partial_chunk(uint64_t bytes) {
    std::lock_guard lock(mu_);
    partial_chunk_ = bytes;
}
void FakeGoogle::set_ignore_range(bool on) {
    std::lock_guard lock(mu_);
    ignore_range_ = on;
}
void FakeGoogle::add_source(std::string name, std::string content, bool ranges) {
    std::lock_guard lock(mu_);
    sources_[std::move(name)] = {std::move(content), ranges};
}
void FakeGoogle::issue_code(std::string code) {
    std::lock_guard lock(mu_);
    last_code_ = std::move(code);
}
void FakeGoogle::expire_upload_sessions() {
    std::lock_guard lock(mu_);
    for (auto it = uploads_.begin(); it != uploads_.end();) it = it->second.done ? std::next(it) : uploads_.erase(it);
}
std::vector<FakeGoogle::Request> FakeGoogle::requests() const {
    std::lock_guard lock(mu_);
    return log_;
}
int FakeGoogle::count(std::string_view method, std::string_view prefix) const {
    std::lock_guard lock(mu_);
    return static_cast<int>(std::ranges::count_if(log_, [&](const Request& r) {
        return (method.empty() || r.method == method) && r.path.starts_with(prefix);
    }));
}
void FakeGoogle::clear_requests() {
    std::lock_guard lock(mu_);
    log_.clear();
}
int FakeGoogle::refreshes() const {
    std::lock_guard lock(mu_);
    return refreshes_;
}
std::vector<Upload> FakeGoogle::uploads() const {
    std::lock_guard lock(mu_);
    std::vector<Upload> out;
    for (const auto& [k, u] : uploads_) out.push_back(u);
    return out;
}
std::optional<FakeFile> FakeGoogle::file(const std::string& id) const {
    std::lock_guard lock(mu_);
    if (auto it = files_.find(id); it != files_.end()) return it->second;
    return std::nullopt;
}
std::string FakeGoogle::last_auth_code() const {
    std::lock_guard lock(mu_);
    return last_code_;
}

void FakeGoogle::serve(std::stop_token st) {
    while (!st.stop_requested()) {
        pollfd p{listen_fd_, POLLIN, 0};
        if (::poll(&p, 1, 50) <= 0) continue;
        const int c = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (c < 0) continue;
        std::erase_if(handlers_, [](Handler& h) {
            if (!h.done->load()) return false;
            h.thread.join();
            ::close(h.fd);
            return true;
        });
        auto done = std::make_shared<std::atomic<bool>>(false);
        handlers_.push_back({std::thread([this, c, done] {
                                 handle(c);
                                 ::shutdown(c, SHUT_RDWR);
                                 done->store(true);
                             }),
                             c, done});
    }
}

void FakeGoogle::handle(int fd) {
    std::string buf;
    char tmp[65536];
    std::size_t head_end = std::string::npos;
    while ((head_end = buf.find("\r\n\r\n")) == std::string::npos) {
        const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0) return;
        buf.append(tmp, static_cast<std::size_t>(n));
    }
    Request r;
    const std::string head = buf.substr(0, head_end);
    const auto line_end = head.find("\r\n");
    const std::string line = head.substr(0, line_end);
    const auto sp1 = line.find(' ');
    const auto sp2 = line.find(' ', sp1 + 1);
    r.method = line.substr(0, sp1);
    const std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    const auto q = target.find('?');
    r.path = target.substr(0, q);
    r.query = q == std::string::npos ? std::string() : target.substr(q + 1);
    std::size_t pos = line_end + 2;
    while (pos < head.size()) {
        const auto e = head.find("\r\n", pos);
        const std::string h = head.substr(pos, (e == std::string::npos ? head.size() : e) - pos);
        pos = e == std::string::npos ? head.size() : e + 2;
        const auto colon = h.find(':');
        if (colon == std::string::npos) continue;
        std::string k = h.substr(0, colon);
        for (char& ch : k) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        std::string v = h.substr(colon + 1);
        while (!v.empty() && v.front() == ' ') v.erase(0, 1);
        r.headers[k] = v;
    }
    std::size_t clen = 0;
    if (auto it = r.headers.find("content-length"); it != r.headers.end()) clen = std::stoull(it->second);
    r.body = buf.substr(head_end + 4);
    while (r.body.size() < clen) {
        const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        r.body.append(tmp, static_cast<std::size_t>(n));
    }
    {
        std::lock_guard lock(mu_);
        log_.push_back(r);
    }
    bool streamed = false;
    const std::string resp = respond(r, fd, streamed);
    if (!streamed) send_all(fd, resp);
}

std::string FakeGoogle::respond(const Request& r, int fd, bool& streamed) {
    auto qp = parse_query(r.query);
    const bool media = qp["alt"] == "media";
    std::unique_lock lock(mu_);
    for (auto& f : faults_) {
        if (f.count <= 0 || !r.path.starts_with(f.path_prefix) || (f.only_media && !media)) continue;
        --f.count;
        if (f.status == 0) {
            ::shutdown(fd, SHUT_RDWR);  // connection reset
            streamed = true;
            return {};
        }
        return api_error(f.status, f.reason);
    }

    auto file_json = [&](const FakeFile& f) {
        std::string j = std::format(R"({{"id":"{}","name":"{}","mimeType":"{}")", esc(f.id), esc(f.name), esc(f.mime));
        if (f.mime != "application/vnd.google-apps.folder" && f.mime != "application/vnd.google-apps.shortcut") {
            j += std::format(R"(,"size":"{}")", f.size_override.value_or(f.content.size()));
        }
        if (!f.md5.empty()) j += std::format(R"(,"md5Checksum":"{}")", f.md5);
        j += std::format(R"(,"modifiedTime":"{}","createdTime":"{}")", f.modified, f.modified);
        j += R"(,"parents":[)";
        for (std::size_t i = 0; i < f.parents.size(); ++i) j += std::format(R"({}"{}")", i ? "," : "", esc(f.parents[i]));
        j += "]";
        if (!f.thumbnail.empty()) j += std::format(R"(,"thumbnailLink":"{}")", esc(f.thumbnail));
        if (!f.drive_id.empty()) j += std::format(R"(,"driveId":"{}")", f.drive_id);
        if (f.width || f.duration_ms) {
            j += R"(,"videoMediaMetadata":{)";
            std::string inner;
            if (f.width) inner += std::format(R"("width":{},"height":{})", *f.width, f.height.value_or(0));
            if (f.duration_ms) inner += std::format(R"({}"durationMillis":"{}")", inner.empty() ? "" : ",", *f.duration_ms);
            j += inner + "}";
        }
        if (!f.shortcut_target.empty()) {
            j += std::format(R"(,"shortcutDetails":{{"targetId":"{}","targetMimeType":"{}"}})", f.shortcut_target, f.shortcut_target_mime);
        }
        if (!f.app_properties.empty()) {
            j += R"(,"appProperties":{)";
            bool first = true;
            for (const auto& [k, v] : f.app_properties) {
                j += std::format(R"({}"{}":"{}")", first ? "" : ",", esc(k), esc(v));
                first = false;
            }
            j += "}";
        }
        j += std::format(R"(,"trashed":{},"webViewLink":"https://drive.google.com/file/d/{}/view"}})", f.trashed ? "true" : "false", f.id);
        return j;
    };

    // --- OAuth ---
    if (r.path == "/token") {
        auto form = parse_query(r.body);
        for (auto& [err, n] : token_faults_) {
            if (n <= 0) continue;
            --n;
            return http(400, std::format(R"({{"error":"{}","error_description":"x"}})", err));
        }
        if (form["grant_type"] == "authorization_code") {
            if (form["code"].empty() || form["code"] != last_code_ || form["code_verifier"].size() < 43) {
                return http(400, R"({"error":"invalid_grant"})");
            }
            return http(200, std::format(R"({{"access_token":"at-{}","expires_in":{},"refresh_token":"rt-1","scope":"{}","token_type":"Bearer"}})",
                                         ++token_seq_, access_ttl_, scope_));
        }
        if (form["grant_type"] == "refresh_token") {
            ++refreshes_;
            return http(200, std::format(R"({{"access_token":"at-{}","expires_in":{},"token_type":"Bearer"}})", ++token_seq_, access_ttl_));
        }
        return http(400, R"({"error":"unsupported_grant_type"})");
    }
    if (r.path == "/revoke") return http(200, "{}");
    if (r.path.starts_with("/src/")) {
        auto it = sources_.find(r.path.substr(5));
        if (it == sources_.end()) return http(404, "");
        const auto& [content, ranges] = it->second;
        if (ranges) {
            if (auto rh = r.headers.find("range"); rh != r.headers.end() && rh->second.starts_with("bytes=")) {
                const uint64_t a = std::stoull(rh->second.substr(6));
                if (a >= content.size()) return http(416, "", "text/plain");
                return http(206, content.substr(static_cast<std::size_t>(a)), "video/mp4",
                            {"Accept-Ranges: bytes", std::format("Content-Range: bytes {}-{}/{}", a, content.size() - 1, content.size())});
            }
            return http(200, content, "video/mp4", {"Accept-Ranges: bytes"});
        }
        return http(200, content, "video/mp4");
    }

    const bool authed = r.headers.contains("authorization") && r.headers.at("authorization").starts_with("Bearer at-");
    if (!r.path.starts_with("/upload/session/") && !authed) return api_error(401, "authError");

    // --- Drive ---
    if (r.path == "/drive/v3/about") {
        return http(200, std::format(R"({{"user":{{"permissionId":"{}","emailAddress":"{}","displayName":"{}","photoLink":""}},"storageQuota":{{"limit":"{}","usage":"{}"}}}})",
                                     permission_id_, esc(email_), esc(display_name_), quota_limit_, quota_usage_));
    }
    if (r.path == "/drive/v3/changes/startPageToken") return http(200, std::format(R"({{"startPageToken":"{}"}})", change_seq_));
    if (r.path == "/drive/v3/changes") {
        const int64_t from = std::stoll(qp["pageToken"].empty() ? "0" : qp["pageToken"]);
        std::string j = R"({"changes":[)";
        bool first = true;
        for (const auto& [seq, id] : changes_) {
            if (seq < from) continue;
            if (!first) j += ",";
            first = false;
            if (id.starts_with("-")) {
                j += std::format(R"({{"fileId":"{}","removed":true}})", id.substr(1));
            } else if (auto it = files_.find(id); it != files_.end()) {
                j += std::format(R"({{"fileId":"{}","removed":false,"file":{}}})", id, file_json(it->second));
            } else {
                j += std::format(R"({{"fileId":"{}","removed":true}})", id);
            }
        }
        j += std::format(R"(],"newStartPageToken":"{}"}})", change_seq_);
        return http(200, j);
    }
    if (r.path == "/drive/v3/drives") {
        std::string j = R"({"drives":[)";
        for (std::size_t i = 0; i < drives_.size(); ++i) {
            j += std::format(R"({}{{"id":"{}","name":"{}"}})", i ? "," : "", drives_[i].first, esc(drives_[i].second));
        }
        return http(200, j + "]}");
    }
    if (r.path == "/drive/v3/files" && r.method == "GET") {
        const std::string q = qp["q"];
        const bool folders_only = q.find("mimeType = 'application/vnd.google-apps.folder'") != std::string::npos;
        std::string parent;
        if (const auto p = q.find("' in parents"); p != std::string::npos) {
            const auto s = q.rfind('\'', p - 1);
            parent = q.substr(s + 1, p - s - 1);
            if (parent == "root") parent = root_id_;
        }
        const bool shared = q.find("sharedWithMe") != std::string::npos;
        std::string prop_key;
        std::string prop_val;
        if (const auto p = q.find("appProperties has"); p != std::string::npos) {
            const auto k = q.find("key='", p) + 5;
            prop_key = q.substr(k, q.find('\'', k) - k);
            const auto v = q.find("value='", p) + 7;
            prop_val = q.substr(v, q.find('\'', v) - v);
        }
        const std::string drive = qp["corpora"] == "drive" ? qp["driveId"] : std::string();
        std::vector<const FakeFile*> match;
        for (const auto& [id, f] : files_) {
            if (f.trashed) continue;
            const bool is_folder = f.mime == "application/vnd.google-apps.folder";
            if (folders_only != is_folder) continue;
            if (!parent.empty() && std::ranges::find(f.parents, parent) == f.parents.end()) continue;
            if (shared && !f.parents.empty()) continue;
            if (!prop_key.empty() && (!f.app_properties.contains(prop_key) || f.app_properties.at(prop_key) != prop_val)) continue;
            if (!drive.empty() ? f.drive_id != drive : (!f.drive_id.empty() && parent.empty())) continue;
            match.push_back(&f);
        }
        const std::size_t page = qp["pageSize"].empty() ? 100 : std::stoul(qp["pageSize"]);
        const std::size_t off = qp["pageToken"].empty() ? 0 : std::stoul(qp["pageToken"]);
        std::string j = R"({"files":[)";
        for (std::size_t i = off; i < match.size() && i < off + page; ++i) j += (i > off ? "," : "") + file_json(*match[i]);
        j += "]";
        if (off + page < match.size()) j += std::format(R"(,"nextPageToken":"{}")", off + page);
        return http(200, j + "}");
    }
    if (r.path == "/drive/v3/files" && r.method == "POST") {
        FakeFile f;
        f.id = std::format("fold{}", ++file_seq_);
        f.name = json_field(r.body, "name");
        f.mime = json_field(r.body, "mimeType");
        f.parents = json_array(r.body, "parents");
        for (auto& p : f.parents) {
            if (p == "root") p = root_id_;
        }
        files_[f.id] = f;
        changes_.emplace_back(change_seq_++, f.id);
        return http(200, file_json(f));
    }
    if (r.path.starts_with("/drive/v3/files/")) {
        std::string id = r.path.substr(16);
        const bool copy = id.ends_with("/copy");
        if (copy) id.resize(id.size() - 5);
        if (id == "root") return http(200, std::format(R"({{"id":"{}"}})", root_id_));
        auto it = files_.find(id);
        if (it == files_.end()) return api_error(404, "notFound");
        if (copy) {
            FakeFile f = it->second;
            f.id = std::format("copy{}", ++file_seq_);
            if (auto n = json_field(r.body, "name"); !n.empty()) f.name = n;
            f.parents = json_array(r.body, "parents");
            files_[f.id] = f;
            return http(200, file_json(f));
        }
        if (!media) return http(200, file_json(it->second));
        const std::string content = it->second.content;
        const uint64_t size = it->second.size_override.value_or(content.size());
        const int trickle = trickle_ms_;
        const bool ignore_range = ignore_range_;
        lock.unlock();
        uint64_t a = 0;
        uint64_t b = size ? size - 1 : 0;
        bool ranged = false;
        if (auto rh = r.headers.find("range"); !ignore_range && rh != r.headers.end() && rh->second.starts_with("bytes=")) {
            ranged = true;
            const std::string spec = rh->second.substr(6);
            const auto dash = spec.find('-');
            a = std::stoull(spec.substr(0, dash));
            if (dash + 1 < spec.size()) b = std::min<uint64_t>(std::stoull(spec.substr(dash + 1)), size - 1);
            if (a >= size) return http(416, "", "text/plain", {std::format("Content-Range: bytes */{}", size)});
        }
        const std::string body = content.substr(static_cast<std::size_t>(a), static_cast<std::size_t>(b - a + 1));
        std::string head = std::format("HTTP/1.1 {} X\r\nContent-Type: application/octet-stream\r\nContent-Length: {}\r\nAccept-Ranges: bytes\r\nConnection: close\r\n",
                                       ranged ? 206 : 200, body.size());
        if (ranged) head += std::format("Content-Range: bytes {}-{}/{}\r\n", a, b, size);
        head += "\r\n";
        send_all(fd, head);
        if (trickle > 0) {
            for (std::size_t off = 0; off < body.size(); off += 16384) {
                if (!send_all(fd, std::string_view(body).substr(off, 16384))) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(trickle));
            }
        } else {
            send_all(fd, body);
        }
        streamed = true;
        return {};
    }

    // --- Uploads ---
    if (r.path == "/upload/drive/v3/files" && qp["uploadType"] == "resumable") {
        Upload u;
        u.session = std::format("s{}", ++upload_seq_);
        u.meta_json = r.body;
        if (auto it = r.headers.find("x-upload-content-length"); it != r.headers.end()) u.total = std::stoull(it->second);
        uploads_[u.session] = u;
        return http(200, "", "application/json", {std::format("Location: {}/upload/session/{}", base(), u.session)});
    }
    if (r.path == "/upload/drive/v3/files" && qp["uploadType"] == "multipart") {
        FakeFile f;
        f.id = std::format("file{}", ++file_seq_);
        f.name = json_field(r.body, "name");
        f.parents = json_array(r.body, "parents");
        f.mime = json_field(r.body, "mimeType");
        const auto sep = r.body.find("\r\n\r\n", r.body.find("Content-Type", r.body.find("--", 10)));
        if (sep != std::string::npos) f.content = r.body.substr(sep + 4);
        files_[f.id] = f;
        return http(200, file_json(f));
    }
    if (r.path.starts_with("/upload/session/")) {
        const std::string sid = r.path.substr(16);
        auto it = uploads_.find(sid);
        if (it == uploads_.end()) return api_error(404, "notFound");
        Upload& u = it->second;
        const std::string cr = r.headers.contains("content-range") ? r.headers.at("content-range") : std::string();
        // "bytes a-b/T", "bytes */T", "bytes a-b/*"
        const auto slash = cr.rfind('/');
        if (slash != std::string::npos && cr.substr(slash + 1) != "*") u.total = std::stoull(cr.substr(slash + 1));
        auto range_header = [&] {
            return u.data.empty() ? std::vector<std::string>{} : std::vector<std::string>{std::format("Range: bytes=0-{}", u.data.size() - 1)};
        };
        if (!cr.starts_with("bytes */")) {
            const auto dash = cr.find('-');
            const uint64_t a = std::stoull(cr.substr(6, dash - 6));
            if (a == u.data.size()) {
                std::string chunk = r.body;
                if (partial_chunk_ && chunk.size() > *partial_chunk_) {
                    chunk.resize(static_cast<std::size_t>(*partial_chunk_));
                    partial_chunk_.reset();
                }
                u.data += chunk;
            }
        }
        if (u.total && u.data.size() >= *u.total && !u.done) {
            u.done = true;
            FakeFile f;
            f.id = std::format("file{}", ++file_seq_);
            f.name = json_field(u.meta_json, "name");
            f.mime = json_field(u.meta_json, "mimeType");
            f.parents = json_array(u.meta_json, "parents");
            f.content = u.data;
            if (const auto p = u.meta_json.find("\"mpvx_src\":\""); p != std::string::npos) {
                f.app_properties["mpvx_src"] = json_field(u.meta_json, "mpvx_src");
            }
            u.file_id = f.id;
            files_[f.id] = f;
            changes_.emplace_back(change_seq_++, f.id);
        }
        if (u.done) return http(200, file_json(files_[u.file_id]));
        return http(308, "", "text/plain", range_header());
    }
    return api_error(404, "notFound");
}

std::function<void(const std::string&)> fake_browser(FakeGoogle& g, std::string error) {
    return [&g, error](const std::string& url) {
        // Pull redirect_uri and state out of the authorization URL and "approve".
        auto q = parse_query(url.substr(url.find('?') + 1));
        const std::string redirect = q["redirect_uri"];
        const std::string state = q["state"];
        const int port = std::stoi(redirect.substr(redirect.rfind(':') + 1));
        std::string code;
        if (error.empty()) {
            static std::atomic<int> n{0};
            code = std::format("code-{}", ++n);
            g.issue_code(code);
        }
        std::thread([port, state, code, error] {
            const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a.sin_port = htons(static_cast<uint16_t>(port));
            if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
                const std::string query = error.empty() ? std::format("code={}&state={}", code, state)
                                                        : std::format("error={}&state={}", error, state);
                send_all(fd, std::format("GET /?{} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\n\r\n", query, port));
                char buf[512];
                while (::recv(fd, buf, sizeof(buf), 0) > 0) {
                }
            }
            ::close(fd);
        }).detach();
    };
}

} // namespace mpvx::test
