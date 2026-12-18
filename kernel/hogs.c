// SPDX-License-Identifier: GPL-2.0-only
#include <linux/atomic.h>
#include <linux/cgroup.h>
#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/oom.h>
#include <linux/pgtable.h>
#include <linux/poll.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

#include "hogs_abi.h"

#if defined(CONFIG_X86_64)
#define HOGS_PT_PARM1(r) ((r)->di)
#define HOGS_PT_PARM2(r) ((r)->si)
#elif defined(CONFIG_ARM64)
#define HOGS_PT_PARM1(r) ((r)->regs[0])
#define HOGS_PT_PARM2(r) ((r)->regs[1])
#else
#error "hogs requires CONFIG_X86_64 or CONFIG_ARM64"
#endif

#define MAX_ACTIVE_EPISODES 16

static unsigned int nr_slots = HOGS_DEFAULT_SLOTS;
module_param(nr_slots, uint, 0444);
MODULE_PARM_DESC(nr_slots, "Pre-allocated OOM snapshot ring slots (2..64, default 8)");

enum slot_state {
    SLOT_FREE = 0,
    SLOT_WRITING = 1,
    SLOT_READY = 2,
    SLOT_DRAINING = 3
};

struct hogs_ring_slot {
    enum slot_state state;
    struct hogs_snapshot snap;
};

struct active_episode {
    struct task_struct *owner;
    const struct mem_cgroup *memcg;
    int slot_idx;
    bool active;
};

struct krp_ep_data {
    int ep_idx;
};

static struct hogs_ring_slot *ring_slots;
static struct active_episode episodes[MAX_ACTIVE_EPISODES];
static DEFINE_RAW_SPINLOCK(ring_lock);
static DECLARE_WAIT_QUEUE_HEAD(hogs_wq);
static DEFINE_MUTEX(hogs_read_mutex);
static atomic_t reader_open = ATOMIC_INIT(0);
static atomic64_t dropped_counter = ATOMIC64_INIT(0);
static __u64 next_seq;

static inline __u64 pages_to_kib(unsigned long pages)
{
    return (__u64)pages << (PAGE_SHIFT - 10);
}

static __u32 map_oom_constraint(enum oom_constraint c)
{
    switch (c) {
    case CONSTRAINT_NONE:
        return HOGS_ABI_CONSTRAINT_NONE;
    case CONSTRAINT_CPUSET:
        return HOGS_ABI_CONSTRAINT_CPUSET;
    case CONSTRAINT_MEMORY_POLICY:
        return HOGS_ABI_CONSTRAINT_MEMPOLICY;
    case CONSTRAINT_MEMCG:
        return HOGS_ABI_CONSTRAINT_MEMCG;
    default:
        return HOGS_ABI_CONSTRAINT_UNKNOWN;
    }
}

static void safe_copy_kstr(char *dst, size_t dst_sz, const char *src)
{
    size_t i;
    char ch;

    if (!dst || dst_sz == 0)
        return;
    dst[0] = '\0';
    if (!src)
        return;

    for (i = 0; i + 1 < dst_sz; i++) {
        if (copy_from_kernel_nofault(&ch, src + i, 1) != 0)
            break;
        if (ch == '\0')
            break;
        dst[i] = (ch >= 0x20 && ch < 0x7f) ? ch : ' ';
    }
    dst[i] = '\0';
}

static void format_bracket_comm(char *dst, size_t dst_sz, const char *comm)
{
    size_t n;

    if (dst_sz < 4) {
        if (dst_sz > 0)
            dst[0] = '\0';
        return;
    }
    n = strnlen(comm, HOGS_COMM_LEN - 1);
    if (n + 2 >= dst_sz)
        n = dst_sz - 3;
    dst[0] = '[';
    memcpy(dst + 1, comm, n);
    dst[n + 1] = ']';
    dst[n + 2] = '\0';
}

static bool is_task_in_memcg(struct task_struct *p, const struct mem_cgroup *target_memcg)
{
    const struct cgroup_subsys_state *target_css;
    const struct cgroup_subsys_state *css;
    int depth;

    if (!target_memcg)
        return false;

    target_css = (const struct cgroup_subsys_state *)target_memcg;
    css = task_css(p, memory_cgrp_id);
    for (depth = 0; css && depth < 32; depth++) {
        if (css == target_css)
            return true;
        css = css->parent;
    }
    return false;
}

