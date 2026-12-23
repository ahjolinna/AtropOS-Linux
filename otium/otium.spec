#
# spec file for package otium
#
# Break reminders for Plasma on Wayland: otiumd, a system tray widget and
# a System Settings page. Written for AtropOS after the ideas of Safe Eyes
# (https://github.com/slgobinath/safeeyes); no Safe Eyes code.
#
# The tarball is otium/src packed as otium-%%{version}:
#   tar -C otium -cJf otium/otium-0.2.0.tar.xz --sort=name \
#       --mtime=@0 --owner=0 --group=0 --numeric-owner \
#       --transform 's,^src,otium-0.2.0,' src

Name:           otium
Version:        0.2.0
Release:        1
Summary:        Break reminders for Plasma on Wayland
License:        GPL-2.0-or-later
Group:          System/GUI/KDE
URL:            https://github.com/ahjolinna/AtropOS-Linux
Source0:        %{name}-%{version}.tar.xz
BuildRequires:  cmake
BuildRequires:  gcc-c++
BuildRequires:  ninja
BuildRequires:  kf6-extra-cmake-modules
# The cmake_kf6 and kf6_build macros live in kf6-filesystem. Slowroll has no
# kf6-rpm-macros package.
BuildRequires:  kf6-filesystem
BuildRequires:  hicolor-icon-theme
BuildRequires:  systemd-rpm-macros
BuildRequires:  cmake(KF6Config)
BuildRequires:  cmake(KF6CoreAddons)
BuildRequires:  cmake(KF6I18n)
BuildRequires:  cmake(KF6IdleTime)
BuildRequires:  cmake(KF6KCMUtils)
BuildRequires:  cmake(KF6Notifications)
BuildRequires:  cmake(LayerShellQt)
BuildRequires:  cmake(Qt6Core)
BuildRequires:  cmake(Qt6DBus)
BuildRequires:  cmake(Qt6Gui)
# widgettest records the network requests of the widget's QML.
BuildRequires:  cmake(Qt6Network)
BuildRequires:  cmake(Qt6Qml)
BuildRequires:  cmake(Qt6Quick)
BuildRequires:  cmake(Qt6QuickControls2)
BuildRequires:  cmake(Qt6Test)
# %%check renders the break screen, the settings page and the widget's
# popup offscreen, and runs otiumd on a session bus of its own
# (dbus-run-session).
BuildRequires:  dbus-1-daemon
BuildRequires:  kf6-kcmutils-imports
BuildRequires:  kf6-kirigami-imports
BuildRequires:  kf6-qqc2-desktop-style
# The widget's QML modules (org.kde.plasma.components, .extras, .core),
# for widgettest. Build only; installed systems get it through Requires.
BuildRequires:  libplasma6-components
# soundtest checks that every sound otium.notifyrc names is in Ocean,
# Plasma's default sound theme; without it the test is skipped.
BuildRequires:  ocean-sound-theme6
BuildRequires:  qqc2-breeze-style6
BuildRequires:  qt6-declarative-imports
Requires:       hicolor-icon-theme
# The break screen needs KWin's layer-shell and the KWin script; the
# widget imports org.kde.plasma.workspace.dbus.
Requires:       plasma6-workspace
Requires:       systemd
Requires:       systemsettings6
# Idle detection on Wayland is a KIdleTime plugin.
Requires:       kf6-kidletime-plugins
# otiumd is a QGuiApplication: the Breeze Qt Quick style needs no
# QApplication, org.kde.desktop does.
Requires:       qqc2-breeze-style6
# rpm adds qt6qmlimport() Requires for the widget's QML files, but not for
# the QML compiled into otiumd and kcm_otium.so. These packages ship the
# modules that QML imports.
Requires:       kf6-kcmutils-imports
Requires:       kf6-kirigami-imports
Requires:       libplasma6-components
Requires:       qt6-declarative-imports
%{?systemd_ordering}

%description
Otium reminds you to rest your eyes and move a little. Every 15 minutes a
short break covers the screens for 15 seconds with a small exercise; every
fifth break is a long one of a minute. A notification comes shortly
before, with Skip and Postpone when they are allowed.

