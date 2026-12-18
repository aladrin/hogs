// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_WORKERS 96
#define MAX_PAIRS   (MAX_WORKERS / 2)
#define PAGE_SZ     4096ULL
#define CHUNK_SMALL (256ULL * 1024ULL)
#define CHUNK_LARGE (1024ULL * 1024ULL)
#define MAX_CHUNKS  1024

enum archetype_kind {
    ARCH_MONOLITH = 0,
    ARCH_MEDIUM_POOL = 1,
    ARCH_CSW_SWARM = 2,
    ARCH_HYBRID_DECOY = 3,
    ARCH_SHMEM_CHURN = 4
};

enum run_phase {
    PHASE_WARMUP = 0,
    PHASE_BREACH = 1,
    PHASE_HOLD = 2,
    PHASE_EXIT = 3
};

struct worker_slot {
    pid_t pid;
    char role[16];
    char comm[16];
    uint64_t warmup_priv_bytes;
    uint64_t breach_priv_bytes;
    uint64_t warmup_shmem_off;
    uint64_t warmup_shmem_len;
    uint64_t breach_shmem_off;
    uint64_t breach_shmem_len;
    int csw_warmup_rounds;
    int csw_step_rounds;
    int do_fork_churn;
    _Atomic uint64_t touched_bytes;
    _Atomic uint64_t csw_ops;
    _Atomic int ready;
};

struct shared_ctrl {
    _Atomic int phase;
    _Atomic int ready_workers;
    int num_workers;
    struct worker_slot slots[MAX_WORKERS];
};

struct lane_cfg {
    char lane_id[16];
    char archetype_str[24];
    enum archetype_kind archetype;
    int wave;
    int lane;
    int mem_max_mib;
    int num_workers;
    char oom_policy[24];
    int oom_group;
    int csw_rounds;
    int jitter_ms;
    char manifest_path[PATH_MAX];
    char go_file[PATH_MAX];
};

static void sleep_ms(int ms)
{
    if (ms <= 0) {
        return;
    }
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int write_str_file(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    size_t len = strlen(val);
    ssize_t wr = write(fd, val, len);
    close(fd);
    return (wr == (ssize_t)len) ? 0 : -1;
}

static int find_self_cgroup_dir(char *out, size_t out_sz)
{
    FILE *fp = fopen("/proc/self/cgroup", "re");
    if (!fp) {
        return -1;
    }
    char line[PATH_MAX];
    int rc = -1;
    while (fgets(line, (int)sizeof(line), fp)) {
        if (strncmp(line, "0::/", 4) == 0) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
                line[--len] = '\0';
            }
            const char *rel = line + 3;
            int n = snprintf(out, out_sz, "/sys/fs/cgroup%s", rel);
            if (n > 0 && (size_t)n < out_sz) {
                rc = 0;
            }
            break;
        }
    }
    fclose(fp);
    return rc;
}

static uint64_t read_cgroup_oom_kills(const char *cg_dir)
{
    if (!cg_dir || cg_dir[0] == '\0') {
        return 0;
    }
    char path[PATH_MAX + 32];
    int n = snprintf(path, sizeof(path), "%s/memory.events", cg_dir);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return 0;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    char buf[512];
    ssize_t rd = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (rd <= 0) {
        return 0;
    }
    buf[rd] = '\0';

    uint64_t kills = 0;
    char *saveptr = NULL;
    for (char *ln = strtok_r(buf, "\n", &saveptr); ln; ln = strtok_r(NULL, "\n", &saveptr)) {
        unsigned long long v = 0;
        if (sscanf(ln, "oom_kill %llu", &v) == 1) {
            kills += (uint64_t)v;
        } else if (sscanf(ln, "oom_group_kill %llu", &v) == 1) {
            kills += (uint64_t)v;
        }
    }
    return kills;
}

static uint64_t align_page(uint64_t bytes)
{
    return (bytes + PAGE_SZ - 1ULL) & ~(PAGE_SZ - 1ULL);
}

