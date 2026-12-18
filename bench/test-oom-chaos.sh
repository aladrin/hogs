#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
  exec sudo "$0" "$@"
fi

WAVES=3
PARALLEL=4
SEED=""
WAVE_BUDGET_MIB=480
WIDE=0
DUMP_DIR="${HOGS_DUMP_DIR:-/var/log/hogs}"

usage() {
  cat << 'USAGE'
Usage: test-oom-chaos.sh [options]
  --waves <N>            Number of sequential parallel waves (default: 3)
  --parallel <P>         Concurrent cgroup OOM lanes per wave (default: 4)
  --seed <S>             Deterministic PRNG seed (default: random 31-bit integer)
  --wave-budget-mib <M>  Aggregate concurrent lane MemoryMax per wave (default: 480)
  --wide                 Emit wide 134-column report instead of standard 80x24 layout
  -h, --help             Show this help
USAGE
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --waves)
      WAVES="$2"
      shift 2
      ;;
    --parallel)
      PARALLEL="$2"
      shift 2
      ;;
    --seed)
      SEED="$2"
      shift 2
      ;;
    --wave-budget-mib)
      WAVE_BUDGET_MIB="$2"
      shift 2
      ;;
    --wide)
      WIDE=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "[!] Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [[ -z "$SEED" ]]; then
  SEED=$(od -An -N4 -tu4 /dev/urandom | tr -d ' ')
  SEED=$(( SEED % 2147483647 ))
  [[ "$SEED" -le 0 ]] && SEED=424242
fi

WORKER_BIN="$(command -v oom-chaos-worker 2>/dev/null || true)"
if [[ -z "$WORKER_BIN" && -x /usr/local/bin/oom-chaos-worker ]]; then
  WORKER_BIN="/usr/local/bin/oom-chaos-worker"
elif [[ -z "$WORKER_BIN" && -x /usr/bin/oom-chaos-worker ]]; then
  WORKER_BIN="/usr/bin/oom-chaos-worker"
fi
if [[ -z "$WORKER_BIN" || ! -x "$WORKER_BIN" ]]; then
  echo "[!] Missing oom-chaos-worker binary in PATH." >&2
  exit 1
fi

MEM_TOTAL_KIB=$(awk '/^MemTotal:/ {print $2}' /proc/meminfo)
MEM_TOTAL_MIB=$(( MEM_TOTAL_KIB / 1024 ))
MAX_SAFE_BUDGET=$(( MEM_TOTAL_MIB - 540 ))
if [[ "$MAX_SAFE_BUDGET" -lt 256 ]]; then
  MAX_SAFE_BUDGET=256
fi
if [[ "$WAVE_BUDGET_MIB" -gt "$MAX_SAFE_BUDGET" ]]; then
  if [[ "$WIDE" -eq 1 ]]; then
    echo "[*] Clamping --wave-budget-mib from ${WAVE_BUDGET_MIB}M to ${MAX_SAFE_BUDGET}M to protect host slice."
  fi
  WAVE_BUDGET_MIB="$MAX_SAFE_BUDGET"
fi

MIN_FLOOR=$(( PARALLEL * 56 ))
if [[ "$WAVE_BUDGET_MIB" -lt "$MIN_FLOOR" ]]; then
  if [[ "$MIN_FLOOR" -le "$MAX_SAFE_BUDGET" ]]; then
    WAVE_BUDGET_MIB="$MIN_FLOOR"
  else
    echo "[!] --parallel ${PARALLEL} exceeds safe guest memory budget (${MAX_SAFE_BUDGET} MiB)." >&2
    exit 1
  fi
fi

SLICE_MAX_MIB=$(( WAVE_BUDGET_MIB + 140 ))
if [[ "$SLICE_MAX_MIB" -gt $(( MEM_TOTAL_MIB - 400 )) ]]; then
  SLICE_MAX_MIB=$(( MEM_TOTAL_MIB - 400 ))
fi

mkdir -p /run/systemd/system "$DUMP_DIR" /run/oom-chaos
find /run/oom-chaos -mindepth 1 -maxdepth 1 -type d -name 'run-*' -mmin +30 -exec rm -rf {} + 2>/dev/null || true

cat > /run/systemd/system/oom-chaos.slice << SLICE
[Unit]
Description=Bounded Umbrella Slice for Parallel Chaos OOM Harness

