#
# spec file for package atropos-vole
#
# Endgame Gear wireless mice in Plasma: the battery in the battery widget,
# and vole-gui's settings in System Settings. Built on the protocol library
# of https://github.com/johanneszab/vole (MIT), vendored unmodified under
# upstream/. The protocol is commit 4ba29de; the firmware flasher is
# commit 8b43440. See upstream/UPSTREAM.md.
#
# The tarball is vole/src packed as atropos-vole-%%{version}:
#   tar -C vole -cJf vole/atropos-vole-0.1.1.tar.xz --sort=name \
#       --mtime=@0 --owner=0 --group=0 --transform 's,^src,atropos-vole-0.1.1,' src

Name:           atropos-vole
Version:        0.1.1
Release:        1
Summary:        Endgame Gear mouse battery and settings for Plasma
License:        GPL-2.0-or-later AND MIT
Group:          Hardware/Other
URL:            https://github.com/ahjolinna/AtropOS-Linux
Source0:        %{name}-%{version}.tar.xz
BuildRequires:  cmake
BuildRequires:  gcc-c++
BuildRequires:  ninja
BuildRequires:  kf6-extra-cmake-modules
# The cmake_kf6 and kf6_build macros live in kf6-filesystem. Slowroll has no
# kf6-rpm-macros package.
BuildRequires:  kf6-filesystem
BuildRequires:  systemd-rpm-macros
BuildRequires:  cmake(KF6CoreAddons)
BuildRequires:  cmake(KF6I18n)
BuildRequires:  cmake(KF6KCMUtils)
BuildRequires:  cmake(Qt6Core)
BuildRequires:  cmake(Qt6DBus)
BuildRequires:  cmake(Qt6Gui)
BuildRequires:  cmake(Qt6Qml)
BuildRequires:  cmake(Qt6Quick)
BuildRequires:  cmake(Qt6Test)
BuildRequires:  pkgconfig(hidapi-hidraw)
BuildRequires:  pkgconfig(libudev)
# %%check: servicetest runs voled on its own session bus, and kcmtest loads
# the page's QML offscreen on another; dbus-run-session is in dbus-1-daemon.
BuildRequires:  dbus-1
BuildRequires:  dbus-1-daemon
BuildRequires:  kf6-kcmutils-imports
BuildRequires:  kf6-kirigami-imports
BuildRequires:  kf6-qqc2-desktop-style
BuildRequires:  qt6-declarative-imports
Requires:       dbus-1
Requires:       polkit
Requires:       systemd
# The battery reaches Plasma's battery widget through UPower.
Requires:       upower
# Slowroll has no qt6qml() providers. The QML modules ship in these packages.
Requires:       kf6-kcmutils-imports
Requires:       kf6-kirigami-imports
Requires:       qt6-declarative-imports
Requires:       systemsettings6
%{?systemd_ordering}

%description
Endgame Gear's wireless mice (OP1w 4k, OP1w 4k v2, XM2w 4k, XM2w 4k v2)
report their battery through a vendor protocol rather than a HID battery,
so Plasma's battery widget does not list them. voled reads the level with
vole's protocol library and hands it to the kernel as a HID battery through
/dev/uhid, where UPower finds it: the widget lists the mouse, and Plasma
warns when it runs low. On its cable the mouse shows as charging.

System Settings > Input Devices > Endgame Gear Mouse sets CPI stages,
lift-off distance, polling rate, sensor and power options, click filters
and button actions, and can re-pair the dongle or reset the mouse. It can
also update the firmware from the vendor's own updater program. The mouse
has to be on its USB-C cable for that, the update resets it to factory
settings, and an interrupted update leaves it in its bootloader, where the
same page can update it again from the start. The page appears when the
dongle, the mouse's cable, or that bootloader is plugged in.

udev starts voled when the dongle, a cabled mouse, or the bootloader
appears, and it exits when they are gone.

%prep
%setup -q
# Ninja rebuilds build.ninja forever when a source timestamp is ahead
# of the worker clock. The tarball is stamped at the epoch, so nothing is.

%build
%cmake_kf6 \
  -DBUILD_TESTING=ON \
  -DVOLE_LIBEXECDIR=%{_libexecdir} \
  -DVOLE_UNITDIR=%{_unitdir} \
  -DVOLE_UDEVRULESDIR=%{_udevrulesdir}
%kf6_build

%install
%kf6_install

%check
# The battery and notification rules and voled's other decisions, the
# settings model, the firmware checks and their plain texts, the device
# worker and voled's D-Bus interface on a stand-in hidapi (no test opens a
# real device), and the page against a stand-in voled, each on a private
# bus. About two and a half minutes; a failure stops the build.
cd build
ctest --output-on-failure

%pre
%service_add_pre atropos-vole.service

%post
%service_add_post atropos-vole.service
%udev_rules_update

%preun
%service_del_preun atropos-vole.service

%postun
%service_del_postun atropos-vole.service
%udev_rules_update

%files
%license COPYING upstream/LICENSE
%doc README.md upstream/UPSTREAM.md
%dir %{_libexecdir}/atropos-vole
%{_libexecdir}/atropos-vole/voled
%{_unitdir}/atropos-vole.service
%{_udevrulesdir}/70-atropos-vole.rules
# dbus-1, polkit and kf6-kcmutils own these directories on an installed
# system. The OBS build root does not have them all, so this package owns
# them too.
%dir %{_datadir}/dbus-1
%dir %{_datadir}/dbus-1/system.d
%{_datadir}/dbus-1/system.d/org.atropos.Vole.conf
%dir %{_datadir}/dbus-1/system-services
%{_datadir}/dbus-1/system-services/org.atropos.Vole.service
%dir %{_datadir}/polkit-1
%dir %{_datadir}/polkit-1/actions
%{_datadir}/polkit-1/actions/org.atropos.vole.policy
%dir %{_kf6_plugindir}/plasma
%dir %{_kf6_plugindir}/plasma/kcms
%dir %{_kf6_plugindir}/plasma/kcms/systemsettings
%{_kf6_plugindir}/plasma/kcms/systemsettings/kcm_vole.so
# Generated by kcmutils_add_qml_kcm, as for every KCM: kcmshell6 and
# KRunner open the page through it. It has NoDisplay=true.
%{_kf6_applicationsdir}/kcm_vole.desktop

%changelog
