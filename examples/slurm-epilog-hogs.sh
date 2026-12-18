#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Slurm Epilog integration hook for hogs.
# Place in slurm.conf:
#   Epilog=/usr/local/share/hogs/examples/slurm-epilog-hogs.sh
#
# Correlates pre-kill hogsd snapshots in /var/log/hogs/ against the
# finishing Slurm job (matching slurmstepd [JOBID.*] in the breaching memcg or
# job UID + runtime window), logs the classification to syslog/journald, and
# writes a per-job post-mortem summary without failing the node Epilog.

set -uo pipefail

# Never drain a compute node due to an Epilog diagnostic error.
trap 'exit 0' ERR

if [[ -z "${SLURM_JOB_ID:-}" ]]; then
  exit 0
fi

DUMP_DIR="${HOGS_DUMP_DIR:-/var/log/hogs}"
SUMMARY_DIR="${HOGS_SLURM_SUMMARY_DIR:-${DUMP_DIR}/slurm}"
CLAIM_DIR="/run/hogs/slurm-claimed"
LOOKBACK_SEC="${HOGS_SLURM_LOOKBACK_SEC:-86400}"
UPDATE_COMMENT="${HOGS_SLURM_UPDATE_COMMENT:-0}"

if [[ ! -d "$DUMP_DIR" ]]; then
  exit 0
fi

mkdir -p "$SUMMARY_DIR" "$CLAIM_DIR" 2>/dev/null || exit 0
find "$CLAIM_DIR" -maxdepth 1 -type f -mtime +3 -delete 2>/dev/null || true

NOW_EPOCH="$(date +%s)"
START_EPOCH="${SLURM_JOB_START_TIME:-0}"
if [[ ! "$START_EPOCH" =~ ^[0-9]+$ ]] || [[ "$START_EPOCH" -le 0 ]]; then
  START_EPOCH=$(( NOW_EPOCH - LOOKBACK_SEC ))
fi
# Allow 5 seconds of clock/start slack.
MIN_EPOCH=$(( START_EPOCH - 5 ))

JOB_UID="${SLURM_JOB_UID:-}"
JOB_USER="${SLURM_JOB_USER:-unknown}"
HOST_SHORT="$(hostname -s 2>/dev/null || hostname)"

matched_dumps=()

while IFS= read -r dump_file; do
  [[ -z "$dump_file" || ! -f "$dump_file" ]] && continue

  mtime="$(stat -c %Y "$dump_file" 2>/dev/null || echo 0)"
  [[ "$mtime" -lt "$MIN_EPOCH" ]] && continue

  seq_id="$(awk '/^oom_episode_seq:/ {print $2; exit}' "$dump_file" 2>/dev/null)"
  [[ -z "$seq_id" ]] && continue

  claim_file="${CLAIM_DIR}/seq-${seq_id}"
  if [[ -f "$claim_file" ]]; then
    continue
  fi

  is_match=0
  # Primary match: slurmstepd: [<SLURM_JOB_ID>.*] present inside breaching memcg.
  if awk -v jid="$SLURM_JOB_ID" '
    $5 ~ /^(IN_MEMCG|VICTIM|GRP_VIC)$/ && $17 == "slurmstepd" {
      pat = "\\[" jid "\\."
      if ($0 ~ pat) { found=1; exit }
    }
    END { exit(found ? 0 : 1) }
  ' "$dump_file" 2>/dev/null; then
    is_match=1
  elif [[ -n "$JOB_UID" ]] && awk -v juid="$JOB_UID" '
    $5 ~ /^(VICTIM|GRP_VIC|IN_MEMCG)$/ && $3 == juid { found=1; exit }
    END { exit(found ? 0 : 1) }
  ' "$dump_file" 2>/dev/null; then
    is_match=1
  fi

  if [[ "$is_match" -eq 1 ]]; then
    if ( set -o noclobber; printf "%s\n" "$SLURM_JOB_ID" > "$claim_file" ) 2>/dev/null; then
      matched_dumps+=("$dump_file")
    fi
  fi
done < <(find "$DUMP_DIR" -maxdepth 1 -type f -name 'oom-*.txt' | sort)

if [[ "${#matched_dumps[@]}" -eq 0 ]]; then
  exit 0
fi

OUT_FILE="${SUMMARY_DIR}/job-${SLURM_JOB_ID}-${HOST_SHORT}-oom.txt"

{
  echo "================================================================================"
  echo " SLURM JOB OOM POST-MORTEM | job_id=${SLURM_JOB_ID} user=${JOB_USER} node=${HOST_SHORT}"
  echo " matched_episodes=${#matched_dumps[@]}"
  echo "================================================================================"
  for df in "${matched_dumps[@]}"; do
    echo ""
    echo "--- Source Snapshot: ${df} ---"
    awk '
      /^timestamp_utc:/ || /^oom_episode_seq:/ || /^oom_constraint:/ ||
      /^trigger_victim_pid:/ || /^trigger_victim_comm:/ || /^episode_group_kills:/ ||
      /^ring0_capture_us:/ || /^classification:/ || /^classification_note:/ { print }
      /^=== BREACHING-SCOPE AGGREGATION/ { in_agg=1; print ""; print; next }
      /^=== HOST-WIDE TOP/ { in_agg=0 }
      in_agg { print }
    ' "$df"
    echo ""
    echo "Top Breaching-Scope Tasks at Pre-Kill Instant:"
    awk '
      /^[[:space:]]*PID[[:space:]]+PPID/ { print; next }
      $5 ~ /^(VICTIM|GRP_VIC|IN_MEMCG)$/ && count < 15 { print; count++ }
    ' "$df"
  done
} > "$OUT_FILE" 2>/dev/null || true

FIRST_DUMP="${matched_dumps[0]}"
CLS="$(awk '/^classification:/ {print $2; exit}' "$FIRST_DUMP" 2>/dev/null || echo UNKNOWN)"
NOTE="$(awk '/^classification_note:/ {sub(/^classification_note:[[:space:]]*/, ""); print; exit}' "$FIRST_DUMP" 2>/dev/null || true)"

logger -t slurm-hogs \
  "job_id=${SLURM_JOB_ID} user=${JOB_USER} node=${HOST_SHORT} class=${CLS} report=${OUT_FILE} ${NOTE}" 2>/dev/null || true

if [[ "$UPDATE_COMMENT" == "1" ]] && command -v scontrol >/dev/null 2>&1; then
  scontrol update "JobId=${SLURM_JOB_ID}" "AdminComment=OOM:${CLS}(${HOST_SHORT})" >/dev/null 2>&1 || true
fi

exit 0
