#
# spec file for package atropos-howdy
#
# System Settings > System Administration > Face Unlock. The page installs
# Howdy, shows the person in the camera, saves their face, and turns face
# unlock on once Howdy has recognised it. The password is not removed.
# None of this restarts the computer by itself.
#

Name:           atropos-howdy
Version:        0.3.0
Release:        1
Summary:        System Settings page to set up face unlock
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
BuildRequires:  systemd-rpm-macros
BuildRequires:  cmake(KF6CoreAddons)
BuildRequires:  cmake(KF6I18n)
BuildRequires:  cmake(KF6KCMUtils)
BuildRequires:  cmake(Qt6Core)
BuildRequires:  cmake(Qt6DBus)
BuildRequires:  cmake(Qt6Qml)
BuildRequires:  cmake(Qt6Quick)
# %%check runs the tests of the helper, the service and the preview program.
# They need no Howdy, no camera and no root.
BuildRequires:  python3
BuildRequires:  python3-dbus-python
BuildRequires:  python3-gobject
# The service is tested on a bus of its own, and the helper with the real
# setfacl. Without these the tests are skipped.
BuildRequires:  acl
BuildRequires:  dbus-1-daemon
# %%check also opens the page itself, off screen, with a stand-in camera.
BuildRequires:  kf6-kcmutils-imports
BuildRequires:  kf6-kirigami-imports
BuildRequires:  kirigami-addons6
BuildRequires:  qt6-declarative-imports
BuildRequires:  qt6-declarative-tools
# The window tests measure text. A build has no font of its own.
BuildRequires:  google-noto-sans-fonts
Requires:       python3
Requires:       python3-dbus-python
Requires:       python3-gobject
Requires:       polkit
# openSUSE splits pkexec from polkit. Every administrator action uses it.
Requires:       pkexec
Requires:       transactional-update
Requires:       systemd
# setfacl. The lock screen runs as the person, who gets to read their own
# saved face and nobody else's.
Requires:       acl
# gpasswd, to take people out of the howdy group that 0.2.0 used.
Requires:       shadow
# Slowroll has no qt6qml() providers. The QML modules ship in these packages.
# The restart prompt, org.kde.LogoutPrompt.
Requires:       plasma6-workspace
Requires:       systemsettings6
Requires:       kf6-kcmutils-imports
Requires:       kf6-kirigami-imports
Requires:       kirigami-addons6
Requires:       qt6-declarative-imports
# Howdy itself may be missing from the repositories. The page shows that
# error, and offers to install it. The preview uses Howdy's own camera and
# face detection code, with the Python modules that Howdy requires.
Recommends:     howdy

%description
System Settings > System Administration > Face Unlock.

Unlock the screen by looking at the camera instead of typing the password.
It works for the lock screen and, if you choose it, for the sign-in screen.

The page installs Howdy and shows you in the camera, so that you can see if
you are in the right place. Then it saves your face and checks that the
camera recognises you. Only after that is face unlock turned on. The
password always keeps working. Installing does not restart the computer.

A photo of you, or someone who looks like you, may get in. An infrared
camera makes this harder, not impossible.

%prep
%setup -q
# Ninja rebuilds build.ninja forever when a source timestamp is ahead
# of the worker clock. The tarball is stamped at the epoch, so nothing is.

%build
%cmake_kf6 -DHOWDY_TESTS=ON
%kf6_build

%install
%kf6_install

%check
# Every test in tests/. Leaves no __pycache__ behind.
sh tests/run_all.sh
# The picture item, and the finished plugin as System Settings opens it. Its
# calls are only checked where there is a session bus.
dbus-run-session -- ctest --test-dir build --output-on-failure

%preun
# Without the page nobody could turn face unlock off any more. The saved
# faces stay. The helper wants a person, and this change is for everyone.
if [ $1 -eq 0 ]; then
    PKEXEC_UID=$(id -u nobody) %{_libexecdir}/atropos-howdy-priv off || :
fi

%files
%license COPYING
%doc README.md
%{_bindir}/atropos-howdy
%{_libexecdir}/atropos-howdy-preview
%{_libexecdir}/atropos-howdy-priv
%dir %{_datadir}/atropos-howdy
%{_datadir}/atropos-howdy/howdylib.py
%{_datadir}/atropos-howdy/howdypam.py
%{_userunitdir}/atropos-howdy.service
# dbus-1, polkit and kf6-kcmutils own these directories on an installed
# system. The OBS build root does not have them all, so this package
# owns them too. The user service is D-Bus activated and is not enabled.
%dir %{_datadir}/dbus-1
%dir %{_datadir}/dbus-1/services
%{_datadir}/dbus-1/services/org.atropos.Howdy.service
%dir %{_datadir}/polkit-1
%dir %{_datadir}/polkit-1/actions
%{_datadir}/polkit-1/actions/org.atropos.howdy.policy
# userdel runs this: a deleted account's saved face goes with it. shadow
# only looks in /etc.
%dir %{_sysconfdir}/shadow-maint
%dir %{_sysconfdir}/shadow-maint/userdel-post.d
%config(noreplace) %{_sysconfdir}/shadow-maint/userdel-post.d/atropos-howdy
# Generated by kcmutils_add_qml_kcm, as for every KCM: kcmshell6 and
# KRunner open the page through it. It has NoDisplay=true.
%{_kf6_applicationsdir}/kcm_atroposhowdy.desktop
%dir %{_kf6_plugindir}/plasma
%dir %{_kf6_plugindir}/plasma/kcms
%dir %{_kf6_plugindir}/plasma/kcms/systemsettings
%{_kf6_plugindir}/plasma/kcms/systemsettings/kcm_atroposhowdy.so

%changelog