[Slice]
MemoryAccounting=yes
MemoryMax=${SLICE_MAX_MIB}M
MemorySwapMax=0
SLICE

systemctl daemon-reload
systemctl start oom-chaos.slice

RUN_STAMP=$(date -u +%Y%m%dT%H%M%SZ)
RUN_DIR="/run/oom-chaos/run-${RUN_STAMP}-seed${SEED}"
mkdir -p "$RUN_DIR"
ln -sfn "$RUN_DIR" /run/oom-chaos/latest

PLAN_FILE="${RUN_DIR}/plan.tsv"
python3 - "$WAVES" "$PARALLEL" "$SEED" "$WAVE_BUDGET_MIB" "$PLAN_FILE" << 'PYPLAN'
import random
import sys

waves = int(sys.argv[1])
parallel = int(sys.argv[2])
seed = int(sys.argv[3])
budget = int(sys.argv[4])
plan_path = sys.argv[5]

rng = random.Random(seed)

archetypes = [
    "MONOLITH",
    "MEDIUM_POOL",
    "CSW_SWARM",
    "HYBRID_DECOY",
    "SHMEM_CHURN",
]
modes = [
    ("continue", 0),
    ("stop", 0),
    ("stop", 1),
]

total_slots = waves * parallel
arch_deck = []
while len(arch_deck) < total_slots:
    block = list(archetypes)
    rng.shuffle(block)
    arch_deck.extend(block)
arch_deck = arch_deck[:total_slots]
rng.shuffle(arch_deck)

mode_deck = []
while len(mode_deck) < total_slots:
    block = list(modes)
    rng.shuffle(block)
    mode_deck.extend(block)
mode_deck = mode_deck[:total_slots]
rng.shuffle(mode_deck)

rows = []
idx = 0
for w in range(1, waves + 1):
    raw_weights = []
    lane_specs = []
    for l in range(1, parallel + 1):
        arch = arch_deck[idx]
        pol, grp = mode_deck[idx]
        idx += 1
        if arch == "MONOLITH":
            wt = rng.uniform(0.8, 1.5)
            workers = 1
            csw = 0
        elif arch == "MEDIUM_POOL":
            wt = rng.uniform(0.9, 1.4)
            workers = rng.randint(4, 8)
            csw = rng.randint(60, 140)
        elif arch == "CSW_SWARM":
            wt = rng.uniform(1.0, 1.5)
            workers = rng.randrange(24, 42, 2)
            csw = rng.randint(450, 900)
        elif arch == "HYBRID_DECOY":
            wt = rng.uniform(1.1, 1.6)
            workers = 1 + rng.randrange(22, 36, 2)
            csw = rng.randint(450, 900)
        else:
            wt = rng.uniform(0.9, 1.4)
            workers = rng.randint(8, 14)
            csw = rng.randint(100, 220)
        jitter = rng.randint(0, 220)
        raw_weights.append(wt)
        lane_specs.append((l, arch, workers, pol, grp, csw, jitter))

    floor_mib = 56
    rem_budget = max(0, budget - parallel * floor_mib)
    w_sum = sum(raw_weights)
    for wt, spec in zip(raw_weights, lane_specs):
        l, arch, workers, pol, grp, csw, jitter = spec
        mem_mib = floor_mib + int((rem_budget * wt) / w_sum)
        mem_mib = max(floor_mib, min(176, mem_mib))
        lane_id = f"w{w}l{l}"
        rows.append(
            f"{w}\t{l}\t{lane_id}\t{arch}\t{mem_mib}\t{workers}\t{pol}\t{grp}\t{csw}\t{jitter}"
        )

with open(plan_path, "w", encoding="utf-8") as fh:
    for r in rows:
        fh.write(r + "\n")
PYPLAN

COLLECTOR_NAME="none"
if systemctl is-active --quiet hogsd.service 2>/dev/null; then
  COLLECTOR_NAME="hogsd.service"
elif systemctl is-active --quiet oom-watchd.service 2>/dev/null; then
  COLLECTOR_NAME="oom-watchd.service"
fi

if [[ "$WIDE" -eq 1 ]]; then
  echo "=========================================================================================="
  echo " CHAOS OOM BENCHMARK | waves=${WAVES} parallel=${PARALLEL} budget=${WAVE_BUDGET_MIB}MiB seed=${SEED}"
  echo " Active collector: ${COLLECTOR_NAME} | Run workspace: ${RUN_DIR}"
  echo "=========================================================================================="
