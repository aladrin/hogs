#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
  exec sudo "$0" "$@"
fi

SKIP_GLOBAL=0
if [[ "${1:-}" == "--skip-global" ]]; then
  SKIP_GLOBAL=1
fi

DUMP_DIR="${HOGS_DUMP_DIR:-/var/log/hogs}"

WORKER_BIN="$(command -v oom-chaos-worker 2>/dev/null || true)"
if [[ -z "$WORKER_BIN" && -x /usr/local/bin/oom-chaos-worker ]]; then
  WORKER_BIN="/usr/local/bin/oom-chaos-worker"
elif [[ -z "$WORKER_BIN" && -x /usr/bin/oom-chaos-worker ]]; then
  WORKER_BIN="/usr/bin/oom-chaos-worker"
fi
if [[ -z "$WORKER_BIN" || ! -x "$WORKER_BIN" ]]; then
  echo "[!] FAIL: oom-chaos-worker binary not found in PATH" >&2
  exit 1
fi

echo "=== [1/4] Collector & Kernel Module Footprint Audit ==="
if [[ ! -c /dev/hogs ]]; then
  echo "[!] FAIL: /dev/hogs character device missing" >&2
  exit 1
fi
if ! systemctl is-active --quiet hogsd.service; then
  echo "[!] FAIL: hogsd.service is not active" >&2
  systemctl status --no-pager hogsd.service >&2 || true
  exit 1
fi
HOGSD_PID=$(systemctl show -p MainPID --value hogsd.service)
VMRSS=$(awk '/^VmRSS:/ {print $2}' "/proc/${HOGSD_PID}/status")
VMLCK=$(awk '/^VmLck:/ {print $2}' "/proc/${HOGSD_PID}/status")
PAGESZ=$(getconf PAGESIZE 2>/dev/null || echo 4096)
RSS_BUDGET_KIB=5120
if [[ "$PAGESZ" -gt 4096 ]]; then
  RSS_BUDGET_KIB=16384
fi
echo "[+] hogsd active (PID=${HOGSD_PID}, VmRSS=${VMRSS} KiB, VmLck=${VMLCK} KiB, budget=${RSS_BUDGET_KIB} KiB)"
if [[ "$VMLCK" -le 0 ]]; then
  echo "[!] FAIL: hogsd VmLck is 0 KiB (mlockall not effective)" >&2
  exit 1
fi
if [[ "$VMRSS" -ge "$RSS_BUDGET_KIB" ]]; then
  echo "[!] FAIL: hogsd VmRSS (${VMRSS} KiB) exceeds ${RSS_BUDGET_KIB} KiB budget" >&2
  exit 1
fi

echo "=== [2/4] Scenario A: Deterministic Single Monolith OOM (CONSTRAINT_MEMCG, MemoryMax=128M) ==="
find "$DUMP_DIR" -maxdepth 1 -type f -name 'oom-*.txt' | sort > /tmp/scen-a-before.list
set +e
systemd-run --wait --collect --quiet \
  -p MemoryAccounting=yes \
  -p MemoryMax=128M \
  -p MemorySwapMax=0 \
  -p OOMPolicy=stop \
  "$WORKER_BIN" \
    --lane-id monoA \
    --archetype MONOLITH \
    --mem-max-mib 128 \
    --workers 1 \
    --oom-policy stop \
    --oom-group 0 || true
set -e
sleep 0.4
find "$DUMP_DIR" -maxdepth 1 -type f -name 'oom-*.txt' | sort > /tmp/scen-a-after.list
DUMP_A=$(comm -13 /tmp/scen-a-before.list /tmp/scen-a-after.list | tail -n 1)
if [[ -z "$DUMP_A" ]]; then
  echo "[!] FAIL: No dump written for Scenario A" >&2
  exit 1
fi
VIC_A=$(awk '/^trigger_victim_pid:/ {print $2}' "$DUMP_A")
CLS_A=$(awk '/^classification:/ {print $2}' "$DUMP_A")
VIC_RSS_A=$(awk -v p="$VIC_A" '$1 == p && $5 == "VICTIM" {print $9}' "$DUMP_A")
echo "[+] Scenario A Dump: $DUMP_A | victim_pid=${VIC_A} | victim_rss=${VIC_RSS_A:-0} KiB | class=${CLS_A}"
if [[ "$CLS_A" != "SINGLE_MONOLITH" || "${VIC_RSS_A:-0}" -lt 90000 ]]; then
  echo "[!] FAIL: Scenario A pre-kill monolith assertion failed" >&2
  exit 1
fi

