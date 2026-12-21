#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Test that systemd-oomd can act in the user session and honors
# ManagedOOMPreference= there. atropos-performance 0.4.0-26 turns memory
# accounting and user@ delegation back on (openSUSE's
# systemd-default-settings turns both off), watches memory pressure on
# user@.service, and gives KWin, ksmserver and the session bus
# ManagedOOMPreference=avoid.
#
#   sudo scripts/test-oomd-preference.sh install
#       Copy those drop-ins from this checkout to /etc, to try them
#       before the package is installed. Reboot afterwards: the
#       accounting default and the delegation apply from boot and login.
#   scripts/test-oomd-preference.sh
#       As the desktop user, after the reboot. Checks the setup, then
#       runs four rounds in a throwaway oomtest.slice with MemoryHigh at
#       200M: two memory hogs (220 MiB and 120 MiB) thrash until
#       systemd-oomd kills one. The last round runs them in user
#       namespaces, as Flatpak runs applications. Nothing outside that
#       slice is touched.
#   sudo scripts/test-oomd-preference.sh remove
#       Remove the /etc copies, once the package is installed, or to go
#       back. Reboot afterwards.

set -u
root=$(cd "$(dirname "$0")/.." && pwd)
perf=$root/performance
session_units=(plasma-kwin_wayland plasma-ksmserver dbus-broker)

copies() {
    printf '%s %s\n' \
        "$perf/80-atropos-accounting.conf" /etc/systemd/system.conf.d/80-atropos-accounting.conf \
        "$perf/80-atropos-user-service.conf" /etc/systemd/system/user@.service.d/80-atropos.conf \
        "$perf/00-atropos-user-oom.conf" /etc/systemd/system/user.slice.d/00-atropos.conf
    local u
    for u in "${session_units[@]}"; do
        printf '%s %s\n' "$perf/80-atropos-session-oom.conf" "/etc/systemd/user/$u.service.d/80-atropos-oomd.conf"
    done
}

case "${1:-run}" in
install)
    [[ $EUID -eq 0 ]] || { echo "install needs root" >&2; exit 1; }
    while read -r src dst; do
        install -D -m 0644 "$src" "$dst" && echo "installed $dst"
    done < <(copies)
    restorecon -R /etc/systemd 2>/dev/null || :
    echo "Reboot, log in, and run this script again as your user."
    exit 0
    ;;
remove)
    [[ $EUID -eq 0 ]] || { echo "remove needs root" >&2; exit 1; }
    while read -r _ dst; do
        rm -f "$dst" && echo "removed $dst"
        rmdir --ignore-fail-on-non-empty "$(dirname "$dst")" 2>/dev/null || :
    done < <(copies)
    echo "Reboot to go back to the packaged settings."
    exit 0
    ;;
run) ;;
*) echo "usage: $0 [install|remove]" >&2; exit 2 ;;
esac

[[ $EUID -ne 0 ]] || { echo "run this as the desktop user, not root" >&2; exit 1; }
uid=$(id -u)
cg=/sys/fs/cgroup/user.slice/user-$uid.slice/user@$uid.service
units=$XDG_RUNTIME_DIR/systemd/user
work=$(mktemp -d "$XDG_RUNTIME_DIR/oomtest.XXXXXX")
fails=0
pass() { echo "  PASS  $*"; }
fail() { echo "  FAIL  $*"; fails=$((fails + 1)); }
xattr() {
    python3 -I -c 'import os, sys
try: print(os.getxattr(sys.argv[1], sys.argv[2]).decode())
except OSError: print("-")' "$1" "$2"
}

echo "== setup"
[[ $(systemctl show -P DefaultMemoryAccounting) == yes ]] \
    && pass "system DefaultMemoryAccounting=yes" || fail "system DefaultMemoryAccounting is not yes"
sub=$(cat "$cg/cgroup.subtree_control")
[[ " $sub " == *" memory "* && " $sub " == *" cpu "* ]] \
    && pass "user@$uid.service passes on: $sub" || fail "user@$uid.service passes on only: $sub"
[[ -e $cg/session.slice/plasma-plasmashell.service/memory.current ]] \
    && pass "session units have memory.current" || fail "session units have no memory.current"
oom=$(oomctl 2>/dev/null)
mem=$(printf '%s\n' "$oom" | sed -n '/^Memory Pressure Monitored CGroups:/,$p')
swap=$(printf '%s\n' "$oom" | sed -n '/^Swap Monitored CGroups:/,/^Memory Pressure Monitored CGroups:/p')
printf '%s\n' "$mem" | grep -q "Path: /user.slice/user-$uid.slice/user@$uid.service" \
    && pass "oomd watches memory pressure on user@$uid.service" || fail "oomd does not watch user@$uid.service"
