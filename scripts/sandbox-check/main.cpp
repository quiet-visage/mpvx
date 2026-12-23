// Runs a probe in the sandbox mpvx uses for plugins (docs/plugin-system-spec.md §7.1), with mpvx's
// own launcher and command line. Built by run.sh; not part of mpvx.
//
// main <launcher> <probe.py>: prints one line per check, and exits with the number that failed.

#include "plugin/sandbox.hpp"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace mpvx::plugin;

namespace {

struct Outcome {
    int exit_code{-1};
    std::string output;
};

Outcome run(const std::vector<std::string>& args) {
    int out[2];
    if (::pipe(out) != 0) return {};
    const pid_t child = ::fork();
    if (child == 0) {
        ::dup2(out[1], 1);
        ::dup2(out[1], 2);
        ::close(out[0]);
        ::close(out[1]);
        std::vector<char*> argv;
        for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execv(argv[0], argv.data());
        ::_exit(127);
    }
    ::close(out[1]);
    Outcome r;
    char buf[4096];
    for (ssize_t n; (n = ::read(out[0], buf, sizeof buf)) > 0;) r.output.append(buf, static_cast<std::size_t>(n));
    ::close(out[0]);
    int status = 0;
    ::waitpid(child, &status, 0);
    r.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    while (r.output.ends_with('\n')) r.output.pop_back();
    return r;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 100;
    std::string base = (fs::temp_directory_path() / "mpvx-sandbox-XXXXXX").string();
    if (!::mkdtemp(base.data())) return 100;
    SandboxSpec spec;
    spec.id = "check";
    spec.instance = "abcd1234";
    spec.plugin_dir = fs::path(base) / "plugin";
    spec.state_dir = fs::path(base) / "state";
    spec.cache_data_dir = fs::path(base) / "cache";
    spec.run_dir = fs::path(base) / "run";
    for (const fs::path& p : {spec.plugin_dir, spec.state_dir, spec.cache_data_dir, spec.run_dir / spec.instance}) fs::create_directories(p);
    fs::copy_file(argv[2], spec.plugin_dir / "probe.py");

    int failed = 0;
    const SystemLayout sys = probe_system_layout();
    for (const bool network : {false, true}) {
        spec.network = network;
        const auto check = [&](const char* name, std::vector<std::string> command) {
            spec.command = std::move(command);
            std::vector<std::string> args{argv[1], std::to_string(::getpid()), "/usr/bin/bwrap"};
            const auto rest = sandbox_argv(spec, sys);
            args.insert(args.end(), rest.begin(), rest.end());
            const Outcome r = run(args);
            const bool ok = r.exit_code == 0;
            failed += ok ? 0 : 1;
            std::printf("  %s  %s, %s network%s%s\n", ok ? "ok    " : "FAILED", name, network ? "with" : "without", r.output.empty() ? "" : ": ",
                        r.output.c_str());
        };
        check("starts", {"/usr/bin/true"});
        check("Python probe", {"/usr/bin/python3", "/plugin/probe.py", network ? "network" : "no-network", std::getenv("HOME") ? std::getenv("HOME") : "/root"});
    }
    std::error_code ec;
    fs::remove_all(base, ec);
    return failed;
}
