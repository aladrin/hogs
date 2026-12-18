/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef HOGS_ABI_H
#define HOGS_ABI_H

#include <linux/types.h>

#define HOGS_ABI_MAGIC     0x484F4753U
#define HOGS_ABI_VERSION   1U

#define HOGS_DEFAULT_SLOTS 8U
#define HOGS_MAX_PROCS     2048U
#define HOGS_COMM_LEN      16U
#define HOGS_ARGS_LEN      128U
#define HOGS_MSG_LEN       96U

#define HOGS_ABI_CONSTRAINT_NONE       0U
#define HOGS_ABI_CONSTRAINT_CPUSET     1U
#define HOGS_ABI_CONSTRAINT_MEMPOLICY  2U
#define HOGS_ABI_CONSTRAINT_MEMCG      3U
#define HOGS_ABI_CONSTRAINT_UNKNOWN    255U

#define HOGS_PROC_F_VICTIM        (1U << 0)
#define HOGS_PROC_F_GROUP_VICTIM  (1U << 1)
#define HOGS_PROC_F_IN_MEMCG      (1U << 2)
#define HOGS_PROC_F_KTHREAD       (1U << 3)
#define HOGS_PROC_F_ARGS_TRUNC    (1U << 4)
#define HOGS_PROC_F_ARGS_NONRES   (1U << 5)

struct hogs_snap_hdr {
    __u32 magic;
    __u32 version;
    __u64 seq;
    __u64 real_ns;
    __u64 mono_ns;
    __u64 capture_dur_ns;
    __u64 totalpages;
    __s64 chosen_points;
    __u64 memcg_id;
    __u64 dropped_events;
    __u32 constraint;
    __s32 order;
    __u32 gfp_mask;
    __s32 trigger_pid;
    __s32 victim_pid;
    __u32 group_kills;
    __u32 total_procs;
    __u32 captured_procs;
    char  trigger_comm[HOGS_COMM_LEN];
    char  victim_comm[HOGS_COMM_LEN];
    char  message[HOGS_MSG_LEN];
};

struct hogs_proc_rec {
    __u64 vsz_kib;
    __u64 anon_kib;
    __u64 file_kib;
    __u64 shmem_kib;
    __u64 swap_kib;
    __u64 pgtables_kib;
    __u64 nvcsw;
    __u64 nivcsw;
    __s32 pid;
    __s32 ppid;
    __u32 uid;
    __u32 nr_threads;
    __u16 flags;
    __s16 oom_score_adj;
    char  state_char;
    char  pad[3];
    char  comm[HOGS_COMM_LEN];
    char  args[HOGS_ARGS_LEN];
};

struct hogs_snapshot {
    struct hogs_snap_hdr hdr;
    struct hogs_proc_rec procs[HOGS_MAX_PROCS];
};

#endif /* HOGS_ABI_H */