static void touch_pages(uint8_t *base, uint64_t len, uint8_t salt)
{
    volatile uint8_t *v = (volatile uint8_t *)base;
    for (uint64_t off = 0; off < len; off += PAGE_SZ) {
        v[off] = (uint8_t)(salt ^ (uint8_t)(off >> 12) ^ 0xA5U);
    }
    if (len > 0) {
        v[len - 1] = (uint8_t)(salt ^ 0x5AU);
    }
    __asm__ __volatile__("" : : "r"(base) : "memory");
}

static bool do_csw_burst(int rfd, int wfd, bool is_even, int rounds, _Atomic uint64_t *ops)
{
    if (rounds <= 0) {
        return false;
    }
    if (rfd < 0 || wfd < 0) {
        for (int r = 0; r < rounds; r++) {
            sched_yield();
            atomic_fetch_add_explicit(ops, 1, memory_order_relaxed);
        }
        return false;
    }

    uint8_t tok = 0x42U;
    if (is_even) {
        if (write(wfd, &tok, 1) != 1) {
            return false;
        }
        for (int r = 0; r < rounds; r++) {
            if (read(rfd, &tok, 1) != 1) {
                return false;
            }
            atomic_fetch_add_explicit(ops, 1, memory_order_relaxed);
            if ((r & 3) == 0) {
                sched_yield();
            }
            if (r + 1 < rounds) {
                tok++;
                if (write(wfd, &tok, 1) != 1) {
                    return false;
                }
            }
        }
    } else {
        for (int r = 0; r < rounds; r++) {
            if (read(rfd, &tok, 1) != 1) {
                return false;
            }
            atomic_fetch_add_explicit(ops, 1, memory_order_relaxed);
            if ((r & 3) == 0) {
                sched_yield();
            }
            tok++;
            if (write(wfd, &tok, 1) != 1) {
                return false;
            }
        }
    }
    return true;
}

static void run_one_fork_churn(const char *lane_id)
{
    pid_t cpid = fork();
    if (cpid < 0) {
        return;
    }
    if (cpid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        (void)write_str_file("/proc/self/oom_score_adj", "0\n");
        char ccomm[16];
        snprintf(ccomm, sizeof(ccomm), "%.8s-churn", lane_id);
        prctl(PR_SET_NAME, ccomm, 0, 0, 0);

        size_t sz = 256ULL * 1024ULL;
        uint8_t *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
            touch_pages(p, sz, (uint8_t)getpid());
            for (int k = 0; k < 4; k++) {
                sched_yield();
            }
            munmap(p, sz);
        }
        _exit(0);
    }
    int st = 0;
    while (waitpid(cpid, &st, 0) < 0 && errno == EINTR) {
    }
}

