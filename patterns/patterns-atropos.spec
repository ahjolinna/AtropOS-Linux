#
# spec file for package patterns-atropos
#
# Copyright (c) 2025 SUSE LLC
# Copyright (c) 2025 Shawn W Dunn <sfalken@kalpadesktop.org>
#
# Based on patterns-kalpa 6.1.1. AtropOS uses kernel-longterm, systemd-boot,
# Slowroll, and one copy of each requirement.

# All modifications and additions to the file contributed by third parties
# remain the property of their copyright owners, unless otherwise agreed
# upon. The license for this file, and modifications and additions to the
# file, is the same license as for the pristine package itself (unless the
# license for the pristine package is not an Open Source License, in which
# case the license is the MIT License). An "Open Source License" is a
# license that conforms to the Open Source Definition (Version 1.9)
# published by the Open Source Initiative.

# Please submit bugfixes or comments via https://bugs.opensuse.org/
#


%bcond_with betatest

Name:           patterns-atropos
Version:        0.4.0
Release:        50
Summary:        Patterns for AtropOS
License:        MIT
Group:          Metapackages
URL:            https://github.com/ahjolinna/AtropOS-Linux
Source0:        %name.rpmlintrc
Source1:        79-atropos-display.preset
Source2:        99-atropos-applications.conf
Source3:        atropos-applications.sh
Source4:        atropos-applications.csh
Source5:        org.qt.qdbusviewer6.desktop
Source6:        atropos-oss-debug.repo
Source7:        bash.bashrc.local
Source8:        82-atropos-tools.preset
Source9:        zsh.zshrc.local
# shadow does not ship /etc/default/useradd. useradd keeps its compiled
# defaults for keys this file does not set. SHELL=/bin/bash is compiled in,
# so the file has to exist or new accounts stay on bash.
Source10:       useradd.default
Source11:       atropos-default-shell
Source12:       atropos-default-shell.service
# Stock tukit does not bind /boot. The EFI partition is mounted there,
# and a kernel update fails inside the snapshot without this bind.
Source13:       20-atropos-boot.conf
ExclusiveArch:  x86_64 aarch64
BuildRequires:  systemd-rpm-macros

%description
This is an internal package that is used to create the patterns as part
of the installation source setup. Installation of this package does
not make sense.

%package base
Summary:        AtropOS Desktop
Group:          Metapackages
Provides:       pattern() = atropos_base
Provides:       pattern-category() = AtropOS
Provides:       pattern-icon() = pattern-kubic
Provides:       pattern-order() = 9200
Provides:       pattern-visible()
%if %{with betatest}
# need to require it as recommends are off
Requires:       pattern() = update_test
%endif

### Base System Requirements
Requires:       aaa_base
Requires:       audit
Requires:       bash
Requires:       bash-completion
# zsh is the login shell. bash stays for scripts.
Requires:       zsh
Requires:       zsh-autosuggestions
Requires:       zsh-syntax-highlighting
Requires:       zsh-history-substring-search
Requires:       zsh-completions
# chsh is used by atropos-default-shell.service, not by the package script.
Requires:       shadow
Requires:       branding
Requires:       build-key
Requires:       busybox
Requires:       ca-certificates
Requires:       ca-certificates-mozilla
Requires:       chrony
Requires:       coreutils
Requires:       coreutils-systemd
# curl indirectly needed by ignition via dracut's url-lib
Requires:       curl
Requires:       distribution-release
Requires:       filesystem
Requires:       glibc
Requires:       glibc-locale
Requires:       glibc-locale-base
Requires:       gzip
Requires:       health-checker
Requires:       health-checker-plugins-MicroOS
Requires:       hostname
Requires:       hwinfo
%ifnarch s390x
Requires:       irqbalance
%endif
Requires:       kernel-longterm
# microos_hardware is not installed. Keep CPU microcode in the base pattern.
%ifarch x86_64
Requires:       ucode-amd
Requires:       ucode-intel
%endif
%ifnarch %{arm}
Requires:       kdump
%endif
Conflicts:      krb5-mini
Requires:       less
Requires:       lastlog2
Requires:       libnss_usrfiles2
Requires:       microos-tools
Requires:       openSUSE-build-key
Requires:       pam
Requires:       pam-config
Requires:       polkit-default-privs
Requires:       procps
Requires:       rpm
Requires:       snapper
Requires:       wtmpdb
# people are addicted to sudo
Requires:       sudo
Requires:       systemd
Requires:       systemd-coredump
Requires:       system-group-wheel
Requires:       sudo-policy-wheel-auth-self
Requires:       terminfo-base
Requires:       timezone
Requires:       udisks2
Requires:       unzip
Requires:       upower
Requires:       usbutils
Requires:       util-linux
Requires:       wget
Requires:       xdg-utils
Requires:       yast2-logs
Requires:       group(nobody)
Requires:       user(nobody)

