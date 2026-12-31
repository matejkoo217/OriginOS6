# lcm_bridge vivo display stack
This module recreates the nodes vivo's framework, FOD and AOD paths probe, and owns
high-brightness mode (HBM) for the panel on top of mi_disp.

## How it works
* Three ksets: `lcm`, `lcm1` and `fingerprint`. `lcm1_attrs` is the same attribute
  array, so `/sys/lcm1/*` is a second-LCM copy landing on the same panel.
* The HBM/SRE stores translate straight into mi_disp features `1` (HBM on) and
  `22` (HBM DBV); the remaining behavioural nodes write mi_disp `disp_param`
  features (`0` dimming, `8` dc mode) or `panel0-backlight` directly.
* No kprobes, no arbiter, no DBV restore: SDR brightness is the framework's
  (SF -> composer -> `panel0-backlight`) and HDR brightness is the display
  driver's (DRM connector HDR state -> clone x2.26, HBM off). See
  `OriginOS6/color_modes/DESIGN-unified-display.md`.
* A `.events` kobject emits `LCM_NODE=`/`LCM_VALUE=` uevents for `fod_bridge`.
* Registers an `lcd-backlight` LED classdev mirroring `panel0-backlight`.

## Files:
| piece  | role |
|---|---|
| `/vendor_dlkm/lib/modules/lcm_bridge.ko` | Display stack bridge. |
| `/vendor/etc/lcm_config/` | `LcmMapNit.json`, `LcmSreConfig.json` overlays |
## Nodes
| node | behaviour |
|---|---|
| `oled_hbm`, `oled_hbm1` | HBM intent, decoded to ladder level `1..6`: `0`/`11`/`25`/`27` off, `1..3` levels 1-3, `20..23` levels 4-7 (clamped to 6), `24`/`26` max, `0x20000000\|n` max when `n != 0`. uevent |
| `lcm_sre`, `lcm_sre1` | same ladder, written as a level `0..6` (`0` = exit HBM). uevent |
| `aod_bl_level` | AOD nit target forwarded to `panel0-backlight/brightness` while `aod_bl_bridge=Y`. Dropped below `aod_bl_min` (60), clamped to `aod_bl_max` (1000, also capped by the panel max), ignored while `screen_on=1`. |
| `screen_on` | panel state gate, `1` = ON, `0` = doze/off, mirrored by `vtsgesture` |
| `aod_disp_info` | Capability string `support_bl_change` follows `aod_bl_bridge` value. |
| `refresh_monitor` | `dynamic_fps` as a plain int.|
| `lcm_fps` | Mirrors `fps=<n>Hz` from `dynamic_fps`. |
| `hbm_max_brightness` | Mirrors `panel0-backlight/max_brightness`|
| `bl_level` | vivo's one scale: `0..2047` is SDR (recorded only, never forwarded), `2048..4094` asks for HBM at that DBV, dropping back below `2048` releases it if this node armed it. |
| `ltpo_mode` | `high_te=240,ltpo_min_fps=60`; min fps is the lowest DRM mode (`card0-DSI-1/modes`), `high_te` is a param (`0` = measured TE, ~121 → `120`, which disables Promotion). |
| `dimming_speed` | mi_disp feature 0, `>0` = on|
| `dc_dimming` | mi_disp feature 8, applied only when the value changes. |
| `lcm_id` | `disp-DSI-0/panel_build_id`, Fallback is `0x00000000`. |
| `panel_name` | Defaults to the real fuxi name `mdss_dsi_m3_38_0c_0a_dsc_cmd`. **Must not match the PD2243 entries in `/system/etc/LcmConfig/*.json`**: a match switches SurfaceFlinger onto the vivo brightness path (`setDisplayBrightnessState` -> the vivo composer AIDL), which the MIUI composer on this port does not implement, so the slider dies. Non-matching keeps SF on the standard HWC `setDisplayBrightness`, which the composer does implement (composer -> `brightness_clone` -> displayfeature HAL -> `panel0-backlight`). Report the vivo identity at runtime only if the PD2243 configs are needed. |
| `panel_info` | `local_hbm=true`, Flag thats needed for FOD animation. |
| `panel_mult_res` | `1` When the DRM mode list has more than one `WxH` (fuxi: `0`). |
| `hbm_status` | `arbiter=0,dbv=<applied HBM DBV>,src=<1 SRE / 2 bl_level>,sre_level=<0..6>` |

