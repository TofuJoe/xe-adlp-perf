> ### Unofficial patches — not an Intel or kernel.org project
>
> A personal patch series for Intel's `xe` GPU driver, built out of tree for Fedora kernels.
> It is **not affiliated with, endorsed by, or supported by Intel or the Linux kernel community.**
> Tested on one laptop. Don't report problems seen with this module to Intel or upstream;
> reproduce them on a stock kernel first.
>
> The kernel is GPL-2.0; these patches and scripts are GPL-2.0 too (see [LICENSE](LICENSE)).

# xe-adlp-perf

Performance patches for the `xe` driver on **Alder Lake-P** integrated graphics, for Fedora 44
kernels **7.3.8** (`patches/7.3.8/`, 30 patches), **7.3.6** (`patches/7.3.6/`, 36 patches), **7.3.3** (`patches/7.3.3/`, 32 patches) and **7.2.5**
(`patches/7.2.5/`, 35 patches).
They started as a fix for one bad bug: on a 5K external monitor, every page flip took 20–70 ms
in the kernel, so the mouse cursor lagged whenever anything animated on screen (a Google Maps tab
was enough). With that fixed, the rest of the flip, render and memory-pressure
paths were profiled and trimmed.

## Impact

Test machine: Lenovo ThinkPad X1, Alder Lake-P iGPU (8086:46a6) running on `xe`, 16 GB RAM with
zram swap, Fedora 44, GNOME 50 (Mutter 50.4). Displays: internal 1920x1200 eDP panel and a
Lenovo P40w-20 at 5120x2160@60 over a USB4/Thunderbolt dock.