Obsoletes:      suse-build-key < 12.1

Conflicts:      gettext-runtime-mini
# openSUSE-repos-Slowroll-NVIDIA enables download.nvidia.com at the
# default priority. That repository's libOpenCL1 and nvidia-libXNVCtrl
# are newer than Slowroll and do not belong to a later dist-upgrade.
# atropos-nvidia ships the same URL at priority 200.
Conflicts:      openSUSE-repos-Slowroll-NVIDIA

### Bootloader
# Installed system. The Agama live ISO may still boot with grub2.
Requires:       systemd-boot
Requires:       sdbootutil
Requires:       sdbootutil-snapper
Requires:       sdbootutil-dracut-measure-pcr
Requires:       efibootmgr
%ifarch aarch64 x86_64
Requires:       mokutil
Requires:       shim
# sbverify, used by atropos-check eac to read the kernel signature.
Requires:       sbsigntools
%endif
Requires:       uefi_mbr
# TPM-2.0 support (boo#1211835)
Requires:       tpm2.0-abrmd
Requires:       tpm2-0-tss
Requires:       tpm2.0-tools
Requires:       dracut-pcr-signature
# Plymouth on the installed system. Branding stays installed so the
# plymouth-branding dependency is met and bgrt remains the fallback.
# plymouth-theme-atropos selects the AtropOS theme. The splash command
# line is shipped by atropos-performance.
Requires:       plymouth
Requires:       plymouth-dracut
Requires:       plymouth-branding-openSUSE
Requires:       plymouth-theme-atropos

### Filesystem Support
Requires:       btrfsmaintenance
Requires:       btrfsprogs
# Support CIFS mounting via mount (boo#1225682)
Requires:       cifs-utils
Requires:       dosfstools
# exfat is an important filesystem too (boo#1222955)
Requires:       exfatprogs
# Add gvfs and gvfs-backends for usability with some flatpaks (boo#1216667)
Requires:       gvfs
Requires:       gvfs-backends
# Dolphin's Share tab (kdenetwork-filesharing) is left out. It offers to
# install Samba through PackageKit, which this system refuses, and folder
# sharing on openSUSE also needs usershares, an SELinux boolean and smbd.
# Obsoletes removes it from systems that already have it. The -lang
# package requires it, and dup does not remove an installed package that
# nothing replaces, so it is obsoleted too. This package's vendor differs
# from openSUSE's, so dup replaces them without asking only when
# AtropOS-release ships solver.dupAllowVendorChange (atropos-dup.conf).
Obsoletes:      kdenetwork-filesharing
Obsoletes:      kdenetwork-filesharing-lang
Requires:       kdnssd
Requires:       kio-fuse
Requires:       ntfs-3g
Requires:       ntfsprogs

### SELinux requirements
Requires:       container-selinux
Requires:       policycoreutils
Requires:       policycoreutils-python-utils
Requires:       selinux-policy-targeted
Requires:       selinux-tools
# Relabel a read-only btrfs root from the initrd. Aeon uses this package.
Requires:       selinux-autorelabel
# Flatpak Steam, Proton, Wine, and Lutris do not depend on this RPM.
# It enables selinuxuser_execmod, execstack, and execheap.
Requires:       selinux-policy-targeted-gaming

### Virtualization and container support
# Kapsule is a KDE Linux pre-alpha. It is not packaged for openSUSE,
# and it needs Incus. Distrobox is the container tool. Podman requires
# runc, netavark, aardvark-dns, passt, conmon, catatonit, and
# fuse-overlayfs, so a new container can be created without extra packages.
Requires:       distrobox
Requires:       podman
Requires:       qemu-guest-agent
Requires:       spice-vdagent

