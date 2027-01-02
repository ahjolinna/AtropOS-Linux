#!/bin/bash
# Check the AtropOS source tree before those files go into a snapshot.
# Run it from anywhere. It does not install or change the system.
#
# The installed-system check is /usr/sbin/atropos-check. The personal
# checklist remains scripts/check-kde-linux.sh. This one looks at the
# files in the git tree: the Agama product, systemd units, KDE and
# systemd drop-ins, and the PackageKit parser test.

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
pass=0
miss=0
skip=0

section() { printf '\n%s\n' "$1"; }
ok() { printf '  ok    %s\n' "$1"; pass=$((pass + 1)); }
bad() { printf '  miss  %s\n' "$1"; miss=$((miss + 1)); }
skipped() { printf '  skip  %s\n' "$1"; skip=$((skip + 1)); }

# The checks themselves need these. Optional tools (ruby, appstreamcli,
# udevadm, the PackageKit headers) are skipped one by one instead.
for tool in awk grep sed tar xz python3; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "validate-configs: $tool is required" >&2
        exit 2
    fi
done

# Sources that ship as tarballs, unpacked once for the content checks.
src=$(mktemp -d)
trap 'rm -rf "$src"' EXIT
for tarball in "$root"/aether/plasma6-theme-aether-dark-*.tar.xz \
               "$root"/wallpapers/atropos-wallpapers-*.tar.xz \
               "$root"/splash/plasma6-lookandfeel-atropos-*.tar.xz \
               "$root"/atychia/atychia-*.tar.xz \
               "$root"/plymouth/plymouth-theme-atropos-*.tar.xz \
               "$root"/vole/atropos-vole-*.tar.xz \
               "$root"/otium/otium-*.tar.xz; do
    [[ -f $tarball ]] || continue
    pkg=$(basename "$(dirname "$tarball")")
    mkdir -p "$src/$pkg"
    tar -xJf "$tarball" -C "$src/$pkg"
done

section "Agama product"
if ! command -v ruby >/dev/null 2>&1; then
    skipped "atropos.yaml product check (ruby is not installed)"
elif ruby -ryaml -e '
  data = YAML.load_file(ARGV[0])
  template = data.dig("storage", "volume_templates", 0)
  abort "no volume template" if template.nil?
  options = template["mount_options"]
  abort "mount_options is #{options.inspect}" unless options == ["compress=zstd:-4", "lazytime"]
  btrfs = template["btrfs"] || {}
  abort "read_only is not true" unless btrfs["read_only"] == true
  abort "default subvolume is #{btrfs["default_subvolume"].inspect}" unless btrfs["default_subvolume"] == "@"
  patterns = data.dig("software", "user_patterns") || []
  debug = patterns.find { |item| item.is_a?(Hash) && item["name"] == "atropos_debug" }
  abort "atropos_debug is not an unchecked user pattern" unless debug && debug["selected"] == false
  nvidia = patterns.find { |item| item.is_a?(Hash) && item["name"] == "atropos_nvidia" }
  abort "atropos_nvidia is not an unchecked user pattern" unless nvidia && nvidia["selected"] == false
  repos = data.dig("software", "installation_repositories") || []
  nvidia_repo = repos.find { |item| item["url"] == "https://download.nvidia.com/opensuse/tumbleweed" }
  abort "NVIDIA Tumbleweed repository is an installation repository" if nvidia_repo
' "$root/products/atropos.yaml"
then
    ok "atropos.yaml parses, and compress=zstd:-4 plus lazytime are the only fstab options"
    ok "atropos_debug is an unchecked installer pattern"
    ok "atropos_nvidia is unchecked and the NVIDIA repository is not an installation repository"
else
    bad "atropos.yaml failed the product check"
fi
meta=$root/release/com.github.atropos.metainfo.xml
if [[ -f $meta ]] && grep -q '<id>com.github.atropos</id>' "$meta" && grep -q 'version="20261020"' "$meta"; then
    ok "operating-system metainfo id is com.github.atropos"
else
    bad "operating-system metainfo id is not com.github.atropos at version 20261020"
fi
if command -v appstreamcli >/dev/null; then
    if appstreamcli validate --no-net "$meta" > "$src/metainfo.txt" 2>&1; then
        ok "com.github.atropos.metainfo.xml validates"
    else
        bad "com.github.atropos.metainfo.xml failed appstreamcli validate"
    fi
else
    skipped "appstreamcli is not installed"
fi

section "JSON"
json_ok=0
while IFS= read -r json; do
    if python3 -c 'import json,sys; json.load(open(sys.argv[1]))' "$json"; then
        ok "${json#"$root"/}"
    else
        bad "${json#"$root"/} is not valid JSON"
    fi
    json_ok=1
done < <(find "$root" -name '*.json' -not -path '*/previews/*')
if ((json_ok == 0)); then
    skipped "no JSON files"
fi

section "systemd units"
if ! command -v systemd-analyze >/dev/null; then
    skipped "systemd-analyze is not installed"
else
    while IFS= read -r unit; do
        base=$(basename "$unit")
        # D-Bus activation files share the suffix but are not systemd units.
        if grep -q '^\[D-BUS Service\]' "$unit"; then
            continue
        fi
        report=$(systemd-analyze verify "$unit" 2>&1 || true)
        ours=$(printf '%s\n' "$report" | grep -F "$base:" || true)
        syntax=$(printf '%s\n' "$ours" | grep -E 'Failed to parse|Assignment outside|Unknown section|Invalid |Bad ' || true)
        if [[ -n "$syntax" ]]; then
            bad "$base $(printf '%s' "$syntax" | tr '\n' ' ')"
        else
            ok "$base parses"
        fi
        if printf '%s\n' "$ours" | grep -q 'not executable'; then
            skipped "$base commands are not installed on this machine"
        fi
    done < <(find "$root" -type f \( -name '*.service' -o -name '*.path' -o -name '*.timer' \))
fi

section "udev rules"
if ! command -v udevadm >/dev/null || ! udevadm verify --help >/dev/null 2>&1; then
    skipped "udevadm verify is not available"
else
    # polkit rules share the .rules suffix but are JavaScript; they start
    # with a // comment, which udev does not use.
    mapfile -t rules < <(find "$root" -type f -name '*.rules' ! -path '*/.git/*' \
        -exec sh -c 'head -n 1 "$1" | grep -q "^//" || echo "$1"' _ {} \;)
    if ((${#rules[@]} == 0)); then
        skipped "no udev rules"
    elif udevadm verify "${rules[@]}" >"$src/udev-verify.txt" 2>&1; then
        ok "${#rules[@]} udev rules"
    else
        bad "udev rules failed: $(tr '\n' ' ' < "$src/udev-verify.txt")"
    fi
fi

section "desktop files"
if ! command -v desktop-file-validate >/dev/null; then
    skipped "desktop-file-validate is not installed"
else
    while IFS= read -r desktop; do
        if desktop-file-validate "$desktop"; then
            ok "${desktop#"$root"/}"
        else
            bad "${desktop#"$root"/} failed desktop-file-validate"
        fi
    done < <(find "$root" -type f -name '*.desktop')
fi

# Key files. Comments and blank lines are allowed. A key line needs '='.
check_ini() {
    local file=$1 line no=0
    local rel=${file#"$root"/}
    if [[ ! -f "$file" ]]; then
        bad "$rel is missing"
        return
    fi
    while IFS= read -r line || [[ -n "$line" ]]; do
        no=$((no + 1))
        case "$line" in
            ''|'#'*|';'*|'['*']') continue ;;
            *=*) continue ;;
            *)
                bad "$rel:$no is not a section or a key"
                return
                ;;
        esac
    done < "$file"
    ok "$rel"
}

section "KDE and systemd drop-ins"
while IFS= read -r ini; do
    check_ini "$ini"
done <<EOF
$root/performance/baloofilerc
$root/performance/kdeglobals
$root/performance/plasmarc
$root/performance/kwinrc
$root/performance/kcminputrc
$root/performance/ksplashrc
$root/performance/gtk-3.0-settings.ini
$root/performance/gtk-4.0-settings.ini
$root/performance/qtlogging.ini
$root/performance/00-atropos-geoclue.conf
$root/performance/00-atropos-journald.conf
$root/performance/00-atropos-oomd.conf
$root/performance/00-atropos-system.conf
$root/performance/00-atropos-user.conf
$root/performance/00-atropos-system-oom.conf
$root/performance/00-atropos-user-oom.conf
$root/performance/00-atropos-zram.conf
$root/performance/00-atropos-killuserprocesses.conf
$root/performance/00-atropos-nowall.conf
$root/packagekit/discoverrc
$root/packagekit/atropos-packagekit.conf
$root/packagekit/atropos-offline-update.conf
$root/packagekit/atropos-mimeapps.list
$root/plymouth/plymouthd.conf
EOF

if grep -q '^LookAndFeelPackage=org.atropos.desktop$' "$root/performance/kdeglobals" \
    && grep -q '^DefaultDarkLookAndFeel=org.atropos.desktop$' "$root/performance/kdeglobals" \
    && grep -q '^DefaultLightLookAndFeel=org.kde.breeze.desktop$' "$root/performance/kdeglobals" \
    && grep -q '^ColorScheme=AetherDark$' "$root/performance/kdeglobals" \
    && grep -q '^Theme=kora$' "$root/performance/kdeglobals" \
    && grep -q '^font=Source Sans 3,' "$root/performance/kdeglobals" \
    && grep -q '^fixed=Source Code Pro,' "$root/performance/kdeglobals"; then
    ok "skel kdeglobals selects AtropOS as the dark theme, Kora, and Source fonts"
else
    bad "skel kdeglobals is missing the AtropOS dark theme, Kora, or Source fonts"
fi
if grep -q '^Theme=kora$' "$src/aether/plasma6-theme-aether-dark-0.0.3a/look-and-feel/org.atropos.aether.desktop/contents/defaults"; then
    ok "global theme defaults select Kora"
else
    bad "global theme defaults do not select Kora"
fi
splash=$src/splash/plasma6-lookandfeel-atropos-0.5
if grep -q '^Theme=org.atropos.desktop$' "$root/performance/ksplashrc" \
    && grep -q '^Theme=org.atropos.desktop$' "$src/aether/plasma6-theme-aether-dark-0.0.3a/look-and-feel/org.atropos.aether.desktop/contents/defaults" \
    && grep -q '^LayoutName=coverswitch$' "$root/performance/kwinrc" \
    && grep -q '^LayoutName=coverswitch$' "$src/aether/plasma6-theme-aether-dark-0.0.3a/look-and-feel/org.atropos.aether.desktop/contents/defaults" \
    && grep -q '^Requires:[[:space:]]*plasma6-lookandfeel-atropos$' "$root/patterns/patterns-atropos.spec" \
    && grep -q '^Requires:[[:space:]]*plasma6-lookandfeel-atropos$' "$root/aether/plasma6-theme-aether-dark.spec" \
    && grep -q '^Requires:[[:space:]]*kdeplasma6-addons$' "$root/patterns/patterns-atropos.spec" \
    && python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); assert d["KPlugin"]["Id"]=="org.atropos.desktop"; assert d["KPlugin"]["Name"]=="AtropOS"; assert d["KPlugin"]["Version"]=="0.5"' \
        "$splash/metadata.json" \
    && [[ -s $splash/contents/splash/images/background.png ]] \
    && grep -q '^Image=atropos-02$' "$splash/contents/defaults" \
    && grep -q '^ColorScheme=AetherDark$' "$splash/contents/defaults" \
    && [[ -s $splash/contents/previews/preview.png ]] \
    && grep -q 'file:///usr/share/wallpapers/atropos-02/contents/images/1376x768.jpg' \
        "$splash/contents/splash/Splash.qml" \
    && grep -q '^Requires:[[:space:]]*atropos-wallpapers$' \
        "$root/splash/plasma6-lookandfeel-atropos.spec"; then
    ok "splash is AtropOS and the task switcher is Cover Switch"
