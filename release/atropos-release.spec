#
# spec file for package AtropOS-release
#
# Rewritten from the 20260608 AtropOS-release package. The os-release
# shape follows current Kalpa/Tumbleweed: a date VERSION_ID, CPE 2.3,
# and /etc/os-release as a symlink into /usr.

Name:           AtropOS-release
Version:        20261020
Release:        11
Summary:        AtropOS
License:        GPL-2.0-or-later
Group:          System/Fhs
URL:            https://github.com/ahjolinna/AtropOS-Linux
Source1:        LICENSE
Source2:        gpg-pubkey-home-ahjolinna.asc
Source3:        atropos.repo
Source4:        com.github.atropos.metainfo.xml
Source5:        atropos-dup.conf
# The AtropOS crown (products/AtropOS.svg, GPL-2.0-only) for
# distribution-logos-AtropOS.
Source6:        AtropOS-logo.svg
Source7:        AtropOS-logo-symbolic.svg
Source8:        AtropOS-logo-touch.svg
# The PNG and ICO copies that every distribution-logos flavour ships.
BuildRequires:  icoutils
BuildRequires:  rsvg-convert
Conflicts:      distribution-release
Provides:       distribution-release
Provides:       suse-release = %{version}-%{release}
Provides:       suse-release-oss = %{version}-%{release}
# zypp keeps this product current with dup, not up (boo#1061384)
Provides:       product-update() = dup
Suggests:       distribution-logos-AtropOS

%description
AtropOS is a rolling immutable Plasma desktop. The base system is
read-only and updates atomically. Applications come from Flatpak.

%package -n distribution-logos-AtropOS
Summary:        AtropOS logos for distributor-logo
License:        GPL-2.0-only
BuildArch:      noarch
# The flavour scheme of distribution-logos-openSUSE-*: one flavour fills
# /usr/share/pixmaps/distribution-logos, and distribution-logos-openSUSE-icons
# links distributor-logo and distributor-logo-symbolic to it. Those icons
# are the logo in About this System and wherever Plasma shows the
# distribution. AtropOS used the MicroOS flavour until this package.
Provides:       distribution-logos
Conflicts:      distribution-logos
Obsoletes:      distribution-logos
# A replacement needs Obsoletes, or a non-interactive dup stops at the
# conflict with the installed flavour.
Obsoletes:      distribution-logos-openSUSE-MicroOS

%description -n distribution-logos-AtropOS
The AtropOS crown as the distribution logo: About this System and
anything else that shows distributor-logo or distributor-logo-symbolic
show AtropOS instead of openSUSE MicroOS. The inline and dual-branding
logos are the crown too, as AtropOS has no wordmark.

%prep

%build
for size in 16 32 48; do
    rsvg-convert -w $size -h $size -o favicon-$size.png %{SOURCE6}
done
icotool -c -o favicon.ico favicon-16.png favicon-32.png favicon-48.png
rsvg-convert -w 180 -h 180 -o apple-touch-icon.png %{SOURCE8}
rsvg-convert -w 128 -h 128 -o light-inline.png %{SOURCE6}

%install
mkdir -p %{buildroot}%{_prefix}/lib/issue.d
mkdir -p %{buildroot}%_defaultlicensedir/%{name}
mkdir -p %{buildroot}%_defaultlicensedir/product/base

printf 'Welcome to AtropOS %s - Kernel \\r (\\l).\n\n' '%{version}' \
    > %{buildroot}%{_prefix}/lib/issue.d/10-AtropOS.issue
printf '\n' > %{buildroot}%{_prefix}/lib/issue.d/90-AtropOS.issue

install -m 0644 %{SOURCE1} %{buildroot}%_defaultlicensedir/%{name}/LICENSE
install -m 0644 %{SOURCE1} %{buildroot}%_defaultlicensedir/product/base/license.txt

# VERSION is informative only on a rolling system, so it is omitted.
cat > %{buildroot}%{_prefix}/lib/os-release <<EOF
NAME="AtropOS"
ID="atropos"
ID_LIKE="suse opensuse opensuse-slowroll opensuse-tumbleweed opensuse-microos opensuse-kalpa"
VERSION_ID="%{version}"
PRETTY_NAME="AtropOS"
ANSI_COLOR="0;32"
# CPE 2.3
CPE_NAME="cpe:2.3:o:atropos:atropos:%{version}:*:*:*:*:*:*:*"
# CPE 2.2
#CPE_NAME="cpe:/o:atropos:atropos:%{version}"
BUG_REPORT_URL="https://github.com/ahjolinna/AtropOS-Linux/issues"
SUPPORT_URL="https://github.com/ahjolinna/AtropOS-Linux"
HOME_URL="https://github.com/ahjolinna/AtropOS-Linux"
DOCUMENTATION_URL="https://github.com/ahjolinna/AtropOS-Linux"
LOGO="distributor-logo"
EOF
mkdir -p %{buildroot}%{_sysconfdir}
ln -s ..%{_prefix}/lib/os-release %{buildroot}%{_sysconfdir}/os-release