static bool translate_resident_user_pfn(struct mm_struct *mm, unsigned long addr, unsigned long *out_pfn)
{
    pgd_t *pgdp;
    pgd_t pgd;
    p4d_t *p4dp;
    p4d_t p4d;
    pud_t *pudp;
    pud_t pud;
    pmd_t *pmdp;
    pmd_t pmd;
    pte_t *ptep;
    pte_t pte;

    pgdp = pgd_offset(mm, addr);
    pgd = READ_ONCE(*pgdp);
    if (pgd_none(pgd) || pgd_bad(pgd) || !pgd_present(pgd))
        return false;

    p4dp = p4d_offset(pgdp, addr);
    p4d = READ_ONCE(*p4dp);
    if (p4d_none(p4d) || p4d_bad(p4d) || !p4d_present(p4d))
        return false;

    pudp = pud_offset(p4dp, addr);
    pud = READ_ONCE(*pudp);
    if (pud_none(pud) || !pud_present(pud))
        return false;
    if (pud_leaf(pud)) {
        *out_pfn = pud_pfn(pud) + ((addr & ~PUD_MASK) >> PAGE_SHIFT);
        return (*out_pfn != 0);
    }
    if (pud_bad(pud))
        return false;

    pmdp = pmd_offset(pudp, addr);
    pmd = READ_ONCE(*pmdp);
    if (pmd_none(pmd) || !pmd_present(pmd))
        return false;
    if (pmd_leaf(pmd)) {
        *out_pfn = pmd_pfn(pmd) + ((addr & ~PMD_MASK) >> PAGE_SHIFT);
        return (*out_pfn != 0);
    }
    if (pmd_bad(pmd))
        return false;

    ptep = pte_offset_kernel(pmdp, addr);
    pte = READ_ONCE(*ptep);
    if (!pte_present(pte) || pte_special(pte))
        return false;

    *out_pfn = pte_pfn(pte);
    return (*out_pfn != 0);
}

/*
 * Invoked with local IRQs disabled and p->alloc_lock held so mm and its
 * page-table pages remain pinned without acquiring mmap_read_lock or mmget.
 */
static void extract_resident_args_nofault(struct mm_struct *mm, struct hogs_proc_rec *rec)
{
    unsigned long arg_start;
    unsigned long arg_end;
    unsigned long total_len;
    unsigned long want;
    unsigned long copied;
    size_t trim;
    size_t i;

    arg_start = READ_ONCE(mm->arg_start);
    arg_end = READ_ONCE(mm->arg_end);

    if (!arg_start || arg_end <= arg_start || arg_start >= TASK_SIZE_MAX) {
        rec->flags |= HOGS_PROC_F_ARGS_NONRES;
        format_bracket_comm(rec->args, sizeof(rec->args), rec->comm);
        return;
    }

    total_len = arg_end - arg_start;
    want = total_len;
    if (want >= HOGS_ARGS_LEN) {
        want = HOGS_ARGS_LEN - 1;
        rec->flags |= HOGS_PROC_F_ARGS_TRUNC;
    }

    copied = 0;
    while (copied < want) {
        unsigned long addr;
        unsigned long page_off;
        unsigned long chunk;
        unsigned long pfn;
        const void *kaddr;

        addr = arg_start + copied;
        page_off = addr & ~PAGE_MASK;
        chunk = PAGE_SIZE - page_off;
        if (chunk > want - copied)
            chunk = want - copied;

        if (!translate_resident_user_pfn(mm, addr, &pfn))
            break;

        kaddr = (const void *)((unsigned long)__va(PFN_PHYS(pfn)) + page_off);
        if (copy_from_kernel_nofault(rec->args + copied, kaddr, chunk) != 0)
            break;

        copied += chunk;
    }

    if (copied == 0) {
        rec->flags |= HOGS_PROC_F_ARGS_NONRES;
        format_bracket_comm(rec->args, sizeof(rec->args), rec->comm);
        return;
    }

    if (copied < want)
        rec->flags |= HOGS_PROC_F_ARGS_TRUNC;

    trim = (size_t)copied;
    while (trim > 0 && rec->args[trim - 1] == '\0')
        trim--;

    if (trim == 0) {
        format_bracket_comm(rec->args, sizeof(rec->args), rec->comm);
        return;
    }

    for (i = 0; i < trim; i++) {
        unsigned char c = (unsigned char)rec->args[i];

        if (c == '\0' || c < 0x20U || c >= 0x7fU)
            rec->args[i] = ' ';
    }
    rec->args[trim] = '\0';
}