else
    bad "splash theme, splash background, Cover Switch, or AtropOS package metadata is missing"
fi
lnf_defaults=$src/aether/plasma6-theme-aether-dark-0.0.3a/look-and-feel/org.atropos.aether.desktop/contents/defaults
wp=$src/wallpapers/atropos-wallpapers-0.1.0
if grep -q '^Image=atropos-02$' "$lnf_defaults" \
    && [[ -f $wp/atropos-02/contents/images/1376x768.jpg ]] \
    && [[ -f $wp/wallpaper-animated.webm ]] \
    && grep -q 'file:///usr/share/atropos/wallpaper-animated.webm' "$wp/org.atropos.video/contents/ui/main.qml" \
    && grep -q '^Requires:[[:space:]]*atropos-wallpapers$' "$root/patterns/patterns-atropos.spec" \
    && grep -q '^Requires:[[:space:]]*atropos-wallpapers$' "$root/aether/plasma6-theme-aether-dark.spec" \
    && grep -q '^Requires:[[:space:]]*qt6-multimedia$' "$root/wallpapers/atropos-wallpapers.spec" \
    && grep -q '^Requires:[[:space:]]*qt6-multimedia-imports$' "$root/wallpapers/atropos-wallpapers.spec"; then
    ok "global theme wallpaper is atropos-02 and the video plugin is packaged"
else
    bad "global theme wallpaper, video plugin, or wallpaper dependency is missing"
fi
if python3 -c '
import json, sys
root = sys.argv[1]
for n in range(1, 8):
    pkg = f"atropos-{n:02d}"
    data = json.load(open(f"{root}/{pkg}/metadata.json"))
    assert data["KPlugin"]["Id"] == pkg, pkg
plugin = json.load(open(f"{root}/org.atropos.video/metadata.json"))
assert plugin["KPackageStructure"] == "Plasma/Wallpaper"
assert plugin["KPlugin"]["Id"] == "org.atropos.video"
' "$wp"; then
    ok "wallpaper package ids are atropos-01 through atropos-07 and org.atropos.video"
else
    bad "wallpaper package metadata ids do not match"
fi
aether_tar=$root/aether/plasma6-theme-aether-dark-0.0.3a.tar.xz
wp_tar=$root/wallpapers/atropos-wallpapers-0.1.0.tar.xz
splash_tar=$root/splash/plasma6-lookandfeel-atropos-0.5.tar.xz
aether_defaults_in_tar=
if [[ -f $aether_tar ]]; then
    aether_defaults_in_tar=$(tar -xJOf "$aether_tar" \
        plasma6-theme-aether-dark-0.0.3a/look-and-feel/org.atropos.aether.desktop/contents/defaults)
fi
if printf '%s\n' "$aether_defaults_in_tar" | grep -q '^Image=atropos-02$' \
    && printf '%s\n' "$aether_defaults_in_tar" | grep -q '^Theme=org.atropos.desktop$' \
    && printf '%s\n' "$aether_defaults_in_tar" | grep -q '^LayoutName=coverswitch$' \
    && [[ -f $wp_tar ]] && tar -tJf "$wp_tar" | grep -q 'atropos-02/contents/images/1376x768.jpg' \
    && tar -tJf "$wp_tar" | grep -q 'atropos-05/contents/images/1584x672.jpg' \
    && tar -tJf "$wp_tar" | grep -q 'atropos-06/contents/images/1376x768.jpg' \
    && tar -tJf "$wp_tar" | grep -q 'atropos-07/contents/images/1376x768.jpg' \
    && ! tar -tJf "$wp_tar" | grep -q 'atropos-08/' \
    && tar -xJOf "$wp_tar" atropos-wallpapers-0.1.0/org.atropos.video/contents/ui/main.qml \
        | grep -q 'file:///usr/share/atropos/wallpaper-animated.webm' \
    && [[ -f $splash_tar ]] && tar -xJOf "$splash_tar" \
        plasma6-lookandfeel-atropos-0.5/metadata.json \
        | python3 -c 'import json,sys; d=json.load(sys.stdin); assert d["KPlugin"]["Id"]=="org.atropos.desktop"' \
    && tar -tJf "$splash_tar" | grep -q 'plasma6-lookandfeel-atropos-0.5/contents/splash/images/background.png' \
    && tar -xJOf "$splash_tar" \
        plasma6-lookandfeel-atropos-0.5/contents/defaults \
        | grep -q '^Image=atropos-02$' \
    && tar -xJOf "$splash_tar" \
        plasma6-lookandfeel-atropos-0.5/contents/splash/Splash.qml \
        | grep -q 'file:///usr/share/wallpapers/atropos-02/contents/images/1376x768.jpg' \
    && tar -xJOf "$aether_tar" \
        plasma6-theme-aether-dark-0.0.3a/widgets/lineedit.svg \
        | grep -q '#1b1e20' \
    && ! tar -xJOf "$aether_tar" \
        plasma6-theme-aether-dark-0.0.3a/widgets/lineedit.svg \
        | grep -q '#f5f4f4' \
    && tar -xJOf "$aether_tar" \
        plasma6-theme-aether-dark-0.0.3a/widgets/tasks.svg \
        | grep -q 'atropos-task-hints'; then
    ok "aether, wallpaper, and splash tarballs carry the AtropOS defaults"
else
    bad "aether, wallpaper, or splash tarball is missing or lacks the AtropOS defaults"
fi
if grep -q '^name=aetherdark$' "$root/performance/plasmarc"; then
    ok "skel plasmarc selects aetherdark"
else
    bad "skel plasmarc does not select aetherdark"
fi
if python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); assert d["KPlugin"]["Id"]=="aetherdark"' \
    "$src/aether/plasma6-theme-aether-dark-0.0.3a/metadata.json"; then
    ok "aether metadata.json id is aetherdark"
else
    bad "aether metadata.json is missing or has the wrong id"
fi
if grep -q '^Name=AetherDark$' "$src/aether/plasma6-theme-aether-dark-0.0.3a/colors" \
    && grep -q '^Requires:[[:space:]]*plasma6-theme-aether-dark$' "$root/patterns/patterns-atropos.spec" \
    && grep -q '^Requires:[[:space:]]*kora-icon-theme$' "$root/patterns/patterns-atropos.spec" \
    && grep -q '^Requires:[[:space:]]*papirus-icon-theme$' "$root/patterns/patterns-atropos.spec"; then
    ok "pattern requires Aether Dark, Kora, and Papirus"
else
    bad "pattern does not require Aether Dark, Kora, and Papirus, or the color scheme id changed"
fi
apps='krfb krdc khelpcenter distrobox podman ark otium lsb-release heimdall'
missing=
for name in $apps; do
    if ! grep -q "^Requires:[[:space:]]*${name}$" "$root/patterns/patterns-atropos.spec"; then
        missing="$missing $name"
    fi
done
flatpak=$root/performance/flatpak-preinstall.txt
for id in org.kde.koko io.github.mpc_qt.mpc-qt org.kde.kcalc org.kde.kolourpaint org.kde.merkuro org.kde.elisa org.kde.skanlite org.kde.kmahjongg; do
    if ! grep -qx "$id" "$flatpak"; then
        missing="$missing $id"
    fi
done
# otium replaces Safe Eyes: not seeded, and removed once where installed.
if grep -qx 'io.github.slgobinath.SafeEyes' "$flatpak" \
    || ! grep -qx 'io.github.slgobinath.SafeEyes' "$root/performance/flatpak-retired.txt"; then
    missing="$missing safeeyes-still-seeded-or-not-retired"
fi
if grep -qx 'org.kde.gwenview' "$flatpak" || grep -qx 'org.kde.haruna' "$flatpak" \
    || grep -qx 'org.kde.ark' "$flatpak"; then
    missing="$missing gwenview-or-haruna-or-ark"
fi
if [[ -z $missing ]]; then
    ok "pattern requires Ark and the desktop tools, and the Flatpak list matches"
else
    bad "desktop packages or Flatpak ids are wrong:${missing}"
fi
if grep -q 'atropos-seed-flatpaks --missing' "$root/performance/atropos-performance.spec" \
    && ! grep -q 'atropos-seed-flatpaks ||' "$root/performance/atropos-performance.spec" \
    && grep -q -- '--missing' "$root/performance/atropos-seed-flatpaks" \
    && bash -n "$root/performance/atropos-seed-flatpaks"; then
    ok "Flatpak seeding waits for first boot, and an upgrade only reports missing apps"
else
    bad "Flatpak seeding still runs during package install"
fi
# From multi-user.target, the skipped service still held boot for
# NetworkManager-wait-online. The timer has the condition instead.
seed=$root/performance/atropos-seed-flatpaks
if grep -q '^ConditionPathExists=!/var/lib/atropos/flatpaks-seeded$' "$seed.timer" \
    && grep -q '^WantedBy=timers.target$' "$seed.timer" \
    && ! grep -q '^\[Install\]' "$seed.service" \
    && grep -q '^enable atropos-seed-flatpaks.timer$' "$root/performance/80-atropos.preset" \
    && ! grep -q '^enable atropos-seed-flatpaks.service$' "$root/performance/80-atropos.preset" \
    && grep -q '%{_unitdir}/atropos-seed-flatpaks.timer$' "$root/performance/atropos-performance.spec" \
    && grep -q 'disable atropos-seed-flatpaks.service' "$root/performance/atropos-performance.spec" \
    && grep -q 'atropos_2dseed_2dflatpaks_2etimer' "$root/performance/01-flatpaks.qml"; then
    ok "a timer starts Flatpak seeding, so a seeded system does not wait for the network at boot"