# sysextmgr breaks transactional-update. Leave it out.

### Device support requirements
## Audio Support: Pipewire is the Default sound server
Requires:       alsa-ucm-conf
Requires:       gstreamer-plugin-pipewire
Requires:       pipewire-alsa
Requires:       pipewire-pulseaudio
# Phonon and its VLC backend are not required. Plasma plays through
# PipeWire. Okular, which used Phonon, is the Flathub app.
Requires:       plasma6-pa
## Printing and Scanning Support
Requires:       cups
Requires:       cups-filters
Requires:       cups-pk-helper
Requires:       epson-inkjet-printer-escpr
Requires:       ghostscript
Requires:       hplip-hpijs
Requires:       kde-print-manager
Requires:       OpenPrintingPPDs
Requires:       printer-driver-brlaser
# Scanner Support (boo#1214614)
Requires:       sane-backends
Requires:       system-config-printer-common
Requires:       system-config-printer-dbus-service
Requires:       udev-configure-printer
## Thunderbolt device management (boo#1208150)
Requires:       bolt
## Bluetooth
Requires:       bluedevil6
Requires:       bluez-cups
Requires:       bluez-firmware
# Support bluetooth file transfer (boo#1225682)
Requires:       bluez-obexd
## For i2c dev handling and permissions
Requires:       ddcutil-i2c-udev-rules
## Add steam-devices to negate users needing to after install
Requires:       steam-devices
# Needed to ensure the desktop can handle varied hardware out of the box
Requires:       kernel-firmware-all
Requires:       sof-firmware
# Support screen rotation (boo#1222711)
Requires:       iio-sensor-proxy
## Support wacom tablets
Requires:       libinput-udev
# Add switcheroo-control
Requires:       switcheroo-control
# Support Vulkan (boo#1223443)
Requires:       libvulkan_radeon
Requires:       libvulkan_intel
# VA-API video decode and encode for AMD (radeonsi) and Intel (iHD,
# Broadwell and newer). Recommends are off, so without these the video
# wallpaper, Spectacle recording and other host apps fall back to the CPU.
# Flatpak applications bring their own drivers. NVIDIA uses its own.
Requires:       Mesa-libva
%ifarch x86_64
Requires:       intel-media-driver
%endif
# Fingerprint readers, FIDO security keys, and smartcard readers.
# Installed only. No PAM factor is added, so a missing finger or key
# cannot block login. Fingerprint enrollment is System Settings, and
# the lock screen uses kde-fingerprint. pcscd.socket is enabled by the
# SUSE preset. libfido2-1 does not require its udev rules.
Requires:       fprintd
Requires:       fprintd-pam
Requires:       pam_u2f
Requires:       libfido2-1
Requires:       libfido2-udev
Requires:       pcsc-ccid
Requires:       pcsc-acsccid
# Add Mesa-demos-egl for kinfocenter6 (kde#502129)
Requires:       Mesa-demo-egl
# Endgame Gear wireless mice (OP1w 4k, XM2w 4k, and their v2): the
# battery in Plasma's widget, and the mouse's settings in System
# Settings. Optional: a Suggests installs nothing, here or with
# recommends off, so it is picked by hand. voled starts only when the
# dongle or a cabled mouse is plugged in.
Suggests:       atropos-vole

# from data/COMMON-DESKTOP
Requires:       desktop-data
Requires:       desktop-file-utils
#
### Power Management
# power-profiles-daemon misbehaves on some machines. tuned-ppd serves the
# same org.freedesktop.UPower.PowerProfiles API and conflicts with it.
# powerdevil6 only recommends power-profiles-daemon, so this require wins.
Requires:       tuned-ppd
Conflicts:      power-profiles-daemon

### Desktop performance
# zram-generator replaces systemd-zram-service so the KDE Linux zram size applies once.
# atropos-performance enables systemd-oomd (from systemd-experimental) and powertop.
Requires:       zram-generator
Requires:       dbus-broker
Requires:       flatpak
Requires:       atropos-performance
# Boot-time check. Repairs writable /etc drift and does not roll back snapshots.
Requires:       atropos-check