static void capture_process_table(
    struct hogs_snapshot *snap,
    struct task_struct *victim,
    const struct mem_cgroup *target_memcg
)
{
    __u64 t_start;
    struct task_struct *p;
    unsigned long irq_flags;
    __u32 total;
    __u32 captured;

    t_start = ktime_get_mono_fast_ns();
    total = 0;
    captured = 0;

    local_irq_save(irq_flags);
    rcu_read_lock();

    for_each_process(p) {
        struct hogs_proc_rec *rec;
        struct task_struct *parent;
        struct signal_struct *sig;
        struct task_struct *t;
        const struct cred *cred;
        __u64 sum_nvcsw;
        __u64 sum_nivcsw;
        __u32 thr_cnt;

        total++;
        if (captured >= HOGS_MAX_PROCS)
            continue;

        rec = &snap->procs[captured];
        memset(rec, 0, sizeof(*rec));

        rec->pid = (__s32)READ_ONCE(p->tgid);
        parent = rcu_dereference(p->real_parent);
        rec->ppid = parent ? (__s32)READ_ONCE(parent->tgid) : 0;

        cred = __task_cred(p);
        rec->uid = cred ? (__u32)__kuid_val(cred->uid) : 0;
        rec->state_char = task_state_to_char(p);

        memcpy(rec->comm, p->comm, HOGS_COMM_LEN - 1);
        rec->comm[HOGS_COMM_LEN - 1] = '\0';

        if (p == victim || (victim && rec->pid == (__s32)READ_ONCE(victim->tgid)))
            rec->flags |= HOGS_PROC_F_VICTIM;

        if (READ_ONCE(p->flags) & PF_KTHREAD)
            rec->flags |= HOGS_PROC_F_KTHREAD;

        if (target_memcg && is_task_in_memcg(p, target_memcg))
            rec->flags |= HOGS_PROC_F_IN_MEMCG;

        sum_nvcsw = 0;
        sum_nivcsw = 0;
        thr_cnt = 0;

        sig = READ_ONCE(p->signal);
        if (sig) {
            rec->oom_score_adj = (__s16)READ_ONCE(sig->oom_score_adj);
            sum_nvcsw = (__u64)READ_ONCE(sig->nvcsw);
            sum_nivcsw = (__u64)READ_ONCE(sig->nivcsw);
        }

        for_each_thread(p, t) {
            sum_nvcsw += (__u64)READ_ONCE(t->nvcsw);
            sum_nivcsw += (__u64)READ_ONCE(t->nivcsw);
            thr_cnt++;
            if (thr_cnt >= 4096U)
                break;
        }
        if (thr_cnt == 0)
            thr_cnt = 1;

        rec->nr_threads = thr_cnt;
        rec->nvcsw = sum_nvcsw;
        rec->nivcsw = sum_nivcsw;

        if (rec->flags & HOGS_PROC_F_KTHREAD) {
            format_bracket_comm(rec->args, sizeof(rec->args), rec->comm);
        } else if (spin_trylock(&p->alloc_lock)) {
            struct mm_struct *mm = p->mm;

            if (mm) {
                rec->vsz_kib = pages_to_kib(READ_ONCE(mm->total_vm));
                rec->anon_kib = pages_to_kib(get_mm_counter(mm, MM_ANONPAGES));
                rec->file_kib = pages_to_kib(get_mm_counter(mm, MM_FILEPAGES));
                rec->shmem_kib = pages_to_kib(get_mm_counter(mm, MM_SHMEMPAGES));
                rec->swap_kib = pages_to_kib(get_mm_counter(mm, MM_SWAPENTS));
                rec->pgtables_kib = (__u64)mm_pgtables_bytes(mm) >> 10;
                extract_resident_args_nofault(mm, rec);
            } else {
                rec->flags |= HOGS_PROC_F_ARGS_NONRES;
                format_bracket_comm(rec->args, sizeof(rec->args), rec->comm);
            }
            spin_unlock(&p->alloc_lock);
        } else {
            rec->flags |= HOGS_PROC_F_ARGS_NONRES;
            format_bracket_comm(rec->args, sizeof(rec->args), rec->comm);
        }

        captured++;
    }

    rcu_read_unlock();
    local_irq_restore(irq_flags);

    snap->hdr.total_procs = total;
    snap->hdr.captured_procs = captured;
    snap->hdr.capture_dur_ns = ktime_get_mono_fast_ns() - t_start;
}

