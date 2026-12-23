#!/usr/bin/env bash
# Whether mpvx can isolate plugins on this system (docs/plugin-system-spec.md §7.4, P0-V2). Uses
# mpvx's own launcher, command line and AppArmor profile. Meant for a virtual machine: where AppArmor
# restricts user namespaces it asks for sudo to load the profile, and removes it again.
#
#   scripts/sandbox-check/run.sh            check this system
#   scripts/sandbox-check/run.sh --bundle   print one self-contained script, for a VM without mpvx
#
# Needs g++ 13 or newer, python3 and bubblewrap.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "${here}/../.." && pwd)"

if [[ "${1:-}" == "--bundle" ]]; then
    echo '#!/usr/bin/env bash'
    echo '# Made by scripts/sandbox-check/run.sh --bundle. On Ubuntu: bash mpvx-sandbox-check.sh'
    echo 'set -euo pipefail'
    echo 'if command -v apt-get >/dev/null && ! { command -v g++ && command -v bwrap && command -v python3; } >/dev/null; then'
    echo '    echo "Installing g++, python3 and bubblewrap..."'
    echo '    if [[ $EUID == 0 ]]; then sudo() { "$@"; }; fi'
    echo '    sudo apt-get update -q </dev/null && sudo apt-get install -y -q g++ python3 bubblewrap </dev/null'
    echo 'fi'
    echo 'dir="$(mktemp -d)"; trap "rm -rf \"$dir\"" EXIT'
    echo 'base64 -d <<"END" | tar -xz -C "$dir"'
    tar -cz -C "${root}" scripts/sandbox-check src/plugin/{sandbox.cpp,sandbox.hpp,launch_main.cpp} \
        packaging/apparmor/mpvx-plugin-launch.in | base64
    echo 'END'
    echo 'bash "$dir/scripts/sandbox-check/run.sh"'
    exit 0
fi

if [[ ${EUID} == 0 ]]; then sudo() { "$@"; }; fi
prefix="$(mktemp -d /var/tmp/mpvx-sandbox-check.XXXXXX)"
profile=/etc/apparmor.d/mpvx-sandbox-check
loaded=0
cleanup() {
    if ((loaded)); then
        sudo apparmor_parser -R "${profile}" || true
        sudo rm -f "${profile}"
    fi
    rm -rf "${prefix}"
}
trap cleanup EXIT
chmod 755 "${prefix}"

launcher="${prefix}/mpvx-plugin-launch"
g++ -std=c++20 -O2 -fno-exceptions -fno-rtti -nostdlib++ "${root}/src/plugin/launch_main.cpp" -o "${launcher}"
g++ -std=c++23 -O1 -I"${root}/src" "${here}/main.cpp" "${root}/src/plugin/sandbox.cpp" -o "${prefix}/check"

restricted="$(cat /proc/sys/kernel/apparmor_restrict_unprivileged_userns 2>/dev/null || echo none)"
echo "System:      $(. /etc/os-release && echo "${PRETTY_NAME}"), Linux $(uname -r)"
echo "Bubblewrap:  $(bwrap --version)"
echo "AppArmor:    restricts user namespaces: ${restricted}"
echo "Landlock:    $(cat /sys/kernel/security/lsm 2>/dev/null | grep -q landlock && echo on || echo "off or unknown")"

echo "Without the profile:"
without=0
"${prefix}/check" "${launcher}" "${here}/probe.py" || without=$?
with=skipped
if [[ "${restricted}" == 1 && -e /etc/apparmor.d/abi/4.0 ]]; then
    echo "With the profile (asks for sudo):"
    sed -e "s|@MPVX_PLUGIN_LAUNCH_PATH@|${launcher}|" -e "s|@CMAKE_INSTALL_PREFIX@|/usr|" \
        -e "s|profile mpvx-plugin-launch|profile mpvx-sandbox-check|" \
        "${root}/packaging/apparmor/mpvx-plugin-launch.in" | sudo tee "${profile}" >/dev/null
    sudo apparmor_parser -r "${profile}"
    loaded=1
    with=0
    "${prefix}/check" "${launcher}" "${here}/probe.py" || with=$?
fi
echo "Result:      failed without the profile: ${without}, with it: ${with}"
[[ "${without}" == 0 || "${with}" == 0 ]]
