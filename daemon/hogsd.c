// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "hogs_abi.h"

#define MAX_AGG_GROUPS 256
#define OUT_BUF_SIZE   (768 * 1024)

struct comm_agg {
    char     comm[HOGS_COMM_LEN];
    uint32_t procs;
    uint32_t threads;
    uint64_t rss_kib;
    uint64_t anon_kib;
    uint64_t shmem_kib;
    uint64_t swap_kib;
    uint64_t pgtables_kib;
    uint64_t eff_kib;
    uint64_t max_proc_eff_kib;
    uint64_t nvcsw;
    uint64_t nivcsw;
};

struct utc_parts {
    int year;
    int month;
    int day;
    int hour;
    int min;
    int sec;
    int usec;
};

/* Pre-faulted static BSS storage: 0 dynamic heap allocations during OOM draining */
static struct hogs_snapshot g_snap;
static uint16_t             g_sort_idx[HOGS_MAX_PROCS];
static struct comm_agg      g_scope_agg[MAX_AGG_GROUPS];
static struct comm_agg      g_host_agg[MAX_AGG_GROUPS];
static char                 g_out_buf[OUT_BUF_SIZE];

static volatile sig_atomic_t g_stop = 0;

static void handle_sig(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void log_err(const char *msg)
{
    size_t len = strlen(msg);
    ssize_t unused = write(STDERR_FILENO, msg, len);
    (void)unused;
}

static uint64_t now_mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t now_real_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Pure integer Howard Hinnant civil-from-days UTC conversion (no tzset/gmtime malloc) */
static void ns_to_utc(uint64_t real_ns, struct utc_parts *out)
{
    if (real_ns == 0) {
        real_ns = now_real_ns();
    }
    uint64_t total_sec = real_ns / 1000000000ULL;
    out->usec = (int)((real_ns % 1000000000ULL) / 1000ULL);

    int64_t days = (int64_t)(total_sec / 86400ULL);
    uint64_t rem = total_sec % 86400ULL;
    out->hour = (int)(rem / 3600ULL);
    rem %= 3600ULL;
    out->min = (int)(rem / 60ULL);
    out->sec = (int)(rem % 60ULL);

    days += 719468;
    int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    uint32_t doe = (uint32_t)(days - era * 146097);
    uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint32_t mp = (5 * doy + 2) / 153;
    uint32_t d = doy - (153 * mp + 2) / 5 + 1;
    uint32_t m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2) ? 1 : 0;

    out->year = (int)y;
    out->month = (int)m;
    out->day = (int)d;
}

static unsigned share_tenths(uint64_t part, uint64_t total)
{
    if (total == 0) {
        return 0U;
    }
    uint64_t v = (part * 1000ULL) / total;
    if (v > 1000ULL) {
        v = 1000ULL;
    }
    return (unsigned)v;
}

static void buf_append(size_t *pos, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void buf_append(size_t *pos, const char *fmt, ...)
{
    if (*pos + 1 >= OUT_BUF_SIZE) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_out_buf + *pos, OUT_BUF_SIZE - *pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t avail = OUT_BUF_SIZE - 1 - *pos;
        *pos += ((size_t)n < avail) ? (size_t)n : avail;
    }
}

static const char *constraint_str(uint32_t c)
{
    switch (c) {
    case HOGS_ABI_CONSTRAINT_NONE:
        return "CONSTRAINT_NONE";
    case HOGS_ABI_CONSTRAINT_CPUSET:
        return "CONSTRAINT_CPUSET";
    case HOGS_ABI_CONSTRAINT_MEMPOLICY:
        return "CONSTRAINT_MEMORY_POLICY";
    case HOGS_ABI_CONSTRAINT_MEMCG:
        return "CONSTRAINT_MEMCG";
    default:
        return "CONSTRAINT_UNKNOWN";
    }
}

static inline uint64_t proc_rss_kib(const struct hogs_proc_rec *r)
{
    return (uint64_t)r->anon_kib + (uint64_t)r->file_kib + (uint64_t)r->shmem_kib;
}

static inline uint64_t proc_eff_kib(const struct hogs_proc_rec *r)
{
    return proc_rss_kib(r) + (uint64_t)r->swap_kib + (uint64_t)r->pgtables_kib;
}

