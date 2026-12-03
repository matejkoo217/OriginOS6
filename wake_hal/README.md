# wake_hal standalone sub-HAL for Xiaomi 13
Publishes `TYPE_VIVOMOTION_DETECT` (**66540**) to the framework as a wakeup +
non-wakeup sensor pair, fed from a slight-movement detector on the bmi26x
accelerometer SSC stream.

## Contents
| file | role |
|---|---|
| `include/hidl_abi.h` | ABI-exact subset of `libhidlbase` + sensors@2.1 types (copy of the light HAL shim`) |
| `include/move_engine.h`, `src/engine.cpp` | libssc client for the pickup SUID, on-change config, event decode, 2 s heartbeat |
| `src/subhal.cpp` | sub-HAL 2.1 vtable, publishes 66540 non-wakeup `0x850` + wakeup `0x851` |
| `src/test_main.cpp` | `move_probe` CLI: prints/forwards move events. |
| `tools/test_aod.sh` | adb-driven AOD cycle (`sleep`/`move`/`wake`) |

## Why not reuse sensor in sensors.ssc.so
The SSC sub-HAL derives the AIDL handle from the sensor type. Every vivo
private type falls back to handle 0/1 (the first SUID), so retyping
`oem_small_movement` to 66540 stole `pickup`'s slot and killed raise-to-wake
(66538). A sub-HAL gets its own handle space (`0x03xxxxxx` here), so 66538 and 66540
can both exist. also `com.vivo.services.nightpearl.i$f` only reacts to a **state change to 1**:
| value | meaning | nightpearl |
|---|---|---|
| **2** | moving | arms the 5 s still timer, and shows the AOD if it was off. |
| **1** | still | hides the aod and turns off screen. |

## AOD brightness
The AOD level is owned by NightPearlUI (vivo's own 5-step ladder, see
`vendor_dlkm/lcm_bridge/README.md`): the daemon maps ambient light (sensor
66544) to `mBrightnessLevel`, NightPearlUI resolves it through
`LcmMapNit.json` and writes `/sys/lcm/aod_bl_level`, and `lcm_bridge`
forwards that to the panel backlight.


### Pocket gating
66540 must be a wakeup sensor (nightpearl only asks for
`getDefaultSensor(66540, true)`).  So the HAL opens TCS3720 proximity SSC stream itself 
(same as `screenoff/src/vtsprox.c`, but via libssc instead of the NDK sensor API) and
suppresses pulses while covered:
```
prox SUID 12039869966451072734 / 16205067581060284402, on-change config
msg_id 769 / 1031, field 1 varint:  1 = covered, 0 = uncovered
```

Measured raw payloads:
```
covered:   08 01 10 00 18 03       08 01 10 83 05 18 34
uncovered: 08 00 10 00 18 03       08 00 10 8a 05 18 34
```

Log: `proximity covered` / `proximity uncovered`, and
`motion delta=… suppressed (proximity covered)`.

## Probe
```sh
adb push build/move_probe /data/local/tmp/move_probe
adb shell 'su -c "chmod 755 /data/local/tmp/move_probe; /data/local/tmp/move_probe 60"'
```
Move the phone a few times while it runs.

The probe prints the raw event hex of the first six events plus decoded values:

```
raw event size=… ts=…: 12 0a 0c 0a 04 …
payload msg=1024 len=12: 0a 04 00 00 80 3f 0a 04 00 00 00 40
[     1] ts=… count=3 1.00 2.00 0.00
```

If the on-change config (514) delivers nothing, try the std sensor config:

```sh
adb shell 'su -c "MOVE_HAL_MSGID=513 /data/local/tmp/move_probe 60"'
```

## Testing hooks
The HAL listens on the **abstract Unix datagram socket `@move_hal`** (blocking
`recv`, no polling).  `vtsgesture` sends a datagram on a single tap; for manual
tests `move_probe --send` does the same:

```sh
adb push build/move_probe /data/local/tmp/move_probe
adb shell su -c '/data/local/tmp/move_probe --send move'   # 2 now, 1 after pulse_ms
adb shell su -c '/data/local/tmp/move_probe --send 2'      # one raw value
adb shell su -c '/data/local/tmp/move_probe --send seq:2,1'
adb shell su -c '/data/local/tmp/move_probe --send raw:2,0,0'
```

`tools/test_aod.sh` drives a full cycle with adb input:

```sh
tools/test_aod.sh setup    # screen_off_remind_show_mode=0, restart daemon
tools/test_aod.sh cycle    # sleep -> inject move -> wait 5 s -> second move -> logs
tools/test_aod.sh sleep
tools/test_aod.sh wake
tools/test_aod.sh move
tools/test_aod.sh value 4
```

## Env / Props:
| env | property | default | meaning |
|---|---|---|---|
| `MOVE_HAL_SOURCE` | `persist.vendor.move_hal.source` | `accel` | `accel`, `oem`, `pickup` |
| `MOVE_HAL_THRESHOLD` | `persist.vendor.move_threshold` | `0.20` | m/s² above the slow baseline |
| `MOVE_HAL_COOLDOWN_MS` | `persist.vendor.move_cooldown_ms` | `3000` | minimum gap between triggers |
| `MOVE_HAL_SUSTAIN` | `persist.vendor.move_sustain` | `3` | consecutive samples above threshold (legacy pre-filter) |
| `MOVE_HAL_VEL` | `persist.vendor.move_vel` | `0.05` | net-velocity threshold (m/s); raise to 0.08–0.15 to reject knocks |
| `MOVE_HAL_PULSE_MS` | `persist.vendor.move_pulse_ms` | `5100` | move→still release delay |
| `MOVE_HAL_RATE` | `persist.vendor.move_rate` | `25` | accelerometer sample rate (Hz) |
| `MOVE_HAL_DEBUG` | `persist.vendor.move_debug` | 0 | log every triggered delta |

The props can be changed on runtime:
```sh
setprop persist.vendor.move_hal.threshold 0.15
setprop persist.vendor.move_hal.cooldown_ms 3000
setprop persist.vendor.move_hal.debug 1
```

## Build 🐥
```sh
./build.sh
```