static void worker_loop(
    int idx,
    const struct lane_cfg *cfg,
    struct shared_ctrl *ctrl,
    uint8_t *shmem_region,
    int rfd,
    int wfd,
    bool is_even
)
{
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    (void)write_str_file("/proc/self/oom_score_adj", "0\n");

    struct worker_slot *slot = &ctrl->slots[idx];
    prctl(PR_SET_NAME, slot->comm, 0, 0, 0);

    uint8_t salt = (uint8_t)((unsigned)getpid() & 0xFFU);
    uint8_t *warmup_buf = NULL;
    uint8_t *chunks[MAX_CHUNKS];
    size_t chunk_lens[MAX_CHUNKS];
    size_t chunk_cnt = 0;
    bool pipe_alive = (rfd >= 0 && wfd >= 0);

    if (slot->warmup_priv_bytes > 0) {
        warmup_buf = mmap(
            NULL,
            (size_t)slot->warmup_priv_bytes,
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS,
            -1,
            0
        );
        if (warmup_buf != MAP_FAILED) {
            touch_pages(warmup_buf, slot->warmup_priv_bytes, salt);
            atomic_fetch_add_explicit(&slot->touched_bytes, slot->warmup_priv_bytes, memory_order_relaxed);
        } else {
            warmup_buf = NULL;
        }
    }

    if (shmem_region && slot->warmup_shmem_len > 0) {
        touch_pages(shmem_region + slot->warmup_shmem_off, slot->warmup_shmem_len, salt);
        atomic_fetch_add_explicit(&slot->touched_bytes, slot->warmup_shmem_len, memory_order_relaxed);
    }

    if (slot->csw_warmup_rounds > 0) {
        pipe_alive = do_csw_burst(rfd, wfd, is_even, slot->csw_warmup_rounds, &slot->csw_ops);
    }

    if (slot->do_fork_churn) {
        for (int c = 0; c < 6; c++) {
            run_one_fork_churn(cfg->lane_id);
        }
    }

    atomic_store_explicit(&slot->ready, 1, memory_order_release);
    atomic_fetch_add_explicit(&ctrl->ready_workers, 1, memory_order_acq_rel);

    while (atomic_load_explicit(&ctrl->phase, memory_order_acquire) == PHASE_WARMUP) {
        if (slot->csw_step_rounds > 0) {
            sched_yield();
        } else {
            sleep_ms(5);
        }
    }

    if (shmem_region && slot->breach_shmem_len > 0 &&
        atomic_load_explicit(&ctrl->phase, memory_order_acquire) == PHASE_BREACH) {
        uint64_t pos = 0;
        while (pos < slot->breach_shmem_len &&
               atomic_load_explicit(&ctrl->phase, memory_order_acquire) == PHASE_BREACH) {
            uint64_t step = slot->breach_shmem_len - pos;
            if (step > CHUNK_SMALL) {
                step = CHUNK_SMALL;
            }
            touch_pages(shmem_region + slot->breach_shmem_off + pos, step, (uint8_t)(salt + 1U));
            atomic_fetch_add_explicit(&slot->touched_bytes, step, memory_order_relaxed);
            pos += step;
        }
    }

    uint64_t extra_target = 0;
    if (slot->breach_priv_bytes > slot->warmup_priv_bytes) {
        extra_target = slot->breach_priv_bytes - slot->warmup_priv_bytes;
    }
    uint64_t step_unit = (cfg->archetype == ARCH_MONOLITH) ? CHUNK_LARGE : CHUNK_SMALL;
    uint64_t allocated_extra = 0;

    while (allocated_extra < extra_target &&
           chunk_cnt < MAX_CHUNKS &&
           atomic_load_explicit(&ctrl->phase, memory_order_acquire) == PHASE_BREACH) {
        uint64_t req = extra_target - allocated_extra;
        if (req > step_unit) {
            req = step_unit;
        }
        req = align_page(req);

        uint8_t *p = mmap(NULL, (size_t)req, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            sleep_ms(2);
            continue;
        }
        touch_pages(p, req, (uint8_t)(salt ^ (uint8_t)chunk_cnt));
        chunks[chunk_cnt] = p;
        chunk_lens[chunk_cnt] = (size_t)req;
        chunk_cnt++;
        allocated_extra += req;
        atomic_fetch_add_explicit(&slot->touched_bytes, req, memory_order_relaxed);

        if (slot->csw_step_rounds > 0) {
            if (pipe_alive) {
                pipe_alive = do_csw_burst(rfd, wfd, is_even, slot->csw_step_rounds, &slot->csw_ops);
            } else {
                do_csw_burst(-1, -1, is_even, slot->csw_step_rounds, &slot->csw_ops);
            }
        }
        if (slot->do_fork_churn && (chunk_cnt & 1U) == 0U) {
            run_one_fork_churn(cfg->lane_id);
        }
        if (cfg->archetype == ARCH_MEDIUM_POOL) {
            sleep_ms(2 + (idx % 4));
        }
    }

    while (atomic_load_explicit(&ctrl->phase, memory_order_acquire) != PHASE_EXIT) {
        if (slot->csw_step_rounds > 0) {
            sched_yield();
            atomic_fetch_add_explicit(&slot->csw_ops, 1, memory_order_relaxed);
            sleep_ms(2);
        } else {
            sleep_ms(10);
        }
    }

    for (size_t i = 0; i < chunk_cnt; i++) {
        munmap(chunks[i], chunk_lens[i]);
    }
    if (warmup_buf) {
        munmap(warmup_buf, (size_t)slot->warmup_priv_bytes);
    }
    if (rfd >= 0) {
        close(rfd);
    }
    if (wfd >= 0) {
        close(wfd);
    }
    _exit(0);
}