else
    bad "Flatpak seeding is not started by its timer, or the Welcome page does not read the timer"
fi
# Omarchy 4.6 desktop tuning: shader caches, sysctls, khugepaged.
# Socket-only CUPS is left out: openSUSE's cups %posttrans disables all
# three units on every update once cups.service is disabled.
if grep -q '^MESA_SHADER_CACHE_MAX_SIZE=${MESA_SHADER_CACHE_MAX_SIZE:-4G}$' "$root/performance/60-atropos-shader-cache.conf" \
    && grep -q '^__GL_SHADER_DISK_CACHE_SIZE=${__GL_SHADER_DISK_CACHE_SIZE:-4294967296}$' "$root/performance/60-atropos-shader-cache.conf" \
    && ! grep -q '^disable cups.service$' "$root/performance/80-atropos.preset" \
    && grep -q '^net.ipv4.tcp_notsent_lowat = 131072$' "$root/performance/11-atropos-performance.conf" \
    && grep -q '^net.ipv4.tcp_wmem = 4096 16384 16777216$' "$root/performance/11-atropos-performance.conf" \
    && grep -q 'khugepaged/defrag - - - - 0$' "$root/performance/atropos-thp.conf" \
    && grep -q '%{_prefix}/lib/environment.d/60-atropos-shader-cache.conf$' "$root/performance/atropos-performance.spec" \
    && grep -q '%{_prefix}/lib/tmpfiles.d/atropos-thp.conf$' "$root/performance/atropos-performance.spec"; then
    ok "4 GiB shader caches, the Omarchy sysctls, and khugepaged without defrag are shipped"
else
    bad "shader cache, sysctl, or khugepaged setting is missing"
fi
# Bazzite and CachyOS: btrfs reclaim, THP shrinker, network sysctls,
# writeback caps for slow internal disks, amdgpu for GCN 1 and 2.
perf=$root/performance
if grep -q '^w /sys/fs/btrfs/\*/allocation/data/dynamic_reclaim - - - - 1$' "$perf/atropos-btrfs-reclaim.conf" \
    && grep -q '^w /sys/fs/btrfs/\*/allocation/data/periodic_reclaim - - - - 1$' "$perf/atropos-btrfs-reclaim.conf" \
    && grep -q 'khugepaged/max_ptes_none - - - - 409$' "$perf/atropos-thp.conf" \
    && grep -q '^net.ipv4.tcp_mtu_probing = 1$' "$perf/11-atropos-performance.conf" \
    && grep -q '^net.core.netdev_max_backlog = 4096$' "$perf/11-atropos-performance.conf" \
    && [[ $(grep -c 'ENV{ID_BUS}!="usb"' "$perf/61-atropos-writeback-limits.rules") -eq 3 ]] \
    && [[ $(grep -c 'ATTR{bdi/max_bytes}="268435456"' "$perf/61-atropos-writeback-limits.rules") -eq 3 ]] \
    && grep -q '^options amdgpu si_support=1 cik_support=1$' "$perf/30-atropos-amdgpu.conf" \
    && grep -q '^options radeon si_support=0 cik_support=0$' "$perf/30-atropos-amdgpu.conf" \
    && grep -q 'tmpfiles.d/atropos-btrfs-reclaim.conf$' "$perf/atropos-performance.spec" \
    && grep -q 'rules.d/61-atropos-writeback-limits.rules$' "$perf/atropos-performance.spec" \
    && grep -q 'modprobe.d/30-atropos-amdgpu.conf$' "$perf/atropos-performance.spec"; then
    ok "btrfs reclaim, THP shrinker, MTU probing, slow-disk writeback caps, and amdgpu for GCN 1/2 are shipped"
else
    bad "one of the Bazzite or CachyOS tweaks is missing from its file or the spec"
fi
# openSUSE's systemd-default-settings turns off memory accounting and
# user@ delegation. Without them systemd-oomd cannot kill in the session.
perf=$root/performance
if grep -q '^DefaultMemoryAccounting=yes$' "$perf/80-atropos-accounting.conf" \
    && ! grep -q '^DefaultMemoryAccounting=' "$perf/00-atropos-system.conf" \
    && grep -q '^Delegate=pids memory cpu$' "$perf/80-atropos-user-service.conf" \
    && grep -q '^ManagedOOMMemoryPressure=kill$' "$perf/80-atropos-user-service.conf" \
    && ! grep -q '^ManagedOOMMemoryPressure=' "$perf/00-atropos-user-oom.conf" \
    && grep -q '^ManagedOOMSwap=kill$' "$perf/00-atropos-user-oom.conf" \
    && grep -q '^ManagedOOMPreference=avoid$' "$perf/80-atropos-session-oom.conf" \
    && grep -q 'system.conf.d/80-atropos-accounting.conf$' "$perf/atropos-performance.spec" \
    && grep -q '_unitdir}/user@.service.d/80-atropos.conf$' "$perf/atropos-performance.spec" \
    && grep -q 'for unit in plasma-kwin_wayland plasma-ksmserver dbus-broker; do' "$perf/atropos-performance.spec" \
    && grep -q '_userunitdir}/dbus-broker.service.d/80-atropos-oomd.conf$' "$perf/atropos-performance.spec" \
    && bash -n "$root/scripts/test-oomd-preference.sh" \
    && grep -q '^(allow systemd_oomd_t self (capability (dac_override)))$' "$perf/atropos-oomd.cil" \
    && grep -q '^(allow systemd_oomd_t cgroup_t (file (open write)))$' "$perf/atropos-oomd.cil" \
    && grep -q '^(allow systemd_oomd_t self (cap_userns (kill)))$' "$perf/atropos-oomd.cil" \
    && grep -q 'semodule -n -s targeted -X 200 -i %{_datadir}/selinux/packages/targeted/atropos-oomd.cil' "$perf/atropos-performance.spec" \
    && grep -q 'semodule -n -X 200 -s targeted -r atropos-oomd' "$perf/atropos-performance.spec"; then
    ok "memory accounting and user@ delegation are back, oomd may kill under SELinux, and it avoids KWin, ksmserver and the session bus"
else
    bad "memory accounting, user@ delegation, the oomd SELinux module, or the session OOM preferences are missing"
fi
bootloader=$root/performance/atropos-bootloader
boot_body=$(grep -v '^[[:space:]]*#' "$bootloader" || true)
if [[ -x $bootloader ]] \
    && bash -n "$bootloader" \
    && printf '%s\n' "$boot_body" | grep -q 'set_timeout 7' \
    && printf '%s\n' "$boot_body" | grep -q 'set_timeout 0' \
    && printf '%s\n' "$boot_body" | grep -q '"$bootctl" set-timeout "$1"' \
    && printf '%s\n' "$boot_body" | grep -q 'LoaderConfigTimeout-' \
    && printf '%s\n' "$boot_body" | grep -q 'bootctl' \
    && ! printf '%s\n' "$boot_body" | grep -q 'sdbootutil' \
    && ! printf '%s\n' "$boot_body" | grep -q 'menu-disabled' \
    && grep -q '^ExecStart=/usr/libexec/atropos-bootloader show$' \
        "$root/performance/atropos-bootloader-show.service" \
    && grep -q '^ExecStop=/usr/libexec/atropos-bootloader hide$' \
        "$root/performance/atropos-bootloader-hide.service" \
    && grep -q '^enable atropos-bootloader-show.service$' \
        "$root/performance/80-atropos.preset" \
    && grep -q '^enable atropos-bootloader-hide.service$' \
        "$root/performance/80-atropos.preset" \
    && grep -q '%{_libexecdir}/atropos-bootloader$' \
        "$root/performance/atropos-performance.spec" \
    && grep -q '%{_unitdir}/atropos-bootloader-show.service$' \
        "$root/performance/atropos-performance.spec" \
    && grep -q '%{_unitdir}/atropos-bootloader-hide.service$' \
        "$root/performance/atropos-performance.spec"; then
    ok "systemd-boot menu uses bootctl timeout 7 and 0"
else
    bad "bootloader script, units, or package file list is wrong"
fi
tools='kvantum-qt6 kvantum-qt5 kvantum-manager kvantum-themes sensors libdisplay-info-tools clinfo inxi conky android-udev-rules android-tools ufw hunspell kup-backup unrar lrzip orca htop git gh osc yubikey-manager flatpak-builder mcfly plocate zsh zsh-autosuggestions zsh-syntax-highlighting zsh-history-substring-search zsh-completions'
missing=
for name in $tools; do
    if ! grep -q "^Requires:[[:space:]]*${name}$" "$root/patterns/patterns-atropos.spec"; then
        missing="$missing $name"
    fi
done
if [[ -z $missing ]] && grep -q 'mcfly init bash' "$root/patterns/bash.bashrc.local" \
    && grep -q '^enable plocate-updatedb.timer$' "$root/patterns/82-atropos-tools.preset"; then
    ok "pattern requires Kvantum and the extra tools"
else
    bad "pattern is missing tools:${missing:- none}, or the mcfly hook or plocate timer is absent"
fi
if grep -q '^disable appstream-sync-cache.service$' "$root/patterns/82-atropos-tools.preset" \
    && grep -q 'preset appstream-sync-cache.service' "$root/patterns/patterns-atropos.spec" \
    && grep -q 'swcatalog/xml' "$root/patterns/patterns-atropos.spec" \
    && grep -q '^BINDDIRS\[boot\]="/boot"$' "$root/patterns/20-atropos-boot.conf" \
    && grep -q 'tukit.conf.d/20-atropos-boot.conf' "$root/patterns/patterns-atropos.spec"; then
    ok "Discover search skips distro packages and tukit binds /boot"
else
    bad "AppStream preset or the /boot tukit bind is missing"
fi
hw='fprintd fprintd-pam pam_u2f libfido2-1 libfido2-udev pcsc-ccid pcsc-acsccid'
missing=
for name in $hw; do
    if ! grep -q "^Requires:[[:space:]]*${name}$" "$root/patterns/patterns-atropos.spec"; then
        missing="$missing $name"
    fi
done
if [[ -z $missing ]]; then
    ok "pattern requires fingerprint, FIDO, and smartcard support"
else
    bad "pattern is missing hardware support:${missing}"
fi