static void sanitize_token(char *dst, size_t dst_sz, const char *src)
{
    if (dst_sz == 0) {
        return;
    }
    size_t i = 0;
    for (; i + 1 < dst_sz && src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c <= 0x20U || c >= 0x7fU) {
            dst[i] = '_';
        } else {
            dst[i] = (char)c;
        }
    }
    if (i == 0 && dst_sz >= 2) {
        dst[0] = '-';
        dst[1] = '\0';
    } else {
        dst[i] = '\0';
    }
}

static size_t agg_insert(struct comm_agg *table, size_t count, const struct hogs_proc_rec *r)
{
    char clean_comm[HOGS_COMM_LEN];
    sanitize_token(clean_comm, sizeof(clean_comm), r->comm);

    size_t slot = count;
    for (size_t i = 0; i < count; i++) {
        if (strncmp(table[i].comm, clean_comm, HOGS_COMM_LEN) == 0) {
            slot = i;
            break;
        }
    }
    if (slot == count) {
        if (count >= MAX_AGG_GROUPS) {
            slot = MAX_AGG_GROUPS - 1;
        } else {
            memset(&table[slot], 0, sizeof(table[slot]));
            snprintf(table[slot].comm, sizeof(table[slot].comm), "%s", clean_comm);
            count++;
        }
    }

    uint64_t rss = proc_rss_kib(r);
    uint64_t eff = proc_eff_kib(r);

    table[slot].procs++;
    table[slot].threads += (uint32_t)r->nr_threads;
    table[slot].rss_kib += rss;
    table[slot].anon_kib += (uint64_t)r->anon_kib;
    table[slot].shmem_kib += (uint64_t)r->shmem_kib;
    table[slot].swap_kib += (uint64_t)r->swap_kib;
    table[slot].pgtables_kib += (uint64_t)r->pgtables_kib;
    table[slot].eff_kib += eff;
    if (eff > table[slot].max_proc_eff_kib) {
        table[slot].max_proc_eff_kib = eff;
    }
    table[slot].nvcsw += (uint64_t)r->nvcsw;
    table[slot].nivcsw += (uint64_t)r->nivcsw;
    return count;
}

static void sort_agg_table(struct comm_agg *table, size_t count)
{
    for (size_t i = 1; i < count; i++) {
        struct comm_agg key = table[i];
        size_t j = i;
        while (j > 0 && table[j - 1].eff_kib < key.eff_kib) {
            table[j] = table[j - 1];
            j--;
        }
        table[j] = key;
    }
}

static bool proc_sorts_before(const struct hogs_proc_rec *a, const struct hogs_proc_rec *b)
{
    uint64_t ra = proc_rss_kib(a);
    uint64_t rb = proc_rss_kib(b);
    if (ra != rb) {
        return ra > rb;
    }
    uint64_t ea = proc_eff_kib(a);
    uint64_t eb = proc_eff_kib(b);
    if (ea != eb) {
        return ea > eb;
    }
    int va = (a->flags & HOGS_PROC_F_VICTIM) ? 1 : 0;
    int vb = (b->flags & HOGS_PROC_F_VICTIM) ? 1 : 0;
    if (va != vb) {
        return va > vb;
    }
    if (a->vsz_kib != b->vsz_kib) {
        return a->vsz_kib > b->vsz_kib;
    }
    return a->pid < b->pid;
}

static void sort_proc_indices(uint32_t n)
{
    static const uint32_t gaps[] = { 1750, 701, 301, 132, 57, 23, 10, 4, 1 };
    for (uint32_t i = 0; i < n; i++) {
        g_sort_idx[i] = (uint16_t)i;
    }
    for (size_t gi = 0; gi < sizeof(gaps) / sizeof(gaps[0]); gi++) {
        uint32_t gap = gaps[gi];
        if (gap >= n) {
            continue;
        }
        for (uint32_t i = gap; i < n; i++) {
            uint16_t tmp = g_sort_idx[i];
            uint32_t j = i;
            while (j >= gap && proc_sorts_before(&g_snap.procs[tmp], &g_snap.procs[g_sort_idx[j - gap]])) {
                g_sort_idx[j] = g_sort_idx[j - gap];
                j -= gap;
            }
            g_sort_idx[j] = tmp;
        }
    }
}