### Networking requirements
Requires:       avahi
Requires:       ethtool
Requires:       fcoe-utils
Requires:       iproute2
Requires:       iputils
# For Mobile Broadband Support (boo#1230006)
Requires:       libmbim
Requires:       NetworkManager
Requires:       NetworkManager-bluetooth
Requires:       NetworkManager-openvpn
Requires:       NetworkManager-wifi
Requires:       openvpn-auth-pam-plugin
Requires:       plasma6-nm
Requires:       plasma6-nm-openconnect
Requires:       plasma6-nm-openvpn
Requires:       wireguard-tools

### Package management
# Discover shows Flatpaks, firmware, and Slowroll updates. The PackageKit
# backend stages transactional-update dup and does not reboot. The zypp
# backend is not installed, so Discover cannot commit into the running snapshot.
Requires:       discover-backend-flatpak
Requires:       discover-backend-fwupd
Requires:       discover-backend-packagekit
Requires:       discover6-notifier
Requires:       PackageKit-backend-atropos
Requires:       transactional-update
Requires:       transactional-update-zypp-config
Requires:       transactional-update-notifier
Requires:       zypper
Requires:       zypp-no-recommends
# zypper ps is useless in transactional mode. It also checks for
# /run/reboot-needed though which is created by transactional-update
Requires:       zypper-needs-restarting

### Plasma requirements
Requires:       aurorae6
Requires:       breeze6-wallpapers
Requires:       kf6-breeze-icons
Requires:       ffmpegthumbs
Requires:       flatpak-kcm6
Requires:       kaccounts-integration
Requires:       kaccounts-providers
Requires:       kde-gtk-config6
Requires:       kde-gtk-config6-gtk3
Requires:       kde-inotify-survey
Requires:       kdeconnect-kde
Requires:       kdegraphics-thumbnailers
Requires:       kdeplasma6-addons
Requires:       kf6-baloo-file
Requires:       kf6-purpose
Requires:       kf6-qqc2-desktop-style
Requires:       kgamma6
Requires:       kio-extras
Requires:       kio-gdrive
Requires:       ksshaskpass6
Requires:       kunifiedpush
Requires:       kwalletmanager
Requires:       libappindicator3-1
Requires:       ocean-sound-theme6
Requires:       oxygen5-sounds
Requires:       pam_kwallet6
Requires:       pinentry
Requires:       plasma-browser-integration
Requires:       plasma6-session
# Welcome Center. It remembers its own seen version and shows itself once.
Requires:       plasma6-welcome
Requires:       plasma6-desktop-emojier
Requires:       plasma6-systemmonitor
Requires:       plasma6-workspace-wallpapers
Requires:       qt6-imageformats
# plasma6-login-manager replaces SDDM. Kalpa's display-manager.service
# alias points at display-manager-legacy.service, and a preset cannot
# retarget that symlink, so %post force-enables plasmalogin.service.
# plasmalogin.service already waits on udevadm settle.
Requires:       plasma6-login-manager
Requires:       plasma6-login-manager-kcm
# Ctrl+Alt+Shift+Esc session recovery. It returns to the previous TTY.
Requires:       atychia
# Break reminders: a tray widget and System Settings > Workspace > Breaks.
# It replaces the Safe Eyes Flatpak, which atropos-performance removes
# once from systems that have it.
Requires:       otium
# Health, the newer kernel, snapshots, and disk unlock after a BIOS
# change. System Settings > System Administration > AtropOS Hub.
Requires:       atropos-hub
Conflicts:      sddm-qt6
Conflicts:      sddm-kcm6
# Needed for proper theming support with GTK Flatpaks
Requires:       xdg-desktop-portal-gtk
Requires:       xdg-desktop-portal-kde6

