#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

swapoff -a
sed -i '/\sswap\s/s/^/#/' /etc/fstab

cat > /etc/sysctl.d/99-oom-test.conf << 'SYSCTL'
vm.oom_dump_tasks = 1
SYSCTL
sysctl --system >/dev/null

mkdir -p /etc/systemd/journald.conf.d
cat > /etc/systemd/journald.conf.d/99-no-ratelimit.conf << 'JOURNAL'
[Journal]
RateLimitIntervalSec=0
RateLimitBurst=0
JOURNAL
systemctl restart systemd-journald

KVER="$(uname -r)"
ARCH="$(uname -m)"

dnf install -y \
  gcc \
  make \
  elfutils-libelf-devel \
  openssl-devel \
  dwarves \
  perl \
  rpm-build \
  python3

if [[ ! -d "/usr/src/kernels/${KVER}" ]]; then
  if ! dnf install -y "kernel-devel-${KVER}"; then
    MINOR_TAG="$(printf '%s\n' "$KVER" | sed -n 's/.*\.el9_\([0-9][0-9]*\).*/9.\1/p')"
    MINOR_TAG="${MINOR_TAG:-9.6}"
    VAULT_RPM="https://dl.rockylinux.org/vault/rocky/${MINOR_TAG}/AppStream/${ARCH}/os/Packages/k/kernel-devel-${KVER}.rpm"
    dnf install -y "$VAULT_RPM"
  fi
fi

ln -sfn "/usr/src/kernels/${KVER}" "/lib/modules/${KVER}/build"

if [[ ! -d /tmp/hogs-src ]]; then
  echo "[!] Missing /tmp/hogs-src upload directory" >&2
  exit 1
fi

rm -rf /usr/local/src/hogs
mkdir -p /usr/local/src/hogs /var/log/hogs
cp -a /tmp/hogs-src/. /usr/local/src/hogs/
rm -rf /tmp/hogs-src

systemctl disable --now oom-watchd.service 2>/dev/null || true
systemctl stop hogsd.service 2>/dev/null || true
rmmod hogs 2>/dev/null || true

make -C /usr/local/src/hogs KVER="${KVER}" clean
make -C /usr/local/src/hogs KVER="${KVER}" all
make -C /usr/local/src/hogs KVER="${KVER}" install install-bench

depmod -a "${KVER}"
modprobe hogs

systemctl daemon-reload
systemctl enable --now hogsd.service
systemctl is-active hogsd.service