static const char *classify_oom(
    size_t scope_grp_cnt,
    uint32_t scope_active_procs,
    uint64_t scope_rss_kib,
    uint64_t scope_shmem_kib,
    uint64_t scope_eff_kib,
    uint64_t top_proc_eff_kib
)
{
    if (scope_eff_kib == 0 || scope_grp_cnt == 0) {
        return "UNDETERMINED";
    }

    uint64_t top_proc_pct = (top_proc_eff_kib * 100ULL) / scope_eff_kib;
    const struct comm_agg *dom = &g_scope_agg[0];
    uint64_t dom_csw = dom->nvcsw + dom->nivcsw;
    uint64_t dom_avg_csw = (dom->procs > 0) ? (dom_csw / dom->procs) : 0;

    if (top_proc_pct >= 60ULL || scope_active_procs <= 1U) {
        return "SINGLE_MONOLITH";
    }

    for (size_t i = 0; i < scope_grp_cnt; i++) {
        const struct comm_agg *g = &g_scope_agg[i];
        uint64_t g_pct = (g->eff_kib * 100ULL) / scope_eff_kib;
        uint64_t g_csw = g->nvcsw + g->nivcsw;
        if (top_proc_pct >= 20ULL && top_proc_pct < 60ULL &&
            g->procs >= 12U && g_pct >= 35ULL && g_csw >= 2000ULL) {
            return "HYBRID_DECOY_SWARM";
        }
    }

    if (dom->procs >= 12U && top_proc_pct < 25ULL &&
        (dom_csw >= 2000ULL || dom_avg_csw >= 100ULL) &&
        (scope_rss_kib == 0 || (scope_shmem_kib * 100ULL) / scope_rss_kib < 25ULL)) {
        return "CONTEXT_SWITCHING_SWARM";
    }

    if (scope_rss_kib > 0 && (scope_shmem_kib * 100ULL) / scope_rss_kib >= 20ULL &&
        scope_active_procs >= 4U) {
        return "SHMEM_CHURN_POOL";
    }

    return "MULTI_WORKER_POOL";
}