printf '%s\n' "$mem" | grep -qx $'\tPath: /user.slice' \
    && fail "oomd still watches memory pressure on /user.slice" || pass "/user.slice has no memory-pressure rule"
printf '%s\n' "$swap" | grep -qx $'\tPath: /user.slice' \
    && pass "/user.slice keeps the swap rule" || fail "/user.slice lost the swap rule"
for u in "${session_units[@]}"; do
    path=/sys/fs/cgroup$(systemctl --user show -P ControlGroup "$u.service")
    [[ $(xattr "$path" user.oomd_avoid) == 1 ]] \
        && pass "$u.service has user.oomd_avoid=1" || fail "$u.service has no user.oomd_avoid"
done

if [[ " $sub " != *" memory "* ]]; then
    echo
    echo "Rounds skipped: without the memory controller MemoryHigh does nothing and"
    echo "oomd has no memory data for the hogs. Run 'sudo $0 install' and reboot."
    rm -rf "$work"
    exit 1
fi

cat > "$work/hog.py" <<'EOF'
import sys
n = int(sys.argv[1]) * 1024 * 1024
b = bytearray(n)
while True:
    for i in range(0, n, 4096):
        b[i] = (b[i] + 1) & 255
EOF
mkdir -p "$units"
w() { printf '%s\n' "$2" > "$units/$1"; }
cleanup() {
    systemctl --user stop oomtest-big.service oomtest-small.service oomtest-session.slice oomtest.slice 2>/dev/null
    systemctl --user reset-failed 'oomtest*' 2>/dev/null
    rm -f "$units"/oomtest*
    systemctl --user daemon-reload
    rm -rf "$work"
}
trap cleanup EXIT
w oomtest.slice '[Slice]
MemoryHigh=200M
ManagedOOMMemoryPressure=kill
ManagedOOMMemoryPressureLimit=10%
ManagedOOMMemoryPressureDurationSec=2s'
wrap=
hog() { # name MiB slice preference
    w "oomtest-$1.service" "[Service]
Slice=$3
ExecStart=${wrap}/usr/bin/python3 -I $work/hog.py $2
RuntimeMaxSec=120
ManagedOOMPreference=$4"
}
killed=
round() { # big-slice big-preference parent-slice-preference
    w oomtest-session.slice "[Slice]
ManagedOOMPreference=$3"
    hog big 220 "$1" "$2"
    hog small 120 oomtest.slice none
    systemctl --user daemon-reload
    systemctl --user start oomtest-big.service oomtest-small.service
    local t=0 big small
    killed=
    while ((t < 60)); do
        sleep 1
        t=$((t + 1))
        big=$(systemctl --user is-active oomtest-big.service)
        small=$(systemctl --user is-active oomtest-small.service)
        if [[ $big != active && $small == active ]]; then killed=big; break; fi
        if [[ $small != active && $big == active ]]; then killed=small; break; fi
        if [[ $small != active && $big != active ]]; then killed=both; break; fi
    done
    # systemd-oomd compares the "full" line with the limit
    echo "  after ${t}s: killed=${killed:-none}  pressure: $(grep '^full' "$cg/oomtest.slice/memory.pressure" 2>/dev/null)"
    systemctl --user stop oomtest-big.service oomtest-small.service 2>/dev/null
    systemctl --user reset-failed 'oomtest*' 2>/dev/null
    # systemd-oomd waits after a kill before it acts again
    sleep 20
}

echo "== round 1: no preference (the big hog should be the natural pick)"
round oomtest.slice none none
baseline=$killed
[[ $baseline == big ]] && pass "oomd killed the big hog" \
    || fail "oomd killed ${baseline:-nothing}; rounds 2 and 3 cannot tell preferences apart"
echo "== round 2: ManagedOOMPreference=avoid on the big hog itself"
round oomtest.slice avoid none
[[ $killed == small ]] && pass "avoid protected the big hog; the small one was killed" \
    || fail "with avoid on the big hog, oomd killed ${killed:-nothing}"
echo "== round 3: ManagedOOMPreference=omit on a parent slice, as CachyOS does for session.slice"
round oomtest-session.slice none omit
[[ $killed == big ]] && pass "a parent slice's omit did not protect the hog below it, as expected" \
    || fail "with omit on the parent slice, oomd killed ${killed:-nothing}"
echo "== round 4: both hogs in their own user namespace, as Flatpak applications are"
wrap="/usr/bin/unshare --user --map-current-user "
round oomtest.slice none none
wrap=
[[ $killed == big ]] && pass "oomd killed the big hog inside a user namespace" \
    || fail "inside user namespaces oomd killed ${killed:-nothing} (SELinux cap_userns kill for systemd_oomd_t?)"

echo
((fails == 0)) && echo "all checks passed" || echo "$fails check(s) failed"
exit $((fails > 0))
