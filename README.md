# hogs

**Pre-Kill Ring 0 Linux OOM Process-Map Snapshotter & Pre-Locked C Aggregator**

Standard `dmesg` logs blame a single memory hog after the fact; `hogs` captures the entire trough—every sibling worker, decoy coordinator, page table, and context-switch counter—synchronously in Ring 0 **before** the Linux OOM killer delivers `SIGKILL` or wakes `oom_reaper`, then drains and classifies the snapshot in Ring 3 through a pre-faulted, `mlockall`-pinned C daemon (`hogsd`) with `0` dynamic heap allocations at trigger time.

Designed with `kdump`-style static memory reservation for swapless HPC compute nodes (Slurm / MPI), AI training hosts (PyTorch `DataLoader` / NCCL), and dense multi-tenant Linux servers where post-mortem OOM triage needs to distinguish a single runaway process from a high-context-switch worker swarm.

---

## Why Userspace OOM Monitors Miss the Evidence

Conventional Ring 3 OOM watchers (polling `/dev/kmsg`, `cgroup.events`, or PSI and spawning `ps` or scanning `/proc`) suffer from five structural failure modes under genuine memory pressure:

1. **The Post-Reap Race (`SIGKILL` + `oom_reaper`):** Inside `mm/oom_kill.c`, `__oom_kill_process()` sends `SIGKILL` and wakes `oom_reaper` within microseconds. By the time a userspace daemon reads `/dev/kmsg`, calls `fork()`/`execve()`, and walks `/proc`, the victim's `mm_struct` is frequently already stripped to `0 KiB` RSS or reaped completely—and under `systemd` `OOMPolicy=stop` or `memory.oom.group=1`, sibling worker processes are torn down alongside it.
2. **`register_oom_notifier` Is Blind to Cgroup v2 OOMs:** In mainline Linux `mm/oom_kill.c`, `blocking_notifier_call_chain(&oom_notify_list, ...)` is gated behind `if (!is_memcg_oom(oc))` and runs prior to victim selection, providing no coverage for `CONSTRAINT_MEMCG` container or Slurm step kills.
3. **`/proc/[pid]/cmdline` Lock & Fault Hazards:** Reading `/proc/[pid]/cmdline` from Ring 3 acquires `mmap_read_lock` on foreign tasks (which can stall behind threads blocked in `out_of_memory()` while holding `mmap_write_lock`) and can trigger page faults during active memory starvation.
4. **Direct-Reclaim Executable Page Eviction (`CONSTRAINT_NONE`):** During global host memory exhaustion, Linux direct reclaim strips clean file-backed `.text` and shared-library pages from idle system daemons right before entering `out_of_memory()`. In global OOM testing on Rocky Linux 9.6 (`MemTotal: 1,494,456 KiB`), direct reclaim reduced `NetworkManager` to `0 KiB` resident file pages and `firewalld`, `tuned`, and `polkitd` to `128 KiB` resident file pages each. An unpinned monitor—or any child binary it attempts to `execve()`—must fault its own executable pages back from storage during a page famine.
5. **Coordinator / Decoy Misattribution:** When one moderately sized coordinator rank (`~33%` of cgroup RAM) coexists with dozens of small, high-churn workers (`~66%` of cgroup RAM + megabytes of page tables), `oom_badness()` typically kills only the single largest process. Standard `dmesg` logs blame the coordinator while the worker swarm vanishes unrecorded.

---

## Architecture

`hogs` splits work cleanly between an atomic Ring 0 snapshotter (`hogs.ko`) and a pre-locked Ring 3 drainer (`hogsd`):

### 1. Ring 0 Snapshotter (`kernel/hogs.c` -> `hogs.ko`)
- **Static Ring Reservation:** Allocates `nr_slots` (default `8`, tunable `2..64`) fixed-size snapshot buffers via `vzalloc()` at `module_init`. Performs `0` `kmalloc`/`vmalloc` calls during OOM execution.
- **Episode-Scoped Kprobes (`x86_64` & `arm64`):**
  - `kretprobe` on `oom_kill_process(struct oom_control *oc, const char *message)` opens an episode context keyed to `current`, captures `oc->constraint`, `oc->order`, `oc->gfp_mask`, `oc->totalpages`, `oc->chosen_points`, and `oc->memcg`, and marks the slot `READY` + wakes `/dev/hogs` upon return.
  - `kprobe` on `__oom_kill_process(struct task_struct *victim, const char *message)` performs the full `for_each_process(p)` RCU sweep on the primary kill **before** `SIGKILL` delivery. Subsequent calls within the same `oom_kill_process()` episode (`memory.oom.group=1` mass kills) coalesce into the same snapshot slot, incrementing `episode_group_kills` and tagging `GRP_VIC` on matching PIDs rather than triggering dump storms.