section "update policy"
# Without this drop-in, dup stops at a solver question whenever an AtropOS
# package and an openSUSE package replace each other, and Discover and
# transactional-update cancel the update.
if grep -qx 'solver.dupAllowVendorChange = true' "$root/release/atropos-dup.conf" \
    && grep -q '^Source5:[[:space:]]*atropos-dup.conf$' "$root/release/atropos-release.spec" \
    && grep -q '^%{_prefix}%{_sysconfdir}/zypp/zypp.conf.d/atropos-dup.conf$' "$root/release/atropos-release.spec"; then
    ok "AtropOS-release allows vendor changes in dup"
else
    bad "AtropOS-release does not ship the dupAllowVendorChange drop-in"
fi
# Accounts that are not admins type an admin's password to stage a system
# update. Without the AUTH_ADMIN_KEEP branch, polkit-default-privs answers
# YES for any active local account.
pkr=$root/performance/49-atropos-desktop.rules
if grep -q '"org.freedesktop.packagekit.system-update"' "$pkr" \
    && grep -q '"org.freedesktop.packagekit.package-eula-accept"' "$pkr" \
    && grep -q '"org.freedesktop.packagekit.trigger-offline-update"' "$pkr" \
    && grep -q 'return polkit.Result.AUTH_ADMIN_KEEP;' "$pkr"; then
    ok "system updates need an admin password for accounts that are not admins"
else
    bad "performance/49-atropos-desktop.rules lost the system-update rule or its AUTH_ADMIN_KEEP branch"
fi
# Discover's "report this issue" links use BUG_REPORT_URL.
if grep -qx 'BUG_REPORT_URL="https://github.com/ahjolinna/AtropOS-Linux/issues"' "$root/release/atropos-release.spec"; then
    ok "os-release sends bug reports to the issues page"
else
    bad "os-release BUG_REPORT_URL is not the issues page"
fi

section "branding"
# About this System shows distributor-logo, which distribution-logos-openSUSE-icons
# links to the installed distribution-logos flavour: AtropOS's must replace
# the MicroOS one in a non-interactive dup, and draw the crown of
# products/AtropOS.svg.
crown_d() { grep -o ' d="[^"]*"' "$1" | head -1; }
if [[ -n $(crown_d "$root/products/AtropOS.svg") ]] \
    && [[ $(crown_d "$root/release/AtropOS-logo.svg") == "$(crown_d "$root/products/AtropOS.svg")" ]] \
    && [[ $(crown_d "$root/release/AtropOS-logo-symbolic.svg") == "$(crown_d "$root/products/AtropOS.svg")" ]] \
    && [[ $(crown_d "$root/release/AtropOS-logo-touch.svg") == "$(crown_d "$root/products/AtropOS.svg")" ]]; then
    ok "the distribution logos draw the crown of products/AtropOS.svg"
else
    bad "release/AtropOS-logo*.svg no longer match the crown in products/AtropOS.svg"
fi
logos_pkg=$(sed -n '/^%package -n distribution-logos-AtropOS$/,/^%description/p' "$root/release/atropos-release.spec")
if grep -qx 'Provides:       distribution-logos' <<< "$logos_pkg" \
    && grep -qx 'Conflicts:      distribution-logos' <<< "$logos_pkg" \
    && grep -qx 'Obsoletes:      distribution-logos-openSUSE-MicroOS' <<< "$logos_pkg" \
    && grep -qx 'Requires:       distribution-logos-AtropOS' "$root/patterns/patterns-atropos.spec" \
    && ! grep -q '^Requires:.*distribution-logos-openSUSE' "$root/patterns/patterns-atropos.spec"; then
    ok "distribution-logos-AtropOS replaces the MicroOS flavour, and the base pattern requires it"
else
    bad "distribution-logos-AtropOS lost its provides or obsoletes, or the pattern still requires an openSUSE flavour"
fi
# filesystem owns /usr/share/pixmaps as 0555. %defattr's 0755 is a file
# conflict, and transactional-update then discards the snapshot.
if grep -qx '%dir %attr(0555,root,root) %{_datadir}/pixmaps' "$root/release/atropos-release.spec" \
    && grep -qx '%dir %{_datadir}/pixmaps/distribution-logos' "$root/release/atropos-release.spec" \
    && grep -Fqx '%{_datadir}/pixmaps/distribution-logos/*' "$root/release/atropos-release.spec" \
    && ! grep -qx '%dir %{_datadir}/pixmaps' "$root/release/atropos-release.spec"; then
    ok "distribution-logos-AtropOS owns /usr/share/pixmaps as mode 0555"
else
    bad "distribution-logos-AtropOS no longer matches filesystem's mode on /usr/share/pixmaps"
fi
# Every system update is staged for the next boot, so the "Apply system
# updates" choice in Software Update stays locked at the backend's mode.
if grep -qx 'UseOfflineUpdates\[\$i\]=false' "$root/packagekit/discoverrc"; then
    ok "Software Update cannot switch Discover to PackageKit offline updates"
else
    bad "packagekit/discoverrc no longer locks UseOfflineUpdates"
fi

section "boot command line"
cmdline_file=$root/performance/00-atropos-cmdline.conf
cmdline_line=$(grep -E '^[^#]' "$cmdline_file" | tr '\n' ' ')
# The old path is not a substring of the new one, but "." is a regex
# wildcard, so match the RPM lines as fixed text.
if grep -Fq '%{buildroot}%{_prefix}/lib/kernel/cmdline.d/00-atropos-silent.conf' "$root/performance/atropos-performance.spec" \
    && grep -Fqx '%{_prefix}/lib/kernel/cmdline.d/00-atropos-silent.conf' "$root/performance/atropos-performance.spec" \
    && ! grep -Fqx '%{_prefix}/kernel/cmdline.d/00-atropos-silent.conf' "$root/performance/atropos-performance.spec"; then
    ok "silent boot options are in /usr/lib/kernel/cmdline.d, which sdbootutil reads"
else
    bad "silent boot options are not where sdbootutil reads them"
fi
for token in quiet splash=silent plymouth.ignore-serial-consoles loglevel=3 vt.global_cursor_default=0 nowatchdog systemd.show_status=auto rd.udev.log_level=1 psi=1 security=selinux selinux=1 iommu.passthrough=0 kexec_load_disabled=1; do
    case " $cmdline_line " in
        *" $token "*) ok "cmdline has $token" ;;
        *) bad "cmdline is missing $token" ;;
    esac
done
for token in nohz_full= rcu_nocbs= zswap.enabled=0 systemd.hostname= amdgpu.dcdebugmask= lsm= selinux=0 enforcing=0; do
    case " $cmdline_line " in
        *" $token"*) bad "cmdline contains rejected $token" ;;
        *) ok "cmdline does not set $token" ;;
    esac
done
if grep -q '^Requires:[[:space:]]*selinux-autorelabel$' "$root/patterns/patterns-atropos.spec"; then
    ok "pattern requires selinux-autorelabel"
else
    bad "pattern does not require selinux-autorelabel"
fi
if grep -q '^Requires:[[:space:]]*selinux-policy-targeted-gaming$' "$root/patterns/patterns-atropos.spec"; then
    ok "pattern requires selinux-policy-targeted-gaming"
else
    bad "pattern does not require selinux-policy-targeted-gaming"
fi

section "presets"
while IFS= read -r preset; do
    rel=${preset#"$root"/}
    bad_line=0
    while IFS= read -r line || [[ -n "$line" ]]; do
        case "$line" in
            ''|'#'*) continue ;;
            enable\ *|disable\ *) continue ;;
            *)
                bad "$rel has '$line'"
                bad_line=1
                break
                ;;
        esac
    done < "$preset"
    if ((bad_line == 0)); then
        ok "$rel"
    fi
done < <(find "$root" -type f -name '*.preset')

section "shell scripts"
while IFS= read -r script; do
    if bash -n "$script"; then
        ok "${script#"$root"/}"
    else
        bad "${script#"$root"/} failed bash -n"
    fi
done < <(find "$root" -type f -name '*.sh')
if [[ -f "$root/check/atropos-check" ]]; then
    if bash -n "$root/check/atropos-check"; then
        ok "check/atropos-check"
    else
        bad "check/atropos-check failed bash -n"
    fi
fi
if [[ -f "$root/check/atropos-check-eac" ]]; then
    if bash -n "$root/check/atropos-check-eac"; then
        ok "check/atropos-check-eac"
    else
        bad "check/atropos-check-eac failed bash -n"
    fi
fi

section "open issues"
if grep -q 'default.target.wants/atychiad.service' "$root/atychia/atychia.spec" \
    && grep -q 'ln -s ../atychiad.service' "$root/atychia/atychia.spec" \
    && grep -q '^Requires:[[:space:]]*kf6-kirigami$' "$root/atychia/atychia.spec" \
    && grep -q '^Requires:[[:space:]]*kf6-kirigami-imports$' "$root/atychia/atychia.spec" \
    && grep -q '^Requires:[[:space:]]*kirigami-addons6$' "$root/atychia/atychia.spec" \
    && ! grep -q 'qt6qml(org.kde.kirigami)' "$root/atychia/atychia.spec"; then
    ok "atychiad.service is enabled by unit name"
else
    bad "atychia spec does not enable atychiad.service by unit name"
fi
# git has the theme as its tarball. plymouth/theme, COPYING and README.md
# are where it is edited, and only on the computer that edits it.
plyver=$(sed -n 's/^Version:[[:space:]]*//p' "$root/plymouth/plymouth-theme-atropos.spec")
ply=$src/plymouth/plymouth-theme-atropos-$plyver
if grep -q 'Disk passphrase' "$ply/atropos.script" \
    && grep -q 'line = "_"' "$ply/atropos.script"; then
    ok "plymouth draws a passphrase when the prompt is empty"
else
    bad "plymouth script hides an empty passphrase"
fi
if grep -q 'gear_key = -1;' "$ply/atropos.script" \
    && grep -q 'text_key = -1;' "$ply/atropos.script" \
    && grep -q 'show_gear(gear_frames - 1);' "$ply/atropos.script" \
    && grep -q '%regenerate_initrd_post' "$root/plymouth/plymouth-theme-atropos.spec"; then
    ok "plymouth keeps painting the finished gear and slogan, and the initrd is rebuilt"
else
    bad "the finished Plymouth frame is not painted again"
fi
if [[ ! -d $root/plymouth/theme ]]; then
    skipped "plymouth/theme is not here, so the tarball cannot be compared with it"
elif diff -rq -x COPYING -x README.md "$ply" "$root/plymouth/theme" >"$src/plymouth-diff.txt" 2>&1 \
    && cmp -s "$ply/COPYING" "$root/plymouth/COPYING" \
    && cmp -s "$ply/README.md" "$root/plymouth/README.md"; then
    ok "the plymouth-theme-atropos tarball is plymouth/theme as it stands"