static void plan_worker_slots(
    const struct lane_cfg *cfg,
    struct shared_ctrl *ctrl,
    uint64_t *out_shmem_total,
    int *out_first_csw_idx
)
{
    uint64_t mem_bytes = (uint64_t)cfg->mem_max_mib * 1024ULL * 1024ULL;
    int n = cfg->num_workers;
    ctrl->num_workers = n;
    *out_shmem_total = 0;
    *out_first_csw_idx = 0;

    uint64_t proc_overhead = (uint64_t)n * 384ULL * 1024ULL;
    uint64_t raw_warmup = (mem_bytes * 50ULL) / 100ULL;
    uint64_t warmup_budget = (raw_warmup > proc_overhead + (uint64_t)n * 64ULL * 1024ULL)
                                 ? (raw_warmup - proc_overhead)
                                 : ((uint64_t)n * 64ULL * 1024ULL);
    if (warmup_budget > (mem_bytes * 58ULL) / 100ULL) {
        warmup_budget = (mem_bytes * 58ULL) / 100ULL;
    }
    uint64_t breach_budget = (mem_bytes * 148ULL) / 100ULL;

    if (cfg->archetype == ARCH_MONOLITH) {
        struct worker_slot *s = &ctrl->slots[0];
        snprintf(s->role, sizeof(s->role), "MONOLITH");
        snprintf(s->comm, sizeof(s->comm), "%.9s-mono", cfg->lane_id);
        s->warmup_priv_bytes = align_page(warmup_budget);
        s->breach_priv_bytes = align_page(breach_budget);
        s->csw_warmup_rounds = 0;
        s->csw_step_rounds = 0;
        *out_first_csw_idx = 1;
        return;
    }

    if (cfg->archetype == ARCH_MEDIUM_POOL) {
        uint64_t weight_sum = 0;
        for (int i = 0; i < n; i++) {
            weight_sum += (uint64_t)(100 + (i % 4) * 25);
        }
        for (int i = 0; i < n; i++) {
            uint64_t w = (uint64_t)(100 + (i % 4) * 25);
            struct worker_slot *s = &ctrl->slots[i];
            snprintf(s->role, sizeof(s->role), "MEDIUM");
            snprintf(s->comm, sizeof(s->comm), "%.10s-med", cfg->lane_id);
            s->warmup_priv_bytes = align_page((warmup_budget * w) / weight_sum);
            s->breach_priv_bytes = align_page((breach_budget * w) / weight_sum);
            s->csw_warmup_rounds = 60;
            s->csw_step_rounds = 4;
        }
        *out_first_csw_idx = 0;
        return;
    }

    if (cfg->archetype == ARCH_CSW_SWARM) {
        uint64_t per_warm = align_page(warmup_budget / (uint64_t)n);
        uint64_t per_breach = align_page(breach_budget / (uint64_t)n);
        for (int i = 0; i < n; i++) {
            struct worker_slot *s = &ctrl->slots[i];
            snprintf(s->role, sizeof(s->role), "SWARM");
            snprintf(s->comm, sizeof(s->comm), "%.8s-swarm", cfg->lane_id);
            s->warmup_priv_bytes = per_warm;
            s->breach_priv_bytes = per_breach;
            s->csw_warmup_rounds = cfg->csw_rounds;
            s->csw_step_rounds = 16;
        }
        *out_first_csw_idx = 0;
        return;
    }

    if (cfg->archetype == ARCH_HYBRID_DECOY) {
        int swarm_n = (n > 1) ? (n - 1) : 1;
        uint64_t decoy_warm = align_page((mem_bytes * 30ULL) / 100ULL);
        uint64_t decoy_breach = align_page((mem_bytes * 38ULL) / 100ULL);
        uint64_t rem_warm = (warmup_budget > decoy_warm + (uint64_t)swarm_n * 64ULL * 1024ULL)
                                ? (warmup_budget - decoy_warm)
                                : ((uint64_t)swarm_n * 64ULL * 1024ULL);
        uint64_t swarm_breach_total = (mem_bytes * 110ULL) / 100ULL;

        struct worker_slot *d = &ctrl->slots[0];
        snprintf(d->role, sizeof(d->role), "DECOY");
        snprintf(d->comm, sizeof(d->comm), "%.8s-decoy", cfg->lane_id);
        d->warmup_priv_bytes = decoy_warm;
        d->breach_priv_bytes = decoy_breach;
        d->csw_warmup_rounds = 0;
        d->csw_step_rounds = 0;

        uint64_t per_warm = align_page(rem_warm / (uint64_t)swarm_n);
        uint64_t per_breach = align_page(swarm_breach_total / (uint64_t)swarm_n);
        for (int i = 1; i < n; i++) {
            struct worker_slot *s = &ctrl->slots[i];
            snprintf(s->role, sizeof(s->role), "SWARM");
            snprintf(s->comm, sizeof(s->comm), "%.8s-hswrm", cfg->lane_id);
            s->warmup_priv_bytes = per_warm;
            s->breach_priv_bytes = per_breach;
            s->csw_warmup_rounds = cfg->csw_rounds;
            s->csw_step_rounds = 16;
        }
        *out_first_csw_idx = 1;
        return;
    }

    /* ARCH_SHMEM_CHURN */
    uint64_t shmem_warm = align_page((warmup_budget * 40ULL) / 100ULL);
    uint64_t shmem_total = align_page((mem_bytes * 45ULL) / 100ULL);
    if (shmem_warm > shmem_total) {
        shmem_warm = shmem_total;
    }
    uint64_t shmem_extra = shmem_total - shmem_warm;
    uint64_t priv_warm_total = (warmup_budget > shmem_warm) ? (warmup_budget - shmem_warm) : ((uint64_t)n * 64ULL * 1024ULL);
    uint64_t priv_breach_total = (mem_bytes * 105ULL) / 100ULL;

    uint64_t warm_slice = align_page(shmem_warm / (uint64_t)n);
    uint64_t extra_slice = align_page(shmem_extra / (uint64_t)n);
    *out_shmem_total = warm_slice * (uint64_t)n + extra_slice * (uint64_t)n;

    for (int i = 0; i < n; i++) {
        struct worker_slot *s = &ctrl->slots[i];
        snprintf(s->role, sizeof(s->role), "SHMEM");
        snprintf(s->comm, sizeof(s->comm), "%.8s-shmem", cfg->lane_id);
        s->warmup_priv_bytes = align_page(priv_warm_total / (uint64_t)n);
        s->breach_priv_bytes = align_page(priv_breach_total / (uint64_t)n);
        s->warmup_shmem_off = (uint64_t)i * warm_slice;
        s->warmup_shmem_len = warm_slice;
        s->breach_shmem_off = warm_slice * (uint64_t)n + (uint64_t)i * extra_slice;
        s->breach_shmem_len = extra_slice;
        s->csw_warmup_rounds = 120;
        s->csw_step_rounds = 8;
        s->do_fork_churn = (i < 2) ? 1 : 0;
    }
    *out_first_csw_idx = 0;
}