static int claim_free_slot_locked(__u64 *out_seq)
{
    unsigned int i;

    for (i = 0; i < nr_slots; i++) {
        if (ring_slots[i].state == SLOT_FREE) {
            ring_slots[i].state = SLOT_WRITING;
            next_seq++;
            *out_seq = next_seq;
            return (int)i;
        }
    }
    return -1;
}

static void init_snap_hdr(struct hogs_snap_hdr *hdr, __u64 seq)
{
    memset(hdr, 0, sizeof(*hdr));
    hdr->magic = HOGS_ABI_MAGIC;
    hdr->version = HOGS_ABI_VERSION;
    hdr->seq = seq;
    hdr->real_ns = ktime_get_real_fast_ns();
    hdr->mono_ns = ktime_get_mono_fast_ns();
    hdr->dropped_events = (__u64)atomic64_read(&dropped_counter);
    hdr->constraint = HOGS_ABI_CONSTRAINT_UNKNOWN;
    hdr->trigger_pid = (__s32)READ_ONCE(current->tgid);
    memcpy(hdr->trigger_comm, current->comm, HOGS_COMM_LEN - 1);
    hdr->trigger_comm[HOGS_COMM_LEN - 1] = '\0';
}

static int oom_kp_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
    struct krp_ep_data *epd;
    const struct oom_control *oc_ptr;
    const char *msg_ptr;
    struct oom_control oc_copy;
    bool have_oc;
    unsigned long flags;
    int slot_idx;
    int ep_idx;
    __u64 seq;

    epd = (struct krp_ep_data *)ri->data;
    epd->ep_idx = -1;

    oc_ptr = (const struct oom_control *)HOGS_PT_PARM1(regs);
    msg_ptr = (const char *)HOGS_PT_PARM2(regs);
    have_oc = (oc_ptr && copy_from_kernel_nofault(&oc_copy, oc_ptr, sizeof(oc_copy)) == 0);

    slot_idx = -1;
    ep_idx = -1;
    seq = 0;

    raw_spin_lock_irqsave(&ring_lock, flags);
    for (ep_idx = 0; ep_idx < MAX_ACTIVE_EPISODES; ep_idx++) {
        if (!episodes[ep_idx].active)
            break;
    }
    if (ep_idx < MAX_ACTIVE_EPISODES) {
        slot_idx = claim_free_slot_locked(&seq);
        if (slot_idx >= 0) {
            episodes[ep_idx].active = true;
            episodes[ep_idx].owner = current;
            episodes[ep_idx].memcg = have_oc ? oc_copy.memcg : NULL;
            episodes[ep_idx].slot_idx = slot_idx;
            epd->ep_idx = ep_idx;
        }
    }
    raw_spin_unlock_irqrestore(&ring_lock, flags);

    if (slot_idx < 0) {
        atomic64_inc(&dropped_counter);
        return 0;
    }

    init_snap_hdr(&ring_slots[slot_idx].snap.hdr, seq);
    safe_copy_kstr(ring_slots[slot_idx].snap.hdr.message, HOGS_MSG_LEN, msg_ptr);

    if (have_oc) {
        struct hogs_snap_hdr *hdr = &ring_slots[slot_idx].snap.hdr;

        hdr->constraint = map_oom_constraint(oc_copy.constraint);
        hdr->order = (__s32)oc_copy.order;
        hdr->gfp_mask = (__u32)oc_copy.gfp_mask;
        hdr->totalpages = (__u64)oc_copy.totalpages;
        hdr->chosen_points = (__s64)oc_copy.chosen_points;
        if (oc_copy.memcg) {
            const struct cgroup_subsys_state *tcss;
            int css_id;

            tcss = (const struct cgroup_subsys_state *)oc_copy.memcg;
            css_id = 0;
            if (copy_from_kernel_nofault(&css_id, &tcss->id, sizeof(css_id)) == 0 && css_id > 0)
                hdr->memcg_id = (__u64)(unsigned int)css_id;
        }
    }

    return 0;
}