Method: `strace -T` on gnome-shell's KMS thread for commit latency, and ftrace
`function_profile` (the scripts in [tools/](tools/)) for kernel CPU time. Times in µs are CPU
time per call. All measurements were taken on 7.2.5 and use the 7.2.5 patch numbers; see
[Kernel 7.3.3](#kernel-733-patches733) for how they map to the 7.3.x series (7.3.6 keeps the 7.3.3 numbers; 7.3.8 renumbers, see [Kernel 7.3.8](#kernel-738-patches738)).

### 5K page flips (Chrome with a Google Maps tab animating)

| | Stock 7.2.5 | Patched (0001–0015) |
|---|---|---|
| Atomic commit (`DRM_IOCTL_MODE_ATOMIC`), average | **20 ms** | **0.17 ms** |
| Atomic commit, worst | 70 ms | 0.54 ms |
| Commits longer than one frame (16.7 ms) | 20 of 60 | 0 of 240 |
| gnome-shell KMS thread CPU | 40–48% of a core | ~1% |

Most of the win is patch 0001, which removes the O(N²) page table fill (on the internal panel,
0001 alone gave 0.33 ms average commits). At 5K, the 0001–0011 build averaged 0.28 ms (0.67 ms
worst); 0012–0015 then removed most of the remaining per-flip CPU:

| Kernel CPU per commit at 5K | After 0001–0011 | After 0001–0015 |
|---|---|---|
| Whole atomic ioctl | 255 µs | 139 µs |
| Commit tail (hardware programming) | 195 µs | 102 µs |
| Display page table pin | 113 µs | 3.7 µs |
| DSB command buffer create / free | 71 / 38 µs | 3.5 / 2.1 µs |
| Plane clear-color read | 30 µs | 2.7 µs |

On the internal panel, the display page table pool (0005) cut pin cost from 125 to 42 µs and unpin
from 53 to 7 µs; per-flip BO creation went from 1 per flip to 4 in 237 flips.

### Rendering at 60 fps (0016–0020 vs 0001–0015)

| | Before | After |
|---|---|---|
| irq_work self-IPIs while rendering | 540/s | 11/s |
| Framebuffer creation per frame (Mutter does ADDFB2 every frame) | 46–73 µs | 25 µs |
| `intel_fill_fb_info` | 23–46 µs | 7 µs |
| Plane format/modifier checks per framebuffer | 42 | 1 (cached) |

### Under memory pressure (0021–0022 vs 0001–0020)

About 1.2 GB of RAM available, 4+ GB in zram, 6+ GB of GPU memory in use (Chrome). Before, the
driver's shrinker kept swapping out buffers of apps that were rendering every frame, and each
app's next GPU submission swapped them straight back in.

| | Before | After |
|---|---|---|
| GPU buffers swapped out | 254/s | 5.5/s |
| GPU buffers swapped back in | 270/s | 27/s |
| GPU submission (exec ioctl), average | 462 µs | 212 µs (36 µs without pressure) |

These two samples were taken at different times, not as a controlled A/B test. The remaining
swap-outs happen inside apps that are themselves stalled waiting for memory (by design, see 0022).

### GPU submission and per-frame bookkeeping (0023–0032 vs 0001–0022)

Measured on the internal panel with `glxgears` at 60 fps on top of the normal desktop, ftrace
function profile over 10 s (2026-09-15):

| | Before | After |
|---|---|---|
| GPU submission (exec ioctl), average | 45 µs | 35 µs |
| Locking the VM and its external buffers per exec | 11.3 µs | 5.5 µs |
| Scheduler dependencies added per job | ~9 | 4.6 |
| PSR frontbuffer flush per display commit | 12.9 µs | 4.9 µs |
| `intel_encoder_can_psr` calls per commit | 28 | 7 |

0027 (lazy shmem backup) and 0028 (fault prefault) only act under memory pressure and were not
measured yet; 0023–0026 are upstream fixes.

### Buffer creation and page clearing (0033–0035 vs 0001–0032)

0033 pools write-back cached pages instead of returning them to the page allocator, and clears them
on the way into the pool rather than on the way out, so buffer creation no longer pays for zeroing:

| | Before | After |
|---|---|---|
| `gem create` for a 6 MiB buffer | 1040 µs | 48 µs |

That moves the cost to the free path, where 0035 makes it cheaper: a block of contiguous pages is
cleared in one pass instead of 4 KiB at a time. Measured with `tools/zeroing/bo-churn.c` (create and
close 400 buffers of a known size, pinned to a P-core), toggling `ttm.pool_clear_contig` between runs:

| Buffer size | Per-page clear | One pass | Package energy |
|---|---|---|---|
| 2 MiB | 99.1 µs/MiB | 70.7 µs/MiB | 2.5 J → 2.0 J |
| 8 MiB | 86.9 µs/MiB | 68.5 µs/MiB | 6.9 J → 5.7 J |

Three alternating rounds at 8 MiB gave 746.8 / 684.3 / 679.5 µs per buffer per-page against
554.0 / 553.0 / 547.1 µs contiguous, with no overlap between the groups.

A microbenchmark (`tools/zeroing/zero.c`) says clearing 4 KiB at a time runs at 14.2 GB/s against
48.4 GB/s over a whole range on this machine, but in the kernel the real gap is much smaller —
about 15 GB/s against 11–12 GB/s — so take the microbenchmark as an upper bound, not a prediction.
There is no fill engine to offload to on this part: no DSA, and `CLZERO` is AMD-only.

0034 (page table cache) was measured at 11 reuses out of 215 page-table creations over 90 s of
desktop use: correct, but little impact next to the pool.

### A tip that is not a patch: the GPU frequency floor

On this machine the firmware's "efficient" frequency is reported as 300 MHz, and with a desktop
that keeps the GPU about 10% busy it simply stays there. Raising the floor halved the time each
render job spends on the GPU (median 1.65 ms → 0.84 ms at 700 MHz) and *raised* RC6 idle residency
from 76% to 87%, because jobs finish sooner:
```
echo 700 | sudo tee /sys/class/drm/card0/device/tile0/gt0/freq0/min_freq
```
Battery cost was not measurable with RAPL on a busy desktop. Undo with `echo 300`.

### Not individually measured

Patches 0002–0004 and 0023–0026 (upstream fixes), 0006 (flip boost), 0007 (exec job allocation),
0008 (LRU refresh for long-running VMs), 0009 (user fence wake-ups), 0010 (TLB invalidation
coalescing), 0027 (lazy shmem backup) and 0028 (fault prefault) were not benchmarked on their own.

## Patches (`patches/7.2.5/`)

| # | What | Origin |
|---|---|---|
| 0001 | O(N) instead of O(N²) display page table fill for remapped framebuffers | Based on Maarten Lankhorst's unmerged series; range sizing reworked |
| 0002 | GuC: fix wake_up race in `handle_sched_done` | Jakub Legowski, intel-xe list (v3) |
| 0003 | Enable HPD polling later during system resume | Imre Deak, upstream 7.3-rc |
| 0004 | GuC: fix `suspend_pending` locking race | Jagmeet Randhawa, intel-xe list (v2), hand-ported |
| 0005 | Pool display page table BOs instead of creating one per flip | |
| 0006 | Briefly raise GPU min frequency when a flip misses vblank (`xe.flip_boost`) | |
| 0007 | Allocate the exec job before taking VM and reservation locks | |
| 0008 | Refresh LRU position of long-running VMs on exec | |
| 0009 | Skip the user fence wake-up when nobody is waiting | |
| 0010 | Coalesce full PPGTT TLB invalidations (`xe.tlb_inval_coalesce`) | |
| 0011 | Hardening of 0006 and 0010 after review | |
| 0012 | Track a backing generation per BO | |
| 0013 | Read the framebuffer clear color without vmap | |
| 0014 | Pool DSB buffers; skip unchanged display page table rewrites | |
| 0015 | Size the pools for two active outputs | |
| 0016 | Signal hardware fences from the interrupt handler instead of irq_work | |
| 0017 | Move shared (dma-buf) BOs to the LRU tail on exec | |
| 0018 | Shrinker: skip busy BOs, keep pages freed before an error | |
| 0019 | Cache per-format plane capability scans for framebuffer creation | |
| 0020 | Shrinker: only skip BOs that were not attempted | |
| 0021 | Shrinker: leave BOs of actively rendering VMs alone (`xe.shrink_active_ms`) | |
| 0022 | Shrinker: apply that only in kswapd and only to idle BOs, so no BO becomes unreclaimable | |
| 0023 | pcode mailbox timeout 1 → 10 ms (spurious `-ETIMEDOUT` under load) | Karthik Poosa, drm-xe-next, hand-ported |
| 0024 | Revert "Clear SEL_FETCH_PLANE_CTL on plane disable" (writes to pipes without selective fetch) | Nemesa Garg, drm-intel-next, Cc stable |
| 0025 | PSR: clear stale selective-fetch enable bits when selective fetch is turned off | Nemesa Garg, drm-intel-next |
| 0026 | Engine-domain forcewake for engine cycle queries instead of waking all domains | Xin Wang, upstream 7.3-rc1 |
| 0027 | Create the shmem backup file lazily in the shrinker, not for every BO at creation | |
| 0028 | CPU fault prefault size tunable, default 512 pages (`xe.prefault_pages`) | |
| 0029 | Skip already-signaled fences when adding dma-resv dependencies to a job | |
| 0030 | Size the exec `drm_exec` object array from the previous lock instead of 4 KiB per exec | |
| 0031 | PSR: frontbuffer flush/invalidate only visit encoders whose PSR is enabled | |
| 0032 | ADDFB2: don't reserve the BO when the write-combine flag is already set | |
| 0033 | Pool write-back cached pages of order > 0, cleared on the way in (`ttm.pool_cached`) — **builds a second module, `ttm.ko`** | |
| 0034 | Cache detached level-0 page tables per VM | |
| 0035 | Clear a pooled block in one pass instead of page by page (`ttm.pool_clear_contig`) | |

0033 and 0035 change the TTM core (`drivers/gpu/drm/ttm/`), not `xe`, so the build produces a
second module, `ttm.ko`, which `install.sh` installs alongside `xe.ko`. TTM is shared with other
DRM drivers, so on a machine with another TTM-based GPU those patches affect it too.

Patches without an origin were written for this series with AI assistance (Claude; marked
`Assisted-by:` in each commit). Patches 0005–0022 and 0027–0032 were checked by independent review
passes before being booted, but none of it has been reviewed by kernel maintainers or run through
Intel's IGT suite. 0006, 0010, 0016, 0018–0022 and 0027 touch GPU frequency control, TLB
invalidation, interrupt handling and memory reclaim, where a bug can mean hangs or corruption
rather than a slow frame.

## Kernel 7.3.3 (`patches/7.3.3/`)

The 7.2.5 series rebased to 7.3.3, minus what 7.3 already contains, plus one new GuC patch and two upstream fixes. The
code of the rebased patches is unchanged except where noted.

| 7.3.3 | 7.2.5 | Note |
|---|---|---|
| 0001–0002 | 0001–0002 | |
| — | 0003 | Dropped: upstream in 7.3 (display resume now enables polling after user access) |
| 0003–0016 | 0004–0017 | |
| 0017 | 0021 | |
| 0018 | 0022, plus what remains of 0018 and 0020 | Upstream 7.3 rewrote the shrinker walk (keeps freed pages, stops on the first real error); only the skip of BOs that return -EBUSY/-EAGAIN before being scanned is left, folded in here |
| 0019 | 0019 | |
| 0020 | 0023 | |
| — | 0024, 0025 | Dropped: upstream in 7.2.y stable |
| — | 0026 | Dropped: upstream in 7.3-rc1 |
| 0021–0029 | 0027–0035 | 0027 and 0029 are the TTM patches (`ttm.ko`) |
| 0030 | new | GuC: skip the 1 µs teardown preemption for idle exec queues (`xe.skip_idle_teardown_preempt`) |
| 0031 | new | Upstream fix badac1974e09 (v7.4-rc3): program `CTX_CS_INDIRECT_CTX_OFFSET` again on pre-Xe2 |
| 0032 | new | Upstream fix e2cdad51ec53: unwrap sync fences before adding them as job dependencies |

0030: when an exec queue is destroyed, xe asks the GuC to preempt it within 1 µs. On ADL-P (GuC
70.49.4) that makes the GuC reset the render engine even for short-lived queues that never ran any
work (Nautilus, Wine and Xwayland startup), which shows up as "Engine reset" + "Timedout job"
lines in the kernel log. The patch skips the 1 µs policy when every job of the queue has
completed. It removes that log noise; it does not fix a separate, rarer video-engine failure
("GuC engine reset request failed" followed by a full GT reset under heavy VA-API decoder churn),
which also happens with a stock module. That failure is fixed by 0031.

0031 and 0032 are upstream fixes picked into this series unchanged, apart from include context in 0032.
0031 fixes the video-engine failure above. Since commit c9dfd66cb91e, xe restored the context's
`INDIRECT_CTX_OFFSET` as 0 on pre-Xe2 parts, a value the PRM marks invalid. On this machine, a decoder churn test reproduced
the GT reset within 6–113 s on every configuration tried, including a stock module. With 0031 it
ran for 300 s with no reset. 0032: when a job waits on a timeline syncobj point that comes from an earlier job on the same exec
queue, the scheduler now sees the dependency as same-queue. Before, it held the job until the earlier
job had completed on the GPU.

The 7.3.3 build was checked to produce the same `ttm.ko` code as the tested module and an `xe.ko`
that differs from it only in four local diagnostic switches that are not published.

## Kernel 7.3.6 (`patches/7.3.6/`)

The 7.3.3 series rebased to 7.3.6 (Fedora `7.3.6-200.fc44`). Stable 7.3.4–7.3.6 contains none of
the fixes below, so a stock 7.3.6 module still has the video-engine GT reset that 0031 fixes. Patch
numbers 0001 and 0004–0032 are unchanged from 7.3.3 and their code applied without edits.

| 7.3.6 | 7.3.3 | Note |
|---|---|---|
| 0001 | 0001 | |
| 0002 | 0003 | Replaced by the merged upstream fix cf4171a20d13 in drm-xe-next ("drm/xe/guc: Fix race around q->guc->suspend_pending access"). Unlike the v2 carried before, kill and the suspend-timeout ban no longer signal the suspend fence; they only wake waiters |
| 0003 | 0002 | Replaced by upstream 3ecbac2365b9 in drm-xe-next ("drm/xe/guc: Do not attribute a TDR disable to a pending suspend"), which also contains the old 0002 wake-up ordering fix |
| 0004–0032 | 0004–0032 | |
| 0033 | new | Upstream 731ed8af13bd in drm-intel-next (Cc stable): re-arm PSR after a flip flush. Hand-ported: 7.3.6 still has the older combined flip/cursor branch in `intel_psr_flush()` |
| 0034 | new | Upstream 233e3453eb70 in drm-intel-next (Cc stable): clear the PSR continuous-full-frame state on flip flush. Hand-ported on top of 0033 |
| 0035 | new | Upstream 146dec4ce1f0 in drm-xe-next (Cc stable): ordered clock reads for the engine-cycles query's `cpu_delta` |
| 0036 | new | Upstream 2ce1acf5ecdb in drm-intel-next: UHBR source PHY updates with LTTPRs. Fedora already carries it in its 7.3.5+ kernels; included only so this `xe.ko` is a superset of Fedora's stock one. UHBR isn't used on ADL-P |

The "Selective fetch area calculation failed in pipe A" line that 7.3.3 printed at boot is gone on
7.3.6, with or without this series (stable 7.3.6 reworked PSR selective fetch).

The 7.3.6 build was checked: the patched source tree is identical to that of the tested module,
`ttm.ko` code is identical, and `xe.ko` differs only in two local diagnostic switches that are not published.

## Kernel 7.3.8 (`patches/7.3.8/`)

The 7.3.6 series rebased to 7.3.8 (Fedora `7.3.8-200.fc44`). Stable 7.3.7 and 7.3.8 picked up eight
of the upstream fixes this series had been carrying, so they are dropped, and the rest is
renumbered. With 7.3.8, a stock module also has the video-engine GT reset fix (the 7.3.6 0031).

Dropped, now in stable: 7.3.6 0002 and 0003 (GuC suspend_pending / TDR), 0020 (pcode mailbox
timeout), 0031 (`CTX_CS_INDIRECT_CTX_OFFSET`), 0032 (sync fence unwrap), 0033 and 0034 (PSR re-arm and
CFF clear, now in their upstream form together with the cursor-update flush they were hand-ported
around), 0035 (engine-cycles clock reads).

| 7.3.8 | 7.3.6 | Note |
|---|---|---|
| 0001 | 0001 | |
| 0002–0015 | 0004–0017 | |
| 0016 | 0018 | Merged with stable 7afe08917db5 ("drm/xe: Don't abort the shrinker walk on -EBUSY"): the capped skip stays for BOs refused before shrinking started; an -EBUSY after that now continues the walk as upstream does |
| 0017 | 0019 | |
| 0018–0027 | 0021–0030 | |
| 0028 | 0036 | Still carried by Fedora 7.3.8 |
| 0029 | — | New: `ttm.beneficial_reclaim`, see below |
| 0030 | — | New: `ttm.beneficial_backoff_ms`, see below |

Everything except 0016 applied without edits. The 7.3.8 build was checked: the patched source tree is
identical to that of the locally built module minus two diagnostic switches that are not published,
`ttm.ko` code is identical, and the imports and `ttm` export CRCs match stock 7.3.8. At the time of
publishing, the 7.3.8 module had been built and installed but not yet run for long; the series
itself is the one that ran on 7.3.6. Update 2026-12-10: 0001–0028 have run in daily use since 2026-12-08
on 7.3.8 with a clean kernel log; 0029 was added (`ttm.ko` only) and its source is identical to the
`ttm.ko` running here. Update 2026-12-11: 0030 was added the same way (`ttm.ko` only, source identical to
the running `ttm.ko`).

### 0029: no reclaim for 2 MiB GPU pages (`ttm.beneficial_reclaim`)

xe asks TTM to prefer 2 MiB pages, and TTM allocates that size with `__GFP_RETRY_MAYFAIL`. Once memory
is fragmented, every 2 MiB attempt that finds no free block goes into direct reclaim and keeps
retrying, and it wakes kswapd at that size. On an integrated GPU, reclaim runs the xe shrinker, so
allocating one GPU buffer swaps other programs' GPU buffers out to shmem, and they are swapped back
in on their next use. 0029 makes the 2 MiB attempt try one compaction pass and then fall back to
smaller pages, the policy transparent huge pages use on page faults. Real reclaim still happens at
order 0 when memory is really short.

`ttm.beneficial_reclaim`: 0 = no compaction or reclaim, 1 = compaction only (default), 2 = upstream.
Measured with memory held to ~2.5 GB available (6 GB anonymous hog on 16 GB, page-cache churn) and
`tools/zeroing/bo-hold` creating 96 × 8 MiB buffers per cycle, four 5-minute windows in the order
1, 2, 2, 1:

| | 1 (default) | 2 (upstream) |
|---|---|---|
| Buffer create, average | 0.79 ms | 1.07 ms |
| Buffer create, p99 | 6.8 ms | 9.8 ms |
| Buffer create, worst | 412 / 85 ms | 1350 / 677 ms |
| Creates over 5 ms | 508 | 823 |
| 2 MiB direct reclaims | 0 | 7515 |
| gnome-shell 2 MiB allocations over 1 ms | 4 | 74 |
| 2 MiB attempts that succeed | 71% / 43% | 96% / 99% |

The median is the same (0.64 ms); 0029 removes the tail. The cost is fewer 2 MiB GPU pages when
memory is fragmented, whose effect on GPU speed was not measured.

### 0030: back off 2 MiB compaction after a failure (`ttm.beneficial_backoff_ms`)

With 0029, each 2 MiB attempt gets one async compaction pass. The page allocator only defers
compaction after synchronous failures, so once memory is fragmented every new buffer and every
swap-in pays for another failed pass. 0030 skips compaction for `ttm.beneficial_backoff_ms`
(default 100) after a failed pass and takes a 2 MiB block only if one is already free; a successful
pass ends the back-off. 0 = never back off (0029 alone). Measured like 0029, with memory held to
~1.5 GB available (8 GB hog), four 5-minute windows in the order 0, 100, 100, 0:

| | 100 (default) | 0 (0029 alone) |
|---|---|---|
| Buffer create, average | 0.41 / 0.46 ms | 1.09 / 0.53 ms |
| Buffer create, p99 | 1.1 / 1.7 ms | 9.9 / 3.4 ms |
| Buffer create, worst | 203 / 141 ms | 825 / 183 ms |
| Creates over 5 ms | 142 | 543 |
| Compaction stalls | 551 | 14166 |
| Direct reclaim stalls | 1216 | 7314 |
| Time in 2 MiB allocations | 4.2 s | 12.6 s |
| 2 MiB attempts that succeed | 58% / 40% | 62% / 74% |

The cost is again fewer 2 MiB GPU pages when memory is fragmented.

## Requirements

- Fedora 44 with kernel `7.3.8-*.fc44.x86_64`, `7.3.6-*.fc44.x86_64`, `7.3.3-*.fc44.x86_64` or `7.2.5-*.fc44.x86_64` and the matching
  `kernel-devel`. `build.sh` picks `patches/<upstream version>/`; other versions need a rebase.
- An Alder Lake-P iGPU running on `xe`. On ADL-P the kernel still defaults to `i915`, so boot with
  (replace `46a6` with your device ID from `lspci -nn | grep VGA`):
  ```
  sudo grubby --update-kernel=ALL --args='i915.force_probe=!46a6 xe.force_probe=46a6'
  ```
  `force_probe` taints the kernel; that is expected.
- With Secure Boot on, a Machine Owner Key (MOK) to sign the module.

0001 should matter on other Alder Lake-P machines with high-resolution outputs, where large
framebuffers use the remapped view. Nothing was tested on other machines or xe platforms.

## Build and install

One-time, if Secure Boot is on (keep `MOK.priv` private and outside this repo):
```
mkdir -p ~/mok && chmod 700 ~/mok
openssl req -new -x509 -newkey rsa:2048 -nodes -days 36500 -outform DER \
  -subj "/CN=local kernel module signing/" -keyout ~/mok/MOK.priv -out ~/mok/MOK.der
sudo mokutil --import ~/mok/MOK.der      # set a one-time password
# reboot, choose "Enroll MOK" in the blue MokManager screen, enter the password
```

Build, sign and install for a kernel:
```
MOK_KEY=~/mok/MOK.priv MOK_CERT=~/mok/MOK.der ./build.sh 7.3.8-200.fc44.x86_64
sudo ./install.sh 7.3.8-200.fc44.x86_64
reboot
```
`build.sh` copies `kernel-devel` into `build/`, drops in the matching upstream `xe`, `i915` and `ttm` sources
(downloaded from cdn.kernel.org and checksum-verified), applies the patches and builds `xe.ko` and
`ttm.ko`. `install.sh` puts both in `/lib/modules/<kernel>/updates/`, keeps a backup of the
initramfs and rebuilds it.

Check after boot:
```
modinfo -n xe                                  # .../updates/xe.ko
modinfo -n ttm                                 # .../updates/ttm.ko
grep -c xe_bo_addr_iter /proc/kallsyms         # non-zero
cat /sys/module/ttm/parameters/pool_cached     # Y
sudo journalctl -k -b | grep -iE 'xe .*(warn|error|timeout)'
```

**Kernel updates:** the module is built for one kernel version. After a kernel update the stock
`xe` comes back until you rebuild for the new kernel (rebasing the patches if the version
changed). `extras/xe-driver-check.sh` with its user service shows a GNOME notification at login
when that happens.

## Turning things off

Undo completely: `sudo ./revert.sh <kernel-version>` and reboot.

Six changes can be switched off at runtime (as root; 7.2.5 numbers, see the mapping above):
```
echo 0 > /sys/module/xe/parameters/flip_boost          # 0006
echo 0 > /sys/module/xe/parameters/tlb_inval_coalesce  # 0010
echo 0 > /sys/module/xe/parameters/shrink_active_ms    # 0021/0022
echo 0 > /sys/module/xe/parameters/prefault_pages      # 0028: back to TTM's 16 pages per fault
echo N > /sys/module/ttm/parameters/pool_cached        # 0033: stop pooling cached pages
echo N > /sys/module/ttm/parameters/pool_clear_contig  # 0035: back to clearing page by page
```
On 7.3.x also:
```
echo 0 > /sys/module/xe/parameters/skip_idle_teardown_preempt   # 0030: always send the 1 µs teardown preemption
```
On 7.3.8 also:
```
echo 2 > /sys/module/ttm/parameters/beneficial_reclaim   # 0029: reclaim for 2 MiB pages as upstream
echo 0 > /sys/module/ttm/parameters/beneficial_backoff_ms # 0030: compact on every 2 MiB attempt
```
or permanently with `xe.flip_boost=0`, `ttm.pool_cached=0` and so on on the kernel command line.
The pool's size cap is `ttm.page_pool_size` (pages per NUMA node).

## Measuring

The `tools/` scripts use ftrace and must run as root. Run them while something repaints (a Maps
tab, `glxgears`):
```
sudo tools/prof3.sh 6            # CPU time of the atomic commit, by stage
sudo tools/prof-fb.sh 6          # framebuffer create/close per frame
sudo tools/prof-pressure.sh 15   # GPU buffer swap-out/in by process, under memory pressure
sudo tools/prof-zero.sh 30       # buffer alloc/free cost, i.e. what 0033 and 0035 change
```
For the page-clearing patches specifically, `tools/zeroing/` has a deterministic buffer-churn
benchmark and the bandwidth and RAPL-energy microbenchmarks used to size them:
```
cd tools/zeroing && gcc -O2 -o bo-churn bo-churn.c && ./bo-churn 400 8
echo N | sudo tee /sys/module/ttm/parameters/pool_clear_contig   # A/B the clearing method
cd tools/zeroing && gcc -O2 -o bo-hold bo-hold.c && ./bo-hold 300   # under memory pressure: 0029, 0030
```
Commit latency as the compositor sees it:
```
top -H -p $(pgrep -x gnome-shell)                       # note the "KMS thread" TID
sudo strace -T -e ioctl -p <TID> 2>&1 | grep MODE_ATOMIC
```