`aod_bl_bridge` and `dimming_bridge` rule a bridge out
individually (`N`/`0` off, `Y`/`1` on, default `Y`); bool params read back
`Y`/`N`. `high_te` is the int param of that group (`0` = measured TE).
`hbm_arbiter` and the kprobes are gone: there is nothing left to arbitrate.

## SRE and elec proxies
vivo's LCD SRE path is not used on AMOLED panel and mi_disp has no
SRE/DRE/ORE block, so these nodes drive the closest real feature. The
`lcm_sre{,1}` ladder itself is listed with the other nodes above.

| node | proxy |
|---|---|
| `lcm_sre_max_level`, `lcm_sre_max_level1` | reads `06` (7 levels, matches the ladder) |
| `sre_enable`, `sre1_enable` | reads `03`, SRE capability |
| `elec_sre`, `elec_sre1` | `>0` = DC mode on (feature 8), `0` = off |
| `extic_enable` | reads `00`, fuxi has no external display IC |
| `vivo_esd_check_enable` | reads `01`, mi_dsi registers the ESD IRQ; also lets `VivoLcmEsd` come up, the gating node is inert tho |
| `shutdown_flag` | `1` = HBM off (feature 1 = 0 only, no DBV write): fast power-down hint |

Inert (last write kept, reads back `0`, nothing pushed): `bl_16k_enable`,
`dre_enable`, `imei_ctl`, `vivo_esd_check_ps`, plus `oled_ore{,1}` which is kept
because `VivoOledSreDisplay.isOreEnable()` peeks it. `oled_hlpmmode{,1}` was
removed: no consumer and no donor driver attribute. `colour_gamut`,
`hdr10p_bl_remap` and `error_info` are stored only (gamut is applied by
SurfaceFlinger, mi_disp has no HDR10+ remap stage).

## HBM control:
* Intent comes from `oled_hbm{,1}`, `lcm_sre{,1}`, the HBM half of `bl_level`
  (`2048..4094`) and `shutdown_flag`.
* One applied state, written to features `1` (on) + `22` (DBV), which bypass
  `panel0-backlight`. The SRE ladder maps `1..6 -> 2590/3000/3390/3800/4094/4094`;
  level 0 / `oled_hbm` off writes **only** feature 1 = 0 (the SDR DBV is never
  restored or rewritten from the kernel).
* `bl_level < 2048` is the framework's SDR level: recorded, never forwarded. An
  HBM state armed by `bl_level` is released by a later `bl_level < 2048`; a
  release from a different source is ignored, so the oled_hbm ladder and the
  framework cannot drop each other's HBM.
* Doze and shutdown keep HBM off; they never write the DBV either.
* There are no kprobes and no state machine: every change is one userspace store.

## Required venor and odm edits:
| file | setting | why |
|---|---|---|
| `/odm/etc/mdss_dsi_m3_38_0c_0a_dsc_cmd_mi.xml` | `HbmEnable=0`, `ManualMaxBl=16384`, `autoMaxBl=16384` | Without it `libmiBrightness` treats `brightness_clone > 8191` as HBM and drives feature 1/22 itself. |
| `/vendor/etc/vivo_config.ini` | `hbm_bl_lvl=false` | SRE HBM goes to `/sys/lcm/oled_hbm`. |

`mdss_dsi_m3_38_0c_0a_dsc_cmd_mi.xml` is Xiaomi 13 panel name, your panel config and HBM handling will be diffrent!

## Needed overlay files:
| file | setting | why |
|---|---|---|
| `/vendor/etc/lcm_config/LcmSreConfig.json` | `transitionPoint: 16000` | lets SRE engage at the auto top (16337). 16383 is unreachable. |
| `/vendor/etc/lcm_config/LcmMapNit.json` | 12-bit header `2047`/`4094` | This one is for AOD brightness mapping, made for fuxi. |

You can also stage them directly to system image.

## Build
```sh
make -C ~/PATH/TO/KERNEL O=/PATH/TO/KERNEL/out ARCH=arm64 LLVM=1 LLVM_IAS=1 M=$PWD modules
```

## Debug
```sh
dmesg | grep 'lcm_bridge:'
cat /sys/lcm/hbm_status              # applied HBM DBV + source
cat /sys/lcm/oled_hbm /sys/lcm/ltpo_mode
```
What to look for: `hbm on, dbv <n> (src <1|2>, sre level <n>)`, `hbm off
(src <n>)`, `disp feature 1/22 = <n>`. There is no `ko`/arbiter output any more.

###### 🐥 im tiny.