static int write_manifest(const struct lane_cfg *cfg, const struct shared_ctrl *ctrl, const char *cg_dir)
{
    char tmp_path[PATH_MAX + 16];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", cfg->manifest_path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        return -1;
    }

    FILE *fp = fopen(tmp_path, "we");
    if (!fp) {
        return -1;
    }

    fprintf(fp, "lane_id=%s\n", cfg->lane_id);
    fprintf(fp, "wave=%d\n", cfg->wave);
    fprintf(fp, "lane=%d\n", cfg->lane);
    fprintf(fp, "archetype=%s\n", cfg->archetype_str);
    fprintf(fp, "mem_max_mib=%d\n", cfg->mem_max_mib);
    fprintf(fp, "oom_policy=%s\n", cfg->oom_policy);
    fprintf(fp, "oom_group=%d\n", cfg->oom_group);
    fprintf(fp, "csw_rounds=%d\n", cfg->csw_rounds);
    fprintf(fp, "jitter_ms=%d\n", cfg->jitter_ms);
    fprintf(fp, "cgroup_dir=%s\n", cg_dir);
    fprintf(fp, "supervisor_pid=%d\n", (int)getpid());
    fprintf(fp, "num_workers=%d\n", ctrl->num_workers);

    fprintf(fp, "worker_pids=");
    for (int i = 0; i < ctrl->num_workers; i++) {
        fprintf(fp, "%s%d", (i == 0) ? "" : ",", (int)ctrl->slots[i].pid);
    }
    fprintf(fp, "\n");

    fprintf(fp, "worker_detail=");
    for (int i = 0; i < ctrl->num_workers; i++) {
        const struct worker_slot *s = &ctrl->slots[i];
        uint64_t warm_kib = (s->warmup_priv_bytes + s->warmup_shmem_len) / 1024ULL;
        uint64_t breach_kib = (s->breach_priv_bytes + s->warmup_shmem_len + s->breach_shmem_len) / 1024ULL;
        fprintf(
            fp,
            "%s%d:%s:%s:%" PRIu64 ":%" PRIu64,
            (i == 0) ? "" : ";",
            (int)s->pid,
            s->role,
            s->comm,
            warm_kib,
            breach_kib
        );
    }
    fprintf(fp, "\n");

    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    return rename(tmp_path, cfg->manifest_path);
}

