# AOD on fuxi (OriginOS 6)
vivo's NightPearl always-on display on the Xiaomi 13 port: a slight move or a
single tap shows it, about 5 s after the last movement it hides again, and the
brightness follows vivo's own ambient-light nit ladder. It needs the `wake_hal`
move sensor (66540), the `light_hal` scene sensor (66544), `lcm_bridge` for the
panel level, and the nit maps in this folder.

## How it works
* `wake_hal` publishes vivo `TYPE_VIVOMOTION_DETECT` (**66540**) as a wakeup
  and non-wakeup sensor, fed by an accelerometer velocity detector.
* nightpearl's state machine (`com.vivo.services.nightpearl.*` inside
  `com.vivo.daemonService`) reacts to that sensor: `2` arms the 5 s still timer
  and shows the view, `1` after the window hides it. The tap from `screenoff/`
  enters the same HAL.
* `light_hal/` publishes vivo's ambient light scene (**66544**), the daemon
  turns its lux into the 5 step nit ladder, and `lcm_bridge` puts that level on
  the panel.
* SystemUI's `NightWakeMode` suspends night dimming while 66540 reports motion,
  and restores it when it reports still.
* The view itself is drawn by `com.vivo.nightpearl`.

## Pieces and where they are staged
| piece | location | role |
|---|---|---|
| `../wake_hal/` | `/vendor/lib64/sensors.move.so` (+ `vendor/etc/sensors/hals.conf`) | publishes 66540, accel detector, prox gate, `@move_hal` socket |
| `../light_hal/` | `/vendor/lib64/sensors.light.so` (+ `vendor/etc/sensors/hals.conf`) | publishes the AOSP light sensor and 66544 ambient scene, lux for the AOD ladder |
| `../screenoff/` | `/vendor/bin/vtsgesture` | sends the single tap to the HAL, mirrors `screen_on`. |
| `../vendor_dlkm/lcm_bridge/` | `/vendor_dlkm/lib/modules/lcm_bridge.ko` | `/sys/lcm*`, AOD level forwarding |
| `./lcm_config/`, `./lcm_config.rc` | `/vendor/etc/lcm_config/`, `/vendor/etc/init/lcm_config.rc` | nit maps for the vivo panel identity |
| `com.vivo.nightpearl` (NightPearlUI.apk) | system | renders the AOD view (`NightPearlShowService`) |
| `com.vivo.daemonService` | system | `nightpearl.i` sensor status, 66540 listener, timers, view state |
| SystemUI `NightWakeMode` | system | consumes 66540 for sleep/night dimming |

for more info read their own Readmes.

## Gate that must be open:
| gate | requirement |
|---|---|
| `support_move_sensor` | `getDefaultSensor(66540, true) != null` Done at boot when the HAL is loaded from `hals.conf` |

The sensor is multi-client (nightpearl, `RaiseUpWakeService`, `faceui`), so the
HAL has to behave like a normal on-change vendor sensor. SystemUI's
`NightWakeMode` takes `values[0] != 1` as motion: motion suspends night
dimming, still restores it, so the `1` edge is also what un-brightens a night
dimmed AOD.

Details are in `../wake_hal/README.md`.

## The movement sensor (66540)
| `value` | meaning |
|---|---|
| **2** | moving: arms the 5 s still timer and shows the AOD if it is hidden |
| **1** | idle: the still-overtime trigger, leads to the hide |

The listener in `com.vivo.services.nightpearl.i$f` is **edge driven**:
* `2` arms a 5000 ms still alarm and shows the AOD when it is hidden.
* `1` after that window hides it again. A `1` emitted immediately hides the
  show.

## The light sensor (66544)
The AOD ladder needs vivo's `SENSOR_TYPE_AMBIENT_LIGHT_SCENE` (**66544**) so 
`../light_hal/` publishes it, both wakeup (`0x845`) and non-wakeup (`0x844`),
from the same TCS3720 raw ALS stream it already serves as light sensor.

* nightpearl's `i$e` listener asks for `getDefaultSensor(66544, true)` and
  steps `mBrightnessLevel` from the lux it gets. Without the sensor the AOD
  sits at one fixed level and logs show
  `LcmSensorManager: light sensor not support`.
* lux is calibrated through `../light_hal/src/lux_table.inc` and vivo's curve,
  so `persist.vendor.light_hal.scale_mul` shifts the AOD steps with it.
* 66544 is multi-client: nightpearl, `LcmSensorManager`, `VivoLcmSre`,
  `VivoBrightnessPolicyService`, `NightWakeMode` and the Zen sleep-light
  listener. In auto-brightness mode vivo's own 66622 "Light Policy Sensor"
  covers the awake path, the AOD still reads 66544.

## AOD brightness
| node | meaning |
|---|---|
| `/sys/lcm/aod_disp_info` | capability string, `support_bl_change=1` enables the nit ladder |
| `/sys/lcm/aod_bl_level` | NightPearlUI's nit target (DBV) |
| `/sys/lcm/screen_on` | 1 = panel ON, mirrored from `debug.tracing.screen_state` |