else
    bad "the plymouth-theme-atropos tarball is stale: $(head -n 3 "$src/plymouth-diff.txt" | tr '\n' ' ')"
fi
if grep -q 'Image=file:///usr/share/wallpapers/atropos-02' "$root/performance/plasmalogin.conf" \
    && grep -q '<bootloader-theme>atropos</bootloader-theme>' "$root/installer/agama-installer-atropos.kiwi" \
    && grep -q 'file = "logo.png"' "$root/grub/theme.txt" \
    && [[ -s $root/grub/logo.png ]] \
    && ! grep -q 'text = "AtropOS"' "$root/grub/theme.txt" \
    && grep -q 'desktop-color: "#0D202F"' "$root/grub/theme.txt" \
    && ! grep -q 'desktop-image:' "$root/grub/theme.txt" \
    && ! grep -q 'background.png' "$root/grub/grub2-branding-atropos.spec" \
    && grep -q '<package name="grub2-branding-atropos"' "$root/installer/agama-installer-atropos.kiwi" \
    && ! grep -q '<package name="grub2-branding-openSUSE"' "$root/installer/agama-installer-atropos.kiwi"; then
    ok "plasmalogin and the ISO grub theme use AtropOS"
else
    bad "plasmalogin wallpaper or the ISO grub theme is not AtropOS"
fi
cdroot=$root/installer/config-cdroot.tar.xz
if tar -xOJf "$cdroot" ./fix_bootconfig.x86_64 | grep -q 'boot/grub2/themes/atropos' \
    && tar -xOJf "$cdroot" ./fix_bootconfig.aarch64 | grep -q 'boot/grub2/themes/atropos' \
    && tar -xOJf "$cdroot" ./fix_bootconfig.x86_64 | grep -q 'live.net_config_tui=1' \
    && tar -xOJf "$cdroot" ./fix_bootconfig.aarch64 | grep -q 'live.net_config_tui=1'; then
    ok "ISO boot script selects the atropos theme and asks Online for a network"
else
    bad "ISO boot script still forces the openSUSE theme or skips the Online network dialog"
fi
if grep -q 'onlyRequired' "$root/installer/config.sh" \
    && grep -q 'download.nvidia.com/opensuse/tumbleweed' "$root/installer/config.sh" \
    && ! grep -q -- '--download-only' "$root/installer/config.sh" \
    && grep -q 'repodata/repomd.xml' "$root/installer/config.sh" \
    && grep -q 'agama-offline-nvidia.json' "$root/installer/config.sh" \
    && grep -q '^ExecStart=/usr/libexec/atropos-agama-config$' "$root/installer/config.sh" \
    && grep -q '<package name="curl"/>' "$root/installer/agama-installer-atropos.kiwi" \
    && grep -q 'mv packages "\$dst/install"' "$root/installer/fix_bootconfig" \
    && grep -q 'gpg-pubkey-nvidia-tumbleweed.asc' "$root/installer/agama-installer-atropos.kiwi" \
    && grep -q 'BEGIN PGP PUBLIC KEY BLOCK' "$root/installer/gpg-pubkey-nvidia-tumbleweed.asc" \
    && grep -q 'nvidia-open-driver-G07-signed-kmp-longterm' "$root/patterns/patterns-atropos.spec" \
    && grep -q 'nvidia-userspace-meta-G07' "$root/patterns/patterns-atropos.spec" \
    && grep -q 'nvidia-video-G07' "$root/patterns/patterns-atropos.spec" \
    && grep -q 'nvidia-compute-utils-G07' "$root/patterns/patterns-atropos.spec" \
    && ! grep -q 'download.nvidia.com/opensuse/tumbleweed' "$root/products/atropos.yaml" \
    && grep -q '^Requires:[[:space:]]*nvidia-open-driver-G07-signed-kmp-meta$' "$root/patterns/patterns-atropos.spec" \
    && grep -q '^Requires:[[:space:]]*nvidia-open-driver-G07-signed-kmp-longterm$' "$root/patterns/patterns-atropos.spec" \
    && grep -q '^Requires:[[:space:]]*nvidia-userspace-meta-G07$' "$root/patterns/patterns-atropos.spec" \
    && grep -q '^Requires:[[:space:]]*nvidia-video-G07$' "$root/patterns/patterns-atropos.spec" \
    && grep -q '^Requires:[[:space:]]*nvidia-compute-utils-G07$' "$root/patterns/patterns-atropos.spec" \
    && grep -q 'extraRepositories' "$root/installer/config.sh" \
    && grep -q '"alias": "agama-nvidia"' "$root/installer/config.sh" \
    && ! grep -q '"alias": "atropos-nvidia"' "$root/installer/config.sh" \
    && grep -q '"priority": 200' "$root/installer/config.sh" \
    && grep -q '2FB03195DECD49492BD1C17AB1D0D788DB27FD5A' "$root/installer/config.sh" \
    && grep -q 'Conflicts:[[:space:]]*openSUSE-repos-Slowroll-NVIDIA' "$root/patterns/patterns-atropos.spec" \
    && grep -q 'priority=200' "$root/nvidia/atropos-nvidia.repo" \
    && grep -q 'gpg-pubkey-nvidia-tumbleweed.asc' "$root/nvidia/atropos-nvidia.spec" \
    && ! grep -q 'Requires:[[:space:]]*openSUSE-repos-Slowroll-NVIDIA' "$root/nvidia/atropos-nvidia.spec" \
    && [ ! -e "$root/nvidia/atropos-nvidia-setup.service" ] \
    && ! grep -q '%{_unitdir}/atropos-nvidia-setup.service' "$root/nvidia/atropos-nvidia.spec" \
    && bash -n "$root/installer/config.sh" \
    && bash -n "$root/installer/fix_bootconfig" \
    && grep -q 'multi-user.target.wants/atropos-nvidia-setup.service' "$root/nvidia/atropos-nvidia.spec"; then
    ok "Agama installs the open G07 driver from a probed repository below Slowroll, and the build downloads nothing"
else
    bad "open G07 install path is incomplete"
fi
if grep -q '^Requires:[[:space:]]*libnvidia-egl-wayland21$' "$root/patterns/patterns-atropos.spec" \
    && grep -q '^Requires:[[:space:]]*libnvidia-egl-wayland1$' "$root/patterns/patterns-atropos.spec"; then
    ok "NVIDIA installs egl-wayland2 beside egl-wayland1, so plasmashell does not leak sync_file descriptors"
else
    bad "patterns-atropos-nvidia does not require both libnvidia-egl-wayland21 and libnvidia-egl-wayland1"
fi
# The login screen must not wait on this. The theme repaints; this only
# asks Plymouth to attach the new NVIDIA display.
if grep -q 'ENV{SYSTEMD_WANTS}="atropos-nvidia-plymouth.service"' "$root/nvidia/99-atropos-nvidia-plymouth.rules" \
    && grep -q 'DRIVERS=="nvidia"' "$root/nvidia/99-atropos-nvidia-plymouth.rules" \
    && grep -qx 'ExecStart=-/usr/bin/plymouth show-splash' "$root/nvidia/atropos-nvidia-plymouth.service" \
    && ! grep -q 'Before=plymouth-quit' "$root/nvidia/atropos-nvidia-plymouth.service" \
    && ! grep -q 'Before=plasmalogin' "$root/nvidia/atropos-nvidia-plymouth.service" \
    && grep -q '99-atropos-nvidia-plymouth.rules' "$root/nvidia/atropos-nvidia.spec"; then
    ok "NVIDIA asks Plymouth to redraw without delaying the login screen"
else
    bad "NVIDIA Plymouth redraw delays the login screen or is missing"
fi
if grep -q '^enable tuned.service$' "$root/performance/80-atropos.preset" \
    && grep -q 'multi-user.target.wants/tuned.service' "$root/performance/atropos-performance.spec" \
    && grep -q 'graphical.target.wants/tuned-ppd.service' "$root/performance/atropos-performance.spec" \
    && grep -q '^BuildRequires:[[:space:]]*tuned$' "$root/performance/atropos-performance.spec" \
    && grep -q '^BuildRequires:[[:space:]]*tuned-ppd$' "$root/performance/atropos-performance.spec" \
    && grep -q '^Requires:[[:space:]]*tuned$' "$root/performance/atropos-performance.spec" \
    && grep -q '^Requires:[[:space:]]*tuned-ppd$' "$root/performance/atropos-performance.spec"; then
    ok "tuned.service and tuned-ppd.service are both enabled"
else
    bad "tuned.service is not enabled with tuned-ppd"
fi
# HDA power saving stays off in every power profile: same-name overrides
# of the stock profiles that include them and set only [audio] timeout=0.
tuned_audio=
for prof in balanced powersave; do
    f=$root/performance/atropos-tuned-$prof.conf
    if ! grep -qx "include=$prof" "$f" 2>/dev/null \
        || ! grep -qx 'timeout=0' "$f" \
        || ! grep -q "^install -D -m 0644 %{SOURCE[0-9]*} %{buildroot}%{_sysconfdir}/tuned/profiles/$prof/tuned.conf$" "$root/performance/atropos-performance.spec" \
        || ! grep -q "^%config(noreplace) %{_sysconfdir}/tuned/profiles/$prof/tuned.conf$" "$root/performance/atropos-performance.spec"; then
        tuned_audio="$tuned_audio $prof"
    fi
done
if [[ -z $tuned_audio ]] && grep -qx 'options snd_hda_intel power_save=0' "$root/performance/20-audio-pm.conf" \
    && [[ ! -e $root/performance/20-audio-pm.rules ]]; then
    ok "HDA power saving is off, and tuned's balanced and powersave keep it off"
else
    bad "HDA power saving: tuned override missing or wrong for:${tuned_audio:- none}, or 20-audio-pm changed"
fi
if grep -q 'LayoutName coverswitch' "$root/performance/atropos-cover-switch" \
    && grep -q 'Applications are still installing' "$root/performance/01-flatpaks.qml" \
    && grep -q 'readonly property string phase' "$root/performance/01-flatpaks.qml" \
    && grep -q 'property bool sawDownload: false' "$root/performance/01-flatpaks.qml" \
    && grep -B4 'onTriggered: page.beginPoll()' "$root/performance/01-flatpaks.qml" | grep -q 'running: true' \
    && ! grep -B4 'onTriggered: page.beginPoll()' "$root/performance/01-flatpaks.qml" | grep -q 'running: page.downloading'; then
    ok "Cover Switch oneshot and the Flatpak welcome page are present"
else
    bad "Cover Switch oneshot or the Flatpak welcome page is missing"
