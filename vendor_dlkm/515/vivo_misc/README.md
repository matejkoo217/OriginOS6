# vivo_misc

The last of the OriginOS/vivo sysfs surface for fuxi port. Nodes that
had no home in `sysid.ko`, `bsts.ko`, `vivo_rsc.ko` or `vddr_stats.ko`.

Every node is either backed by real kernel data or is inert storage node.

## Nodes
| node | status | source | format |
|---|---|---|---|
| `/sys/class/kgsl/kgsl-3d0/gpu_active_time` | **real** | `/sys/class/kgsl/kgsl-3d0/gpubusy` (`"<idle> <total>"`, ms, cumulative) | `"%llu\n"` ms |
| `/sys/kernel/pagecache_stat/pagecache_stat` | **real** | `/proc/meminfo` | one line, kB, see below |
| `/sys/kernel/hung_ctl/hung_task_enable` | **real** | `/proc/sys/kernel/hung_task_timeout_secs` | `"%d\n"`, 1 = armed |
| `/sys/kernel/hung_ctl/hung_task_whitelist` | inert storage | last write | text |
| `/sys/kernel/hung_ctl/hung_task_criticallist` | inert storage | last write | text |
| `/sys/kernel/hung_ctl/hung_task_keyword_whitelist` | inert storage | last write | text |
| `/sys/kernel/hung_ctl/hung_task_keyword_criticallist` | inert storage | last write | text |
| `/sys/power/soc_sleep/stats` | **inert** | none  the vendor MSGRAM block is not safely reachable from a module (a read aborted the kernel), SMEM data is driver-private | one line, `unavailable: …` |
| `/sys/power/system_sleep/stats` | **inert** | same | same one line |
| `/sys/power/rpmh_stats/master_stats` | **inert** | same | same one line |
| `/sys/class/tshell/amb_temp` | **real** | `quiet_therm` thermal zone | `"%lld\n"` whole °C |
| `/sys/class/tshell/amb_enable` | inert storage | last write | int |
| `/sys/class/tshell/shelltemp_en` | inert storage | last write | int |
| `/sys/class/tshell/tshell_game` | inert storage | last write | int |
| `/sys/class/tshell/tshell_shell` | inert storage | last write | int |
| `/sys/vforce/func_set` | inert storage | last write | int |
| `/sys/vforce/get_forcedata` | inert storage | last write | int |


## Real nodes details:
### `/sys/class/kgsl/kgsl-3d0/gpu_active_time`

kgsl publishes `gpubusy` as two cumulative millisecond counters:
```text
<idle> <total>
```
and the module reports `total - idle`:
```text
gpu_active_time = total - idle          [ms, cumulative since GPU probe]
```
Example: `gpubusy` = `5370 1035142` -> `gpu_active_time` = `1029772`.

If `gpubusy` cannot be read (msm_kgsl not probed yet, or the line does not parse) the node reports `0`.

### `/sys/kernel/pagecache_stat/pagecache_stat`

One line built from `/proc/meminfo`:
```text
cached=<Cached> buffers=<Buffers> active_file=<Active(file)> inactive_file=<Inactive(file)> dirty=<Dirty> writeback=<Writeback>
```
All 6 values are the plain **kB** numbers that `/proc/meminfo` prints for
those keys  no scaling, no summation, no derived field. Unreadable keys stay
at 0.

### `/sys/kernel/hung_ctl/hung_task_enable`
* read: `1` when `/proc/sys/kernel/hung_task_timeout_secs != 0`, else `0`.
* write `0`: writes `0` to the sysctl, which disables the detector
  (`kernel/hung_task.c` treats 0 as "off").
* write non-zero: if the detector is already armed the write is a no-op;
  otherwise the last non-zero timeout observed (captured at module load, 120 s
  by default, `CONFIG_DEFAULT_HUNG_TASK_TIMEOUT` on this kernel) is written
  back.

The four list nodes are pure storage: they accept and echo back the last
write (up to 511 characters) because volantis/vivo userspace only ever writes
and re-reads its own lists and this kernel has no consumer for them.

