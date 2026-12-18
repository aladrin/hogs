%{!?_unitdir:%global _unitdir /usr/lib/systemd/system}
%{!?_modulesloaddir:%global _modulesloaddir /usr/lib/modules-load.d}

Name:           hogs
Version:        0.1.0
Release:        1%{?dist}
Summary:        Zero-allocation pre-kill Linux OOM process-map snapshotter and aggregator
License:        GPL-2.0-only
URL:            https://github.com/aladrin/hogs
Source0:        %{name}-%{version}.tar.gz

ExclusiveArch:  x86_64 aarch64
BuildRequires:  gcc
BuildRequires:  make
Requires:       %{name}-kmod = %{version}

%description
hogs captures the complete host process memory and context-switch map
synchronously in Ring 0 prior to Linux OOM SIGKILL delivery and oom_reaper
teardown, then drains and classifies the snapshot in Ring 3 via a pre-faulted,
mlockall-pinned C daemon (hogsd) with zero trigger-time heap allocations.

%package dkms
Summary:        DKMS kernel module for hogs
BuildArch:      noarch
Provides:       %{name}-kmod = %{version}
Requires:       dkms
Requires:       gcc
Requires:       make
Requires:       kernel-devel

%description dkms
Out-of-tree Linux kernel module source (hogs.ko) managed via DKMS for
pre-kill OOM process-table snapshotting across CONSTRAINT_MEMCG and global
CONSTRAINT_NONE events.

%package bench
Summary:        Deterministic and parallel chaos OOM benchmark suite for hogs
Requires:       %{name} = %{version}-%{release}
Requires:       python3
Requires:       systemd

%description bench
Validation and seeded parallel chaos harness (oom-chaos-worker,
test-oom-scenarios.sh, test-oom-chaos.sh) for benchmarking OOM process-map
capture across monolith, worker-pool, shmem-churn, hybrid-decoy, and
high-context-switch swarm workloads.

%prep
%setup -q

%build
%{__cc} %{?optflags}%{!?optflags:-O2 -g} -Wall -Wextra -std=gnu11 \
    -Iinclude -o daemon/hogsd daemon/hogsd.c
%{__cc} %{?optflags}%{!?optflags:-O2 -g} -Wall -Wextra -std=gnu11 \
    -o bench/oom-chaos-worker bench/oom-chaos-worker.c

%install
install -d -m 0755 %{buildroot}%{_sbindir}
install -m 0755 daemon/hogsd %{buildroot}%{_sbindir}/hogsd

install -d -m 0755 %{buildroot}%{_unitdir}
sed "s|@SBINDIR@|%{_sbindir}|g" packaging/hogsd.service \
    > %{buildroot}%{_unitdir}/hogsd.service
chmod 0644 %{buildroot}%{_unitdir}/hogsd.service

install -d -m 0755 %{buildroot}%{_modulesloaddir}
printf "hogs\n" > %{buildroot}%{_modulesloaddir}/hogs.conf
chmod 0644 %{buildroot}%{_modulesloaddir}/hogs.conf

install -d -m 0755 %{buildroot}%{_datadir}/hogs/examples
install -m 0755 examples/slurm-epilog-hogs.sh \
    %{buildroot}%{_datadir}/hogs/examples/slurm-epilog-hogs.sh

install -d -m 0755 %{buildroot}%{_localstatedir}/log/hogs

install -d -m 0755 %{buildroot}%{_usrsrc}/%{name}-%{version}/include
install -d -m 0755 %{buildroot}%{_usrsrc}/%{name}-%{version}/kernel
install -m 0644 dkms.conf %{buildroot}%{_usrsrc}/%{name}-%{version}/dkms.conf
install -m 0644 include/hogs_abi.h \
    %{buildroot}%{_usrsrc}/%{name}-%{version}/include/hogs_abi.h
install -m 0644 kernel/Kbuild \
    %{buildroot}%{_usrsrc}/%{name}-%{version}/kernel/Kbuild
install -m 0644 kernel/hogs.c \
    %{buildroot}%{_usrsrc}/%{name}-%{version}/kernel/hogs.c

install -d -m 0755 %{buildroot}%{_bindir}
install -m 0755 bench/oom-chaos-worker %{buildroot}%{_bindir}/oom-chaos-worker
install -m 0755 bench/test-oom-scenarios.sh %{buildroot}%{_bindir}/test-oom-scenarios.sh
install -m 0755 bench/test-oom-chaos.sh %{buildroot}%{_bindir}/test-oom-chaos.sh

%post
if [ $1 -eq 1 ] && [ -x /usr/bin/systemctl ]; then
    /usr/bin/systemctl daemon-reload >/dev/null 2>&1 || :
fi

%preun
if [ $1 -eq 0 ] && [ -x /usr/bin/systemctl ]; then
    /usr/bin/systemctl --no-reload disable --now hogsd.service >/dev/null 2>&1 || :
fi

%postun
if [ -x /usr/bin/systemctl ]; then
    /usr/bin/systemctl daemon-reload >/dev/null 2>&1 || :
    if [ $1 -ge 1 ]; then
        /usr/bin/systemctl try-restart hogsd.service >/dev/null 2>&1 || :
    fi
fi

%post dkms
if [ -x /usr/sbin/dkms ]; then
    /usr/sbin/dkms add -m %{name} -v %{version} --rpm_safe_upgrade >/dev/null 2>&1 || :
    /usr/sbin/dkms build -m %{name} -v %{version} >/dev/null 2>&1 || :
    /usr/sbin/dkms install -m %{name} -v %{version} >/dev/null 2>&1 || :
fi

%preun dkms
if [ $1 -eq 0 ] && [ -x /usr/sbin/dkms ]; then
    /usr/sbin/dkms remove -m %{name} -v %{version} --all --rpm_safe_upgrade >/dev/null 2>&1 || :
fi

%files
%license LICENSE
%doc README.md
%{_sbindir}/hogsd
%{_unitdir}/hogsd.service
%{_modulesloaddir}/hogs.conf
%dir %{_datadir}/hogs
%dir %{_datadir}/hogs/examples
%{_datadir}/hogs/examples/slurm-epilog-hogs.sh
%dir %{_localstatedir}/log/hogs

%files dkms
%license LICENSE
%{_usrsrc}/%{name}-%{version}

%files bench
%{_bindir}/oom-chaos-worker
%{_bindir}/test-oom-scenarios.sh
%{_bindir}/test-oom-chaos.sh

%changelog
* Fri Dec 18 2026 David Diggles <aladrin@gmail.com> - 0.1.0-1
- Initial 0.1.0 release of hogs.ko, hogsd, and chaos benchmark suite