fi
if grep -q '^ExecStart=/usr/sbin/powertop --auto-tune$' "$root/performance/atropos-powertop.service" \
    && grep -q '^Z /var/log/tuned 0755 root root -$' "$root/performance/atropos-tuned-log.conf" \
    && grep -q 'ENV{DM_NAME}=="cr_root"' "$root/performance/90-atropos-hide-system-disk.rules" \
    && grep -q 'UDISKS_IGNORE' "$root/performance/90-atropos-hide-system-disk.rules" \
    && bash -n "$root/performance/atropos-hide-system-disk" \
    && bash -n "$root/performance/atropos-formcard-overlay" \
    && grep -q 'Unknown/Default' "$root/performance/atropos-AboutPage.qml" \
    && ! grep -q '^prefer ' "$root/performance/atropos-formcard.qmldir"; then
    ok "powertop path, tuned log label, hidden system disk, and Discover RPM label are packaged"
else
    bad "powertop path, tuned log label, hidden system disk, or Discover RPM label is missing"
fi
pk=$root/packagekit/pk-backend-atropos.c
# The check passes the options transactional-update dup passes:
# --auto-agree-with-product-licenses, never --auto-agree-with-licenses.
if grep -q 'no output' "$pk" \
    && grep -q 'ATROPOS_BUNDLE_NAME' "$pk" \
    && grep -q '"--auto-agree-with-product-licenses"' "$pk" \
    && ! grep -q '"--auto-agree-with-licenses"' "$pk" \
    && grep -q '^pk_backend_cancel (' "$pk" \
    && grep -q 'pk_backend_job_thread_create (job' "$pk"; then
    ok "PackageKit errors are not blank, updates are one row, jobs run in threads, Cancel exists"
else
    bad "PackageKit backend lost its error text, its thread, Cancel, or the transactional-update options"
fi
# Discover shows its Restart screen only on RestartSchedule, and it has no
# Cancel while it checks, so a check without a limit can hang it.
if grep -q '"RestartSchedule"' "$pk" \
    && grep -qF 'check_deadline = g_get_monotonic_time () + (gint64) ATROPOS_CHECK_TIMEOUT_SECS * ATROPOS_SECOND_US;' "$pk" \
    && grep -qF 'run_check (job, refresh_argv, &refresh, check_deadline)' "$pk" \
    && grep -qF 'run_check (job, dup_argv, &dup, check_deadline)' "$pk" \
    && grep -qF 'if (left <= G_USEC_PER_SEC) {' "$pk"; then
    ok "PackageKit sends RestartSchedule and checks have a time limit"
else
    bad "PackageKit backend lost RestartSchedule or the check time limit"
fi
qdv=$root/patterns/org.qt.qdbusviewer6.desktop
# Hidden=true makes KService skip the override and show the original.
if grep -qx 'NoDisplay=true' "$qdv" && ! grep -q '^Hidden=' "$qdv"; then
    ok "Qt 6 D-Bus Viewer is hidden with NoDisplay, without Hidden"
else
    bad "the qdbusviewer6 override needs NoDisplay=true and no Hidden= line"
fi
perf=$root/performance
if grep -q '%{_sysconfdir}/sysctl.d/11-atropos-performance.conf' "$perf/atropos-performance.spec" \
    && grep -q '^ExecStart=/usr/bin/ssh-agent -D -a %t/ssh-agent.socket$' "$perf/atropos-ssh-agent.service" \
    && grep -q -- '--show-runtime' "$perf/atropos-configure-firefox" \
    && grep -q '^expected_qmldir=[0-9a-f]\{64\}$' "$perf/atropos-formcard-overlay" \
    && ! grep -q 'klipper' "$perf/atropos-AboutPage.qml" \
    && grep -q '^Restart=on-failure$' "$perf/atropos-seed-flatpaks.service" \
    && grep -q '^ExecCondition=' "$perf/atropos-powertop.service" \
    && grep -q 'has_active_seat_session' "$root/atychia/atychia-as-root" \
    && ! grep -q 'exit 1' <(grep -v '^#' "$root/plymouth/99atropos-plymouth-label.module-setup.sh") \
    && bash -n "$root/installer/atropos-agama-post" \
    && grep -q 'scripts: {post:' "$root/installer/config.sh"; then
    ok "swappiness survives tuned, ssh-agent runs, Firefox setup is locale-proof, the About overlay is version-checked"
else
    bad "one of the 2026-11-07 review fixes is missing (sysctl, ssh-agent, Firefox, overlay, Flatpak retry, powertop, atychia, plymouth, installer)"
fi
# Without discard in crypttab, dm-crypt drops TRIM and fstrim.timer never
# reaches an encrypted SSD. The post script edits only the target given.
post_tmp=$(mktemp -d)
mkdir -p "$post_tmp/etc"
printf '%s\n' 'cr_root UUID=0 none x-initrd.attach' > "$post_tmp/etc/crypttab"
ATROPOS_TARGET=$post_tmp bash "$root/installer/atropos-agama-post" >/dev/null 2>&1
if grep -qx 'cr_root UUID=0 none x-initrd.attach,discard' "$post_tmp/etc/crypttab"; then
    ok "the installer adds discard to /etc/crypttab, so TRIM reaches an encrypted SSD"
else
    bad "atropos-agama-post does not add discard to /etc/crypttab"
fi
rm -rf "$post_tmp"
# noatime: every btrfs line, explicit atime choices and other lines kept,
# for new installs (the post script runs the target's copy) and once on
# upgrade (the trigger).
atime_tmp=$(mktemp -d)
mkdir -p "$atime_tmp/etc" "$atime_tmp/usr/libexec"
cp "$root/performance/atropos-fstab-noatime" "$atime_tmp/usr/libexec/"
chmod +x "$atime_tmp/usr/libexec/atropos-fstab-noatime"
printf '%s\n' '/dev/mapper/cr_root / btrfs ro=vfs,compress=zstd:-4,lazytime 0 0' \
    '/dev/mapper/cr_root  /home  btrfs  subvol=/@/home  0  0' \
    'UUID=1 /keep btrfs relatime 0 0' '/etc /etc none bind,x-initrd.mount 0 0' > "$atime_tmp/etc/fstab"
ATROPOS_TARGET=$atime_tmp bash "$root/installer/atropos-agama-post" >/dev/null 2>&1
if [[ "$(cat "$atime_tmp/etc/fstab")" == "$(printf '%s\n' '/dev/mapper/cr_root / btrfs ro=vfs,compress=zstd:-4,lazytime,noatime 0 0' \
        '/dev/mapper/cr_root  /home  btrfs  subvol=/@/home,noatime  0  0' \
        'UUID=1 /keep btrfs relatime 0 0' '/etc /etc none bind,x-initrd.mount 0 0')" ]] \
    && grep -q '^%triggerpostun -- atropos-performance < 0.4.0-24$' "$root/performance/atropos-performance.spec" \
    && grep -q '%{_libexecdir}/atropos-fstab-noatime$' "$root/performance/atropos-performance.spec"; then
    ok "btrfs mounts get noatime on install and once on upgrade"
else
    bad "atropos-fstab-noatime, its upgrade trigger, or the installer step is wrong"
fi
rm -rf "$atime_tmp"
if grep -q '^UseOfflineUpdates\[\$i\]=false$' "$root/packagekit/discoverrc" \
    && grep -q '^Sources=flathub$' "$root/packagekit/discoverrc" \
    && grep -q '^currentApplicationBackend=flatpak-backend$' "$root/packagekit/discoverrc"; then
    ok "Discover home page uses Flathub"
else
    bad "Discover is not set to Flathub"
fi
pks=$root/packagekit/PackageKit-backend-atropos.spec
# discover6-backend-packagekit requires appstream-provider. Its only other
# provider, libzypp-plugin-appdata, writes the distro catalog on refresh.
if grep -q '^Provides:[[:space:]]*appstream-provider$' "$pks" \
    && grep -q '^Obsoletes:[[:space:]]*libzypp-plugin-appdata$' "$pks" \
    && grep -q '^R /var/cache/swcatalog/xml$' "$root/packagekit/atropos-swcatalog.conf" \
    && grep -q '%{_tmpfilesdir}/atropos-swcatalog.conf' "$pks"; then
    ok "Discover search has no distro AppStream catalog"
else
    bad "libzypp-plugin-appdata is not replaced, or the catalog is not cleared at boot"
fi
# Discover cannot install one .rpm, so it is not offered for .rpm files (Ark
# lists them). Removed Associations count only in a mimeapps.list. The
# backend's cache folder comes from tmpfiles, and %check stops on a
# PackageKit whose backend prototypes the backend does not copy.
if grep -qx 'application/x-rpm=org.kde.discover.desktop' "$root/packagekit/atropos-mimeapps.list" \
    && grep -qx '%config(noreplace) %{_sysconfdir}/xdg/mimeapps.list' "$pks" \
    && grep -qx 'd /var/cache/atropos-packagekit 0755 root root -' "$root/packagekit/atropos-packagekit-cache.conf" \
    && grep -qx '%{_tmpfilesdir}/atropos-packagekit-cache.conf' "$pks" \
    && grep -qx 'if \[ "$pk_version" != 1.4.0 \]; then' "$pks"; then
    ok "Discover does not open .rpm files, the backend cache is packaged, and %check pins PackageKit 1.4.0"
else
    bad "the .rpm association, the cache tmpfiles line or the PackageKit version check is missing"
fi
# Discover moves the System updates row only on ItemProgress.
if grep -q 'pk_backend_job_set_item_progress (job, run->item_id' "$pk" \
    && grep -q 'run_command (job, argv, &dup, 0, package_id)' "$pk"; then
    ok "the System updates row shows update progress"
else
    bad "the update sends no progress for the System updates row"
fi
# openSUSE ships pkexec apart from polkit. A page that runs it without
# requiring it fails on every administrator action.
for page in hub howdy; do
    page_spec="$root/$page/atropos-$page.spec"
    [[ -f $page_spec ]] || continue
    page_version=$(sed -n 's/^Version: *//p' "$page_spec")
    page_tar="$root/$page/atropos-$page-$page_version.tar.xz"
    if ! page_source=$(tar xJOf "$page_tar" --wildcards '*/service/*' 2>/dev/null) || [[ -z $page_source ]]; then
        bad "atropos-$page-$page_version.tar.xz has no readable service folder"
    elif [[ $page_source == *'"pkexec"'* ]] && ! grep -q '^Requires: *pkexec$' "$page_spec"; then
        bad "atropos-$page runs pkexec but does not require it"
    else
        ok "atropos-$page requires the pkexec it runs"
    fi