static int oom_kp_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
    struct krp_ep_data *epd;
    unsigned long flags;
    int ep_idx;
    int slot_idx;
    bool notify;

    epd = (struct krp_ep_data *)ri->data;
    ep_idx = epd->ep_idx;
    if (ep_idx < 0 || ep_idx >= MAX_ACTIVE_EPISODES)
        return 0;

    notify = false;
    raw_spin_lock_irqsave(&ring_lock, flags);
    if (episodes[ep_idx].active && episodes[ep_idx].owner == current) {
        slot_idx = episodes[ep_idx].slot_idx;
        episodes[ep_idx].active = false;
        episodes[ep_idx].owner = NULL;
        episodes[ep_idx].memcg = NULL;
        episodes[ep_idx].slot_idx = -1;

        if (slot_idx >= 0 && (unsigned int)slot_idx < nr_slots &&
            ring_slots[slot_idx].state == SLOT_WRITING) {
            if (ring_slots[slot_idx].snap.hdr.group_kills > 0) {
                ring_slots[slot_idx].state = SLOT_READY;
                notify = true;
            } else {
                ring_slots[slot_idx].state = SLOT_FREE;
            }
        }
    }
    raw_spin_unlock_irqrestore(&ring_lock, flags);

    if (notify)
        wake_up_interruptible(&hogs_wq);

    return 0;
}

static int inner_kp_pre(struct kprobe *p, struct pt_regs *regs)
{
    struct task_struct *victim;
    const char *msg_ptr;
    unsigned long flags;
    int i;
    int slot_idx;
    const struct mem_cgroup *target_memcg;
    bool found_ep;
    __u64 fallback_seq;

    victim = (struct task_struct *)HOGS_PT_PARM1(regs);
    msg_ptr = (const char *)HOGS_PT_PARM2(regs);
    if (!victim)
        return 0;

    slot_idx = -1;
    target_memcg = NULL;
    found_ep = false;
    fallback_seq = 0;

    raw_spin_lock_irqsave(&ring_lock, flags);
    for (i = 0; i < MAX_ACTIVE_EPISODES; i++) {
        if (episodes[i].active && episodes[i].owner == current) {
            slot_idx = episodes[i].slot_idx;
            target_memcg = episodes[i].memcg;
            found_ep = true;
            break;
        }
    }
    if (!found_ep)
        slot_idx = claim_free_slot_locked(&fallback_seq);
    raw_spin_unlock_irqrestore(&ring_lock, flags);

    if (slot_idx < 0) {
        if (!found_ep)
            atomic64_inc(&dropped_counter);
        return 0;
    }

    if (found_ep) {
        struct hogs_snapshot *snap = &ring_slots[slot_idx].snap;

        if (snap->hdr.group_kills == 0) {
            snap->hdr.group_kills = 1;
            snap->hdr.victim_pid = (__s32)READ_ONCE(victim->tgid);
            memcpy(snap->hdr.victim_comm, victim->comm, HOGS_COMM_LEN - 1);
            snap->hdr.victim_comm[HOGS_COMM_LEN - 1] = '\0';
            if (snap->hdr.message[0] == '\0')
                safe_copy_kstr(snap->hdr.message, HOGS_MSG_LEN, msg_ptr);
            capture_process_table(snap, victim, target_memcg);
        } else {
            __s32 gpid = (__s32)READ_ONCE(victim->tgid);
            __u32 k;

            snap->hdr.group_kills++;
            for (k = 0; k < snap->hdr.captured_procs; k++) {
                if (snap->procs[k].pid == gpid) {
                    snap->procs[k].flags |= HOGS_PROC_F_GROUP_VICTIM;
                    break;
                }
            }
        }
        return 0;
    }

    {
        struct hogs_snapshot *snap = &ring_slots[slot_idx].snap;

        init_snap_hdr(&snap->hdr, fallback_seq);
        safe_copy_kstr(snap->hdr.message, HOGS_MSG_LEN, msg_ptr);
        snap->hdr.group_kills = 1;
        snap->hdr.victim_pid = (__s32)READ_ONCE(victim->tgid);
        memcpy(snap->hdr.victim_comm, victim->comm, HOGS_COMM_LEN - 1);
        snap->hdr.victim_comm[HOGS_COMM_LEN - 1] = '\0';
        capture_process_table(snap, victim, NULL);

        raw_spin_lock_irqsave(&ring_lock, flags);
        ring_slots[slot_idx].state = SLOT_READY;
        raw_spin_unlock_irqrestore(&ring_lock, flags);
        wake_up_interruptible(&hogs_wq);
    }

    return 0;
}