### Themeing and Branding
# Stock openSUSE Plasma branding. There is no plasma6-branding-MicroOS.
# Logos and presets do have a MicroOS package: that is the immutable set.
# atropos-performance disables transactional-update.timer over that preset.
# kalpa-themes is not used. The installed desktop is Aether Dark,
# Kora, the Adobe Source fonts, and the AtropOS wallpapers.
# The global theme wallpaper is atropos-02.
# The silent video is the Video wallpaper type in the same package.
# The login splash is AtropOS. Aether Dark does not ship a splash.
# kdeplasma6-addons provides the Cover Switch task switcher.
# kora-icon-theme ships the dark theme as "kora". Papirus stays
# installed so it can be selected later.
Requires:       plasma6-theme-aether-dark
Requires:       atropos-wallpapers
Requires:       plasma6-lookandfeel-atropos
Requires:       kora-icon-theme
Requires:       papirus-icon-theme
# Third-party Qt themes. The default widget style stays Breeze.
Requires:       kvantum-qt6
Requires:       kvantum-qt5
Requires:       kvantum-manager
Requires:       kvantum-themes
Requires:       plasma6-branding-openSUSE
# The AtropOS crown as distributor-logo (About this System). It obsoletes
# the MicroOS flavour this pattern required before.
Requires:       distribution-logos-AtropOS
Requires:       (gtk4-metatheme-breeze if gtk4)
Requires:       (gtk2-metatheme-breeze if gtk2)
Requires:       (gtk3-metatheme-breeze if gtk3)
Requires:       hicolor-icon-theme-branding-openSUSE
Requires:       AtropOS-release
Requires:       systemd-icon-branding-openSUSE
Requires:       systemd-presets-branding-MicroOS

### Applications
# RPMs that need to talk to the system directly. Photos, Okular, KWrite,
# MPC-QT, KCalc, KolourPaint, and Firefox come from Flathub
# through atropos-performance on first boot. Ark is an RPM so Dolphin
# can open archives with the system service menus.
Requires:       dolphin
Requires:       ark
Requires:       konsole
Requires:       partitionmanager
Requires:       spectacle
Requires:       krfb
Requires:       krdc
Requires:       khelpcenter
Requires:       fastfetch
Requires:       susepaste
Requires:       vim-small
# nano is the default EDITOR (atropos-performance). vi is no first editor.
Requires:       nano
Requires:       openssh
# Already pulled in by plasma6-nm for Wi-Fi QR codes. Listed so the scanner
# stays when that changes.
Requires:       qrca
# Chinese, Japanese, Korean and Vietnamese input. Not enabled by default:
# choose Fcitx 5 in System Settings, Keyboard, Virtual Keyboard.
Requires:       fcitx5
Requires:       fcitx5-configtool
Requires:       fcitx5-qt6
Requires:       fcitx5-gtk3
Requires:       fcitx5-gtk4
Requires:       fcitx5-chinese-addons
Requires:       fcitx5-mozc
Requires:       fcitx5-hangul
Requires:       fcitx5-chewing
Requires:       fcitx5-unikey

### Tools
# di-edid-decode is /usr/bin/di-edid-decode from libdisplay-info-tools.
Requires:       sensors
Requires:       libdisplay-info-tools
Requires:       clinfo
Requires:       inxi
Requires:       conky
# lsb_release names the distribution from /etc/os-release, for conky
# configs and scripts that call it.
Requires:       lsb-release
Requires:       htop
Requires:       git
# GitHub CLI. Slowroll ships this as gh.
Requires:       gh
Requires:       osc
Requires:       plocate
# unrar is in the non-oss repository. The product already enables that repo.
Requires:       unrar
Requires:       lrzip
Requires:       android-udev-rules
Requires:       android-tools
# Samsung's download mode (Odin protocol), for phones and tablets that
# fastboot cannot flash. Ships its own udev rule.
Requires:       heimdall
# Installed with ENABLED=no. No preset starts ufw.service.
Requires:       ufw
# The hunspell package also requires the en_US dictionary.
Requires:       hunspell
Requires:       kup-backup
Requires:       orca
Requires:       yubikey-manager
Requires:       flatpak-builder
# flatpak-builder applies source patches with /usr/bin/patch. Slowroll has
# patch and busybox-patch for it. Without a choice the OBS image is
# unresolvable, and installs could get BusyBox's reduced patch.
Requires:       patch
# busybox-patch conflicts with patch, and dup does not remove an installed
# package to settle a conflict, so the update stopped at a solver question.
# Obsoletes lets dup replace it. busybox itself stays.
Obsoletes:      busybox-patch
Requires:       mcfly
# Manual pages. MicroOS leaves them out; "man ls" should work in a terminal.
Requires:       man
Requires:       man-pages
# Gaming mice and keyboards: ratbagd is the service Piper talks to. It is
# D-Bus activated, so no preset is needed.
Requires:       ratbagd
Requires:       libratbag-tools
# Command-line tools KDE Linux ships.
Requires:       ripgrep
Requires:       fd
Requires:       fzf
Requires:       bat
Requires:       tree
Requires:       zip
Requires:       trash-cli
Requires:       tealdeer
Requires:       wl-clipboard
Requires:       nvtop
Requires:       git-lfs
Requires:       lshw
Requires:       alsa-utils
Requires:       libva-utils
Requires:       cpupower