static int format_and_write_dump(int dump_dir_fd)
{
    const struct hogs_snap_hdr *hdr = &g_snap.hdr;
    uint32_t nprocs = hdr->captured_procs;
    if (nprocs > HOGS_MAX_PROCS) {
        nprocs = HOGS_MAX_PROCS;
    }

    bool memcg_scoped = (hdr->constraint == HOGS_ABI_CONSTRAINT_MEMCG);
    size_t scope_grp_cnt = 0;
    size_t host_grp_cnt = 0;

    uint32_t scope_procs = 0;
    uint32_t scope_active_procs = 0;
    uint64_t scope_rss_kib = 0;
    uint64_t scope_shmem_kib = 0;
    uint64_t scope_pgt_kib = 0;
    uint64_t scope_eff_kib = 0;
    uint64_t scope_csw = 0;

    int32_t top_proc_pid = 0;
    char top_proc_comm[HOGS_COMM_LEN];
    top_proc_comm[0] = '-';
    top_proc_comm[1] = '\0';
    uint64_t top_proc_eff_kib = 0;

    for (uint32_t i = 0; i < nprocs; i++) {
        const struct hogs_proc_rec *r = &g_snap.procs[i];
        if (r->flags & HOGS_PROC_F_KTHREAD) {
            continue;
        }
        host_grp_cnt = agg_insert(g_host_agg, host_grp_cnt, r);

        bool in_scope = memcg_scoped
                            ? ((r->flags & (HOGS_PROC_F_IN_MEMCG | HOGS_PROC_F_VICTIM)) != 0)
                            : true;
        if (!in_scope) {
            continue;
        }

        scope_procs++;
        if (r->oom_score_adj > -500) {
            scope_active_procs++;
        }

        uint64_t rss = proc_rss_kib(r);
        uint64_t eff = proc_eff_kib(r);
        scope_rss_kib += rss;
        scope_shmem_kib += (uint64_t)r->shmem_kib;
        scope_pgt_kib += (uint64_t)r->pgtables_kib;
        scope_eff_kib += eff;
        scope_csw += ((uint64_t)r->nvcsw + (uint64_t)r->nivcsw);

        if (eff > top_proc_eff_kib) {
            top_proc_eff_kib = eff;
            top_proc_pid = r->pid;
            sanitize_token(top_proc_comm, sizeof(top_proc_comm), r->comm);
        }

        if (r->oom_score_adj > -500 || scope_grp_cnt == 0) {
            scope_grp_cnt = agg_insert(g_scope_agg, scope_grp_cnt, r);
        }
    }

    if (scope_grp_cnt == 0) {
        for (uint32_t i = 0; i < nprocs; i++) {
            const struct hogs_proc_rec *r = &g_snap.procs[i];
            if (r->flags & HOGS_PROC_F_KTHREAD) {
                continue;
            }
            bool in_scope = memcg_scoped
                                ? ((r->flags & (HOGS_PROC_F_IN_MEMCG | HOGS_PROC_F_VICTIM)) != 0)
                                : true;
            if (in_scope) {
                scope_grp_cnt = agg_insert(g_scope_agg, scope_grp_cnt, r);
            }
        }
    }

    sort_agg_table(g_scope_agg, scope_grp_cnt);
    sort_agg_table(g_host_agg, host_grp_cnt);
    sort_proc_indices(nprocs);

    const char *cls = classify_oom(
        scope_grp_cnt,
        scope_active_procs,
        scope_rss_kib,
        scope_shmem_kib,
        scope_eff_kib,
        top_proc_eff_kib
    );

    struct utc_parts utc;
    ns_to_utc((uint64_t)hdr->real_ns, &utc);

    uint64_t drain_ns = 0;
    uint64_t cur_mono = now_mono_ns();
    if (cur_mono >= (uint64_t)hdr->mono_ns) {
        drain_ns = cur_mono - (uint64_t)hdr->mono_ns;
    }

    unsigned top_pct_x10 = share_tenths(top_proc_eff_kib, scope_eff_kib);
    const char *dom_comm = (scope_grp_cnt > 0) ? g_scope_agg[0].comm : "-";
    uint32_t dom_procs = (scope_grp_cnt > 0) ? g_scope_agg[0].procs : 0;
    unsigned dom_pct_x10 = (scope_grp_cnt > 0)
                               ? share_tenths(g_scope_agg[0].eff_kib, scope_eff_kib)
                               : 0U;
    uint64_t dom_csw = (scope_grp_cnt > 0) ? (g_scope_agg[0].nvcsw + g_scope_agg[0].nivcsw) : 0;

    size_t pos = 0;
    buf_append(
        &pos,
        "timestamp_utc:       %04d-%02d-%02dT%02d:%02d:%02d.%06dZ\n"
        "oom_episode_seq:     %" PRIu64 "\n"
        "oom_constraint:      %s (memcg_id=%" PRIu64 " order=%d gfp=0x%x totalpages=%" PRIu64 ")\n"
        "oom_message:         %s\n"
        "trigger_task:        %d (%s)\n"
        "trigger_victim_pid:  %d\n"
        "trigger_victim_comm: %s\n"
        "episode_group_kills: %u\n"
        "chosen_points:       %" PRId64 "\n"
        "ring0_capture_us:    %" PRIu64 ".%03" PRIu64 "\n"
        "end_to_end_drain_us: %" PRIu64 ".%03" PRIu64 "\n"
        "ring_dropped_events: %" PRIu64 "\n"
        "captured_tasks:      %u/%u\n"
        "classification:      %s\n"
        "classification_note: scope_tasks=%u scope_rss=%" PRIu64 "KiB scope_pgtables=%" PRIu64 "KiB "
        "top_pid=%d(%s)=%u.%u%% dom_comm=%s(n=%u)=%u.%u%% dom_csw=%" PRIu64 " scope_csw=%" PRIu64 "\n\n",
        utc.year, utc.month, utc.day, utc.hour, utc.min, utc.sec, utc.usec,
        (uint64_t)hdr->seq,
        constraint_str(hdr->constraint), (uint64_t)hdr->memcg_id, (int)hdr->order, (unsigned)hdr->gfp_mask, (uint64_t)hdr->totalpages,
        hdr->message[0] ? hdr->message : "-",
        (int)hdr->trigger_pid, hdr->trigger_comm[0] ? hdr->trigger_comm : "-",
        (int)hdr->victim_pid,
        hdr->victim_comm[0] ? hdr->victim_comm : "-",
        (unsigned)hdr->group_kills,
        (int64_t)hdr->chosen_points,
        (uint64_t)(hdr->capture_dur_ns / 1000ULL), (uint64_t)(hdr->capture_dur_ns % 1000ULL),
        (uint64_t)(drain_ns / 1000ULL), (uint64_t)(drain_ns % 1000ULL),
        (uint64_t)hdr->dropped_events,
        (unsigned)nprocs, (unsigned)hdr->total_procs,
        cls,
        (unsigned)scope_procs, scope_rss_kib, scope_pgt_kib,
        (int)top_proc_pid, top_proc_comm, top_pct_x10 / 10U, top_pct_x10 % 10U,
        dom_comm, (unsigned)dom_procs, dom_pct_x10 / 10U, dom_pct_x10 % 10U,
        dom_csw, scope_csw
    );

    buf_append(
        &pos,
        "=== BREACHING-SCOPE AGGREGATION BY COMMAND (%s) ===\n"
        "%-16s %6s %6s %10s %10s %10s %9s %7s %11s %11s\n",
        memcg_scoped ? "IN_MEMCG" : "GLOBAL_HOST",
        "GROUP_COMM", "PROCS", "THRS", "RSS_KIB", "ANON_KIB", "SHMEM_KIB",
        "PGT_KIB", "SHARE%", "NVCSW_SUM", "NIVCSW_SUM"
    );
    size_t scope_show = (scope_grp_cnt < 16) ? scope_grp_cnt : 16;
    for (size_t i = 0; i < scope_show; i++) {
        const struct comm_agg *g = &g_scope_agg[i];
        unsigned pct_x10 = share_tenths(g->eff_kib, scope_eff_kib);
        char pct_buf[32];
        snprintf(pct_buf, sizeof(pct_buf), "%u.%u%%", pct_x10 / 10U, pct_x10 % 10U);
        buf_append(
            &pos,
            "%-16s %6u %6u %10" PRIu64 " %10" PRIu64 " %10" PRIu64 " %9" PRIu64 " %7s %11" PRIu64 " %11" PRIu64 "\n",
            g->comm, (unsigned)g->procs, (unsigned)g->threads, g->rss_kib, g->anon_kib, g->shmem_kib,
            g->pgtables_kib, pct_buf, g->nvcsw, g->nivcsw
        );
    }

    buf_append(
        &pos,
        "\n=== HOST-WIDE TOP 10 COMMANDS BY MEMORY ===\n"
        "%-16s %6s %6s %10s %10s %10s %9s %11s %11s\n",
        "HOST_COMM", "PROCS", "THRS", "RSS_KIB", "ANON_KIB", "SHMEM_KIB",
        "PGT_KIB", "NVCSW_SUM", "NIVCSW_SUM"
    );
    size_t host_show = (host_grp_cnt < 10) ? host_grp_cnt : 10;
    for (size_t i = 0; i < host_show; i++) {
        const struct comm_agg *g = &g_host_agg[i];
        buf_append(
            &pos,
            "%-16s %6u %6u %10" PRIu64 " %10" PRIu64 " %10" PRIu64 " %9" PRIu64 " %11" PRIu64 " %11" PRIu64 "\n",
            g->comm, (unsigned)g->procs, (unsigned)g->threads, g->rss_kib, g->anon_kib, g->shmem_kib,
            g->pgtables_kib, g->nvcsw, g->nivcsw
        );
    }

    buf_append(
        &pos,
        "\n    PID    PPID    UID STAT SCOPE      THR OOM_ADJ       VSZ       RSS      ANON      FILE     SHMEM      SWAP  PGTABLES     NVCSW    NIVCSW COMMAND          ARGS\n"
    );

    for (uint32_t s = 0; s < nprocs; s++) {
        const struct hogs_proc_rec *r = &g_snap.procs[g_sort_idx[s]];
        const char *scope_tag = "HOST";
        if (r->flags & HOGS_PROC_F_VICTIM) {
            scope_tag = "VICTIM";
        } else if (r->flags & HOGS_PROC_F_GROUP_VICTIM) {
            scope_tag = "GRP_VIC";
        } else if (r->flags & HOGS_PROC_F_IN_MEMCG) {
            scope_tag = "IN_MEMCG";
        } else if (r->flags & HOGS_PROC_F_KTHREAD) {
            scope_tag = "KTHREAD";
        }

        char st_buf[4];
        st_buf[0] = (r->state_char >= 0x21 && r->state_char < 0x7f) ? r->state_char : '?';
        st_buf[1] = '\0';

        char clean_comm[HOGS_COMM_LEN];
        sanitize_token(clean_comm, sizeof(clean_comm), r->comm);

        uint64_t rss = proc_rss_kib(r);
        buf_append(
            &pos,
            "%7d %7d %6u %-4s %-9s %4u %7d %9" PRIu64 " %9" PRIu64 " %9" PRIu64 " %9" PRIu64 " %9" PRIu64 " %9" PRIu64 " %9" PRIu64 " %9" PRIu64 " %9" PRIu64 " %-16s %s\n",
            (int)r->pid,
            (int)r->ppid,
            (unsigned)r->uid,
            st_buf,
            scope_tag,
            (unsigned)r->nr_threads,
            (int)r->oom_score_adj,
            (uint64_t)r->vsz_kib,
            rss,
            (uint64_t)r->anon_kib,
            (uint64_t)r->file_kib,
            (uint64_t)r->shmem_kib,
            (uint64_t)r->swap_kib,
            (uint64_t)r->pgtables_kib,
            (uint64_t)r->nvcsw,
            (uint64_t)r->nivcsw,
            clean_comm,
            r->args[0] ? r->args : "-"
        );
    }

    char tmp_name[256];
    char final_name[256];
    snprintf(
        tmp_name,
        sizeof(tmp_name),
        ".tmp-oom-%04d%02d%02dT%02d%02d%02d.%06dZ-seq%" PRIu64 ".txt",
        utc.year, utc.month, utc.day, utc.hour, utc.min, utc.sec, utc.usec,
        (uint64_t)hdr->seq
    );
    snprintf(
        final_name,
        sizeof(final_name),
        "oom-%04d%02d%02dT%02d%02d%02d.%06dZ-seq%" PRIu64 ".txt",
        utc.year, utc.month, utc.day, utc.hour, utc.min, utc.sec, utc.usec,
        (uint64_t)hdr->seq
    );

    int fd = openat(dump_dir_fd, tmp_name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        log_err("hogsd: openat temp dump failed\n");
        return -1;
    }

    size_t written = 0;
    while (written < pos) {
        ssize_t wr = write(fd, g_out_buf + written, pos - written);
        if (wr < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            unlinkat(dump_dir_fd, tmp_name, 0);
            log_err("hogsd: write dump failed\n");
            return -1;
        }
        written += (size_t)wr;
    }

    (void)fdatasync(fd);
    close(fd);

    if (renameat(dump_dir_fd, tmp_name, dump_dir_fd, final_name) != 0) {
        unlinkat(dump_dir_fd, tmp_name, 0);
        log_err("hogsd: renameat dump failed\n");
        return -1;
    }

    return 0;
}

