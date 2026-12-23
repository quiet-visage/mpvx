// mpvx-plugin-launch <pid of mpvx> <program> [arguments…]
//
// Runs bwrap with what bwrap can't do for itself (docs/plugin-system-spec.md §7.1). It must run
// nothing else: on Ubuntu it has an AppArmor profile that allows user namespaces (§16).
//
// Only libc and system calls; nothing from mpvx. Exit codes: 125 mpvx is gone, 126 the sandbox
// can't be completed, 127 the program can't be run.

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_landlock_create_ruleset
#define SYS_landlock_create_ruleset 444
#endif
#ifndef SYS_landlock_restrict_self
#define SYS_landlock_restrict_self 446
#endif
#ifndef SYS_close_range
#define SYS_close_range 436
#endif

namespace {

// <linux/landlock.h>, spelled out because older kernel headers lack `scoped`.
struct RulesetAttr {
    uint64_t handled_access_fs;
    uint64_t handled_access_net;
    uint64_t scoped;
};
constexpr uint32_t kCreateRulesetVersion = 1;
constexpr uint64_t kScopeAbstractUnixSocket = 1;
constexpr long kAbiWithScopes = 6;  // Linux 6.12

[[noreturn]] void die(int code, const char* what) {
    fprintf(stderr, "mpvx-plugin-launch: %s: %s\n", what, strerror(errno));
    _exit(code);
}

void close_inherited() {
    if (syscall(SYS_close_range, 3U, ~0U, 0U) == 0) return;
    const long max = sysconf(_SC_OPEN_MAX);
    for (int fd = 3; fd < (max > 0 ? max : 1024); ++fd) close(fd);
}

// No connections to abstract Unix sockets of programs outside, such as the X server. It is
// inherited by everything the plugin starts.
void scope_abstract_sockets(const char* program) {
    struct stat st;
    // An old bwrap can be setuid, which no_new_privs would turn off. Settings shows a note then.
    if (stat(program, &st) == 0 && (st.st_mode & S_ISUID) != 0) return;
    if (syscall(SYS_landlock_create_ruleset, nullptr, 0UL, kCreateRulesetVersion) < kAbiWithScopes) return;

    const RulesetAttr attr{0, 0, kScopeAbstractUnixSocket};
    const long fd = syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0U);
    if (fd < 0) die(126, "landlock_create_ruleset");
    if (prctl(PR_SET_NO_NEW_PRIVS, 1UL, 0UL, 0UL, 0UL) != 0) die(126, "no_new_privs");
    if (syscall(SYS_landlock_restrict_self, static_cast<int>(fd), 0U) != 0) die(126, "landlock_restrict_self");
    close(static_cast<int>(fd));
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        fputs("usage: mpvx-plugin-launch <pid of mpvx> <bwrap> [arguments]\n", stderr);
        return 125;
    }
    // The signal comes first: mpvx could die between the two.
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) die(126, "parent death signal");
    char* end = nullptr;
    const long parent = strtol(argv[1], &end, 10);
    if (end == argv[1] || *end != '\0' || parent != getppid()) return 125;
    close_inherited();
    scope_abstract_sockets(argv[2]);
    execv(argv[2], argv + 2);
    die(127, argv[2]);
}