### `/sys/power/soc_sleep/stats`, `/sys/power/system_sleep/stats`, `/sys/power/rpmh_stats/master_stats`
These three nodes are **present but inert, on purpose**. Each returns exactly one line:
```text
unavailable: per-subsystem sleep stats live in SMEM, not exposed
```

No numbers, no magic, no "invalid" text.

**Why they are not populated.** `soc_sleep_stats.ko` never creates its
`/sys/power/soc_sleep` node on this port, and reproducing its data from a
loadable module turned out to be unsafe:

* The vendor driver locates its SoC block at `res->start + <u32 read from
  res->start + 0x04>`. Its match data (rodata symbols `rpm_data` /
  `rpmh_legacy_data` / `rpmh_data`, 16 bytes each:
  `{ u32 offset_addr; u32 ddr_offset_addr; u32 num_stats; u32 flag; }`) says
  `offset_addr = 0x04` and `num_stats = 3` for `qcom,rpmh-sleep-stats`, and on
  this board that register reads `0x000f0048`  a block roughly **1 MB past
  the 1024-byte register window** described by the node's `reg = <>`.
* An earlier revision of this module ioremapped and read that computed
  address. **Reading it aborted the kernel**: the device hard-rebooted within
  a second of `insmod` (the shell died immediately after load). The address is
  outside any mapped MSGRAM window, so the `readl` faulted with no handler.
* The offset cannot be reached with `res.start | offset` either (what
  `vddr_stats.c` does for the DDR block): OR and ADD only agree while the
  offset fits in the low bits of `res.start`, and `0xf0048` does not.

**Where the real data lives:** The vendor's per-subsystem numbers are not in
that MSGRAM: `subsystem_sleep_stats_show()` obtains each one with
`qcom_smem_get(host, item, NULL)` from an **SMEM item** (which is also why the
vendor has separate `LPM`/`Client_votes` variants). SMEM host/item ids are
driver-private and come from the DT/probe, so a generic module cannot name the
right item; guessing one would mean reading an arbitrary SMEM slot.

The nodes stay inert unless the data is exposed by a driver that
already owns the SMEM item (or by patching `soc_sleep_stats.ko`). They remain
present so OriginOS userspace finds the files instead of getting `ENOENT`.

### `/sys/class/tshell/amb_temp`
Real ambient/skin temperature, in whole degrees Celsius, read on every access
from a thermal zone:

* zone chosen once at first read, by (lower-cased) `type` substring, in this
  order: `quiet_therm`, `quiet-therm`, `ambient`, `skin`, `back_temp`,
  `xo-therm`, `battery`.
* `quiet_therm` is the PMIC board thermistor and the usual ambient/skin
  sensor on this platform (it is one of the zones vivo's own
  `_V_TemperatureUtils` enumerates).
* fallback: the first `thermal_zoneN` that has a `temp` node.

`thermal_zoneN/temp` is millidegrees C and is divided by 100 exactly once:
`amb_temp = temp_millideg / 100`. Out-of-range readings (> 1000 °C) report 0.