fi

for (( w = 1; w <= WAVES; w++ )); do
  if [[ "$WIDE" -eq 1 ]]; then
    echo "[*] Wave ${w}/${WAVES}: launching ${PARALLEL} parallel chaos lanes..."
  elif [[ -t 1 ]]; then
    printf '\r\033[2K[*] Wave %d/%d: launching %d parallel chaos lanes (seed=%s)...' \
      "$w" "$WAVES" "$PARALLEL" "$SEED"
  fi
  find "$DUMP_DIR" -maxdepth 1 -type f -name 'oom-*.txt' | sort > "${RUN_DIR}/wave-${w}-before.list"

  CURSOR=$(journalctl -k -n 1 --show-cursor 2>/dev/null | awk '/^-- cursor: / {print substr($0, 12)}' | tail -n 1 || true)
  GO_FILE="${RUN_DIR}/wave-${w}.go"
  rm -f "$GO_FILE"

  declare -a WAVE_PIDS=()
  declare -a WAVE_MANIFESTS=()

  while IFS=$'\t' read -r rw rl lane_id arch mem_mib workers pol grp csw jitter; do
    [[ "$rw" -ne "$w" ]] && continue
    manifest="${RUN_DIR}/${lane_id}.manifest"
    WAVE_MANIFESTS+=("$manifest")
    unit_name="oom-chaos-${RUN_STAMP}-${lane_id}"

    (
      set +e
      timeout 25s systemd-run \
        --unit="$unit_name" \
        --slice=oom-chaos.slice \
        --wait \
        --collect \
        --quiet \
        -p MemoryAccounting=yes \
        -p "MemoryMax=${mem_mib}M" \
        -p MemorySwapMax=0 \
        -p "OOMPolicy=${pol}" \
        -p KillMode=control-group \
        -p TimeoutStopSec=5s \
        "$WORKER_BIN" \
          --lane-id "$lane_id" \
          --wave "$rw" \
          --lane "$rl" \
          --archetype "$arch" \
          --mem-max-mib "$mem_mib" \
          --workers "$workers" \
          --oom-policy "$pol" \
          --oom-group "$grp" \
          --csw-rounds "$csw" \
          --jitter-ms "$jitter" \
          --manifest "$manifest" \
          --go-file "$GO_FILE" >/dev/null 2>&1
      exit 0
    ) &
    WAVE_PIDS+=("$!")
  done < "$PLAN_FILE"

  for (( tick = 0; tick < 200; tick++ )); do
    ready_cnt=0
    for mf in "${WAVE_MANIFESTS[@]}"; do
      [[ -f "$mf" ]] && ready_cnt=$(( ready_cnt + 1 ))
    done
    if [[ "$ready_cnt" -ge "${#WAVE_MANIFESTS[@]}" ]]; then
      break
    fi
    sleep 0.02
  done

  touch "$GO_FILE"

  for bg_pid in "${WAVE_PIDS[@]}"; do
    wait "$bg_pid" || true
  done

  sleep 0.35
  prev_cnt=$(find "$DUMP_DIR" -maxdepth 1 -type f -name 'oom-*.txt' | wc -l)
  stable_ticks=0
  for (( drain = 0; drain < 20; drain++ )); do
    sleep 0.20
    cur_cnt=$(find "$DUMP_DIR" -maxdepth 1 -type f -name 'oom-*.txt' | wc -l)
    if [[ "$cur_cnt" -eq "$prev_cnt" ]]; then
      stable_ticks=$(( stable_ticks + 1 ))
      [[ "$stable_ticks" -ge 2 ]] && break
    else
      stable_ticks=0
      prev_cnt="$cur_cnt"
    fi
  done

  find "$DUMP_DIR" -maxdepth 1 -type f -name 'oom-*.txt' | sort > "${RUN_DIR}/wave-${w}-after.list"
  comm -13 "${RUN_DIR}/wave-${w}-before.list" "${RUN_DIR}/wave-${w}-after.list" > "${RUN_DIR}/wave-${w}-dumps.list"

  if [[ -n "$CURSOR" ]]; then
    journalctl -k -o json --after-cursor="$CURSOR" > "${RUN_DIR}/wave-${w}-journal.jsonl" 2>/dev/null || true
  else
    journalctl -k -o json -n 500 > "${RUN_DIR}/wave-${w}-journal.jsonl" 2>/dev/null || true
  fi
