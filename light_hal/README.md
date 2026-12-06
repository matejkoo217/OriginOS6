# Light HAL for OriginOS6 on fuxi (Xiaomi 13)
Ambient light for vivo's `AutomaticBrightnessController`, `LcmSensorManager`,
`VemStateObserver` (night wake) and the composer's ZEISS true tone, sourced from
the TCS3720 through the sensors DSP (`libssc`).

Two processes, **one DSP session**:
```
  light_hal_backend                     init service, class core, always up.
  ├─ ssc_interface created once at boot, light + raw ALS subscribed forever.
  ├─ count → lux (table + hooks)     → /data/vendor/display/light_lux
  ├─ colour channels → CCT (McCamy)  → /data/vendor/display/light_cct
  └─ 48-byte frames                  → abstract unix socket @light_hal
                                                │
  sensors.light.so (sub-HAL in the sensors multihal, restarts freely).
  ├─ connect() + read frames, fan out to 4 HIDL handles.
  └─ owns our whole sensor list.
```

Its split becouse `ssc_interface` cannot be destroyed on this libssc, the
complete-object destructor is `bti c; ret` (`_ZN13ssc_interfaceD1Ev`, 0xd42c) and
the deleting one is literally `bl abort@plt` (`_ZN13ssc_interfaceD0Ev`, 0xd434),
so an in-process design leaks one session per reconnect and had to cap rebuilds.
With the backend holding session, the framework and the multihal can
restart, activate and deactivate as much as they like:

* a sub-HAL restart is a socket reconnect, and **the handle list it publishes
  never changes**  which is what used to take `system_server` down through
  `SensorDevice::reconnect()` → *"Sensor handles changed, cannot re-enable
  sensors."*.
* the SSC callback thread never does binder work: it writes one small frame to a
  non-blocking socket, so a slow HalProxy can only drop frames, never stall the
  DSP.

## Build
```bash
./build.sh
```

## Setup
```
/vendor/bin/hw/light_hal_backend                 root:shell 0755
/vendor/lib64/sensors.light.so                   frontend, 0644
/vendor/etc/init/light.rc                        service vendor-light-hal-backend
/vendor/etc/sensors/hals.conf                    must add sensors.light.so
```

## IPC
Abstract unix socket `@light_hal`.One frame per published sample (`include/light_ipc.h`):
```c
struct Frame {          // 48 B, magic 'LHL1'
    uint32_t magic, seq;
    uint64_t tsNs;      // CLOCK_BOOTTIME, sanitised by the backend
    float    lux;       // valid when luxValid
    float    ch[4];     // clear/red/green/blue, valid when channelsValid
    uint32_t luxValid, channelsValid;
};
```
The frontend reconnects after any disconnect. Its `initialize()` never fails. (i hope)

## Published sensors
| handle | type | notes |
|---|---|---|
| `0x33` | `android.sensor.light` (5) | `values[0]` = lux; on-change, non-wakeup |
| `0x844` | `android.sensor.ambient_light_scene` (66544) | `values[0]` = lux, non-wakeup |
| `0x83f` | `xiaomi.sensor.ambientlight.raw` (33171111) | `values[0..3]` = clear, red, green, blue; special-trigger |
| `0x845` | same, wakeup | what `LcmSensorManager`, `VemStateObserver`/night wake, PEM and Zen listen to |