### Fonts
Requires:       adobe-sourcecodepro-fonts
Requires:       adobe-sourcesans3-fonts
Requires:       adobe-sourcesanspro-fonts
Requires:       adobe-sourceserifpro-fonts
Requires:       adwaita-fonts
Requires:       cantarell-fonts
Requires:       dejavu-fonts
Requires:       ghostscript-fonts-std
Requires:       ghostscript-fonts-std-converted
Requires:       google-carlito-fonts
Requires:       google-noto-sans-cjk-fonts
Requires:       google-noto-coloremoji-fonts
Requires:       google-noto-sans-symbols-fonts
Requires:       google-noto-sans-symbols2-fonts
Requires:       google-opensans-fonts
Requires:       google-roboto-fonts
Requires:       hack-fonts
Requires:       ibm-plex-mono-fonts
Requires:       liberation-fonts
Requires:       suse-fonts

%ifarch x86_64
%package nvidia
Summary:        NVIDIA open driver (signed G07)
Group:          Metapackages
Provides:       pattern() = atropos_nvidia
Provides:       pattern-category() = AtropOS
Provides:       pattern-icon() = pattern-kubic
Provides:       pattern-order() = 9210
Provides:       pattern-visible()
ExclusiveArch:  x86_64
Requires:       atropos-nvidia
# Installed during the Agama solve, from the priority 200 NVIDIA
# repository. Agama adds that repository on the online ISO, and on
# offline media when it answers.
Requires:       nvidia-open-driver-G07-signed-kmp-meta
Requires:       nvidia-open-driver-G07-signed-kmp-longterm
Requires:       nvidia-userspace-meta-G07
Requires:       nvidia-video-G07
Requires:       nvidia-compute-utils-G07
# nvidia-gl-G07 accepts either EGL Wayland platform, and the solver picks
# libnvidia-egl-wayland1. Its explicit sync path leaks about four
# sync_file descriptors per notification popup. plasmashell reaches the
# 1024 soft limit after hours, the panel freezes, and it exits 255.
# egl-wayland2 does not leak. Its 09_ platform file loads before the 10_
# one, so clients use it. Requiring it satisfies nvidia-gl-G07 alone, and
# a fresh solve would then drop egl-wayland1. Keep both, as upgraded
# systems have them.
Requires:       libnvidia-egl-wayland21
Requires:       libnvidia-egl-wayland1
# kernel-default needs its own open module. The Hub installs
# nvidia-open-driver-G07-signed-kmp-default beside it. The longterm
# module stays required above. CUDA and the G06 driver stay out.
Conflicts:      nvidia-open-driver-G07-signed-cuda-kmp-default
Conflicts:      nvidia-open-driver-G07-signed-cuda-kmp-longterm
Conflicts:      nvidia-open-driver-G06-signed-kmp-meta
Conflicts:      nvidia-driver-G06-kmp-meta

%description nvidia
Open NVIDIA driver for Turing and newer GPUs. Selecting this pattern
installs the open G07 driver during the Agama solve, so the first
Plasma session is not software rendering. The repository priority stays
below Slowroll, so libOpenCL1 and nvidia-libXNVCtrl stay on the
openSUSE builds. The proprietary driver and the CUDA kernel module are
left out.
%endif