done

if [[ "$WIDE" -eq 0 && -t 1 ]]; then
  printf '\r\033[2K'
fi

REPORT_TSV="${DUMP_DIR}/chaos-report-${RUN_STAMP}-seed${SEED}.tsv"

python3 - "$RUN_DIR" "$WAVES" "$PARALLEL" "$SEED" "$REPORT_TSV" "$COLLECTOR_NAME" "$WIDE" << 'PYAUDIT'
from datetime import datetime
import glob
import json
import os
import re
import subprocess
import sys

run_dir = sys.argv[1]
waves = int(sys.argv[2])
parallel = int(sys.argv[3])
seed = int(sys.argv[4])
report_tsv = sys.argv[5]
collector_service = sys.argv[6]
wide_mode = int(sys.argv[7]) == 1

RE_KILLED = re.compile(
    r"Killed process\s+(\d+)\s+\(([^)]+)\)"
    r"(?:.*?total-vm:(\d+)kB)?(?:.*?anon-rss:(\d+)kB)?"
    r"(?:.*?file-rss:(\d+)kB)?(?:.*?shmem-rss:(\d+)kB)?"
)


def inspect_collector(unit_name: str) -> dict:
    info = {"service": unit_name, "pid": 0, "rss_kib": 0, "vsz_kib": 0, "lck_kib": 0}
    if unit_name == "none":
        return info
    try:
        out = subprocess.check_output(
            ["systemctl", "show", "-p", "MainPID", "--value", unit_name],
            text=True,
        ).strip()
        pid = int(out)
    except Exception:
        return info
    if pid <= 0:
        return info
    info["pid"] = pid
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8") as fh:
            for ln in fh:
                if ln.startswith("VmRSS:"):
                    info["rss_kib"] = int(ln.split()[1])
                elif ln.startswith("VmSize:"):
                    info["vsz_kib"] = int(ln.split()[1])
                elif ln.startswith("VmLck:"):
                    info["lck_kib"] = int(ln.split()[1])
    except OSError:
        pass
    return info


def parse_manifest(path: str) -> dict:
    data = {}
    with open(path, "r", encoding="utf-8") as fh:
        for ln in fh:
            ln = ln.strip()
            if "=" not in ln:
                continue
            k, v = ln.split("=", 1)
            data[k] = v
    pids = []
    if data.get("worker_pids"):
        pids = [int(x) for x in data["worker_pids"].split(",") if x.strip()]
    data["worker_pid_list"] = pids
    data["supervisor_pid_int"] = int(data.get("supervisor_pid", "0"))
    return data