OriginOS6 needs both wakeup and non-wakeup otherwise light sensor not support` and leaves
`LcmSensorManager` dead.

## Lux pipeline
Only the **raw** stream is photometric. `src/lux_table.inc` is the
log10-interpolated count:

 lux table built from miui14 values through vivo's curve; `lux = luxFromCount(ch0) * scale_mul`.

The light-SUID stream is **not** an absolute lux source on its own: the DSP hands
out a gain-inflated value without dividing the gain out, so it wanders (`1659` in
a 0.3 lx room, `657` at ~22 lx on one gain, `751` at 22 lx on another) and
`luxFromCount()` of it would be nonsense. It is used for two things:

* an **ambient-change detector**: a >5 % move re-subscribes the raw stream, which
  is what revives a stalled raw stream;
* the **panel-off bridge** (`light_ratio`): `raw_count / light_value` is learned
  whenever both streams are live (~92 on this unit) and while the panel is off
  the published lux becomes `luxFromCount(light_value * light_ratio)`, so the AOD
  keeps following the ambient instead of freezing at the screen-off value. See
  *Engine behaviour*.

With the panel off, `ambient_light` is the *only* stream left: the raw one is the
display-synced instance and the DSP stops it for every client.

```bash
setprop persist.vendor.light_hal.scale_mul 1.0          # gain on both paths
setprop persist.vendor.light_hal.lux_override -1        # test hook, MUST stay -1 or bomb
```
Increase `scale_mul` if auto-brightness is too dim, decrease it if too bright.

**Never set `lux_override` to 0.** Fuxi sensor never reports below `0.051 lx`,
so vivo's zero-lux path (`CurveManager.isInAbsoluteDark`, `handlePemSleepModeBrightness`,
`MinimumBrightness.handleDarkUserModifed`) is only reachable through the hook and it takes
 `system_server` down anyway.

## Ambient colour (true tone)
The composer's ZEISS true tone follows ambient colour. `xiaomi.sensor.front_cct`
(33171088) / `front_cct_strm` (33171089) are advertised by `/vendor/lib64/sensors.ssc.so`
but never emit, so the CCT is derived from the four colour channels of the TCS3720:
```
/data/vendor/display/light_cct    8 bytes, "%7.1f\n" (kelvin), pwrite at 0
```

Matrix = the device's own `tcs3720_platform.als.cct_coefs` calibration from
`/mnt/vendor/persist/sensors/registry/registry`. CCT from xy with McCamy.
Published at most once a second and only when the value moved by ≥ 100 K or ≥ 3 %;
nothing below ~2 lx (`ch0 < 70`).

## Debugging
Needs ro.jkoo.debug=true and light hal restart.
```
/data/vendor/display/light_lux       %7.1f\n   published lux (backend)
/data/vendor/display/light_cct       %7.1f\n   kelvin (backend)
/data/vendor/display/light_backend   backend: clients/connects/samples/frames/drops/lux/cct
/data/vendor/display/light_state     engine: per-stream events/samples/slast/fallback/rebuilds/resub
                                     + panel= light_ratio= bridge_lux= total_rebuilds= (see below)