## Skipped, on purpose
| path group | reason |
|---|---|
| `mtk_*`, `mt_usb`, `ccci`, `helio-dvfsrc`, `thppool`, `slbc`, `stm32_debug` | MediaTek-only. |
| `binder/*`, `fg/*`, `mmc/*` debug nodes | debugfs-only paths, and debugfs is not even mounted on this port (`/sys/kernel/debug` absent). They cannot be provided from sysfs. |
| `/sys/devices/.../{vusb,usb_eye_tune,mi_memory,vfcs_bat_encryptor,mt-battery}` | MTK again. |
| `/sys/class/backlight/panel1-backlight` | fuxi has a single panel. |
| `/sys/class/spmi0-03`, `/sys/class/0-03` | SPMI peripheral device names from the vivo PMIC set; SPMI device numbering differs on this platform (and both are `-03` aliases of a differently numbered PMIC). |
| `/sys/gmc`, `/sys/gcp` | vivo GPU-governor userspace nodes from vivo's kgsl fork. This kernel's kgsl has no such hooks; faking them would mean faking the governor. |
| `/sys/fs/cgroup/*_uid_*` probes | would require changes in cgroup core, not a node. |
| `/sys/fs/pstore` | `CONFIG_PSTORE=y` but the directory only exists once a backend registers; creating it from a module would fake a kernel subsystem. |
| `/sys/firmware/devicetree/chosen/*` | generated by the OF core from the live devicetree; adding children means changing the DT, not writing a module. |
| `/sys/module/{lowmemorykiller/parameters/minfree, msm_thermal/core_control/cpus_offlined, qpnp_power_on/parameters/odd_pon, vivo_display/parameters/lcm_debug_enabled}` | Optional item, skipped as "not clean": `parameters/` is created and owned by the `module_param` core for each *loaded* module's kset, and `lowmemorykiller` / `msm_thermal` do not even exist in this kernel (`CONFIG_LOW_MEMORY_KILLER` and `CONFIG_MSM_THERMAL` are unset). Adding kobjects under a foreign module's parameter directory can outlive that module's unload and breaks the kernfs ownership rules, so no hack was attempted. |

## Load order and lifetime

* The kobjects this module creates itself (`pagecache_stat`, `hung_ctl`,
  `soc_sleep`, `system_sleep`, `rpmh_stats`, `tshell`, `touchscreen`,
  `media`, `vforce`, the zram subdirectories) are released on unload.
* Files added inside foreign directories (`kgsl-3d0/gpu_active_time`,
  `zram0/wb`) are removed with `sysfs_remove_file()` before the extra
  reference taken on those kobjects is dropped; the directories themselves
  are never touched.
* If a directory already exists (another module, or a re-load) it is reused
  through `kernfs_find_and_get_ns()` instead of failing the load.
* `kgsl-3d0` and `zram0` may still be probing when `modules.load` reaches
  `vivo_misc.ko` (`msm_kgsl.ko` is listed before it, `zram` is built in), so
  both are retried from a delayed work every 2 s for 30 s. Everything else is
  created synchronously at init.
* The attribute flavour is probed at runtime, not assumed: a directory that
  contains `uevent` is a `struct device` directory and gets `device_attribute`
  callbacks, a plain kobject directory gets `kobj_attribute` callbacks.
  Mixing them up is a CFI failure on the first read, and kgsl in particular
  has both kinds of directories.

## Build
```sh
make -C /PATH/TO/KERNEL O=/PATH/TO/KERNEL M=$PWD ARCH=arm64 LLVM=1 LLVM_IAS=1 modules
```

## Removed on purpose: /sys/block/zram0 extensions
At first this module created `/sys/block/zram0/{wb,zram_wb,zram_mcomp,gswapd/*,zhp/*}` as
inert storage nodes. That crashed `system_server` in a loop and is **not** coming back anytime soon:

* vivo's `PivotZHP.getCurZhpdMode()` (vivo-services.jar) does `split("\n")` and reads `arr_line[1]`
  then `Integer.parseInt(curMode.substring(2), 16)`. A one-line `0` gives `ArrayIndexOutOfBoundsException`
  (`length=1; index=1`) on every `BATTERY_CHANGED`, which kills system_server -> framework restart,
  black screen, SurfaceFlinger restarts and eventually a reboot.
* `PivotZHP.isZHPEnable()` only does `Os.stat("/sys/block/zram0/zhp/enable")`: if the file exists it
  decides ZHP is supported and starts driving the whole (absent) ZHP engine, which is what kept the
  CPU busy.
* The framework handles a *missing* node correctly (`PivotFile.readFile()` returns "" for a missing
  file and the caller returns 0), so the right state is "no node at all".

`/sys/media/{status,writelimit}` was removed for the same class of reason: vivo's `PivotDMSR`
returns early when `/sys/media/status` is **absent** and starts its DMSR monitor (timer, media
process hooks, daily `writelimit` write) when it exists, so an inert node silently enabled a
framework monitor with no kernel implementation behind it.

