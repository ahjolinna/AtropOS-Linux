#
# spec file for package atropos-check
#
# Boot-time and on-demand check for an installed AtropOS system.
# The source-tree check stays in scripts/validate-configs.sh.

Name:           atropos-check
Version:        0.1.0
Release:        14
Summary:        Check and repair an installed AtropOS system
License:        MIT AND Apache-2.0
Group:          System/Base
URL:            https://github.com/ahjolinna/AtropOS-Linux
BuildArch:      noarch
BuildRequires:  systemd-rpm-macros
Source0:        atropos-check
Source1:        atropos-check.service
Source2:        81-atropos-check.preset
Source3:        atropos-check-eac
Source4:        atropos-collect-logs
Requires:       systemd
Requires:       mokutil
Requires:       openssl
Requires:       sbsigntools
Requires:       tpm2.0-tools
# TPM2 disk unlock check and its guided repair
Requires:       cryptsetup
Requires:       jq
# atropos-collect-logs
Requires:       sudo
Requires:       tar
Requires:       zstd

%description
Reports whether an installed AtropOS system still matches the Kalpa and
Slowroll layout: the btrfs root, the boot command line, the PackageKit
backend, Discover, Baloo, and the systemd policy. The boot service repairs
only writable /etc drift, and the permissions of the TPM2 policy that
AtropOS Hub reads. It does not remount disks, rewrite fstab, rewrite
boot entries, or change the display manager. When TPM2 disk unlock
stops working, for example after a BIOS update, it names what changed,
and an interactive atropos-check --fix re-seals the disk key after asking
for the recovery PIN or the disk passphrase. atropos-check eac reports
Easy Anti-Cheat Linux v2 readiness and changes nothing.
atropos-collect-logs saves the logs and system information a bug report
needs into one archive in the home folder.

%prep

%build

%install
install -D -m 0755 %{SOURCE0} %{buildroot}%{_sbindir}/atropos-check
install -D -m 0755 %{SOURCE3} %{buildroot}%{_sbindir}/atropos-check-eac
install -D -m 0755 %{SOURCE4} %{buildroot}%{_bindir}/atropos-collect-logs
install -D -m 0644 %{SOURCE1} %{buildroot}%{_unitdir}/atropos-check.service
install -D -m 0644 %{SOURCE2} %{buildroot}%{_prefix}/lib/systemd/system-preset/81-atropos-check.preset

%pre
%service_add_pre atropos-check.service

%post
%service_add_post atropos-check.service

%preun
%service_del_preun atropos-check.service

%postun
%service_del_postun atropos-check.service

%files
%{_sbindir}/atropos-check
%{_sbindir}/atropos-check-eac
%{_bindir}/atropos-collect-logs
%{_unitdir}/atropos-check.service
%{_prefix}/lib/systemd/system-preset/81-atropos-check.preset

%changelog