%package debug
Summary:        Debugging tools
Group:          Metapackages
Provides:       pattern() = atropos_debug
Provides:       pattern-category() = AtropOS
Provides:       pattern-icon() = pattern-kubic
Provides:       pattern-order() = 9220
Provides:       pattern-visible()
Requires:       gdb
Requires:       strace
Requires:       ltrace
Requires:       perf
Requires:       elfutils
Requires:       elfutils-debuginfod
Requires:       binutils
Requires:       valgrind
Requires:       heaptrack
Requires:       bcc-tools
Requires:       bpftrace

%description debug
Debuggers and tracers, including gdb. Also enables the Slowroll debuginfo
repository so symbols can be installed later. It does not download every
debuginfo package. kdump and the crashkernel reservation are not included.

%description base
AtropOS base system. Immutable Plasma desktop built from openSUSE Slowroll
packages, with TPM measured boot, systemd-oomd, Aether Dark, and the
AtropOS 02 wallpaper.

%prep
# empty on purpose

%build
# empty on purpose

%install
mkdir -p %{buildroot}%{_docdir}/patterns-atropos/
PATTERNS='
    base
    debug
'
%ifarch x86_64
PATTERNS="$PATTERNS
    nvidia
"
%endif
for i in $PATTERNS; do
    echo "This file marks the pattern $i to be installed." \
        > %{buildroot}%{_docdir}/patterns-atropos/${i}.txt
done
install -D -m 0644 %{SOURCE1} %{buildroot}%{_prefix}/lib/systemd/system-preset/79-atropos-display.preset
install -D -m 0644 %{SOURCE2} %{buildroot}%{_prefix}/lib/environment.d/99-atropos-applications.conf
install -D -m 0644 %{SOURCE3} %{buildroot}%{_sysconfdir}/profile.d/atropos-applications.sh
install -D -m 0644 %{SOURCE4} %{buildroot}%{_sysconfdir}/profile.d/atropos-applications.csh
install -D -m 0644 %{SOURCE5} %{buildroot}%{_datadir}/atropos/applications/org.qt.qdbusviewer6.desktop
install -D -m 0644 %{SOURCE6} %{buildroot}%{_sysconfdir}/zypp/repos.d/atropos-oss-debug.repo
install -D -m 0644 %{SOURCE7} %{buildroot}%{_sysconfdir}/bash.bashrc.local
install -D -m 0644 %{SOURCE9} %{buildroot}%{_sysconfdir}/zsh.zshrc.local
install -D -m 0644 %{SOURCE10} %{buildroot}%{_sysconfdir}/default/useradd
install -D -m 0755 %{SOURCE11} %{buildroot}%{_libexecdir}/atropos-default-shell
install -D -m 0644 %{SOURCE12} %{buildroot}%{_unitdir}/atropos-default-shell.service
mkdir -p %{buildroot}%{_unitdir}/multi-user.target.wants
ln -s ../atropos-default-shell.service \
    %{buildroot}%{_unitdir}/multi-user.target.wants/atropos-default-shell.service
install -D -m 0644 %{SOURCE8} %{buildroot}%{_prefix}/lib/systemd/system-preset/82-atropos-tools.preset
install -D -m 0644 %{SOURCE13} %{buildroot}%{_prefix}/etc/tukit.conf.d/20-atropos-boot.conf
install -D -m 0644 %{SOURCE5} %{buildroot}%{_sysconfdir}/skel/.local/share/applications/org.qt.qdbusviewer6.desktop

%post base
# Disable the legacy alias before enabling plasmalogin. Both units use
# Alias=display-manager.service, and disabling the old one afterwards
# would remove the symlink this enable just created.
if [ -x /usr/bin/systemctl ]; then
    systemctl --no-reload disable display-manager-legacy.service >/dev/null 2>&1 || :
    systemctl --no-reload disable sddm.service >/dev/null 2>&1 || :
    systemctl --no-reload enable --force plasmalogin.service >/dev/null 2>&1 || :
    # plocate's own scriptlet runs before this package's preset is installed.
    systemctl --no-reload preset plocate-updatedb.timer >/dev/null 2>&1 || :
    # The unit's own scriptlet also runs before this preset is installed,
    # and an image that already booted has the catalog on disk.
    systemctl --no-reload preset appstream-sync-cache.service >/dev/null 2>&1 || :
