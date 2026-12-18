#include "cloud/drive_api.hpp"

#include "cloud/json.hpp"

#include <charconv>

namespace mpvx::cloud {

std::optional<uint64_t> parse_u64(std::string_view s) {
    uint64_t v = 0;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || p != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

std::optional<uint64_t> content_range_total(std::string_view h) {
    const auto slash = h.rfind('/');
    if (slash == std::string_view::npos) return std::nullopt;
    return parse_u64(h.substr(slash + 1));
}

std::optional<uint64_t> confirmed_from_range(std::string_view h) {
    // "bytes=0-1048575"
    const auto dash = h.rfind('-');
    if (!h.starts_with("bytes=") || dash == std::string_view::npos) return std::nullopt;
    auto last = parse_u64(h.substr(dash + 1));
    if (!last) return std::nullopt;
    return *last + 1;
}

std::string thumbnail_at_size(std::string_view link, uint32_t max_dim) {
    const uint32_t dim = max_dim > 0 ? max_dim : 320;
    const std::string suffix = std::format("=s{}", dim);
    const auto slash = link.rfind('/');
    const auto eq = link.rfind('=');
    if (eq != std::string_view::npos && (slash == std::string_view::npos || eq > slash) && eq + 1 < link.size() &&
        link[eq + 1] == 's') {
        return std::string(link.substr(0, eq)) + suffix;
    }
    return std::string(link) + suffix;
}

std::string thumbnail_at_320(std::string_view link) { return thumbnail_at_size(link, 320); }

DriveApi::DriveApi(Endpoints ep, std::shared_ptr<TokenProvider> tokens, double backoff_scale,
                   const std::atomic<bool>* cancel)
    : ep_(std::move(ep)), tokens_(std::move(tokens)), backoff_scale_(backoff_scale), cancel_(cancel) {}

Result<HttpResponse> DriveApi::call(HttpRequest req, bool auth, bool retry_transient) {
    if (!req.cancel) req.cancel = cancel_;
    const std::vector<std::string> base_headers = req.headers;
    bool retried_401 = false;
    int rate_tries = 0;
    int transient_tries = 0;
    while (true) {
        req.headers = base_headers;
        if (auth) {
            auto token = tokens_->access_token();
            if (!token) return std::unexpected(token.error());
            req.headers.push_back("Authorization: Bearer " + *token);
        }
        auto r = http_perform(req);
        if (!r) {
            if ((r.error().code == ErrorCode::Network || r.error().code == ErrorCode::Timeout) && transient_tries < 3 &&
                !req.read_body && retry_transient) {
                if (!sleep_cancellable(backoff_delay(transient_tries++, std::chrono::milliseconds(500),
                                                     std::chrono::seconds(8), backoff_scale_),
                                       req.cancel)) {
                    return fail(ErrorCode::Cancelled, "Cancelled.");
                }
                continue;
            }
            return std::unexpected(std::move(r.error()));
        }
        if (r->status == 401 && auth) {
            if (!retried_401) {
                tokens_->invalidate();
                retried_401 = true;
                continue;
            }
            Error e = api_error_from(*r);
            e.code = ErrorCode::NeedsSignIn;
            return std::unexpected(e);
        }
        if (r->status == 429 || r->status == 403) {
            const Error e = api_error_from(*r);
            if (e.code == ErrorCode::RateLimited && rate_tries < 6 && !req.read_body) {
                if (!sleep_cancellable(backoff_delay(rate_tries++, std::chrono::milliseconds(500),
                                                     std::chrono::seconds(16), backoff_scale_),
                                       req.cancel)) {
                    return fail(ErrorCode::Cancelled, "Cancelled.");
                }
                continue;
            }
        }
        if (r->status >= 500 && transient_tries < 4 && !req.read_body) {
            if (!sleep_cancellable(backoff_delay(transient_tries++, std::chrono::milliseconds(500),
                                                 std::chrono::seconds(16), backoff_scale_),
                                   req.cancel)) {
                return fail(ErrorCode::Cancelled, "Cancelled.");
            }
            continue;
        }
        return std::move(*r);
    }
}

template <typename T>
Result<T> DriveApi::call_json(HttpRequest req) {
    auto r = call(std::move(req));
    if (!r) return std::unexpected(r.error());
    if (r->status < 200 || r->status >= 300) return std::unexpected(api_error_from(*r));
    return json::read<T>(r->body);
}

namespace {

HttpRequest get(std::string url) {
    HttpRequest r;
    r.url = std::move(url);
    return r;
}

HttpRequest post_json(std::string url, std::string body) {
    HttpRequest r;
    r.method = "POST";
    r.url = std::move(url);
    r.headers = {"Content-Type: application/json; charset=UTF-8"};
    r.body = std::move(body);
    return r;
}

} // namespace

Result<wire::About> DriveApi::about() {
    return call_json<wire::About>(get(ep_.api + "/about?fields=" +
                                      url_escape("user(permissionId,emailAddress,displayName,photoLink),storageQuota(limit,usage)")));
}

Result<wire::File> DriveApi::get_file(std::string_view id, std::string_view fields) {
    if (!is_drive_id(id)) return fail(ErrorCode::Invalid, "Invalid Drive file ID.");
    return call_json<wire::File>(
        get(std::format("{}/files/{}?supportsAllDrives=true&fields={}", ep_.api, id, url_escape(fields))));
}

Result<wire::FileList> DriveApi::list(const ListQuery& q) {
    std::string url = std::format("{}/files?supportsAllDrives=true&includeItemsFromAllDrives=true&pageSize={}&q={}&fields={}",
                                  ep_.api, q.page_size, url_escape(q.q), url_escape(q.fields));
    url += "&corpora=" + url_escape(q.corpora);
    if (!q.drive_id.empty()) url += "&driveId=" + url_escape(q.drive_id);
    if (!q.page_token.empty()) url += "&pageToken=" + url_escape(q.page_token);
    if (!q.order_by.empty()) url += "&orderBy=" + url_escape(q.order_by);
    return call_json<wire::FileList>(get(std::move(url)));
}

Result<wire::DriveList> DriveApi::drives(std::string_view page_token) {
    std::string url = ep_.api + "/drives?pageSize=100&fields=" + url_escape("nextPageToken,drives(id,name)");
    if (!page_token.empty()) url += "&pageToken=" + url_escape(page_token);
    return call_json<wire::DriveList>(get(std::move(url)));
}

Result<std::string> DriveApi::start_page_token(std::string_view drive_id) {
    std::string url = ep_.api + "/changes/startPageToken?supportsAllDrives=true";
    if (!drive_id.empty()) url += "&driveId=" + url_escape(drive_id);
    auto r = call_json<wire::StartPageToken>(get(std::move(url)));
    if (!r) return std::unexpected(r.error());
    return r->startPageToken;
}

Result<wire::ChangeList> DriveApi::changes(std::string_view page_token, std::string_view drive_id) {
    std::string url = std::format(
        "{}/changes?pageToken={}&pageSize=1000&includeItemsFromAllDrives=true&supportsAllDrives=true&fields={}", ep_.api,
        url_escape(page_token),
        url_escape(std::format("nextPageToken,newStartPageToken,changes(fileId,removed,driveId,file({}))", kCandidateFields)));
    if (!drive_id.empty()) url += "&driveId=" + url_escape(drive_id);
    return call_json<wire::ChangeList>(get(std::move(url)));
}

Result<wire::File> DriveApi::create_folder(std::string_view name, std::string_view parent) {
    wire::NewFolder f;
    f.name = std::string(name);
    if (!parent.empty()) f.parents = std::vector<std::string>{std::string(parent)};
    return call_json<wire::File>(post_json(ep_.api + "/files?supportsAllDrives=true&fields=id,name", json::write(f)));
}

Result<wire::File> DriveApi::copy(std::string_view id, const wire::UploadMeta& meta) {
    if (!is_drive_id(id)) return fail(ErrorCode::Invalid, "Invalid Drive file ID.");
    return call_json<wire::File>(
        post_json(std::format("{}/files/{}/copy?supportsAllDrives=true&fields=id,name,webViewLink,size", ep_.api, id),
                  json::write(meta)));
}

Result<wire::File> DriveApi::multipart_upload(const wire::UploadMeta& meta, std::string_view mime, std::string_view bytes) {
    const std::string boundary = "mpvx" + std::to_string(std::hash<std::string_view>{}(bytes) ^ 0x5bd1e995u);
    std::string body = std::format("--{}\r\nContent-Type: application/json; charset=UTF-8\r\n\r\n{}\r\n--{}\r\nContent-Type: {}\r\n\r\n",
                                   boundary, json::write(meta), boundary, mime);
    body += bytes;
    body += std::format("\r\n--{}--\r\n", boundary);
    HttpRequest req;
    req.method = "POST";
    req.url = ep_.upload + "/files?uploadType=multipart&supportsAllDrives=true&fields=id,name,webViewLink";
    req.headers = {std::format("Content-Type: multipart/related; boundary={}", boundary)};
    req.body = std::move(body);
    return call_json<wire::File>(std::move(req));
}

Result<wire::FileList> DriveApi::find_by_app_property(std::string_view key, std::string_view value) {
    auto escape_q = [](std::string_view s) {
        std::string out;
        for (char c : s) {
            if (c == '\'' || c == '\\') out += '\\';
            out += c;
        }
        return out;
    };
    ListQuery q;
    q.q = std::format("appProperties has {{ key='{}' and value='{}' }} and trashed=false", escape_q(key), escape_q(value));
    q.fields = "files(id,name,parents,webViewLink,createdTime)";
    q.page_size = 10;
    return list(q);
}

Result<std::string> DriveApi::start_resumable(const wire::UploadMeta& meta, std::string_view mime,
                                              std::optional<uint64_t> total) {
    HttpRequest req = post_json(ep_.upload + "/files?uploadType=resumable&supportsAllDrives=true&fields=id,name,webViewLink,size",
                                json::write(meta));
    req.headers.push_back(std::format("X-Upload-Content-Type: {}", mime));
    if (total) req.headers.push_back(std::format("X-Upload-Content-Length: {}", *total));
    auto r = call(std::move(req));
    if (!r) return std::unexpected(r.error());
    if (r->status != 200) return std::unexpected(api_error_from(*r));
    const std::string_view loc = r->header("location");
    if (loc.empty()) return fail(ErrorCode::Parse, "Google Drive did not start the upload.");
    return std::string(loc);
}

namespace {

Result<UploadProgress> upload_reply(const HttpResponse& r) {
    UploadProgress p;
    if (r.status == 200 || r.status == 201) {
        auto f = json::read<wire::File>(r.body);
        if (!f) return std::unexpected(f.error());
        p.done = true;
        if (f->size) p.confirmed = parse_u64(*f->size).value_or(0);
        p.file = std::move(*f);
        return p;
    }
    if (r.status == 308) {
        p.confirmed = confirmed_from_range(r.header("range")).value_or(0);
        return p;
    }
    if (r.status == 404 || r.status == 410) {
        return fail(ErrorCode::NotFound, "The upload session expired.", r.status, "sessionExpired");
    }
    return std::unexpected(api_error_from(r));
}

} // namespace

Result<UploadProgress> DriveApi::put_chunk(const std::string& session, uint64_t offset, std::string_view data,
                                           std::optional<uint64_t> total) {
    HttpRequest req;
    req.method = "PUT";
    req.url = session;
    req.body = std::string(data);
    req.timeout_ms = 0;
    req.low_speed_seconds = 60;
    const std::string tot = total ? std::to_string(*total) : std::string("*");
    if (data.empty()) {
        req.headers = {std::format("Content-Range: bytes */{}", tot)};
    } else {
        req.headers = {std::format("Content-Range: bytes {}-{}/{}", offset, offset + data.size() - 1, tot)};
    }
    // The session URI authorizes the upload by itself; the token is still sent (Google accepts it).
    auto r = call(std::move(req));
    if (!r) return std::unexpected(r.error());
    return upload_reply(*r);
}

Result<UploadProgress> DriveApi::query_upload(const std::string& session, std::optional<uint64_t> total) {
    return put_chunk(session, 0, {}, total);
}

Result<std::string> DriveApi::fetch_url(std::string_view url, bool auth, std::size_t max_bytes) {
    HttpRequest req;
    req.url = std::string(url);
    req.timeout_ms = 30'000;
    auto r = call(std::move(req), auth);
    if (!r) return std::unexpected(r.error());
    if (r->status != 200) return std::unexpected(api_error_from(*r));
    if (r->body.size() > max_bytes) return fail(ErrorCode::Parse, "Response too large.");
    return std::move(r->body);
}

Result<std::string> DriveApi::fetch_thumbnail(std::string_view link, uint32_t max_dim) {
    return fetch_url(thumbnail_at_size(link, max_dim), /*auth=*/true, 4u << 20);
}

template Result<wire::File> DriveApi::call_json<wire::File>(HttpRequest);
template Result<wire::FileList> DriveApi::call_json<wire::FileList>(HttpRequest);

} // namespace mpvx::cloud
