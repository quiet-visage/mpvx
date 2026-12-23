#pragma once

// In-process fake of the Google endpoints mpvx uses (docs/google-drive-spec.md §12): an HTTP/1.1
// server on 127.0.0.1:0 implementing the token endpoint, about, files.list/get (+ alt=media with
// Range), files.copy/create, drives.list, changes.*, resumable and multipart uploads, revoke, and
// injectable faults. One connection per request ("Connection: close").

#include "cloud/types.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mpvx::test {

struct FakeFile {
    std::string id{};
    std::string name{};
    std::string mime{};
    std::vector<std::string> parents{};
    std::string content{};  // served by alt=media (size = content.size() unless size_override)
    std::optional<uint64_t> size_override{};
    std::string md5{};
    std::string modified{"2026-01-02T03:04:05.000Z"};
    std::string thumbnail{};  // thumbnailLink ("" = none)
    std::string drive_id{};
    std::map<std::string, std::string> app_properties{};
    std::optional<int> width{}, height{};
    std::optional<int64_t> duration_ms{};
    std::string shortcut_target{};
    std::string shortcut_target_mime{};
    bool trashed{false};
};

struct Fault {
    std::string path_prefix{};  // e.g. "/drive/v3/files/abc" (matched against the request path)
    int status{0};              // HTTP status to return; 0 = connection reset
    std::string reason{};       // errors[0].reason / OAuth error
    int count{1};               // how many requests it affects
    bool only_media{false};     // only alt=media requests
};

struct Upload {
    std::string session;
    std::string meta_json;
    std::string data;
    std::optional<uint64_t> total;
    bool done{false};
    std::string file_id;
};

class FakeGoogle {
public:
    FakeGoogle();
    ~FakeGoogle();
    FakeGoogle(const FakeGoogle&) = delete;
    FakeGoogle& operator=(const FakeGoogle&) = delete;

    [[nodiscard]] int port() const noexcept { return port_; }
    [[nodiscard]] cloud::Endpoints endpoints() const;
    [[nodiscard]] std::string base() const;

    // --- State ---
    void add_file(FakeFile f);
    void remove_file(const std::string& id);   // also records a change
    void update_file(FakeFile f);              // upsert + change
    void add_drive(std::string id, std::string name);
    void set_user(std::string permission_id, std::string email, std::string name = "Test User");
    void set_root_id(std::string id);
    void set_granted_scope(std::string scope);  // token response "scope"
    void set_quota(uint64_t limit, uint64_t usage);
    void fail(Fault f);
    void fail_token(std::string error, int count = 1);  // invalid_grant / invalid_client
    void set_access_ttl(int64_t seconds);
    void set_trickle_ms(int ms);  // delay per 16 KiB of alt=media bodies (slow networks)
    // Accept at most this many bytes per upload chunk (308 with a shorter Range), once.
    void accept_partial_chunk(uint64_t bytes);
    void expire_upload_sessions();
    void issue_code(std::string code);  // the authorization code the token endpoint accepts
    void set_ignore_range(bool on);     // alt=media answers 200 with the whole body
    // A plain HTTP source for Save-to-Drive tests: GET /src/<name> (Range honoured if ranges).
    void add_source(std::string name, std::string content, bool ranges = true);

    // --- Observation ---
    struct Request {
        std::string method;
        std::string path;   // without query
        std::string query;
        std::map<std::string, std::string> headers;  // lowercase names
        std::string body;
    };
    [[nodiscard]] std::vector<Request> requests() const;
    [[nodiscard]] int count(std::string_view method, std::string_view path_prefix) const;
    void clear_requests();
    [[nodiscard]] int refreshes() const;
    [[nodiscard]] std::vector<Upload> uploads() const;
    [[nodiscard]] std::optional<FakeFile> file(const std::string& id) const;
    [[nodiscard]] std::string last_auth_code() const;

private:
    void serve(std::stop_token st);
    void handle(int fd);
    std::string respond(const Request& r, int fd, bool& streamed);

    int listen_fd_{-1};
    int port_{0};
    std::jthread thread_;
    struct Handler {
        std::thread thread;
        int fd;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Handler> handlers_;  // serve() only, and the destructor once serve() has ended
    mutable std::mutex mu_;
    std::vector<Request> log_;
    std::map<std::string, FakeFile> files_;
    std::vector<std::pair<std::string, std::string>> drives_;
    std::vector<std::pair<int64_t, std::string>> changes_;  // (change number, file id or "-<id>" removed)
    int64_t change_seq_{1};
    std::string permission_id_{"1234567890"};
    std::string email_{"me@example.com"};
    std::string display_name_{"Test User"};
    std::string root_id_{"0ARootFolder"};
    std::string scope_;
    uint64_t quota_limit_{15ull << 30};
    uint64_t quota_usage_{1ull << 30};
    std::vector<Fault> faults_;
    std::vector<std::pair<std::string, int>> token_faults_;
    int64_t access_ttl_{3600};
    int trickle_ms_{0};
    std::optional<uint64_t> partial_chunk_;
    int refreshes_{0};
    int token_seq_{0};
    std::map<std::string, Upload> uploads_;
    int upload_seq_{0};
    int file_seq_{0};
    std::string last_code_;
    bool ignore_range_{false};
    std::map<std::string, std::pair<std::string, bool>> sources_;
};

// Simulates the browser in sign-in tests: opens the auth URL's redirect with a code.
std::function<void(const std::string&)> fake_browser(FakeGoogle& g, std::string error = {});

} // namespace mpvx::test