static void prefault_memory(void)
{
    volatile uint8_t stack_touch[65536];
    for (size_t i = 0; i < sizeof(stack_touch); i += 4096) {
        stack_touch[i] = (uint8_t)i;
    }
    memset(&g_snap, 0, sizeof(g_snap));
    memset(g_sort_idx, 0, sizeof(g_sort_idx));
    memset(g_scope_agg, 0, sizeof(g_scope_agg));
    memset(g_host_agg, 0, sizeof(g_host_agg));
    memset(g_out_buf, 0, sizeof(g_out_buf));
}

int main(int argc, char **argv)
{
    const char *dump_dir = "/var/log/hogs";
    const char *dev_path = "/dev/hogs";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            dump_dir = argv[++i];
        } else if (strcmp(argv[i], "-D") == 0 && i + 1 < argc) {
            dev_path = argv[++i];
        } else {
            log_err("Usage: hogsd [-d /var/log/hogs] [-D /dev/hogs]\n");
            return 2;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    (void)mkdir(dump_dir, 0755);
    int dump_dir_fd = open(dump_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dump_dir_fd < 0) {
        log_err("hogsd: failed to open dump directory\n");
        return 1;
    }

    int dev_fd = open(dev_path, O_RDONLY | O_CLOEXEC);
    if (dev_fd < 0) {
        log_err("hogsd: failed to open /dev/hogs\n");
        close(dump_dir_fd);
        return 1;
    }

    prefault_memory();
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        log_err("hogsd: mlockall(MCL_CURRENT | MCL_FUTURE) failed\n");
        close(dev_fd);
        close(dump_dir_fd);
        return 1;
    }

    struct pollfd pfd;
    pfd.fd = dev_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    while (!g_stop) {
        int prc = poll(&pfd, 1, 1000);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            log_err("hogsd: poll error on /dev/hogs\n");
            break;
        }
        if (prc == 0 || !(pfd.revents & POLLIN)) {
            continue;
        }

        ssize_t rd = read(dev_fd, &g_snap, sizeof(g_snap));
        if (rd < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            log_err("hogsd: read error on /dev/hogs\n");
            break;
        }
        if ((size_t)rd < sizeof(struct hogs_snap_hdr)) {
            continue;
        }
        if (g_snap.hdr.magic != HOGS_ABI_MAGIC || g_snap.hdr.version != HOGS_ABI_VERSION) {
            log_err("hogsd: ABI magic/version mismatch\n");
            continue;
        }

        (void)format_and_write_dump(dump_dir_fd);
    }

    close(dev_fd);
    close(dump_dir_fd);
    return 0;
}