install -D -m 0644 %{SOURCE2} %{buildroot}%{_prefix}/lib/rpm/gnupg/keys/gpg-pubkey-home-ahjolinna.asc
install -D -m 0644 %{SOURCE3} %{buildroot}%{_sysconfdir}/zypp/repos.d/atropos.repo
# Discover reverses the HOME_URL host and appends ID.
# github.com plus ID=atropos is com.github.atropos. The repository path is not part of that id.
# The release version matches VERSION_ID so Discover does not offer an upgrade.
install -D -m 0644 %{SOURCE4} %{buildroot}%{_datadir}/metainfo/com.github.atropos.metainfo.xml
# Vendor changes are allowed in dup. libzypp merges /usr/etc/zypp/zypp.conf.d
# under /etc/zypp/zypp.conf.d, so an admin can still override it.
install -D -m 0644 %{SOURCE5} %{buildroot}%{_prefix}%{_sysconfdir}/zypp/zypp.conf.d/atropos-dup.conf

logos=%{buildroot}%{_datadir}/pixmaps/distribution-logos
install -D -m 0644 %{SOURCE6} $logos/square-hicolor.svg
install -D -m 0644 %{SOURCE7} $logos/square-symbolic.svg
install -D -m 0644 %{SOURCE6} $logos/light-inline.svg
install -D -m 0644 %{SOURCE6} $logos/light-dual-branding.svg
install -D -m 0644 %{SOURCE8} $logos/apple-touch-icon.svg
install -D -m 0644 apple-touch-icon.png $logos/apple-touch-icon.png
install -D -m 0644 light-inline.png $logos/light-inline.png
install -D -m 0644 favicon.ico $logos/favicon.ico

%post
# Agama imports this file itself. The installed system uses the rpm keyring.
rpm --import %{_prefix}/lib/rpm/gnupg/keys/gpg-pubkey-home-ahjolinna.asc || :

%files
%defattr(644,root,root,755)
%dir %_defaultlicensedir/%{name}
%license %_defaultlicensedir/%{name}/LICENSE
%dir %_defaultlicensedir/product
%dir %_defaultlicensedir/product/base
%_defaultlicensedir/product/base/license.txt
%{_sysconfdir}/os-release
%{_prefix}/lib/os-release
%dir %{_prefix}/lib/issue.d
%{_prefix}/lib/issue.d/*-AtropOS.issue
# rpm and libzypp own these directories when they are installed. The OBS
# build root for this package does not, so own them here too.
%dir %{_prefix}/lib/rpm
%dir %{_prefix}/lib/rpm/gnupg
%dir %{_prefix}/lib/rpm/gnupg/keys
%{_prefix}/lib/rpm/gnupg/keys/gpg-pubkey-home-ahjolinna.asc
%dir %{_sysconfdir}/zypp
%dir %{_sysconfdir}/zypp/repos.d
%config(noreplace) %{_sysconfdir}/zypp/repos.d/atropos.repo
# libzypp owns these on an installed system. The OBS build root does not.
%dir %{_prefix}%{_sysconfdir}
%dir %{_prefix}%{_sysconfdir}/zypp
%dir %{_prefix}%{_sysconfdir}/zypp/zypp.conf.d
%{_prefix}%{_sysconfdir}/zypp/zypp.conf.d/atropos-dup.conf
# appstream may own this directory. The OBS build root for this package
# does not, so own it here too.
%dir %{_datadir}/metainfo
%{_datadir}/metainfo/com.github.atropos.metainfo.xml

%files -n distribution-logos-AtropOS
%defattr(644,root,root,755)
# filesystem owns /usr/share/pixmaps as mode 0555. A different mode is
# a file conflict, and a conflict makes transactional-update discard
# the snapshot.
%dir %attr(0555,root,root) %{_datadir}/pixmaps
%dir %{_datadir}/pixmaps/distribution-logos
%{_datadir}/pixmaps/distribution-logos/*

%changelog
