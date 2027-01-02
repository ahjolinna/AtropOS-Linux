#
# spec file for package PackageKit-backend-atropos
#
# Discover's Update action stages transactional-update dup. The reboot stays
# with the user.

Name:           PackageKit-backend-atropos
Version:        0.1.0
Release:        25
Summary:        PackageKit backend that stages AtropOS updates
License:        GPL-2.0-or-later
Group:          System/Packages
URL:            https://github.com/ahjolinna/AtropOS-Linux
BuildRequires:  gcc
BuildRequires:  glibc-devel
BuildRequires:  pkgconfig(glib-2.0)
BuildRequires:  pkgconfig(packagekit-glib2)
BuildRequires:  systemd-rpm-macros
Source0:        pk-backend-atropos.c
Source1:        atropos-packagekit.conf
Source2:        atropos-offline-update.conf
Source3:        discoverrc
Source4:        atropos-swcatalog.conf
Source5:        atropos-mimeapps.list
Source6:        atropos-packagekit-cache.conf
Requires:       PackageKit
Requires:       transactional-update
Requires:       zypper
# gdbus sends the "update installed" notification; runuser runs it as the user.
# Package names, not file paths: the OBS image solver cannot resolve those.
Requires:       glib2-tools
Requires:       util-linux
Provides:       PackageKit-backend
Conflicts:      PackageKit-backend-zypp
# discover6-backend-packagekit requires appstream-provider, which only
# libzypp-plugin-appdata provides. That plugin rewrites the distro
# AppStream catalog after every zypper refresh, and Discover search then
# lists RPMs beside Flathub. This package keeps Discover's PackageKit
# backend for system updates and removes the plugin.
Provides:       appstream-provider
Obsoletes:      libzypp-plugin-appdata

%description
PackageKit backend used by Discover on AtropOS. Checking for updates
runs zypper dup --dry-run and reports one System updates row: the number
of packages, the download size and what is updated, new or removed. A
check does not trust a new repository signing key on its own. Update All
runs transactional-update dup in a new snapshot and does not reboot.
While that snapshot is waiting, a check returns no packages and asks for
a reboot, so Discover does not offer Update All again. The user who
started the update gets one notification then, and a later check does
not send another.
Resolve reports installed packages and staged updates from the last
check, so Discover can open. Installing or removing individual RPM
packages is refused, and Discover is not offered for .rpm files.
Flatpak updates stay on Discover's Flatpak backend.
The distro AppStream catalog is not installed, so Discover search lists
Flatpaks. During an update, Discover's bar and the System updates row
follow the download and the install. The bar stays empty while the
snapshot is made and the update is solved, and waits at 95 percent while
the snapshot is closed.
A failed check or update says what happened, whether anything was
changed and what to do, in plain sentences: a license, a file conflict,
a missing dependency, a package file that was not published yet, a full
disk, an unreachable server, another program holding the package
manager, a key this computer does not trust, a file that failed its
safety check, or the last lines of the log. Snapshot cleanup is not the
reason shown in Discover.

%prep
# A copy in the build directory, so that the debugsource package of OBS's
# debuginfo flag contains the source that gdb shows.
cp -p %{SOURCE0} .

%build
gcc -shared -fPIC %{optflags} -Wall -Wextra \
	$(pkg-config --cflags glib-2.0 packagekit-glib2) \
	-o libpk_backend_atropos.so pk-backend-atropos.c \
	$(pkg-config --libs glib-2.0 packagekit-glib2)

%check
# The backend copies PackageKit's backend prototypes: PackageKit installs
# no backend header, and a wrong prototype still links. They are the same
# in the versions below. For a new PackageKit, compare them with its
# pk-backend.h and pk-backend-job.h, then add the version here.
pk_version=$(pkg-config --modversion packagekit-glib2)
case "$pk_version" in
1.4.0|1.4.1) ;;
*)
	echo "PackageKit $pk_version is new: check the backend prototypes" >&2
	exit 1
	;;
esac
# The parser and error-text tests in the source. A failure stops the build.
gcc %{optflags} -Wall -Wextra -DATROPOS_PK_TEST \
	$(pkg-config --cflags glib-2.0 packagekit-glib2) \
	-o atropos-pk-test pk-backend-atropos.c \
	$(pkg-config --libs glib-2.0 packagekit-glib2)
./atropos-pk-test

%install
install -D -m 0755 libpk_backend_atropos.so %{buildroot}%{_libdir}/packagekit-backend/libpk_backend_atropos.so
install -D -m 0644 %{SOURCE1} %{buildroot}%{_unitdir}/packagekit.service.d/atropos.conf
install -D -m 0644 %{SOURCE2} %{buildroot}%{_unitdir}/packagekit-offline-update.service.d/atropos.conf
install -D -m 0644 %{SOURCE3} %{buildroot}%{_sysconfdir}/xdg/discoverrc
install -D -m 0644 %{SOURCE4} %{buildroot}%{_tmpfilesdir}/atropos-swcatalog.conf
install -D -m 0644 %{SOURCE5} %{buildroot}%{_sysconfdir}/xdg/mimeapps.list
install -D -m 0644 %{SOURCE6} %{buildroot}%{_tmpfilesdir}/atropos-packagekit-cache.conf

%post
# transactional-update runs this scriptlet in the new snapshot while
# packagekitd is still running that dup. The snapshot has its own /run,
# so a restart there could not reach the running daemon; the check keeps
# it out of the snapshot. The new backend starts when the new snapshot
# boots. A plain rpm install restarts packagekitd now.
if [ -z "${TRANSACTIONAL_UPDATE:-}" ] && [ -x /usr/bin/systemctl ]; then
    systemctl try-restart packagekit.service >/dev/null 2>&1 || :
fi

%postun
if [ "$1" -eq 0 ] && [ -z "${TRANSACTIONAL_UPDATE:-}" ] && [ -x /usr/bin/systemctl ]; then
    systemctl try-restart packagekit.service >/dev/null 2>&1 || :
fi

%files
%dir %{_libdir}/packagekit-backend
%{_libdir}/packagekit-backend/libpk_backend_atropos.so
%dir %{_unitdir}/packagekit.service.d
%{_unitdir}/packagekit.service.d/atropos.conf
%dir %{_unitdir}/packagekit-offline-update.service.d
%{_unitdir}/packagekit-offline-update.service.d/atropos.conf
%config(noreplace) %{_sysconfdir}/xdg/discoverrc
%config(noreplace) %{_sysconfdir}/xdg/mimeapps.list
%{_tmpfilesdir}/atropos-swcatalog.conf
%{_tmpfilesdir}/atropos-packagekit-cache.conf

%changelog