done
if grep -q '/usr/libexec/atychia-as-root' "$src/atychia/atychia-0.19/src/atychiad/main.cpp" \
    && ! grep -q 'u"pkexec"' "$src/atychia/atychia-0.19/src/atychiad/main.cpp" \
    && bash -n "$root/atychia/atychia-as-root" \
    && grep -q 'NOPASSWD: /usr/libexec/atychia-as-root' "$root/atychia/atropos-atychia.sudoers" \
    && grep -q 'SecureAttentionKey' "$root/atychia/z-atropos-atychia.conf"; then
    ok "atychia starts through sudo and the greeter does not take the chord"
else
    bad "atychia still depends on pkexec or does not hide the chord from the greeter"
fi
if awk '
    /^\[Colors:View\]/ { view=1; next }
    /^\[/ { view=0 }
    view && $0 == "BackgroundNormal=27,30,32" { dark=1 }
    END { exit !dark }
' "$src/aether/plasma6-theme-aether-dark-0.0.3a/colors" \
    && grep -q '^DecorationFocus=199,8,11$' "$src/aether/plasma6-theme-aether-dark-0.0.3a/colors" \
    && grep -q '^Name=AetherDark$' "$src/aether/plasma6-theme-aether-dark-0.0.3a/colors" \
    && ! grep -q '0,164,137' "$src/aether/plasma6-theme-aether-dark-0.0.3a/colors" \
    && ! grep -q '61,174,233' "$src/aether/plasma6-theme-aether-dark-0.0.3a/colors"; then
    ok "AetherDark is openSUSE dark with rose accent 199,8,11"
else
    bad "AetherDark is not the openSUSE dark scheme with rose accent"
fi
if [[ -f $root/patterns/bash.bashrc.local ]] \
    && grep -q 'HISTFILE' "$root/patterns/bash.bashrc.local" \
    && bash -n "$root/patterns/bash.bashrc.local" \
    && bash -n "$root/performance/atropos-cover-switch" \
    && bash -n "$root/check/atropos-check" \
    && bash -n "$root/check/atropos-check-eac" \
    && grep -q 'mcfly init zsh' "$root/patterns/zsh.zshrc.local" \
    && grep -q 'zsh-syntax-highlighting.zsh' "$root/patterns/zsh.zshrc.local" \
    && grep -q 'zsh-autosuggestions.zsh' "$root/patterns/zsh.zshrc.local" \
    && grep -q 'history-substring-search-up' "$root/patterns/zsh.zshrc.local" \
    && grep -q 'complete-word' "$root/patterns/zsh.zshrc.local" \
    && grep -q 'backward-kill-word' "$root/patterns/zsh.zshrc.local" \
    && grep -q 'unsetopt nomatch' "$root/patterns/zsh.zshrc.local" \
    && grep -q '^SHELL=/bin/zsh$' "$root/patterns/useradd.default" \
    && bash -n "$root/patterns/atropos-default-shell" \
    && grep -q 'chsh -s /bin/zsh' "$root/patterns/atropos-default-shell" \
    && grep -q 'default-shell-migrated' "$root/patterns/atropos-default-shell" \
    && grep -q 'ConditionPathExists=!/var/lib/atropos/default-shell-migrated' \
        "$root/patterns/atropos-default-shell.service" \
    && grep -q 'Before=display-manager.service' \
        "$root/patterns/atropos-default-shell.service" \
    && grep -q 'enable atropos-default-shell.service' \
        "$root/patterns/82-atropos-tools.preset" \
    && grep -q 'atropos-default-shell.service' "$root/patterns/patterns-atropos.spec" \
    && ! grep -q '/etc/atropos/default-shell-zsh' "$root/patterns/patterns-atropos.spec" \
    && grep -q '%attr(0750,root,root) %{_sysconfdir}/sudoers.d' "$root/atychia/atychia.spec"; then
    ok "mcfly hook and shell helpers parse"
else
    bad "mcfly hook or a shell helper failed to parse"
fi
# OBS learns of a push only through scripts/obs-sync.sh, run by the OBS sync
# workflow. A packaging directory without a row there never reaches OBS.
sync_rows=$("$root/scripts/obs-sync.sh" --list 2>/dev/null | awk '{ print $1 }')
sync_missing=
for spec in "$root"/*/*.spec "$root"/*/*.kiwi; do
    [[ -e $spec ]] || continue
    dir=$(basename "$(dirname "$spec")")
    grep -qx -- "$dir" <<< "$sync_rows" || sync_missing="$sync_missing $dir"
done
if [[ -z $sync_missing ]] \
    && grep -q '^        run: bash scripts/obs-sync.sh$' "$root/.github/workflows/obs-sync.yml" \
    && grep -q 'OBS_TOKEN: ${{ secrets.OBS_TOKEN }}' "$root/.github/workflows/obs-sync.yml" \
    && grep -q 'fetch-depth: 0' "$root/.github/workflows/obs-sync.yml" \
    && bash -n "$root/scripts/obs-sync.sh"; then
    ok "every packaging directory has a row in scripts/obs-sync.sh, and the workflow runs it"
else
    bad "OBS sync: no row in scripts/obs-sync.sh for:${sync_missing:- (rows fine)}, or the workflow does not run it"
fi
# 2026-12-01 review: root writes into the user's home, repairs written via
# /tmp, the Firefox trigger, the USB root-disk check, network accounts in
# the shell migration, and getpwuid in a PackageKit job thread.
if grep -q "runuser -u \"\$user\" -- /bin/sh -c 'umask 077; set -C; cat > \"\$1\"'" "$root/check/atropos-collect-logs" \
    && ! grep -q 'chown "$user": "$home' "$root/check/atropos-collect-logs" \
    && ! grep -q 'mktemp /tmp/atropos-check' "$root/check/atropos-check" \
    && [[ $(grep -c 'commit_tmp "$tmp" "$file"' "$root/check/atropos-check") -eq 3 ]] \
    && grep -q '^PathExists=/var/lib/flatpak/app/org.mozilla.firefox/current$' "$root/performance/atropos-configure-firefox.path" \
    && grep -q 'lsblk -nsro NAME "$root"' "$root/performance/atropos-usb-dirty-pages" \
    && ! grep -q 'df --output=source' "$root/performance/atropos-usb-dirty-pages" \
    && grep -q '^done < /etc/passwd$' "$root/patterns/atropos-default-shell" \
    && ! grep -q 'getent passwd' "$root/patterns/atropos-default-shell" \
    && ! grep -q 'getpwuid (' "$root/packagekit/pk-backend-atropos.c" \
    && grep -q 'getpwuid_r (uid, &pwd' "$root/packagekit/pk-backend-atropos.c"; then
    ok "collect-logs writes as the user, check repairs keep mode and label, Firefox waits for the deploy, the USB root disk is found, local accounts only, getpwuid_r"
else
    bad "one of the 2026-12-01 review fixes is missing (collect-logs, atropos-check writers, Firefox path, USB root disk, default shell, getpwuid_r)"
fi
# A TPM2 policy that only root may read was reported as a missing one.
if grep -q '^elif \[\[ ! -e \$pcrlock_json \]\]; then$' "$root/check/atropos-check" \
    && grep -q 'skipped "TPM2 policy (run as root, \$pcrlock_json is not readable)"' "$root/check/atropos-check" \
    && grep -q '^    tpm2_policy_readable$' "$root/check/atropos-check"; then
    ok "atropos-check tells an unreadable TPM2 policy from a missing one"
else
    bad "atropos-check reports an unreadable TPM2 policy as missing"
fi
# Four kernels leave the next update no place in the TPM2 policy.
if grep -q '^    tpm2_kernels_fit$' "$root/check/atropos-check" \
    && hub_helper=$(tar -xOf "$root"/hub/atropos-hub-*.tar.xz --wildcards '*/service/atropos-hub-priv' 2>/dev/null) \
    && grep -q '^    if keep_fewer_kernels; then$' <<<"$hub_helper" \
    && grep -q 'multiversion.kernels = latest,running' <<<"$hub_helper"; then
    ok "atropos-check warns about too many kernels for disk unlock, and the Hub limits them"
else
    bad "the limit on old kernels for TPM2 disk unlock is missing in atropos-check or the Hub"
fi
# performance/atropos-oomd.cil adds what selinux-policy-targeted lacks for
# systemd-oomd to kill (bsc#1274560). Once a newer policy mentions the bug,
# test without the module and drop it if the kills still work. A mention
# can be a partial fix: 20261030 brought cap_userns kill but not the other
# two rules. Then set oomd_policy_tested to the version that still needs
# the module. Test: sudo semodule -X 200 -r atropos-oomd, reboot,
# scripts/test-oomd-preference.sh, and sudo semodule -X 200 -i
# performance/atropos-oomd.cil to put it back.
oomd_policy_tested=20261019
if [[ ! -e $root/performance/atropos-oomd.cil ]]; then
    ok "atropos-oomd.cil is gone (bsc#1274560 is fixed)"
elif ! oomd_policy=$(rpm -q --qf '%{VERSION}' selinux-policy-targeted 2>/dev/null); then
    skipped "selinux-policy-targeted is not installed, so bsc#1274560 cannot be checked"
elif [[ $oomd_policy =~ ^[0-9]+$ ]] && ((oomd_policy > oomd_policy_tested)) \
    && rpm -q --changelog selinux-policy-targeted 2>/dev/null | grep -q '1274560'; then
    bad "selinux-policy-targeted $oomd_policy mentions bsc#1274560: test without atropos-oomd.cil, then drop it or set oomd_policy_tested=$oomd_policy"
else
    ok "selinux-policy-targeted $oomd_policy does not mention bsc#1274560 after $oomd_policy_tested, so atropos-oomd.cil stays"
fi

section "Endgame Gear mouse"
vole=$root/vole
# git has the tarball, which is what OBS builds; vole/src is where it is
# edited, and only on the computer that edits it.
vver=$(sed -n 's/^Version:[[:space:]]*//p' "$vole/atropos-vole.spec")
vsrc=$src/vole/atropos-vole-$vver
if [[ -d $vsrc ]]; then
    ok "atropos-vole-$vver.tar.xz matches the spec version"
else
    bad "vole has no atropos-vole-$vver.tar.xz to match its spec"
fi
# voled's battery device declares a mouse so hid-input keeps the battery;
# udev hides that node from libinput by the phys string voled gives it.
phys=$(sed -n 's/.*kPhys = "\([^"]*\)".*/\1/p' "$vsrc/daemon/uhidbattery.h")
if [[ -n $phys ]] \
    && grep -q "ATTRS{phys}==\"$phys\", ENV{LIBINPUT_IGNORE_DEVICE}=\"1\"" "$vsrc/data/70-atropos-vole.rules" \
    && grep -q 'ENV{SYSTEMD_WANTS}+="atropos-vole.service"' "$vsrc/data/70-atropos-vole.rules"; then
    ok "udev starts voled and keeps its battery device out of libinput ($phys)"
else
    bad "70-atropos-vole.rules does not match voled's phys string or does not start atropos-vole.service"
fi
# An interrupted firmware update re-enumerates as a different product ID.
# Those IDs have to start voled, and the page has to be able to finish the
# update, without the bootloader being treated as a mouse to configure.
if grep -q 'idProduct}=="1971|1983|1967|1981"' "$vsrc/data/70-atropos-vole.rules" \
    && grep -q 'isBootloaderUsbId' "$vsrc/common/supported.h" \
    && grep -q 'FlashFirmware' "$vsrc/daemon/service.h" \
    && grep -q 'chooseUpdater' "$vsrc/kcm/volekcm.h" \
    && grep -q 'upstream/fw/flasher.cpp' "$vsrc/CMakeLists.txt"; then
    ok "a mouse left in its firmware bootloader can be updated from System Settings"
else
    bad "firmware update is missing the bootloader device, the settings action, or the flasher"
fi
if grep -q '^BusName=org.atropos.Vole$' "$vsrc/data/atropos-vole.service.in" \
    && grep -q '^ExecStart=@VOLE_LIBEXECDIR@/atropos-vole/voled$' "$vsrc/data/atropos-vole.service.in" \
    && grep -q '^Name=org.atropos.Vole$' "$vsrc/data/org.atropos.Vole.service" \
    && grep -q '^SystemdService=atropos-vole.service$' "$vsrc/data/org.atropos.Vole.service" \
    && grep -q '<allow own="org.atropos.Vole"/>' "$vsrc/data/org.atropos.Vole.conf" \
    && grep -q 'kConfigureAction\[\] = "org.atropos.vole.configure"' "$vsrc/daemon/polkit.h" \
    && grep -q '<action id="org.atropos.vole.configure">' "$vsrc/data/org.atropos.vole.policy" \
    && grep -q '<allow_active>yes</allow_active>' "$vsrc/data/org.atropos.vole.policy"; then
    ok "voled's unit, D-Bus name and polkit action agree"
else
    bad "voled's unit, D-Bus activation, bus policy or polkit action disagree"
fi
if python3 -c '
import json, sys
d = json.load(open(sys.argv[1]))
assert d["X-KDE-System-Settings-Parent-Category"] == "input-devices"
assert d["X-KDE-System-Settings-Uses-ModuleData"] is True
' "$vsrc/kcm/kcm_vole.json" 2>/dev/null; then
    ok "kcm_vole is under Input Devices and hides without the hardware"
else
    bad "kcm_vole.json lost its category or its module data"
fi
if [[ ! -d $vole/src ]]; then
    skipped "vole/src is not here, so the tarball cannot be compared with it"
elif diff -r "$vsrc" "$vole/src" >"$src/vole-diff.txt" 2>&1; then
    ok "the atropos-vole tarball is vole/src as it stands"
else
    bad "the atropos-vole tarball is stale: $(head -n 3 "$src/vole-diff.txt" | tr '\n' ' ')"
fi

section "Break reminders"
otium=$root/otium
# As for vole: git has the tarball, otium/src is where it is edited.
over=$(sed -n 's/^Version:[[:space:]]*//p' "$otium/otium.spec")
osrc=$src/otium/otium-$over
if [[ -d $osrc ]]; then
    ok "otium-$over.tar.xz matches the spec version"
else
    bad "otium has no otium-$over.tar.xz to match its spec"
fi
# One bus name and path everywhere: the unit, D-Bus activation, otiumd, the
# widget's activation service, and the spec's link that starts it.
if grep -q '^BusName=org.atropos.Otium$' "$osrc/data/otium.service.in" \
    && grep -q '^ExecStart=@OTIUM_LIBEXECDIR@/otiumd$' "$osrc/data/otium.service.in" \
    && grep -q '^ConditionEnvironment=WAYLAND_DISPLAY$' "$osrc/data/otium.service.in" \
    && grep -q '^Name=org.atropos.Otium$' "$osrc/data/org.atropos.Otium.service.in" \
    && grep -q '^SystemdService=otium.service$' "$osrc/data/org.atropos.Otium.service.in" \
    && grep -q 'ServiceName = QStringLiteral("org.atropos.Otium")' "$osrc/daemon/service.cpp" \
    && grep -q 'ObjectPath = QStringLiteral("/Otium")' "$osrc/daemon/service.cpp" \
    && grep -q '"X-Plasma-DBusActivationService": "org.atropos.Otium"' "$osrc/plasmoid/package/metadata.json" \
    && grep -q '^ln -s ../otium.service %{buildroot}%{_userunitdir}/graphical-session.target.wants/otium.service$' "$otium/otium.spec"; then
    ok "otium's unit, D-Bus activation, daemon and widget use one bus name"
else
    bad "otium's unit, D-Bus activation file, otiumd, widget metadata or wants link disagree"
fi
# Ordered after the target that wants it, so the target does not order
# itself after otiumd: the pattern in systemd.special(7). Ordering after a
# target that only wants the unit indirectly (plasma-workspace.target) is
# the kde-baloo cycle.
if grep -q '^PartOf=graphical-session.target$' "$osrc/data/otium.service.in" \
    && grep -q '^After=graphical-session.target$' "$osrc/data/otium.service.in" \
    && grep -q '^WantedBy=graphical-session.target$' "$osrc/data/otium.service.in" \
    && ! grep -q '^[^#].*plasma-workspace.target' "$osrc/data/otium.service.in"; then
    ok "otium.service is part of, ordered after and wanted by graphical-session.target"
else
    bad "otium.service lost the graphical-session.target pattern (see systemd.special(7))"
fi
# Every method the widget, the settings page and the KWin script call is a
# scriptable slot of otiumd, and the script is installed where otiumd looks.
otium_missing=
for member in $(grep -o 'call("[A-Za-z]*"' "$osrc/plasmoid/package/contents/ui/OtiumService.qml" | cut -d'"' -f2 | sort -u) \
              Reload SetActiveWindow; do
    grep -q "Q_SCRIPTABLE .* $member(" "$osrc/daemon/service.h" || otium_missing="$otium_missing $member"
done
# Plasma's D-Bus encoder treats the signature as one value. The argument
# list is a struct. "b" sends TakeBreak with no arguments, otiumd answers
# UnknownMethod, and the widget used to call that "not a Wayland session".
if grep -q 'call("TakeBreak", \[longBreak\], "(b)", refresh)' "$osrc/plasmoid/package/contents/ui/OtiumService.qml" \
    && grep -q 'call("Pause", \[minutes\], "(i)", refresh)' "$osrc/plasmoid/package/contents/ui/OtiumService.qml" \
    && ! grep -q 'UnknownMethod' "$osrc/plasmoid/package/contents/ui/OtiumService.qml"; then
    ok "the tray widget calls TakeBreak and Pause with a struct signature"
else
    bad "the tray widget's TakeBreak or Pause signature is not a struct, or UnknownMethod still means offline"
fi
if [[ -z $otium_missing ]] \
    && grep -q 'QStringLiteral("Reload")' "$osrc/kcm/otiumkcm.cpp" \
    && grep -q '"org.atropos.Otium", "/Otium", "org.atropos.Otium", "SetActiveWindow"' "$osrc/data/kwin-activewindow.js" \
    && grep -q 'QStringLiteral("otium/kwin-activewindow.js")' "$osrc/daemon/kwinscript.cpp" \
    && grep -q 'install(FILES data/kwin-activewindow.js DESTINATION ${KDE_INSTALL_DATADIR}/otium)' "$osrc/CMakeLists.txt"; then
    ok "otiumd exports every method its widget, settings page and KWin script call"
else
    bad "otium: D-Bus methods called but not exported:${otium_missing:- none}, or the KWin script path changed"
fi
# The otium command calls the same methods, and the spec ships it.
otium_missing=
for member in $(grep -o 'call(QStringLiteral("[A-Za-z]*")' "$osrc/tools/otium.cpp" | cut -d'"' -f2 | sort -u); do
    grep -q "Q_SCRIPTABLE .* $member(" "$osrc/daemon/service.h" || otium_missing="$otium_missing $member"
done
if [[ -z $otium_missing ]] && grep -q '^%{_bindir}/otium$' "$otium/otium.spec"; then
    ok "the otium command calls only methods otiumd exports, and the spec ships it"
else
    bad "otium command: methods not exported:${otium_missing:- none}, or %{_bindir}/otium is not in the spec"
fi
if python3 -c '
import json, sys
d = json.load(open(sys.argv[1]))
assert d["X-KDE-System-Settings-Parent-Category"] == "workspace"
' "$osrc/kcm/kcm_otium.json" 2>/dev/null \
    && grep -q 'QStringLiteral("workspace")' "$osrc/tests/kcmtest.cpp"; then
    ok "kcm_otium is under Workspace"
else
    bad "kcm_otium.json and kcmtest disagree on the category, or it is not Workspace"
fi
if [[ ! -d $otium/src ]]; then
    skipped "otium/src is not here, so the tarball cannot be compared with it"
elif diff -r "$osrc" "$otium/src" >"$src/otium-diff.txt" 2>&1; then
    ok "the otium tarball is otium/src as it stands"
else
    bad "the otium tarball is stale: $(head -n 3 "$src/otium-diff.txt" | tr '\n' ' ')"
fi

section "PackageKit parser"
pk_src=$root/packagekit/pk-backend-atropos.c
if ! pkg-config --exists glib-2.0 packagekit-glib2; then
    skipped "PackageKit headers are not installed (ATROPOS_PK_TEST)"
else
    pk_bin=$(mktemp "$src/pk-test.XXXXXX")
    # shellcheck disable=SC2046  # pkg-config flags must split into words
    if gcc -DATROPOS_PK_TEST -Wall -Wextra \
        $(pkg-config --cflags glib-2.0 packagekit-glib2) \
        -o "$pk_bin" "$pk_src" \
        $(pkg-config --libs glib-2.0 packagekit-glib2) >"$src/pk-build.txt" 2>&1 \
        && "$pk_bin" >"$src/pk-test.txt" 2>&1
    then
        ok "ATROPOS_PK_TEST"
    else
        # The test binary logs many expected warnings; show only its last lines.
        bad "ATROPOS_PK_TEST failed ($(tr '\n' ' ' < "$src/pk-build.txt") $(tail -n 5 "$src/pk-test.txt" 2>/dev/null | tr '\n' ' '))"
    fi
    rm -f "$pk_bin"
fi

printf '\n%d ok, %d missing, %d skipped\n' "$pass" "$miss" "$skip"
if ((miss > 0)); then
    exit 1
fi
exit 0