/data/vendor/display/light_front     frontend: frames/reconnects/post counters/client flags
```

`panel=1` means `/sys/lcm/screen_on` says the panel is on; with `panel=0` the
raw ALS is gone (expected) and the published lux comes from the bridge:
`light_ratio` is the learned raw-counts-per-light-unit factor and `bridge_lux`
is what `light_value` currently maps to. `raw_fails=4` marks "parked, panel off".

`backend: samples=` advancing at ~20/s with `clients=1` and `drops=0` is the
healthy state. Read them with:

```bash
adb shell su -c 'cat /data/vendor/display/light_backend; cat /data/vendor/display/light_front'
adb shell su -c 'grep light_hal /proc/net/unix'          # @light_hal bound + connected
adb shell su -c 'getprop init.svc.vendor-light-hal-backend'
```

30 s logcat block (tag `sensors-light`):

```
stats: light(on) events=… samples=… slast=…ms raw=… lux=… (mul … ovr …) | raw(on) events=… samples=… slast=…ms
state: light(act=1 cfg=1 fails=0) raw(act=1 cfg=1 fails=0) fallback=0 rebuilds=0 lastRebuildAgo=…ms
resub: light=0 last=-1ms raw=0 last=-1ms
pair: rawCount=… (…ms old) lightValue=… (…ms old) light*100=… ratio=…
config: msgid light=514 raw=514 rate=20.0Hz delivery=1 heartbeat=500ms heldLux=…
clock: skew raw=+…ms light=+…ms | age raw=…ms light=…ms | substituted=…
post: light=… dropped=… since=…ms maxGap=…ms client(light=1 raw=1 scene=0x0) frames=…
```
* `events` counts every SSC message (acks and config responses included),
  `samples` only decoded data  `events` climbing with `slast` stuck is the
  "ack-only" failure, and the watchdog acts on `slast`, not on `events`.
* `clock:` separates the DSP clock skew from the age of the last delivered sample:
 `substituted=` counts samples whose timestamp was off the local clock and got re-stamped with `CLOCK_BOOTTIME`.
* `pair:` documents that the two streams are unrelated in scale.

## Engine behaviour
* Raw stream quiet for **10 s** (`lastSampleNs`) → re-subscribe (disable+enable
  on the same session). The light-SUID stream gets a 30 s leash because it is
  on-change paced.
* Rebuilds create a new `ssc_interface`; capped at **3 per episode, 60 s apart**.
  At the cap it re-subscribes instead of rebuilding (leaks nothing)  with the
  backend owning one session, this path is rarely reached.
* **Leak cap:** libssc's `ssc_interface` destructor is a stub, so every rebuild
  leaks the old QMI client (2 threads) and the per-episode counter resets on the
  next sample. `light_state` carries `total_rebuilds=` (monotonic for the
  process); at **8** the backend re-execs on the next panel-off edge (hard limit
  **16** if the panel never turns off). Process death closes the leaked QMI
  clients and the new session starts clean, so the DSP never accumulates the
  ~90 stale clients that make sensor activation hit its 2 s sync timeout and
  delay screen-on to 3-6 s. The frontend reconnects in ~0.5 s; the lux bridge
  covers the gap.
* **Frontend re-arm:** every scene (66544) / light (5) activation sends
  `kCtlRearm` over the control socket. The backend rebuilds the raw
  `ssc_interface` immediately (bypassing the 60 s throttle) when the raw stream
  needs it: skipped if a raw sample is younger than 2 s (the screen-off
  activation), debounced by 1 s (screen-on fires 3 activations 50 ms apart), and
  is delayed if the panel still reports off. The delayed request fires on
  the first tick where the panel reports on.
* **Panel state** (`panel=` in `light_state`) comes from
  `debug.tracing.screen_state` (2 = ON), falling back to
  `/sys/class/vts/vivo_ts/status/lcd_on` and only then `/sys/lcm/screen_on` 
  that mirror is written by `vtsgesture`. On top
  of that the park lets one rebuild through every 60 s
  (`panel state says off - probing one rebuild`), so a stale panel signal can
  never wedge the raw stream. `ambient_light_raw` is
  the display-synced ("boled") ALS instance: once the panel leaves power mode ON
  the DSP stops delivering it to **every** client. The new client gets one 88-sample burst while the panel is
  still transitioning = panel enters Doze = 0 samples for the rest of the show.
  So a rebuild at scene-activation can never be fast enough; the lux was always
  the screen-off value.
* **Light-stream bridge:** while the panel is off (`/sys/lcm/screen_on == 0`)
  the engine publishes `luxFromCount(light_value * ratio)` instead of the frozen
  last raw lux, where `ratio` (raw counts per light unit) is learned from both
  streams while the panel is on (~92 on this unit, stable within 10 % over
  20–666 lx). `ambient_light` is the non-display-synced instance of the same
  TCS3720 and keeps running at 2–4 Hz with the panel off, so the AOD ladder
  follows the ambient. In that state the raw watchdog/rearm/rebuild paths are
  parked (`raw_fails=4`)  they would only leak QMI clients  and the backend no
  longer re-execs, which used to drop the frontend and forget the held lux every
  60 s. `lux_override` and `scale_mul` still win over the bridge.
* Anything that arrives on the raw stream resets `healthFails` and the rebuild
  budget. So does the light client going 0→1.
* Event timestamps are sanitised: ≤ 0, more than ±5 s off `CLOCK_BOOTTIME` or
  going backwards → replaced with the local boottime clock and counted in
  `substituted=`.
* The frontend rate-limits light/scene posts to 25 Hz (`40 ms`) and resets that
  gate on every `activate`, so a re-activation never waits for the next tick.

### 🐥 shhh dont tell anyone im here!