- **Lockless Cross-`mm` Resident `args` Extraction:** Holds `local_irq_save()` + `rcu_read_lock()` + `spin_trylock(&p->alloc_lock)` (pinning `p->mm` without `mmget()`/`mmput()` sleep hazards or `mmap_read_lock`), walks `pgd -> p4d -> pud -> pmd -> pte` (supporting `1 GiB` PUD / `2 MiB` PMD hugepages and `4 KiB` PTEs), and copies resident `mm->arg_start..arg_end` bytes from the kernel direct map via `copy_from_kernel_nofault()`.
- **Per-Task Telemetry:** Captures `pid`, `ppid`, `uid`, `state`, `nr_threads`, `oom_score_adj`, `vsz_kib`, `anon_kib`, `file_kib`, `shmem_kib`, `swap_kib`, `pgtables_kib`, thread-group summed `nvcsw` + `nivcsw` (`signal_struct` + live threads), `[VICTIM]` / `[GRP_VIC]` / `[IN_MEMCG]` / `[KTHREAD]` scope flags, `comm`, and `args`.

### 2. Pre-Locked Ring 3 Drainer (`daemon/hogsd.c` -> `hogsd`)
- **Pinned Footprint:** Pre-touches stack and static BSS buffers (`g_snap`, aggregation tables, sort indices, and `768 KiB` output formatting buffer) at startup, then calls `mlockall(MCL_CURRENT | MCL_FUTURE)` under `OOMScoreAdjust=-1000`.
- **Zero-Idle Polling & Zero Trigger Allocations:** Sleeps in `poll()` on `/dev/hogs` (`0%` idle CPU noise), drains binary snapshots in a single `read()`, computes breaching-scope (`IN_MEMCG` or `GLOBAL_HOST`) and host-wide rollups by `comm`, classifies the OOM topology, and writes crash-consistent reports into `/var/log/hogs/` via `openat` -> `write` -> `fdatasync` -> `renameat`.
- **Automated Workload Classification:**
  - `SINGLE_MONOLITH` — Single process dominates breaching-scope effective memory (`RSS + swap + pgtables`).
  - `CONTEXT_SWITCHING_SWARM` — Many small worker processes with high aggregate voluntary/involuntary context switches (`nvcsw + nivcsw`) collectively exhaust memory.
  - `HYBRID_DECOY_SWARM` — Single large low-switch process (`20%–60%` of scope) co-located with a high-switch worker swarm consuming the remaining budget.
  - `SHMEM_CHURN_POOL` — Multi-process shared-memory (`TMPFS` / `MAP_SHARED`) and fork-churn exhaustion.
  - `MULTI_WORKER_POOL` — Medium multi-worker memory exhaustion without swarm-scale context switching.

---

## Empirical A/B Benchmark (`--seed 20261218`)

Measured on an isolated `2`-vCPU, `1,536 MiB` RAM swapless KVM guest running Rocky Linux 9.6 (`5.14.0-570.28.1.el9_6.x86_64`, unified cgroup v2) executing `3` waves of `4` concurrent randomized OOM cgroups (`12` parallel lanes, `192` spawned workers across all `5` archetypes and `OOMPolicy=continue`, `OOMPolicy=stop`, and `memory.oom.group=1`). Exact latencies and memory footprints vary with CPU core count, host contention, page size, and total task count:

![hogs 80x24 parallel chaos benchmark](docs/hogs-benchmark.png)

| Metric | Ring 3 `/dev/kmsg` + `ps` Baseline | `hogs.ko` + `hogsd` |
|---|---|---|
| **Ring 3 Daemon Footprint** | `9,472 KiB` `VmRSS`, `0 KiB` `VmLck` (+ `ps` fork) | `3,712 KiB` `VmRSS`, `3,788 KiB` `VmLck` (`0` forks) |
| **Trigger-Time Heap Allocations** | Python runtime + `fork()` + `execve()` | `0` bytes in Ring 0 and Ring 3 |
| **Primary Victim PID + Non-Zero RSS** | `6/12` PIDs (`5/12` with non-zero RSS) | `12/12` lanes (exact match to kernel `Killed process` RSS) |
| **Workload Worker Visibility** | `93/192` workers (`7/12` lanes at `0 KiB` RSS) | `192/192` workers across all `12` lanes |
| **Dumps Written (`60–68` Kernel Kills)** | `68` dumps (`50` redundant group-kill storm dumps) | `12` dumps (`0` redundant storm dumps across `60` kills) |
| **Context-Switch & Pagetable Metrics** | `0/12` dumps | `12/12` dumps (`nvcsw`, `nivcsw`, `pgtables`, `SCOPE`) |
| **Archetype Root-Cause Match** | Unclassified | `12/12` lanes matched ground-truth archetype |
| **Ring 0 Atomic Sweep Duration** | N/A | `66.5 us` (global OOM) / `344.5 us` p50 (`545.3 us` max) |
| **End-to-End Drain Latency** | `1,120.8 ms` p50 / `1,407.6 ms` max | `0.79 ms` (global OOM) / `3.35 ms` p50 (`6.32 ms` max) |