static bool has_ready_slot(void)
{
    unsigned long flags;
    unsigned int i;
    bool ready;

    ready = false;
    raw_spin_lock_irqsave(&ring_lock, flags);
    for (i = 0; i < nr_slots; i++) {
        if (ring_slots[i].state == SLOT_READY) {
            ready = true;
            break;
        }
    }
    raw_spin_unlock_irqrestore(&ring_lock, flags);
    return ready;
}

static int claim_oldest_ready_slot(void)
{
    unsigned long flags;
    unsigned int i;
    int best_idx;
    __u64 best_seq;

    best_idx = -1;
    best_seq = ~0ULL;

    raw_spin_lock_irqsave(&ring_lock, flags);
    for (i = 0; i < nr_slots; i++) {
        if (ring_slots[i].state == SLOT_READY) {
            if (best_idx < 0 || ring_slots[i].snap.hdr.seq < best_seq) {
                best_idx = (int)i;
                best_seq = ring_slots[i].snap.hdr.seq;
            }
        }
    }
    if (best_idx >= 0)
        ring_slots[best_idx].state = SLOT_DRAINING;
    raw_spin_unlock_irqrestore(&ring_lock, flags);

    return best_idx;
}

static void finish_draining_slot(int idx, enum slot_state new_state)
{
    unsigned long flags;

    raw_spin_lock_irqsave(&ring_lock, flags);
    if (idx >= 0 && (unsigned int)idx < nr_slots && ring_slots[idx].state == SLOT_DRAINING)
        ring_slots[idx].state = new_state;
    raw_spin_unlock_irqrestore(&ring_lock, flags);
}

static int hogs_open(struct inode *inode, struct file *filp)
{
    if (atomic_cmpxchg(&reader_open, 0, 1) != 0)
        return -EBUSY;
    return nonseekable_open(inode, filp);
}

static int hogs_release(struct inode *inode, struct file *filp)
{
    atomic_set(&reader_open, 0);
    return 0;
}

static __poll_t hogs_poll(struct file *filp, struct poll_table_struct *wait)
{
    poll_wait(filp, &hogs_wq, wait);
    if (has_ready_slot())
        return EPOLLIN | EPOLLRDNORM;
    return 0;
}