The daemon maps the lux from 66544 to a `NightPearlRequest` level, the
ladder `0 = 5 nit, 1 = 29 nit, 2 = 50 nit, 3 = 120 nit, 4 = 150 nit`. Levels
3 and 4 need the `vivo.aod.brightness` configstore feature, without it the
ladder tops out at level 2 (50 nit). NightPearlUI resolves the level through
`/system/etc/LcmConfig/LcmMapNit.json` (index = DBV, value = nits) and writes
`/sys/lcm/aod_bl_level`, which `lcm_bridge` forwards to the panel backlight
when `aod_bl_bridge = Y` (`1`; bool params read back `Y`/`N`).
The table carries the ladder as anchors, `5/29/50/120/150` nit -> DBV
`120/210/600/800/1000`, so `lcm_bridge` no longer tunes the level: it only drops
writes below `aod_bl_min` (60) and clamps to `aod_bl_max` (1000).
The lookup resolves because `panel_name` reports the PD2243 identity and `lcm_config.rc` bind mounts 
our value corrected nit maps over the system ones, see `./lcm_config/` and `vendor_dlkm/lcm_bridge/README.md`. 
Writes are ignored while `/sys/lcm/screen_on = 1`

## Full screen AOD
| setting | value |
|---|---|
| `ro.vivo.keyguard_full_aod.enable` | `1` in `/odm/etc/build.prop` |
| `support_full_screen` | `3` and `4`, both advertised in `aod_disp_info` |

Both values are advertised are in `vendor_dlkm/lcm_bridge/README.md`. 
`support_bl_change` follows the `aod_bl_bridge` gate and is rewritten when param changes.

## Nit maps
| file | goes to |
|---|---|
| `lcm_config/LcmMapNit.json` | `/vendor/etc/lcm_config/` |
| `lcm_config.rc` | `/vendor/etc/init/lcm_config.rc` |

Map keep the PD2243 `panel_name` (`mdss_dsi_pd2243_amb678bu01_s6e3hc4_wqhd_cmd
panel`) that `lcm_bridge` reports, and only override the values with fuxi's
16 bit scale: `normal_brightness_max=16383`, `hbm_brightness_max=4095`. The
stock 2047/4094 dims the whole panel about 8x.
Its `lcm_map_nit` nit column is regenerated so the AOD ladder lands on DBV
`120/210/600/800/1000` for `5/29/50/120/150` nit (NightPearl's `k()` picks the
last DBV whose nit is `<= target`), the rest is a linear ramp up to DBV 4094.

## Staging
```
../wake_hal/build/sensors.move.so        /vendor/lib64/sensors.move.so
../light_hal/build/sensors.light.so      /vendor/lib64/sensors.light.so
../screenoff/out/vtsgesture              /vendor/bin/vtsgesture
../vendor_dlkm/lcm_bridge/lcm_bridge.ko  /vendor_dlkm/lib/modules/lcm_bridge.ko
./lcm_config/                            /vendor/etc/lcm_config/
./lcm_config.rc                          /vendor/etc/init/lcm_config.rc
```

`hals.conf` needs both sub-HALs:

```
...
sensors.light.so
sensors.move.so
```


## Settings and props
| key | value | why |
|---|---|---|
| `ro.vivo.keyguard_full_aod.enable` | `1` | enable the full AOD path (add to odm)|
| `settings system screen_off_remind_show_mode` | `0` | enable `isSupportMoveShow` and the hide branch |
| `settings system support_move_sensor_flag` | `1` | written by the daemon at boot when 66540 exists |
| `persist.vendor.move_hal.*` | X | see `../wake_hal/README.md` |
| `persist.vendor.light_hal.*` | X | lux calibration and SSC config, see `../light_hal/README.md` |
| `/sys/module/lcm_bridge/parameters/aod_bl_*` | `60/1000` | AOD level drop, ceiling (no floor/gain: the DBV comes from the table) |
| `/sys/module/lcm_bridge/parameters/aod_bl_bridge` | `Y` | forward `aod_bl_level`, advertises `support_bl_change` (`N`/`0` disables) |

After changing `aod_bl_bridge` restart `com.vivo.nightpearl`:

## Testing

```sh
# sensors present and subscribed
dumpsys sensorservice | grep -E '66540|66544|Move Sensor|Light Scene'

# manual move without touching the phone
adb push wake_hal/build/move_probe /data/local/tmp/
adb shell su -c '/data/local/tmp/move_probe --send move'   # 2 now, 1 after pulse_ms

# watch the state machine
adb logcat -s sensors-move sensors-light _V_nightpearl _V_SensorStatus_0 \
    _V_DeviceUtils _V_nightpearl_display

# full cycle (sleep, move, 5 s, second move, logs)
wake_hal/tools/test_aod.sh cycle

# setup only: screen_off_remind_show_mode=0 + daemon restart
wake_hal/tools/test_aod.sh setup

# panel state
dumpsys SurfaceFlinger | grep powerMode      # Off / Doze / DozeSuspend
cat /sys/class/backlight/panel0-backlight/brightness
```
# 🐥 BoOoOOoOoOo scary!
