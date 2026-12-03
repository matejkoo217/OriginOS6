#!/usr/bin/env bash
# Just script for debugging. 🐥
# Requires the deployed sensors.move.so (injection test hook) and a running
# nightpearl.  Uses adb input for power and a property for the 66540 event.
set -euo pipefail

ADB=${ADB:-adb}
PROP=persist.vendor.move_hal.inject

say() { printf '\n=== %s\n' "$*"; }
power_mode() {
    $ADB shell 'dumpsys SurfaceFlinger' 2>/dev/null | grep -i -m2 -E 'powerMode|Display Power' || true
    $ADB shell 'dumpsys power' 2>/dev/null | grep -m1 'mWakefulness=' || true
}
inject() {
    $ADB shell "setprop $PROP '$1'"
    sleep 0.5
    $ADB shell "setprop $PROP ''"
}
move_show_setting() {
    local v
    v=$($ADB shell 'settings get system screen_off_remind_show_mode' 2>/dev/null | tr -d '\r')
    echo "screen_off_remind_show_mode=$v (0 required for nightpearl isSupportMoveShow)"
    $ADB shell 'settings get system support_move_sensor_flag' 2>/dev/null | tr -d '\r' | sed 's/^/support_move_sensor_flag=/'
}
case "${1:-cycle}" in
    setup)
        say "enable move-show (device setting)"
        $ADB shell 'settings put system screen_off_remind_show_mode 0'
        move_show_setting
        say "restart daemon so DeviceUtils re-reads the move sensor"
        $ADB shell 'su -c "killall com.vivo.daemonService"' || true
        sleep 3
        $ADB logcat -d -s _V_DeviceUtils | grep -E 'isSupportMoveShow|support move sensor' | tail -5
        ;;
    sleep)
        say sleep
        $ADB shell 'input keyevent 223'   # KEYCODE_SLEEP
        sleep 2
        power_mode
        ;;
    wake)
        say wake
        $ADB shell 'input keyevent 224'   # KEYCODE_WAKEUP
        sleep 1
        power_mode
        ;;
    move)
        say "inject move"
        inject move
        sleep 2
        power_mode
        ;;
    value)
        say "inject value ${2:?value}"
        inject "${2}"
        sleep 1
        power_mode
        ;;
    cycle)
        move_show_setting
        say "sleep"
        $ADB shell 'input keyevent 223'
        sleep 3
        power_mode
        $ADB logcat -c
        say "inject move (4 -> 1)"
        inject move
        sleep 3
        power_mode
        say "wait for nightpearl still timeout (5 s)"
        sleep 6
        power_mode
        say "second move"
        inject move
        sleep 3
        power_mode
        say "logs"
        $ADB logcat -d -s sensors-move _V_nightpearl _V_SensorStatus_0 \
            | grep -E 'moveState|updateViewShowState|moveStill|STILL|HIDE_VIEW|enableLightSensor|inject' \
            | tail -40 || true
        ;;
    *)
        echo "usage: $0 [cycle|sleep|wake|move|value N]" >&2
        exit 2
        ;;
esac