echo "=== [3/4] Scenario B: Deterministic Context-Switching Swarm OOM (CONSTRAINT_MEMCG, 32 workers, MemoryMax=128M) ==="
find "$DUMP_DIR" -maxdepth 1 -type f -name 'oom-*.txt' | sort > /tmp/scen-b-before.list
set +e
systemd-run --wait --collect --quiet \
  -p MemoryAccounting=yes \
  -p MemoryMax=128M \
  -p MemorySwapMax=0 \
  -p OOMPolicy=stop \
  "$WORKER_BIN" \
    --lane-id swrmB \
    --archetype CSW_SWARM \
    --mem-max-mib 128 \
    --workers 32 \
    --csw-rounds 750 \
    --oom-policy stop \
    --oom-group 0 || true
set -e
sleep 0.4
find "$DUMP_DIR" -maxdepth 1 -type f -name 'oom-*.txt' | sort > /tmp/scen-b-after.list
DUMP_B=$(comm -13 /tmp/scen-b-before.list /tmp/scen-b-after.list | tail -n 1)
if [[ -z "$DUMP_B" ]]; then
  echo "[!] FAIL: No dump written for Scenario B" >&2
  exit 1
fi
CLS_B=$(awk '/^classification:/ {print $2}' "$DUMP_B")
SWRM_CNT=$(awk '$17 == "swrmB-swarm" {c++} END {print c+0}' "$DUMP_B")
echo "[+] Scenario B Dump: $DUMP_B | captured_swarm_workers=${SWRM_CNT}/32 | class=${CLS_B}"
if [[ "$CLS_B" != "CONTEXT_SWITCHING_SWARM" || "$SWRM_CNT" -ne 32 ]]; then
  echo "[!] FAIL: Scenario B pre-kill swarm assertion failed" >&2
  exit 1
fi

if [[ "$SKIP_GLOBAL" -eq 1 ]]; then
  echo "=== [4/4] Scenario C: Skipped (--skip-global) ==="
  echo "[+] DETERMINISTIC MEMCG ACCEPTANCE CHECKS PASSED"
  exit 0
fi

echo "=== [4/4] Scenario C: Deterministic Global Host OOM (CONSTRAINT_NONE, Unconstrained Host RAM) ==="
MEM_TOTAL_KIB=$(awk '/^MemTotal:/ {print $2}' /proc/meminfo)
MIN_GLOBAL_VIC_KIB=$(( MEM_TOTAL_KIB / 3 ))

find "$DUMP_DIR" -maxdepth 1 -type f -name 'oom-*.txt' | sort > /tmp/scen-c-before.list
set +e
systemd-run --wait --collect --quiet \
  -p OOMScoreAdjust=800 \
  /usr/bin/python3 -c '
with open("/proc/self/oom_score_adj", "w") as fh:
    fh.write("800\n")
chunks = []
step = 4 * 1024 * 1024
while True:
    chunks.append(b"Z" * step)
' >/dev/null 2>&1 || true
set -e
sleep 0.5
find "$DUMP_DIR" -maxdepth 1 -type f -name 'oom-*.txt' | sort > /tmp/scen-c-after.list
DUMP_C=$(comm -13 /tmp/scen-c-before.list /tmp/scen-c-after.list | tail -n 1)
if [[ -z "$DUMP_C" ]]; then
  echo "[!] FAIL: No dump written for Scenario C (global CONSTRAINT_NONE)" >&2
  exit 1
fi
CONST_C=$(awk '/^oom_constraint:/ {print $2}' "$DUMP_C")
VIC_C=$(awk '/^trigger_victim_pid:/ {print $2}' "$DUMP_C")
CLS_C=$(awk '/^classification:/ {print $2}' "$DUMP_C")
DROP_C=$(awk '/^ring_dropped_events:/ {print $2}' "$DUMP_C")
R0_C=$(awk '/^ring0_capture_us:/ {print $2}' "$DUMP_C")
DRAIN_C=$(awk '/^end_to_end_drain_us:/ {print $2}' "$DUMP_C")
VIC_RSS_C=$(awk -v p="$VIC_C" '$1 == p && $5 == "VICTIM" {print $9}' "$DUMP_C")
echo "[+] Scenario C Dump: $DUMP_C | constraint=${CONST_C} | victim_pid=${VIC_C} | victim_rss=${VIC_RSS_C:-0} KiB | class=${CLS_C} | r0_us=${R0_C} | drain_us=${DRAIN_C}"

if [[ "$CONST_C" != "CONSTRAINT_NONE" || "$CLS_C" != "SINGLE_MONOLITH" || "${VIC_RSS_C:-0}" -lt "$MIN_GLOBAL_VIC_KIB" || "${DROP_C:-1}" -ne 0 ]]; then
  echo "[!] FAIL: Scenario C global host OOM assertion failed" >&2
  head -n 30 "$DUMP_C" >&2 || true
  exit 1
fi
systemctl is-active --quiet hogsd.service
systemctl is-active --quiet sshd.service

echo ""
echo "--- Sample Header & Aggregation from Global Host OOM ($DUMP_C) ---"
head -n 36 "$DUMP_C"
echo "[+] ALL 4 DETERMINISTIC ACCEPTANCE CHECKS PASSED (MEMCG + GLOBAL HOST OOM)"