### Sample Snapshot Output (`CONTEXT_SWITCHING_SWARM`)

```text
timestamp_utc:       2026-12-18T06:36:07.912358Z
oom_episode_seq:     2
oom_constraint:      CONSTRAINT_MEMCG (memcg_id=136 order=0 gfp=0xcc0 totalpages=32768)
oom_message:         Memory cgroup out of memory
trigger_task:        38796 (swrmB-swarm)
trigger_victim_pid:  38799
trigger_victim_comm: swrmB-swarm
episode_group_kills: 1
chosen_points:       1228
ring0_capture_us:    126.340
end_to_end_drain_us: 2833.982
ring_dropped_events: 0
captured_tasks:      157/157
classification:      CONTEXT_SWITCHING_SWARM
classification_note: scope_tasks=33 scope_rss=148480KiB scope_pgtables=1576KiB top_pid=38772(swrmB-swarm)=3.2% dom_comm=swrmB-swarm(n=32)=98.9% dom_csw=114461 scope_csw=114559

=== BREACHING-SCOPE AGGREGATION BY COMMAND (IN_MEMCG) ===
GROUP_COMM        PROCS   THRS    RSS_KIB   ANON_KIB  SHMEM_KIB   PGT_KIB  SHARE%   NVCSW_SUM  NIVCSW_SUM
swrmB-swarm          32     32     146944     126464          0      1536   98.9%       27638       86823
swrmB-sup             1      1       1536          0          0        40    1.0%          56          42
```

---

## Build, Install & Packaging

### Requirements
- Linux kernel `5.14+` (`x86_64` or `aarch64`) with `CONFIG_KPROBES=y` and matching `kernel-devel` headers.
- `gcc`, `make` (and `rpm-build` / `dkms` for RPM packaging).
- On UEFI Secure Boot systems (`lockdown=integrity`), `hogs.ko` must be signed with an enrolled Machine Owner Key (MOK).

### Direct Build & Install

```sh
make all
sudo make install
sudo depmod -a
sudo modprobe hogs nr_slots=8
sudo systemctl daemon-reload
sudo systemctl enable --now hogsd.service
```

### Build EL9 / Fedora RPMs (`hogs`, `hogs-dkms`, `hogs-bench`)

```sh
make rpm
ls -lh build-rpm/RPMS/*/*.rpm
```

### Slurm Compute-Node Epilog Integration
Add `examples/slurm-epilog-hogs.sh` (installed to `/usr/local/share/hogs/examples/slurm-epilog-hogs.sh` or `/usr/share/hogs/examples/slurm-epilog-hogs.sh`) to `slurm.conf`:

```ini
Epilog=/usr/share/hogs/examples/slurm-epilog-hogs.sh
```

When a job step triggers a cgroup OOM kill, the Epilog matches the breaching cgroup's `slurmstepd` `[JOBID.*]` record (or job UID + runtime window), writes `/var/log/hogs/slurm/job-<JOBID>-<NODE>-oom.txt`, and logs the workload classification and per-command RSS / context-switch breakdown to syslog/journald (`slurm-hogs`).

---

## Reproducing the Vagrant Lab & Chaos Benchmark

With `vagrant` and `vagrant-libvirt` installed:

```sh
vagrant up
vagrant ssh -c '
  sudo /usr/local/bin/test-oom-scenarios.sh
  sudo /usr/local/bin/test-oom-chaos.sh --seed 20261218
'
```

- `test-oom-scenarios.sh` validates daemon `VmRSS`/`VmLck` budgets, a `128 MiB` `SINGLE_MONOLITH` cgroup OOM, a 32-worker `CONTEXT_SWITCHING_SWARM` cgroup OOM, and an unconstrained `CONSTRAINT_NONE` global host OOM (`--skip-global` skips the full-host exhaustion step on shared machines).
- `test-oom-chaos.sh` defaults to a compact `80x24` terminal report (pass `--wide` for the full 134-column layout) and supports configurable `--waves`, `--parallel` lanes, `--wave-budget-mib`, and `--seed` values, saving structured TSV reports under `/var/log/hogs/chaos-report-*.tsv`.

---

## License

`GPL-2.0-only` — see [LICENSE](LICENSE).