The breaks wait while you are away, the screen is locked or the computer
sleeps, and time away as long as a break counts as one. They also wait,
keeping the time left, while a game is running or a film or show is
playing. For games and for films you can choose whether Resume may bring
breaks back while they go on; by default it cannot. A video in a web
browser counts as a film only while its window is fullscreen or in
front. A break that falls due during a fullscreen window, while a listed
app is in front, or in Do Not Disturb mode, is not shown. While a break
is on screen, sleep and screen locking stay off.

After a long break the screen locks, when automatic screen locking is
on; this can be turned off. Holding Esc for 5 seconds ends any break,
strict ones too.

The system tray widget shows the time to the next break, takes one now
(or on a middle-click), or pauses reminders for a while. System Settings
> Workspace > Breaks sets the intervals, how strict breaks are, the apps
during which no breaks are shown, and the exercises. The otium command
does the same from a terminal: otium --status, --take-break, --pause,
--disable.

Wayland only: the break screen is a layer-shell surface above panels and
fullscreen windows.

%prep
%setup -q
# Ninja rebuilds build.ninja forever when a source timestamp is ahead
# of the worker clock. The tarball is stamped at the epoch, so nothing is.

%build
%cmake_kf6 \
  -DBUILD_TESTING=ON \
  -DOTIUM_LIBEXECDIR=%{_libexecdir}
%kf6_build

%install
%kf6_install
# Enabled for every user by a static link, as atropos-nvidia's session
# check is, so the first login does not depend on a preset scriptlet.
# "Remind me to take breaks" in the settings turns the breaks off.
mkdir -p %{buildroot}%{_userunitdir}/graphical-session.target.wants
ln -s ../otium.service %{buildroot}%{_userunitdir}/graphical-session.target.wants/otium.service

%check
# The schedule on a fake clock; the break screen, settings page and
# widget rendered offscreen, where a QML warning fails; otiumd --offscreen
# driven by the otium command; and the notification sounds. A failure
# stops the build.
cd build
ctest --output-on-failure

%pre
%systemd_user_pre otium.service

%post
%systemd_user_post otium.service

%preun
%systemd_user_preun otium.service

%postun
%systemd_user_postun otium.service

%files
%license COPYING
%doc README.md
%{_bindir}/otium
%{_libexecdir}/otiumd
%{_userunitdir}/otium.service
# systemd owns /usr/lib/systemd/user. It does not ship this wants
# directory. Own it so the OBS build root does not fail the package.
%dir %{_userunitdir}/graphical-session.target.wants
%{_userunitdir}/graphical-session.target.wants/otium.service
%{_datadir}/otium
%{_kf6_applicationsdir}/org.atropos.otium.desktop
# Generated by kcmutils_add_qml_kcm, as for every KCM: kcmshell6 and
# KRunner open the page through it. It has NoDisplay=true.
%{_kf6_applicationsdir}/kcm_otium.desktop
%{_datadir}/icons/hicolor/scalable/apps/otium.svg
%{_datadir}/icons/hicolor/symbolic/apps/otium-symbolic.svg
# plasma-workspace, dbus-1, kf6-knotifications and kf6-kcmutils own these
# directories on an installed system. The OBS build root does not have
# them all, so this package owns them too.
%dir %{_datadir}/plasma
%dir %{_datadir}/plasma/plasmoids
%{_datadir}/plasma/plasmoids/org.atropos.otium
%dir %{_datadir}/dbus-1
%dir %{_datadir}/dbus-1/services
%{_datadir}/dbus-1/services/org.atropos.Otium.service
%dir %{_datadir}/knotifications6
%{_datadir}/knotifications6/otium.notifyrc
%dir %{_kf6_plugindir}/plasma
%dir %{_kf6_plugindir}/plasma/kcms
%dir %{_kf6_plugindir}/plasma/kcms/systemsettings
%{_kf6_plugindir}/plasma/kcms/systemsettings/kcm_otium.so

%changelog
