# vivo_rsc FOR 5.15 A13 !

Userspace ABI shim for vivo's RSC (resource scheduler) on the OriginOS 6 port.

The stock vivo kernel exposes `/sys/rsc/*`, `/sys/vivo_bgc/*`, `/proc/vivo_rsc/*`,
`/proc/vivo_bgc/*`, `/proc/aware/*` and `/proc/bootprof`, consumed by OriginOS
services. These interfaces are missing from the Xiaomi kernel, causing repeated
`ENOENT` errors.

This module recreates the RSC interface and implements the functionality that can
be mapped to existing kernel facilities: task QoS (uclamp via
`sched_setattr_nocheck`), RT boosts, cpuset/cpufreq scene caps, system wide
`sched_util_clamp_min` boosts, memory QoS and related features. Everything that is
temporarily applied is reverted by a delayed work, so a dead userspace can never
leave the machine throttled or boosted forever.

`/proc/pem` is **not** provided by this module: the real vivo `pem_driver` is
loaded on this port and owns that tree (aprocess, cmd, event, frozen_sns,
pem_pid_time, thml_*). The same goes for `/proc/fas`, which belongs to another
driver.

## Implementation
- Recreates `/sys/rsc`, `/sys/vivo_bgc` and the `/proc` trees listed below.
- Implements real functionality where equivalent kernel interfaces are available.
- Uses uclamp, scheduler policies, cpufreq, cpusets and memory management interfaces.
- Automatically reverts temporary boosts and limits to prevent them from remaining active indefinitely.
- Everything is enabled at load time: there are **no opt-in `insmod` flags** and no
  per-feature module parameters. The only switches are the `/sys` gates below,
  which are the ones vivo's own services write.

## Gates
| gate | path | effect |
|------|------|--------|
| engine | `/sys/rsc/enabled` | master switch, also clears every active boost/cap |
| QoS | `/sys/rsc/qos_enable` | allows non-RT boosts/caps |
| SVP | `/sys/rsc/rsc_svp` (`rsc_boost`) | allows RT boosts |
| MBD | `/sys/rsc/mbd/mbd_enable` | memory bandwidth/refault reporting |

All of these default to `1` (everything armed). RT requests are degraded to plain
uclamp boosts, and `resume_cpus` only ever brings CPUs back online — it never
offlines them.

## Module parameters
The parameter list is deliberately minimal (`/sys/module/vivo_rsc/parameters/`):

| parameter | default | effect |
|-----------|---------|--------|
| `rsc_permissive` | `1` | `0666` nodes; `0` = strict `0660` root:system |
| `rsc_boost_ms` | `3000` | lifetime of a temporary boost/cap (clamped 100..10000) |
| `ui_boost_umin` | `512` | `uclamp.util_min` used by `svp_ui_boost` / `ex_boost` / `fp_hint` |
| `sys_boost_step` | `256` | `sched_util_clamp_min` step per `sched_boost` level |
| `debug` | `0` | `/sys/rsc/debug` action-log mask (`0` = quiet) |
| `func_debug` | `0` | `/sys/rsc/func_debug` per-function mask |

Every show handler is live (there is no read allow-list); only the nodes marked
inert below answer `0`.

## Node table

### /sys
| path | real/inert | source |
|------|-----------|--------|
| `/sys/rsc/*` | real | `rsc_attrs.c`, `rsc_engine.c` (uclamp/RT/cpufreq/cpuset/cgroup/memqos) |
| `/sys/rsc/binder_cmd`, `binder_event`, `binder_frozen_callback`, `binder_frozen_callback_cmd` | inert | `vivo_rsc_main.c`, write accepted, reads `0` |
| `/sys/vivo_bgc/binder_cmd` | inert | `vivo_rsc_main.c`, same semantics as `/sys/rsc/binder_cmd` |
| `/sys/vivo_bgc/binder_event` | inert | idem |
| `/sys/vivo_bgc/binder_frozen_callback` | inert | idem |
| `/sys/vivo_bgc/binder_frozen_callback_cmd` | inert | idem |

`/sys/rsc/fas` (and `fas_gpu` / `fas_mem`) is the RSC scheduler scene tree
(`freq_max`, `resume_cpus`, `fla_*`, `deplist_waker`, `ex_boost`, ...). It is not
related to `/proc/fas` and stays as it is.

### /proc/vivo_rsc
| path | real/inert | source |
|------|-----------|--------|
| `frame_set_priority` | real | `rsc_current_boost()` (uclamp umin on the writing task) |
| `binder_block_query` | inert | `vivo_rsc_main.c`, reads `0` |
| `binder_boost_desc` | inert | idem |
| `check_lmk` | real | `si_meminfo()` low-memory flag |
| `mem_blocks_mb` | real | `si_meminfo()`/`si_swapinfo()` |
| `mem_antifrag` | real | `rsc_buddyinfo()` buddy blocks |

### /proc/vivo_bgc
| path | real/inert | source |
|------|-----------|--------|
| `binder_block_query` | inert | `vivo_rsc_main.c`, accepts writes, reads `0` |

### /proc/aware
| path | real/inert | source |
|------|-----------|--------|
| `aware_ctrl` | real (gate) | enables/disables the uid collectors |
| `fg_uids` | real | uids of `/dev/cpuset/top-app/tasks` (`rsc_cpuset_uids()`) |
| `bg_uids` | real | uids of `/dev/cpuset/{background,system-background}/tasks` |

### /proc
| path | real/inert | source |
|------|-----------|--------|
| `bootprof` | real | `ktime_get_boottime_ns()` monotonic boot time in ms |
| `bootvprof` | inert (echo storage) | stores the last write, reads `0` when never written |

Every inert node accepts writes and answers `0` (never an empty read), so integer
parsers on the Android side do not choke.

## Build

```sh
make -C /PATH/TO/KERNEL O=/PATH/TO/KERNEL M=$PWD ARCH=arm64 LLVM=1 LLVM_IAS=1 modules
```