static ssize_t hogs_read(struct file *filp, char __user *ubuf, size_t count, loff_t *ppos)
{
    int slot_idx;
    __u32 nprocs;
    size_t need_bytes;
    ssize_t ret;

    if (count < sizeof(struct hogs_snap_hdr))
        return -EINVAL;

    if (mutex_lock_interruptible(&hogs_read_mutex) != 0)
        return -ERESTARTSYS;

    for (;;) {
        slot_idx = claim_oldest_ready_slot();
        if (slot_idx >= 0)
            break;

        if (filp->f_flags & O_NONBLOCK) {
            mutex_unlock(&hogs_read_mutex);
            return -EAGAIN;
        }

        mutex_unlock(&hogs_read_mutex);
        if (wait_event_interruptible(hogs_wq, has_ready_slot()) != 0)
            return -ERESTARTSYS;
        if (mutex_lock_interruptible(&hogs_read_mutex) != 0)
            return -ERESTARTSYS;
    }

    ring_slots[slot_idx].snap.hdr.dropped_events = (__u64)atomic64_read(&dropped_counter);
    nprocs = ring_slots[slot_idx].snap.hdr.captured_procs;
    if (nprocs > HOGS_MAX_PROCS)
        nprocs = HOGS_MAX_PROCS;

    need_bytes = sizeof(struct hogs_snap_hdr) + (size_t)nprocs * sizeof(struct hogs_proc_rec);
    if (count < need_bytes) {
        finish_draining_slot(slot_idx, SLOT_READY);
        ret = -EMSGSIZE;
        goto out_unlock;
    }

    if (copy_to_user(ubuf, &ring_slots[slot_idx].snap, need_bytes) != 0) {
        finish_draining_slot(slot_idx, SLOT_READY);
        ret = -EFAULT;
        goto out_unlock;
    }

    finish_draining_slot(slot_idx, SLOT_FREE);
    ret = (ssize_t)need_bytes;

out_unlock:
    mutex_unlock(&hogs_read_mutex);
    return ret;
}

static const struct file_operations hogs_fops = {
    .owner = THIS_MODULE,
    .open = hogs_open,
    .release = hogs_release,
    .poll = hogs_poll,
    .read = hogs_read,
    .llseek = no_llseek,
};

static struct miscdevice hogs_miscdev = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "hogs",
    .fops = &hogs_fops,
    .mode = 0400,
};

static struct kretprobe outer_krp = {
    .kp.symbol_name = "oom_kill_process",
    .entry_handler = oom_kp_entry,
    .handler = oom_kp_ret,
    .data_size = sizeof(struct krp_ep_data),
    .maxactive = MAX_ACTIVE_EPISODES,
};

static struct kprobe inner_kp = {
    .symbol_name = "__oom_kill_process",
    .pre_handler = inner_kp_pre,
};

static int __init hogs_init(void)
{
    size_t alloc_bytes;
    int rc;

    if (nr_slots < 2U)
        nr_slots = 2U;
    else if (nr_slots > 64U)
        nr_slots = 64U;

    alloc_bytes = (size_t)nr_slots * sizeof(struct hogs_ring_slot);
    ring_slots = vzalloc(alloc_bytes);
    if (!ring_slots)
        return -ENOMEM;

    rc = misc_register(&hogs_miscdev);
    if (rc != 0) {
        pr_err("hogs: misc_register failed (%d)\n", rc);
        vfree(ring_slots);
        return rc;
    }

    rc = register_kretprobe(&outer_krp);
    if (rc != 0) {
        pr_err("hogs: register_kretprobe(oom_kill_process) failed (%d)\n", rc);
        misc_deregister(&hogs_miscdev);
        vfree(ring_slots);
        return rc;
    }

    rc = register_kprobe(&inner_kp);
    if (rc != 0) {
        pr_err("hogs: register_kprobe(__oom_kill_process) failed (%d)\n", rc);
        unregister_kretprobe(&outer_krp);
        misc_deregister(&hogs_miscdev);
        vfree(ring_slots);
        return rc;
    }

    pr_info("hogs: pre-allocated %u snapshot slots (%zu KiB), hooked oom_kill_process\n",
            nr_slots, alloc_bytes >> 10);
    return 0;
}

static void __exit hogs_exit(void)
{
    unregister_kprobe(&inner_kp);
    unregister_kretprobe(&outer_krp);
    misc_deregister(&hogs_miscdev);
    vfree(ring_slots);
    pr_info("hogs: unloaded\n");
}

module_init(hogs_init);
module_exit(hogs_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("David Diggles");
MODULE_DESCRIPTION("Zero-allocation pre-kill Linux OOM process-map snapshotter");