static int parse_args(int argc, char **argv, struct lane_cfg *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->lane_id, sizeof(cfg->lane_id), "w1l1");
    snprintf(cfg->archetype_str, sizeof(cfg->archetype_str), "MONOLITH");
    snprintf(cfg->oom_policy, sizeof(cfg->oom_policy), "stop");
    cfg->wave = 1;
    cfg->lane = 1;
    cfg->mem_max_mib = 96;
    cfg->num_workers = 1;
    cfg->csw_rounds = 500;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--lane-id") == 0 && i + 1 < argc) {
            snprintf(cfg->lane_id, sizeof(cfg->lane_id), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--wave") == 0 && i + 1 < argc) {
            cfg->wave = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--lane") == 0 && i + 1 < argc) {
            cfg->lane = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--archetype") == 0 && i + 1 < argc) {
            snprintf(cfg->archetype_str, sizeof(cfg->archetype_str), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--mem-max-mib") == 0 && i + 1 < argc) {
            cfg->mem_max_mib = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--workers") == 0 && i + 1 < argc) {
            cfg->num_workers = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--oom-policy") == 0 && i + 1 < argc) {
            snprintf(cfg->oom_policy, sizeof(cfg->oom_policy), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--oom-group") == 0 && i + 1 < argc) {
            cfg->oom_group = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--csw-rounds") == 0 && i + 1 < argc) {
            cfg->csw_rounds = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--jitter-ms") == 0 && i + 1 < argc) {
            cfg->jitter_ms = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) {
            snprintf(cfg->manifest_path, sizeof(cfg->manifest_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--go-file") == 0 && i + 1 < argc) {
            snprintf(cfg->go_file, sizeof(cfg->go_file), "%s", argv[++i]);
        } else {
            fprintf(stderr, "Unknown or incomplete argument: %s\n", argv[i]);
            return -1;
        }
    }

    if (strcmp(cfg->archetype_str, "MONOLITH") == 0) {
        cfg->archetype = ARCH_MONOLITH;
        cfg->num_workers = 1;
    } else if (strcmp(cfg->archetype_str, "MEDIUM_POOL") == 0) {
        cfg->archetype = ARCH_MEDIUM_POOL;
    } else if (strcmp(cfg->archetype_str, "CSW_SWARM") == 0) {
        cfg->archetype = ARCH_CSW_SWARM;
    } else if (strcmp(cfg->archetype_str, "HYBRID_DECOY") == 0) {
        cfg->archetype = ARCH_HYBRID_DECOY;
        if (cfg->num_workers < 3) {
            cfg->num_workers = 17;
        }
    } else if (strcmp(cfg->archetype_str, "SHMEM_CHURN") == 0) {
        cfg->archetype = ARCH_SHMEM_CHURN;
    } else {
        fprintf(stderr, "Unsupported archetype: %s\n", cfg->archetype_str);
        return -1;
    }

    if (cfg->num_workers < 1) {
        cfg->num_workers = 1;
    }
    if (cfg->num_workers > MAX_WORKERS) {
        cfg->num_workers = MAX_WORKERS;
    }
    if (cfg->mem_max_mib < 32) {
        cfg->mem_max_mib = 32;
    }
    return 0;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    struct lane_cfg cfg;
    if (parse_args(argc, argv, &cfg) != 0) {
        return 2;
    }

    char cg_dir[PATH_MAX];
    cg_dir[0] = '\0';
    if (find_self_cgroup_dir(cg_dir, sizeof(cg_dir)) == 0 && cfg.oom_group == 1) {
        char grp_path[PATH_MAX + 32];
        int n = snprintf(grp_path, sizeof(grp_path), "%s/memory.oom.group", cg_dir);
        if (n > 0 && (size_t)n < sizeof(grp_path)) {
            (void)write_str_file(grp_path, "1\n");
        }
    }

    struct shared_ctrl *ctrl = mmap(
        NULL,
        sizeof(*ctrl),
        PROT_READ | PROT_WRITE,
        MAP_SHARED | MAP_ANONYMOUS,
        -1,
        0
    );
    if (ctrl == MAP_FAILED) {
        perror("mmap shared_ctrl");
        return 1;
    }
    memset(ctrl, 0, sizeof(*ctrl));
    atomic_store_explicit(&ctrl->phase, PHASE_WARMUP, memory_order_relaxed);

    uint64_t shmem_total = 0;
    int first_csw_idx = 0;
    plan_worker_slots(&cfg, ctrl, &shmem_total, &first_csw_idx);

    uint8_t *shmem_region = NULL;
    if (shmem_total > 0) {
        shmem_region = mmap(
            NULL,
            (size_t)shmem_total,
            PROT_READ | PROT_WRITE,
            MAP_SHARED | MAP_ANONYMOUS,
            -1,
            0
        );
        if (shmem_region == MAP_FAILED) {
            shmem_region = NULL;
        }
    }

    int csw_count = (cfg.num_workers > first_csw_idx) ? (cfg.num_workers - first_csw_idx) : 0;
    int num_pairs = csw_count / 2;
    int pipe_ab[MAX_PAIRS][2];
    int pipe_ba[MAX_PAIRS][2];

    for (int p = 0; p < num_pairs; p++) {
        if (pipe2(pipe_ab[p], O_CLOEXEC) != 0 || pipe2(pipe_ba[p], O_CLOEXEC) != 0) {
            perror("pipe2");
            return 1;
        }
    }

    for (int i = 0; i < cfg.num_workers; i++) {
        int rfd = -1;
        int wfd = -1;
        bool is_even = false;

        if (i >= first_csw_idx) {
            int rel = i - first_csw_idx;
            int p = rel / 2;
            if (p < num_pairs) {
                if ((rel % 2) == 0) {
                    is_even = true;
                    rfd = pipe_ba[p][0];
                    wfd = pipe_ab[p][1];
                } else {
                    is_even = false;
                    rfd = pipe_ab[p][0];
                    wfd = pipe_ba[p][1];
                }
            }
        }

        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return 1;
        }
        if (pid == 0) {
            for (int p = 0; p < num_pairs; p++) {
                int fds[4] = { pipe_ab[p][0], pipe_ab[p][1], pipe_ba[p][0], pipe_ba[p][1] };
                for (int k = 0; k < 4; k++) {
                    if (fds[k] != rfd && fds[k] != wfd) {
                        close(fds[k]);
                    }
                }
            }
            worker_loop(i, &cfg, ctrl, shmem_region, rfd, wfd, is_even);
        }
        ctrl->slots[i].pid = pid;
    }

    for (int p = 0; p < num_pairs; p++) {
        close(pipe_ab[p][0]);
        close(pipe_ab[p][1]);
        close(pipe_ba[p][0]);
        close(pipe_ba[p][1]);
    }

    char sup_comm[16];
    snprintf(sup_comm, sizeof(sup_comm), "%.10s-sup", cfg.lane_id);
    prctl(PR_SET_NAME, sup_comm, 0, 0, 0);
    (void)write_str_file("/proc/self/oom_score_adj", "-900\n");

    uint64_t t0 = mono_ms();
    while (atomic_load_explicit(&ctrl->ready_workers, memory_order_acquire) < cfg.num_workers) {
        int st = 0;
        if (waitpid(-1, &st, WNOHANG) > 0) {
            break;
        }
        if (mono_ms() - t0 > 6000ULL) {
            break;
        }
        sleep_ms(5);
    }

    if (cfg.manifest_path[0] != '\0') {
        (void)write_manifest(&cfg, ctrl, cg_dir);
    }

    if (cfg.go_file[0] != '\0') {
        uint64_t tw = mono_ms();
        while (access(cfg.go_file, F_OK) != 0) {
            if (mono_ms() - tw > 5000ULL) {
                break;
            }
            sleep_ms(10);
        }
    }

    sleep_ms(cfg.jitter_ms);

    uint64_t base_kills = read_cgroup_oom_kills(cg_dir);
    atomic_store_explicit(&ctrl->phase, PHASE_BREACH, memory_order_release);

    int live_children = cfg.num_workers;
    bool oom_seen = false;
    uint64_t breach_start = mono_ms();

    while (live_children > 0) {
        int st = 0;
        pid_t dead;
        while ((dead = waitpid(-1, &st, WNOHANG)) > 0) {
            live_children--;
            if (WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL) {
                oom_seen = true;
            }
        }
        if (!oom_seen && read_cgroup_oom_kills(cg_dir) > base_kills) {
            oom_seen = true;
        }
        if (oom_seen) {
            atomic_store_explicit(&ctrl->phase, PHASE_HOLD, memory_order_release);
            break;
        }
        if (mono_ms() - breach_start > 12000ULL) {
            break;
        }
        sleep_ms(2);
    }

    if (oom_seen && live_children > 0) {
        sleep_ms(350);
    }

    atomic_store_explicit(&ctrl->phase, PHASE_EXIT, memory_order_release);

    uint64_t drain_start = mono_ms();
    while (live_children > 0 && mono_ms() - drain_start < 3000ULL) {
        int st = 0;
        pid_t dead = waitpid(-1, &st, WNOHANG);
        if (dead > 0) {
            live_children--;
        } else if (dead < 0 && errno == ECHILD) {
            live_children = 0;
            break;
        } else {
            sleep_ms(10);
        }
    }

    if (live_children > 0) {
        for (int i = 0; i < cfg.num_workers; i++) {
            if (ctrl->slots[i].pid > 0) {
                kill(ctrl->slots[i].pid, SIGKILL);
            }
        }
        while (waitpid(-1, NULL, 0) > 0) {
        }
    }

    if (shmem_region) {
        munmap(shmem_region, (size_t)shmem_total);
    }
    munmap(ctrl, sizeof(*ctrl));
    return oom_seen ? 99 : 0;
}