fi
# /var is a separate subvolume, so this removes the catalog on the
# running system. Discover's PackageKit plugin reads it for search.
# Flatpak results do not come from this directory.
if [ -d /var/cache/swcatalog/xml ]; then
    find /var/cache/swcatalog/xml -maxdepth 1 -type f \( -name '*.xml' -o -name '*.xml.gz' \) -delete || :
fi
# Aeon and MicroOS relabel a read-only root from /etc/selinux/.autorelabel.
# /.autorelabel cannot be written on the snapshot. selinux-autorelabel
# removes the marker after a successful relabel and leaves
# /etc/selinux/.relabelled. Later installs do not request it again.
# Kiwi writes /.kconfig and /.profile while building the live ISO.
if [ ! -e /.kconfig ] && [ ! -e /.profile ] \
    && [ ! -e /etc/selinux/.relabelled ] \
    && [ ! -e /etc/selinux/.autorelabel ]; then
    mkdir -p /etc/selinux
    : > /etc/selinux/.autorelabel
fi
# snapper's installation helper writes NUMBER_LIMIT="2-10" and
# NUMBER_LIMIT_IMPORTANT="4-10". On a read-only root,
# transactional-update marks every old root snapshot important, so up
# to 10 of them stay. Each one has a boot menu entry per kernel, and its
# initrds fill the 1 GB ESP. Keep 3 old roots, or 2 when the quota
# limits are reached, next to the one in use. Only the installer's
# values are replaced, so a config set by hand is left alone. Agama
# writes these values after the packages are installed, so a new
# install gets the change from the next update of this package.
conf=/etc/snapper/configs/root
if [ -f "$conf" ] && grep -Eq '^NUMBER_LIMIT(_IMPORTANT)?="(2|4)-10"$' "$conf"; then
    sed -i -e 's/^NUMBER_LIMIT="2-10"$/NUMBER_LIMIT="2-3"/' \
        -e 's/^NUMBER_LIMIT_IMPORTANT="4-10"$/NUMBER_LIMIT_IMPORTANT="2-3"/' "$conf" || :
    [ ! -x /usr/sbin/restorecon ] || /usr/sbin/restorecon "$conf" || :
fi

%files base
%dir %{_docdir}/patterns-atropos
%{_docdir}/patterns-atropos/base.txt
%{_prefix}/lib/systemd/system-preset/79-atropos-display.preset
%{_prefix}/lib/systemd/system-preset/82-atropos-tools.preset
%dir %{_prefix}/etc/tukit.conf.d
%{_prefix}/etc/tukit.conf.d/20-atropos-boot.conf
%config(noreplace) %{_sysconfdir}/bash.bashrc.local
%config(noreplace) %{_sysconfdir}/zsh.zshrc.local
%config(noreplace) %{_sysconfdir}/default/useradd
%{_libexecdir}/atropos-default-shell
%{_unitdir}/atropos-default-shell.service
%dir %{_unitdir}/multi-user.target.wants
%{_unitdir}/multi-user.target.wants/atropos-default-shell.service
%{_prefix}/lib/environment.d/99-atropos-applications.conf
%{_sysconfdir}/profile.d/atropos-applications.sh
%{_sysconfdir}/profile.d/atropos-applications.csh
%dir %{_datadir}/atropos
%dir %{_datadir}/atropos/applications
%{_datadir}/atropos/applications/org.qt.qdbusviewer6.desktop
%dir %{_sysconfdir}/skel/.local
%dir %{_sysconfdir}/skel/.local/share
%dir %{_sysconfdir}/skel/.local/share/applications
%{_sysconfdir}/skel/.local/share/applications/org.qt.qdbusviewer6.desktop

%ifarch x86_64
%files nvidia
%{_docdir}/patterns-atropos/nvidia.txt
%endif

%files debug
%dir %{_docdir}/patterns-atropos
%{_docdir}/patterns-atropos/debug.txt
%dir %{_sysconfdir}/zypp
%dir %{_sysconfdir}/zypp/repos.d
%config(noreplace) %{_sysconfdir}/zypp/repos.d/atropos-oss-debug.repo

%changelog
