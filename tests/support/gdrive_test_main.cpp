// The Google Drive plugin as in plugins/gdrive/src/main.cpp, but it talks to the servers named in
// the file endpoints.json in its folder. The real program can't be told to do that.
#include "cloud/json.hpp"
#include "gdrive/plugin.hpp"
#include "sdk/files.hpp"
#include "sdk/transport.hpp"

#include <filesystem>

int main() {
    const auto folder = std::filesystem::read_symlink("/proc/self/exe").parent_path().parent_path();
    const auto text = mpvx::sdk::read_file(folder / "endpoints.json");
    const auto endpoints = text ? mpvx::cloud::json::read<mpvx::cloud::Endpoints>(*text) : mpvx::cloud::fail(mpvx::cloud::ErrorCode::NotFound, "endpoints.json");
    if (!endpoints) return 2;
    mpvx::gdrive::Options options;
    options.endpoints = *endpoints;
    options.backoff_scale = 0.0;
    options.recheck = std::chrono::milliseconds(200);
    return mpvx::gdrive::run(*mpvx::sdk::pipe_transport(), options);
}