def parse_dump(path: str) -> dict:
    res = {
        "path": path,
        "header_utc_us": None,
        "mtime_us": int(os.stat(path).st_mtime_ns // 1000),
        "trigger_pid": None,
        "classification": "-",
        "r0_us": None,
        "e2e_drain_ms": None,
        "has_csw_cols": False,
        "pid_rss": {},
    }
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            lines = fh.readlines()
    except OSError:
        return res

    in_table = False
    pid_idx = 0
    rss_idx = 4

    for ln in lines:
        s = ln.strip()
        if not in_table:
            if s.startswith("timestamp_utc:"):
                val = s.split(":", 1)[1].strip()
                if val.endswith("Z"):
                    val = val[:-1] + "+00:00"
                try:
                    dt = datetime.fromisoformat(val)
                    res["header_utc_us"] = int(dt.timestamp() * 1_000_000)
                except ValueError:
                    pass
            elif s.startswith("trigger_victim_pid:"):
                try:
                    res["trigger_pid"] = int(s.split(":", 1)[1].strip())
                except ValueError:
                    pass
            elif s.startswith("ring0_capture_us:"):
                try:
                    res["r0_us"] = float(s.split(":", 1)[1].strip())
                except ValueError:
                    pass
            elif s.startswith("end_to_end_drain_us:"):
                try:
                    res["e2e_drain_ms"] = float(s.split(":", 1)[1].strip()) / 1000.0
                except ValueError:
                    pass
            elif s.startswith("classification:"):
                res["classification"] = s.split(":", 1)[1].strip()
            elif s.startswith("kmsg_trigger:"):
                body = s.split(":", 1)[1].strip()
                mk = RE_KILLED.search(body)
                if mk and res["trigger_pid"] is None:
                    res["trigger_pid"] = int(mk.group(1))
            elif s.startswith("PID ") or s.startswith("PID\t"):
                cols = s.split()
                if cols and cols[0] == "PID":
                    in_table = True
                    pid_idx = cols.index("PID")
                    if "RSS" in cols:
                        rss_idx = cols.index("RSS")
                    elif "RSS_KIB" in cols:
                        rss_idx = cols.index("RSS_KIB")
                    upper_cols = {c.upper() for c in cols}
                    if "NVCSW" in upper_cols and "NIVCSW" in upper_cols:
                        res["has_csw_cols"] = True
            continue

        if not s or s.startswith("---"):
            continue
        cols = s.split()
        if len(cols) <= max(pid_idx, rss_idx):
            continue
        if not cols[pid_idx].isdigit():
            continue
        pid = int(cols[pid_idx])
        try:
            rss = int(cols[rss_idx])
        except ValueError:
            rss = 0
        res["pid_rss"][pid] = rss

    return res


def fmt_r0_5(val) -> str:
    if val is None:
        return "    -"
    if val < 1000.0:
        return f"{val:5.1f}"
    return f"{val:5.0f}"


def fmt_dr_5(val) -> str:
    if val is None:
        return "    -"
    if val < 100.0:
        return f"{val:5.2f}"
    if val < 1000.0:
        return f"{val:5.1f}"
    return f"{val:5.0f}"


coll = inspect_collector(collector_service)
lane_records = []

for w in range(1, waves + 1):
    mfiles = sorted(glob.glob(os.path.join(run_dir, f"w{w}l*.manifest")))
    lanes = {}
    pid_to_lane = {}
    for mf in mfiles:
        m = parse_manifest(mf)
        lid = m["lane_id"]
        lanes[lid] = m
        for wp in m["worker_pid_list"]:
            pid_to_lane[wp] = lid
        if m["supervisor_pid_int"] > 0:
            pid_to_lane[m["supervisor_pid_int"]] = lid

    kills_by_lane = {lid: [] for lid in lanes}
    jpath = os.path.join(run_dir, f"wave-{w}-journal.jsonl")
    if os.path.exists(jpath):
        with open(jpath, "r", encoding="utf-8", errors="replace") as fh:
            for ln in fh:
                ln = ln.strip()
                if not ln:
                    continue
                try:
                    obj = json.loads(ln)
                except json.JSONDecodeError:
                    continue
                msg = str(obj.get("MESSAGE", ""))
                mk = RE_KILLED.search(msg)
                if not mk:
                    continue
                kpid = int(mk.group(1))
                kcomm = mk.group(2)
                anon = int(mk.group(4) or 0)
                file_rss = int(mk.group(5) or 0)
                shmem = int(mk.group(6) or 0)

                rt_us = None
                if "__REALTIME_TIMESTAMP" in obj:
                    try:
                        rt_us = int(obj["__REALTIME_TIMESTAMP"])
                    except ValueError:
                        rt_us = None

                lid = pid_to_lane.get(kpid)
                if lid is None:
                    for cand_lid in lanes:
                        if kcomm.startswith(cand_lid + "-"):
                            lid = cand_lid
                            break
                if lid is not None:
                    kills_by_lane[lid].append(
                        {
                            "pid": kpid,
                            "comm": kcomm,
                            "rss_kib": anon + file_rss + shmem,
                            "rt_us": rt_us,
                        }
                    )

    dumps_list_path = os.path.join(run_dir, f"wave-{w}-dumps.list")
    wave_dumps = []
    if os.path.exists(dumps_list_path):
        with open(dumps_list_path, "r", encoding="utf-8") as fh:
            for dpath in fh:
                dpath = dpath.strip()
                if dpath and os.path.exists(dpath):
                    wave_dumps.append(parse_dump(dpath))

    dumps_by_lane = {lid: [] for lid in lanes}
    for d in wave_dumps:
        tpid = d["trigger_pid"]
        lid = pid_to_lane.get(tpid) if tpid is not None else None
        if lid is None and tpid is not None:
            for cand_lid, klst in kills_by_lane.items():
                if any(k["pid"] == tpid for k in klst):
                    lid = cand_lid
                    break
        if lid is not None:
            dumps_by_lane[lid].append(d)

    for lid in sorted(lanes.keys(), key=lambda x: int(lanes[x]["lane"])):
        m = lanes[lid]
        klst = kills_by_lane[lid]
        dlst = sorted(dumps_by_lane[lid], key=lambda x: x["mtime_us"])
        mode_str = f"{m['oom_policy']}/grp={m['oom_group']}"
        short_pol = "cont" if m["oom_policy"] == "continue" else "stop"
        short_mode = f"{short_pol}/g{m['oom_group']}"
        spawned = len(m["worker_pid_list"])

        primary_victim_pid = klst[0]["pid"] if klst else 0
        primary_victim_comm = klst[0]["comm"] if klst else "-"
        primary_victim_rss = klst[0]["rss_kib"] if klst else 0
        kill_rt_us = klst[0]["rt_us"] if klst else None

        if not dlst:
            victim_state = "NO_DUMP" if klst else "NO_KILL"
            seen_workers = 0
            lane_rss_kib = 0
            has_csw = "NO"
            r0_us_val = None
            r0_us_str = "-"
            drain_ms_val = None
            drain_ms_str = "-"
            cls_str = "-"
        else:
            d0 = dlst[0]
            victim_state = "HIT" if (primary_victim_pid in d0["pid_rss"]) else "MISS"
            seen_workers = sum(1 for wp in m["worker_pid_list"] if wp in d0["pid_rss"])
            lane_rss_kib = sum(d0["pid_rss"].get(wp, 0) for wp in m["worker_pid_list"])
            has_csw = "YES" if d0["has_csw_cols"] else "NO"
            cls_str = d0["classification"]

            if d0["r0_us"] is not None:
                r0_us_val = d0["r0_us"]
                r0_us_str = f"{r0_us_val:.1f}"
            else:
                r0_us_val = None
                r0_us_str = "-"

            if d0["e2e_drain_ms"] is not None:
                drain_ms_val = d0["e2e_drain_ms"]
                drain_ms_str = f"{drain_ms_val:.2f}"
            elif kill_rt_us is not None:
                drain_ms_val = max(0.0, (d0["mtime_us"] - kill_rt_us) / 1000.0)
                drain_ms_str = f"{drain_ms_val:.2f}"
            else:
                drain_ms_val = None
                drain_ms_str = "-"

        lane_records.append(
            {
                "lane_id": lid,
                "wave": w,
                "archetype": m["archetype"],
                "mem_max_mib": int(m["mem_max_mib"]),
                "mode": mode_str,
                "short_mode": short_mode,
                "oom_group": int(m["oom_group"]),
                "spawned": spawned,
                "kills": len(klst),
                "dumps": len(dlst),
                "victim_pid": primary_victim_pid,
                "victim_comm": primary_victim_comm,
                "victim_kernel_rss_kib": primary_victim_rss,
                "victim_state": victim_state,
                "seen_workers": seen_workers,
                "lane_rss_kib": lane_rss_kib,
                "has_csw": has_csw,
                "classification": cls_str,
                "r0_us": r0_us_val,
                "r0_us_str": r0_us_str,
                "drain_ms": drain_ms_val,
                "drain_ms_str": drain_ms_str,
            }
        )

oom_lanes = [r for r in lane_records if r["kills"] > 0]
lanes_with_dump = [r for r in oom_lanes if r["dumps"] > 0]
victim_hits = [r for r in oom_lanes if r["victim_state"] == "HIT"]
total_spawned = sum(r["spawned"] for r in oom_lanes)
total_seen = sum(r["seen_workers"] for r in oom_lanes)
total_kills = sum(r["kills"] for r in oom_lanes)
total_dumps = sum(r["dumps"] for r in oom_lanes)
redundant_dumps = sum(max(0, r["dumps"] - 1) for r in oom_lanes if r["oom_group"] == 1)
csw_yes = sum(1 for r in lanes_with_dump if r["has_csw"] == "YES")
classified_yes = sum(1 for r in lanes_with_dump if r["classification"] not in ("-", "UNDETERMINED"))
r0_vals = sorted(r["r0_us"] for r in lanes_with_dump if r["r0_us"] is not None)
drains = sorted(r["drain_ms"] for r in lanes_with_dump if r["drain_ms"] is not None)


def pct(a: int, b: int) -> str:
    return f"{(100.0 * a / b):.1f}%" if b > 0 else "0.0%"


with open(report_tsv, "w", encoding="utf-8") as fh:
    cols = [
        "seed",
        "collector",
        "collector_rss_kib",
        "lane_id",
        "wave",
        "archetype",
        "mem_max_mib",
        "mode",
        "spawned_workers",
        "kernel_kills",
        "matched_dumps",
        "victim_pid",
        "victim_comm",
        "victim_state",
        "seen_workers",
        "victim_kernel_rss_kib",
        "captured_lane_rss_kib",
        "has_csw",
        "classification",
        "ring0_capture_us",
        "drain_ms",
    ]
    fh.write("\t".join(cols) + "\n")
    for r in lane_records:
        row = [
            str(seed),
            coll["service"],
            str(coll["rss_kib"]),
            r["lane_id"],
            str(r["wave"]),
            r["archetype"],
            str(r["mem_max_mib"]),
            r["mode"],
            str(r["spawned"]),
            str(r["kills"]),
            str(r["dumps"]),
            str(r["victim_pid"]),
            r["victim_comm"],
            r["victim_state"],
            str(r["seen_workers"]),
            str(r["victim_kernel_rss_kib"]),
            str(r["lane_rss_kib"]),
            r["has_csw"],
            r["classification"],
            r["r0_us_str"],
            r["drain_ms_str"],
        ]
        fh.write("\t".join(row) + "\n")

if wide_mode:
    print(
        f"\nCollector Status: {coll['service']} (pid={coll['pid']}) | "
        f"VmRSS={coll['rss_kib']} KiB | VmSize={coll['vsz_kib']} KiB | VmLck={coll['lck_kib']} KiB\n"
    )
    hdr = (
        f"{'LANE':<6} {'ARCHETYPE':<13} {'LIM':>5} {'MODE':<15} "
        f"{'KILLS':>5} {'DUMPS':>5} {'VICTIM':<7} {'WORKERS':>8} "
        f"{'VIC_RSS_K':>9} {'DUMP_RSS_K':>10} {'CLASS':<24} {'R0_US':>7} {'DRAIN_MS':>8}"
    )
    print(hdr)
    print("-" * len(hdr))
    for r in lane_records:
        lim_s = f"{r['mem_max_mib']}M"
        wrk_s = f"{r['seen_workers']}/{r['spawned']}"
        print(
            f"{r['lane_id']:<6} {r['archetype']:<13} {lim_s:>5} {r['mode']:<15} "
            f"{r['kills']:>5} {r['dumps']:>5} {r['victim_state']:<7} {wrk_s:>8} "
            f"{r['victim_kernel_rss_kib']:>9} {r['lane_rss_kib']:>10} "
            f"{r['classification']:<24} {r['r0_us_str']:>7} {r['drain_ms_str']:>8}"
        )
    print("-" * len(hdr))
    print("AGGREGATE SCORECARD:")
    print(f"  Seed / Reproducibility        : --seed {seed}")
    print(f"  Collector Footprint           : {coll['service']} RSS={coll['rss_kib']} KiB, VmLck={coll['lck_kib']} KiB")
    print(f"  OOM Lanes Triggered           : {len(oom_lanes)}/{len(lane_records)} lanes ({total_kills} kernel process kills)")
    print(f"  Lanes With >=1 Matched Dump   : {len(lanes_with_dump)}/{len(oom_lanes)} ({pct(len(lanes_with_dump), len(oom_lanes))})")
    print(f"  Total Dumps vs Group Storms   : {total_dumps} total dumps ({redundant_dumps} redundant group-kill storm dumps)")
    print(f"  Primary Victim Survival Rate  : {len(victim_hits)}/{len(oom_lanes)} ({pct(len(victim_hits), len(oom_lanes))})")
    print(f"  Workload Worker Visibility    : {total_seen}/{total_spawned} ({pct(total_seen, total_spawned)})")
    print(f"  CSW Telemetry & Classified    : {csw_yes}/{len(lanes_with_dump)} CSW | {classified_yes}/{len(lanes_with_dump)} classified")
    if r0_vals:
        r0_p50 = r0_vals[len(r0_vals) // 2]
        r0_p95 = r0_vals[min(len(r0_vals) - 1, int(len(r0_vals) * 0.95))]
        print(f"  Ring 0 Atomic Sweep (us)      : p50={r0_p50:.1f} us | p95={r0_p95:.1f} us | max={r0_vals[-1]:.1f} us")
    if drains:
        d_p50 = drains[len(drains) // 2]
        d_p95 = drains[min(len(drains) - 1, int(len(drains) * 0.95))]
        print(f"  End-to-End Drain Latency (ms) : p50={d_p50:.2f} ms | p95={d_p95:.2f} ms | max={drains[-1]:.2f} ms")
    print(f"  Saved TSV Report              : {report_tsv}")
else:
    # Standard 80x24 layout: 79 columns max, 22 lines total for 12 lanes.
    short_svc = coll["service"].replace(".service", "")
    banner = (
        f"HOGS CHAOS | {waves}x{parallel}={len(lane_records)} lanes "
        f"seed={seed} | {short_svc} RSS={coll['rss_kib']}K Lck={coll['lck_kib']}K"
    )
    print(banner[:79])
    hdr = (
        f"{'LANE':<4} {'LIM':>4} {'MODE':<7} {'KIL':>3} {'DMP':>3} "
        f"{'VIC':<3} {'WRKRS':>5} {'SCOPE_K':>7} {'CLASS':<23} {'R0_US':>5} {'DR_MS':>5}"
    )
    print(hdr)
    print("-" * 79)
    vic_map = {"HIT": "HIT", "MISS": "MIS", "NO_DUMP": "NOD", "NO_KILL": "NOK"}
    for r in lane_records:
        lim_s = f"{r['mem_max_mib']}M"
        wrk_s = f"{r['seen_workers']}/{r['spawned']}"
        vic_s = vic_map.get(r["victim_state"], r["victim_state"][:3])
        cls_s = r["classification"][:23]
        print(
            f"{r['lane_id']:<4} {lim_s:>4} {r['short_mode']:<7} "
            f"{r['kills']:>3} {r['dumps']:>3} {vic_s:<3} {wrk_s:>5} "
            f"{r['lane_rss_kib']:>7} {cls_s:<23} "
            f"{fmt_r0_5(r['r0_us'])} {fmt_dr_5(r['drain_ms'])}"
        )
    print("-" * 79)
    print(
        f"SCORECARD (--seed {seed}): {len(lanes_with_dump)}/{len(oom_lanes)} dumps | "
        f"{total_kills} kills -> {total_dumps} dumps ({redundant_dumps} storm)"
    )
    print(
        f"  Victim & Worker Capture : {len(victim_hits)}/{len(oom_lanes)} "
        f"({pct(len(victim_hits), len(oom_lanes))}) victims | "
        f"{total_seen}/{total_spawned} ({pct(total_seen, total_spawned)}) workers"
    )
    print(
        f"  Telemetry & Archetypes  : {csw_yes}/{len(lanes_with_dump)} CSW (nvcsw/nivcsw) | "
        f"{classified_yes}/{len(lanes_with_dump)} classified"
    )
    if r0_vals:
        r0_p50 = r0_vals[len(r0_vals) // 2]
        r0_p95 = r0_vals[min(len(r0_vals) - 1, int(len(r0_vals) * 0.95))]
        print(f"  Ring 0 Atomic Sweep     : p50={r0_p50:.1f} us | p95={r0_p95:.1f} us | max={r0_vals[-1]:.1f} us")
    else:
        print("  Ring 0 Atomic Sweep     : n/a (userspace collector)")
    if drains:
        d_p50 = drains[len(drains) // 2]
        d_p95 = drains[min(len(drains) - 1, int(len(drains) * 0.95))]
        print(f"  Ring 3 End-to-End Drain : p50={d_p50:.2f} ms | p95={d_p95:.2f} ms | max={drains[-1]:.2f} ms")
    else:
        print("  Ring 3 End-to-End Drain : n/a")
    rep_line = f"  Report : {report_tsv}"
    if len(rep_line) > 79:
        rep_line = f"  Report : .../{os.path.basename(report_tsv)}"
    print(rep_line[:79])
PYAUDIT
