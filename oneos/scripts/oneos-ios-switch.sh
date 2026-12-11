#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# OneOS iDroid Switcher for Samsung Galaxy S25 (SM-S931B, Snapdragon 8 Elite / Adreno 830):
#   1. Pushes OneOS binaries & Turnip KGSL driver (--push)
#   2. Launches gpu-host isolated inside a private mount namespace with Mesa Turnip 26.3.1
#      (One UI's global /vendor/lib64/hw/vulkan.adreno.so is never modified!)
#   3. Launches ikernel with real Adreno 830 GPU (--gpu @idroid-gpu --refresh 120)
#   4. Pauses One UI display (--mode fast|freeze|full) and attaches oneos-ios-drm to /dev/dri/card0
#   5. Hold Vol+ + Vol- for 1.5 s (or Ctrl+C) to return cleanly to One UI.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

STAGE="/data/local/tmp/oneos-ios"
IDROID_DIR="/data/local/tmp/idroid"
GPU_DIR="/data/local/tmp/idroid-gpu"
MODE="${ONEOS_IOS_MODE:-full}"     # full (recommended) | fast | freeze (experimental)
RES="${ONEOS_IOS_RES:-1080x2340}"
HZ="${ONEOS_IOS_HZ:-120}"
PUSH=0
KEEP_RUNNING=0

usage() {
    cat <<'EOF'
Usage: oneos/scripts/oneos-ios-switch.sh [options]

Options:
  --push                    Push OneOS binaries, ikernel & Turnip to S25 before starting
  --mode full|fast|freeze   One UI background handling (default: full)
  --full | --fast | --freeze
  --res WxH                 gpu-host display mode (default: 1080x2340)
  --hz N                    iOS panel refresh rate (default: 120)
  --keep-running            Leave iOS running in background when returning to One UI
  -h, --help                Show this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --push) PUSH=1; shift ;;
        --mode) MODE="${2:-full}"; shift 2 ;;
        --fast) MODE="fast"; shift ;;
        --freeze) MODE="freeze"; shift ;;
        --full) MODE="full"; shift ;;
        --res) RES="${2:-1080x2340}"; shift 2 ;;
        --hz) HZ="${2:-120}"; shift 2 ;;
        --keep-running) KEEP_RUNNING=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "ERROR: unknown arg: $1" >&2; exit 2 ;;
    esac
done

if [ "${PUSH}" = "1" ]; then
    adb shell "mkdir -p ${STAGE}/bin ${GPU_DIR}/turnip"
    adb push "${REPO_ROOT}/build/oneos/bin/oneos-turnip-exec" "${STAGE}/bin/" >/dev/null
    adb push "${REPO_ROOT}/build/oneos/bin/oneos-ios-drm" "${STAGE}/bin/" >/dev/null
    if [ -f "${REPO_ROOT}/build/oneos/bin/oneos-ios-audio" ]; then
        adb push "${REPO_ROOT}/build/oneos/bin/oneos-ios-audio" "${STAGE}/bin/" >/dev/null
    fi
    if [ -f "${REPO_ROOT}/build/oneos/bin/oneos-ios-hw" ]; then
        adb push "${REPO_ROOT}/build/oneos/bin/oneos-ios-hw" "${STAGE}/bin/" >/dev/null
    fi
    if [ -f "${REPO_ROOT}/build/oneos/bin/gpu-host" ]; then
        adb push "${REPO_ROOT}/build/oneos/bin/gpu-host" "${GPU_DIR}/bin/gpu-host" >/dev/null
        adb shell "chmod +x ${GPU_DIR}/bin/gpu-host"
    fi
    adb push "${REPO_ROOT}/build/android/ikernel" "${IDROID_DIR}/ikernel" >/dev/null
    if [ -f "${REPO_ROOT}/build/turnip-android/libvulkan_freedreno.so" ]; then
        adb push "${REPO_ROOT}/build/turnip-android/libvulkan_freedreno.so" "${GPU_DIR}/turnip/libvulkan_freedreno.so" >/dev/null
    elif [ -f "${REPO_ROOT}/build/turnip-android/bld/src/freedreno/vulkan/libvulkan_freedreno.so" ]; then
        adb push "${REPO_ROOT}/build/turnip-android/bld/src/freedreno/vulkan/libvulkan_freedreno.so" "${GPU_DIR}/turnip/libvulkan_freedreno.so" >/dev/null
    fi
    adb shell "chmod +x ${STAGE}/bin/oneos-turnip-exec ${STAGE}/bin/oneos-ios-drm ${STAGE}/bin/oneos-ios-audio ${STAGE}/bin/oneos-ios-hw ${IDROID_DIR}/ikernel 2>/dev/null || chmod +x ${STAGE}/bin/oneos-turnip-exec ${STAGE}/bin/oneos-ios-drm ${IDROID_DIR}/ikernel"
    adb shell "chcon u:object_r:same_process_hal_file:s0 ${GPU_DIR}/turnip/libvulkan_freedreno.so 2>/dev/null || true"
fi

echo "==> Switching S25 display to DarwinKMS (mode=${MODE}, ${RES}@${HZ}Hz, Turnip KGSL; hold Vol+ + Vol- 1.5s to return to One UI, even if USB is unplugged)..."
# Stage the on-device supervisor so it runs detached (setsid, HUP-immune):
# unplugging USB never strands the phone in a black screen, and Vol+ + Vol- always restores One UI.
adb shell "mkdir -p ${STAGE} && cat > ${STAGE}/supervisor.sh" <<EOF
#!/system/bin/sh
set -e
trap '' HUP
SWITCH_MODE="${MODE}"
KEEP_RUNNING="${KEEP_RUNNING}"
STAGE="${STAGE}"
IDROID_DIR="${IDROID_DIR}"
GPU_DIR="${GPU_DIR}"
FROZEN_PIDS=""
WIFI_HOLD_PIDS=""
STOPPED_ZYGOTE=0
RESTORED=0
OLD_CPU_LIMIT=""
OLD_GPU_PWR=""
OLD_BL=""
DRM_EXTRA_ARGS=""
WLAN_IP=""
WLAN_GW=""
THERMAL_PID=""
ZYGOTE_GUARD_PID=""
CFL="/sys/devices/system/cpu/cpufreq_limit/cpufreq_max_limit"
KGSL_PWR="/sys/class/kgsl/kgsl-3d0/thermal_pwrlevel"
BL_PATH="/sys/class/backlight/panel0-backlight/brightness"

echo \$\$ > "\${STAGE}/supervisor.pid"

# Snapshot original SSRM limits & panel backlight while One UI is active
[ -r "\${CFL}" ] && OLD_CPU_LIMIT="\$(cat "\${CFL}" 2>/dev/null || true)"
[ -r "\${KGSL_PWR}" ] && OLD_GPU_PWR="\$(cat "\${KGSL_PWR}" 2>/dev/null || true)"
[ -r "\${BL_PATH}" ] && OLD_BL="\$(cat "\${BL_PATH}" 2>/dev/null || true)"

COMPOSER_SVC=""
for c in vendor.qti.hardware.display.composer vendor.qti.hardware.display.composer-service vendor.composer-hal-3-0 vendor.hwcomposer-3-0 vendor.hwcomposer-2-4; do
    [ -n "\$(getprop init.svc.\$c)" ] && { COMPOSER_SVC="\$c"; break; }
done
[ -n "\${COMPOSER_SVC}" ] || COMPOSER_SVC="\$(getprop | sed -n 's/^\[init\.svc\.\([^]]*\)\]: \[running\]\$/\1/p' | grep -m1 -E 'hwcomposer|display\.composer|graphics\.composer' || true)"

kill_idroid() {
    # End guests first, then SIGTERM gpu-host so v0.4's rvg_quiesce_for_exit flushes
    # the shader pipeline cache (.cache/reims-vgpu-rt/g3) cleanly before fallback SIGKILL.
    ps -A -o PID,ARGS | awk '/ikernel --root/ && !/awk/ {print \$1}' | xargs -r kill -9 2>/dev/null || true
    for _bin in oneos-ios-drm oneos-ios-audio oneos-ios-hw display-relay; do
        kill -9 \$(pidof "\$_bin" 2>/dev/null || true) 2>/dev/null || true
    done
    _gpids="\$(pidof gpu-host 2>/dev/null || true)"
    if [ -n "\$_gpids" ]; then
        kill -TERM \$_gpids 2>/dev/null || true
        _w=0
        while [ "\$_w" -lt 25 ] && pidof gpu-host >/dev/null 2>&1; do
            sleep 0.1; _w=\$((_w + 1))
        done
    fi
    for _pass in 1 2; do
        for _bin in oneos-ios-drm oneos-ios-audio oneos-ios-hw gpu-host display-relay; do
            kill -9 \$(pidof "\$_bin" 2>/dev/null || true) 2>/dev/null || true
        done
        ps -A -o PID,ARGS | awk '/ikernel --root/ && !/awk/ {print \$1}' | xargs -r kill -9 2>/dev/null || true
        sleep 0.15
    done
}

restore_oneui() {
    [ "\${RESTORED}" = "1" ] && return 0
    RESTORED=1
    echo "==> Restoring One UI (mode=\${SWITCH_MODE})..."
    [ -n "\${THERMAL_PID}" ] && kill -TERM "\${THERMAL_PID}" 2>/dev/null || true
    [ -n "\${ZYGOTE_GUARD_PID}" ] && kill -TERM "\${ZYGOTE_GUARD_PID}" 2>/dev/null || true
    sleep 0.1
    [ -n "\${ZYGOTE_GUARD_PID}" ] && kill -9 "\${ZYGOTE_GUARD_PID}" 2>/dev/null || true
    [ -n "\${THERMAL_PID}" ] && kill -9 "\${THERMAL_PID}" 2>/dev/null || true
    if [ "\${KEEP_RUNNING}" != "1" ]; then
        kill_idroid
    fi
    # Restore Samsung LTPO VRR/LFD back to dynamic normal behavior
    if [ -w /sys/class/lcd/panel/vrr_lfd ]; then
        echo "client=disp scope=normal fix=0" > /sys/class/lcd/panel/vrr_lfd 2>/dev/null || true
    fi
    # Restore original panel backlight level
    [ -n "\${OLD_BL}" ] && [ -w "\${BL_PATH}" ] && echo "\${OLD_BL}" > "\${BL_PATH}" 2>/dev/null || true
    # Restore original SSRM CPU/GPU limits (falling back to unlocked -1/0 if unset)
    [ -w "\${CFL}" ] && echo "\${OLD_CPU_LIMIT:--1}" > "\${CFL}" 2>/dev/null || true
    [ -w "\${KGSL_PWR}" ] && echo "\${OLD_GPU_PWR:-0}" > "\${KGSL_PWR}" 2>/dev/null || true
    for p in /sys/devices/system/cpu/cpufreq/policy*; do
        cat "\$p/cpuinfo_max_freq" > "\$p/scaling_max_freq" 2>/dev/null || true
    done
    [ -n "\${COMPOSER_SVC}" ] && setprop ctl.start "\${COMPOSER_SVC}" 2>/dev/null || true
    sleep 0.3
    setprop ctl.start surfaceflinger 2>/dev/null || true
    if [ -n "\${WIFI_HOLD_PIDS}" ]; then
        kill -CONT \${WIFI_HOLD_PIDS} 2>/dev/null || true
    fi
    if [ "\${STOPPED_ZYGOTE}" = "1" ]; then
        sleep 0.3
        setprop ctl.start zygote 2>/dev/null || true
        [ -n "\$(getprop init.svc.zygote_secondary)" ] && setprop ctl.start zygote_secondary 2>/dev/null || true
    fi
    if [ -n "\${FROZEN_PIDS}" ]; then
        kill -CONT \${FROZEN_PIDS} 2>/dev/null || true
    fi
    rm -f "\${STAGE}/supervisor.pid"
    echo "==> Returned to One UI cleanly."
}
trap restore_oneui EXIT INT TERM

# If --push updated binaries on disk, restart any running iDroid processes so stale
# (deleted) executables are never left running.
if [ "${PUSH}" = "1" ]; then
    kill_idroid
    sleep 0.3
fi

# Start gpu-host (isolated Turnip KGSL mount namespace) + ikernel if not already running
if ! pgrep -x gpu-host >/dev/null 2>&1; then
    kill_idroid
    sleep 0.5
    cd "\${GPU_DIR}"
    rm -f host.log
    # Direct abstract UNIX SEQPACKET connection (@idroid-display): no display-relay hop,
    # no run-as, and zero dependency on an installed Android APK.
    (ONEOS_LINEAR_DISPLAY=1 HOME="\${GPU_DIR}" TMPDIR="\${GPU_DIR}/tmp" LD_LIBRARY_PATH="\${GPU_DIR}/lib" \
        setsid "\${STAGE}/bin/oneos-turnip-exec" "\${GPU_DIR}/turnip/libvulkan_freedreno.so" \
        ./bin/gpu-host -v --display @idroid-display --mode "${RES}" @idroid-gpu \
        > host.log 2>&1 < /dev/null & echo \$! > host.pid)
    i=0
    until grep -q "listening on" host.log 2>/dev/null || [ \$i -ge 100 ]; do
        sleep 0.1; i=\$((i + 1))
    done
    grep -q "listening on" host.log || { echo "ERROR: gpu-host failed to start:"; tail -n 20 host.log; exit 1; }
fi

# Start Layer-2 host hardware daemon (@darwinkms-hw: backlight, battery, EV_FF vibrator)
# BEFORE ikernel so IOKit discovers all host hardware cleanly on boot.
if [ -x "\${STAGE}/bin/oneos-ios-hw" ] && ! pgrep -x oneos-ios-hw >/dev/null 2>&1; then
    rm -f "\${STAGE}/hw.log"
    (setsid "\${STAGE}/bin/oneos-ios-hw" > "\${STAGE}/hw.log" 2>&1 < /dev/null &)
    i=0
    until grep -q "Listening on @darwinkms-hw" "\${STAGE}/hw.log" 2>/dev/null || [ \$i -ge 20 ]; do
        sleep 0.1; i=\$((i + 1))
    done
fi

if ! pgrep -x ikernel >/dev/null 2>&1; then
    # Sync iOS timezone to Android's active timezone (matching v0.4 GuestFiles.timeZone).
    _tz="\$(getprop persist.sys.timezone 2>/dev/null || true)"
    if [ -n "\$_tz" ] && [ -f "\${IDROID_DIR}/root/usr/share/zoneinfo.default/\$_tz" ]; then
        mkdir -p "\${IDROID_DIR}/root/private/var/db/timezone" 2>/dev/null || true
        ln -snf "/var/db/timezone/zoneinfo/\$_tz" "\${IDROID_DIR}/root/private/var/db/timezone/localtime" 2>/dev/null || true
    fi
    cd "\${IDROID_DIR}"
    rm -f boot.log
    (setsid ./ikernel --root root --gpu @idroid-gpu --gpu-not cameracaptured \
        --panel "${RES}" \
        --guest-env CA_DISABLE_PRECOMPILED_PIPELINES=1 \
        --guest-env CA_DISABLE_COMPRESSED_CG_IMAGES=1 \
        --guest-env CA_DISABLE_COMPUTE_BLUR=1 \
        --guest-env CA_DISABLE_BACKDROP_COMPUTE=1 \
        --refresh "${HZ}" --log frames /sbin/launchd > boot.log 2>&1 < /dev/null &)
fi

# Start native Qualcomm PAL speaker audio bridge (works in --mode full without system_server)
if [ -x "\${STAGE}/bin/oneos-ios-audio" ] && [ -r /vendor/lib64/libpalclient.so ] && ! pgrep -x oneos-ios-audio >/dev/null 2>&1; then
    rm -f "\${STAGE}/audio.log"
    (LD_LIBRARY_PATH="/system/lib64:/vendor/lib64" \
        setsid "\${STAGE}/bin/oneos-ios-audio" --port 27043 > "\${STAGE}/audio.log" 2>&1 < /dev/null &)
fi

if [ "\${SWITCH_MODE}" = "freeze" ]; then
    am kill-all 2>/dev/null || true
    FROZEN_PIDS="\$(ps -A -o PID,USER,NAME | awk '
        NR==1 { next }
        \$3 ~ /(ikernel|gpu-host|display-relay|oneos-ios-drm|oneos-ios-audio|oneos-ios-hw|adbd|audioserver|mediaserver|mediacodec|surfaceflinger|system_server|com\.android\.systemui)/ { next }
        \$2 ~ /^u0_a[0-9]+$/ || \$3 == "com.sec.android.app.launcher" { printf "%s ", \$1 }
    ')"
    [ -n "\${FROZEN_PIDS}" ] && kill -STOP \${FROZEN_PIDS} 2>/dev/null || true
elif [ "\${SWITCH_MODE}" = "full" ]; then
    echo "==> [full] True OneOS takeover: stopping One UI zygote (0% Android UI, native C /dev/watchdog feeder, Rescue Party untouched)..."
    DRM_EXTRA_ARGS="--watchdog"
    # Snapshot active Wi-Fi IP/gateway and stage iOS resolv.conf before stopping zygote.
    WLAN_IP="\$(ip -4 -o addr show dev wlan0 2>/dev/null | awk '{print \$4; exit}' || true)"
    WLAN_GW="\$(ip route show table wlan0 2>/dev/null | awk '/^default via/{print \$3; exit}' || true)"
    mkdir -p "\${IDROID_DIR}/root/private/var/run" "\${IDROID_DIR}/root/private/etc" 2>/dev/null || true
    chmod 755 "\${IDROID_DIR}/root/private/var/run" 2>/dev/null || true
    {
        [ -n "\${WLAN_GW}" ] && echo "nameserver \${WLAN_GW}"
        echo "nameserver 1.1.1.1"
        echo "nameserver 8.8.8.8"
    } > "\${IDROID_DIR}/root/private/var/run/resolv.conf"
    cp "\${IDROID_DIR}/root/private/var/run/resolv.conf" "\${IDROID_DIR}/root/private/etc/resolv.conf" 2>/dev/null || true
    chmod 644 "\${IDROID_DIR}/root/private/var/run/resolv.conf" "\${IDROID_DIR}/root/private/etc/resolv.conf" 2>/dev/null || true
    # Pause Wi-Fi control daemons across zygote stop so Binder teardown does not drop the
    # active kernel wlan0 802.11 association. Always resumed cleanly in restore_oneui.
    WIFI_HOLD_PIDS="\$(for _w in android.hardware.wifi-service vendor.samsung.hardware.wifi-service wificond wpa_supplicant; do pidof "\$_w" 2>/dev/null || true; done | tr '\n' ' ')"
    [ -n "\${WIFI_HOLD_PIDS}" ] && kill -STOP \${WIFI_HOLD_PIDS} 2>/dev/null || true
    setprop ctl.stop bootchecker 2>/dev/null || true
    setprop ctl.stop zygote 2>/dev/null || true
    [ -n "\$(getprop init.svc.zygote_secondary)" ] && setprop ctl.stop zygote_secondary 2>/dev/null || true
    STOPPED_ZYGOTE=1
    sleep 0.5
    kill -9 \$(pidof system_server 2>/dev/null || true) 2>/dev/null || true
    kill -9 \$(pidof zygote64 2>/dev/null || true) 2>/dev/null || true
    # Ensure wlan0 retains its IP and default route in both table wlan0 and main.
    if [ -n "\${WLAN_IP}" ]; then
        ip link set wlan0 up 2>/dev/null || true
        ip -4 addr show dev wlan0 2>/dev/null | grep -q "\${WLAN_IP%%/*}" || ip addr add "\${WLAN_IP}" dev wlan0 2>/dev/null || true
        [ -n "\${WLAN_GW}" ] && ip route replace default via "\${WLAN_GW}" dev wlan0 table wlan0 2>/dev/null || true
        [ -n "\${WLAN_GW}" ] && ip route replace default via "\${WLAN_GW}" dev wlan0 2>/dev/null || true
    fi
    # Keep zygote stopped while DarwinKMS is active (hardware /dev/watchdog is fed
    # directly in C inside oneos-ios-drm with O_CLOEXEC, oom_score_adj=-1000, and magic-close 'V').
    (
        echo -1000 > /proc/\$\$/oom_score_adj 2>/dev/null || true
        while true; do
            [ "\$(getprop init.svc.zygote 2>/dev/null)" = "running" ] && setprop ctl.stop zygote 2>/dev/null || true
            if [ -f "\${IDROID_DIR}/root/private/etc/resolv.conf" ] && [ -d "\${IDROID_DIR}/root/private/var/run" ] && [ ! -f "\${IDROID_DIR}/root/private/var/run/resolv.conf" ]; then
                cp "\${IDROID_DIR}/root/private/etc/resolv.conf" "\${IDROID_DIR}/root/private/var/run/resolv.conf" 2>/dev/null || true
                chmod 644 "\${IDROID_DIR}/root/private/var/run/resolv.conf" 2>/dev/null || true
            fi
            sleep 2
        done
    ) >/dev/null 2>&1 &
    ZYGOTE_GUARD_PID=\$!
    # In --mode full, system_server (and Samsung SSRM) are stopped, while Linux kernel/AOP
    # hardware thermal protection (tsens, thermal-engine, BCL) stays active. Release SSRM's
    # stale screen-off clamp and run a 0.5 s stepped Snapdragon 8 Elite thermal guard using
    # Samsung's case thermistor (battery/lrp, fallback sec-ap-thermistor), battery cell temp,
    # 5-sample (2.5 s) SoC minimum smoothing (ignores brief SM8750 Oryon boot/launch spikes),
    # and a 6 s dwell timer before releasing a thermal step (inspired by akshaynexus/OneiOS & YumikoHayamato, MIT):
    #   normal  : 85% CPU clocks + GPU pwrlevel 0 (1200 MHz)
    #   step 1  : 70% CPU clocks + GPU pwrlevel 2 (soc5 >= 88 C | lrp >= 44.5 C | bat >= 45.5 C)
    #   step 2  : 55% CPU clocks + GPU pwrlevel 4 (soc5 >= 94 C | lrp >= 46.5 C | bat >= 47.0 C)
    #   release : step 2 -> 1 at <= 86/45.0/45.5 C; step 1 -> 0 at <= 80/43.0/44.0 C (after >= 6 s dwell)
    [ -w "\${CFL}" ] && echo -1 > "\${CFL}" 2>/dev/null || true
    [ -w "\${KGSL_PWR}" ] && echo 0 > "\${KGSL_PWR}" 2>/dev/null || true
    (
        echo -1000 > /proc/\$\$/oom_score_adj 2>/dev/null || true
        P0="/sys/devices/system/cpu/cpufreq/policy0"
        P6="/sys/devices/system/cpu/cpufreq/policy6"
        MAX0="\$(cat "\$P0/cpuinfo_max_freq" 2>/dev/null || echo 0)"
        MAX6="\$(cat "\$P6/cpuinfo_max_freq" 2>/dev/null || echo 0)"
        NOM0=\$((MAX0 * 85 / 100)); NOM6=\$((MAX6 * 85 / 100))
        MID0=\$((MAX0 * 70 / 100)); MID6=\$((MAX6 * 70 / 100))
        LOW0=\$((MAX0 * 55 / 100)); LOW6=\$((MAX6 * 55 / 100))
        LEVEL=-1
        DWELL=0
        SOC0=0; SOC1=0; SOC2=0; SOC3=0; SOC4=0
        while true; do
            maxt=0
            for z in /sys/class/thermal/thermal_zone*; do
                case "\$(cat "\$z/type" 2>/dev/null)" in
                    cpu-hw-trip-*) continue ;;
                    cpu-0-*|cpu-1-*|cpuss-*|gpuss-*)
                        t="\$(cat "\$z/temp" 2>/dev/null || echo 0)"
                        case "\$t" in ''|*[!0-9]*) t=0 ;; esac
                        [ "\$t" -gt "\$maxt" ] && maxt="\$t"
                        ;;
                esac
            done
            # 5-sample (2.5 s) minimum window for SoC junction temperature
            SOC0="\$SOC1"; SOC1="\$SOC2"; SOC2="\$SOC3"; SOC3="\$SOC4"; SOC4="\$maxt"
            soc_min="\$SOC0"
            [ "\$SOC1" -lt "\$soc_min" ] && soc_min="\$SOC1"
            [ "\$SOC2" -lt "\$soc_min" ] && soc_min="\$SOC2"
            [ "\$SOC3" -lt "\$soc_min" ] && soc_min="\$SOC3"
            [ "\$SOC4" -lt "\$soc_min" ] && soc_min="\$SOC4"

            batt="\$(cat /sys/class/power_supply/battery/temp 2>/dev/null || echo 0)"
            case "\$batt" in ''|*[!0-9]*) batt=0 ;; esac

            caset="\$(cat /sys/class/power_supply/battery/lrp 2>/dev/null || cat /sys/class/sec/sec-ap-thermistor/temperature 2>/dev/null || echo 0)"
            case "\$caset" in ''|*[!0-9]*) caset=0 ;; esac

            want="\$LEVEL"
            if [ "\$LEVEL" -lt 0 ]; then
                want=0
            fi
            if [ "\$soc_min" -ge 94000 ] || [ "\$caset" -ge 465 ] || [ "\$batt" -ge 470 ]; then
                want=2
            elif [ "\$LEVEL" = 2 ]; then
                if [ "\$DWELL" -ge 12 ] && [ "\$soc_min" -le 86000 ] && [ "\$caset" -le 450 ] && [ "\$batt" -le 455 ]; then
                    want=1
                fi
            elif [ "\$soc_min" -ge 88000 ] || [ "\$caset" -ge 445 ] || [ "\$batt" -ge 455 ]; then
                want=1
            elif [ "\$LEVEL" = 1 ]; then
                if [ "\$DWELL" -ge 12 ] && [ "\$soc_min" -le 80000 ] && [ "\$caset" -le 430 ] && [ "\$batt" -le 440 ]; then
                    want=0
                fi
            fi
            if [ "\$want" != "\$LEVEL" ]; then
                if [ "\$want" = 2 ]; then
                    [ "\$LOW0" -gt 0 ] && echo "\$LOW0" > "\$P0/scaling_max_freq" 2>/dev/null || true
                    [ "\$LOW6" -gt 0 ] && echo "\$LOW6" > "\$P6/scaling_max_freq" 2>/dev/null || true
                    [ -w "\${KGSL_PWR}" ] && echo 4 > "\${KGSL_PWR}" 2>/dev/null || true
                elif [ "\$want" = 1 ]; then
                    [ "\$MID0" -gt 0 ] && echo "\$MID0" > "\$P0/scaling_max_freq" 2>/dev/null || true
                    [ "\$MID6" -gt 0 ] && echo "\$MID6" > "\$P6/scaling_max_freq" 2>/dev/null || true
                    [ -w "\${KGSL_PWR}" ] && echo 2 > "\${KGSL_PWR}" 2>/dev/null || true
                else
                    [ "\$NOM0" -gt 0 ] && echo "\$NOM0" > "\$P0/scaling_max_freq" 2>/dev/null || true
                    [ "\$NOM6" -gt 0 ] && echo "\$NOM6" > "\$P6/scaling_max_freq" 2>/dev/null || true
                    [ -w "\${KGSL_PWR}" ] && echo 0 > "\${KGSL_PWR}" 2>/dev/null || true
                fi
                LEVEL="\$want"
                DWELL=0
            else
                DWELL=\$((DWELL + 1))
            fi
            sleep 0.5
        done
    ) >/dev/null 2>&1 &
    THERMAL_PID=\$!
fi

echo "==> Pausing SurfaceFlinger + \${COMPOSER_SVC:-none} for direct DRM/KMS..."
setprop ctl.stop bootchecker 2>/dev/null || true
setprop ctl.stop surfaceflinger
n=0
while [ "\$n" -lt 25 ] && pidof surfaceflinger >/dev/null 2>&1; do
    kill -9 \$(pidof surfaceflinger 2>/dev/null || true) 2>/dev/null || true
    n=\$((n + 1)); sleep 0.1
done
if [ -n "\${COMPOSER_SVC}" ]; then
    setprop ctl.stop "\${COMPOSER_SVC}"
    n=0
    while [ "\$n" -lt 30 ] && [ "\$(getprop init.svc.\${COMPOSER_SVC})" != "stopped" ]; do
        n=\$((n + 1)); sleep 0.1
    done
fi

[ -w /sys/class/sec/tsp/enabled ] && echo 2,1 > /sys/class/sec/tsp/enabled 2>/dev/null || true

# Unlock Samsung LTPO VRR/LFD before DRM modeset: clear any stale vid max=30 cap from
# One UI and pin LFD to high refresh (fix=1) so the panel scans out at full 120 Hz.
if [ -w /sys/class/lcd/panel/vrr_lfd ]; then
    echo "client=vid scope=normal max=0" > /sys/class/lcd/panel/vrr_lfd 2>/dev/null || true
    echo "client=disp scope=normal fix=1" > /sys/class/lcd/panel/vrr_lfd 2>/dev/null || true
fi

"\${STAGE}/bin/oneos-ios-drm" --drm /dev/dri/card0 --port 27042 \${DRM_EXTRA_ARGS} || true
EOF

# Launch the detached on-device supervisor and tail its log on the host.
# Ctrl+C on the host signals oneos-ios-drm to exit cleanly; unplugging USB leaves
# the detached supervisor running on the phone so Vol+ + Vol- always restores One UI.
on_host_int() {
    echo ""
    echo "==> Requesting clean One UI restore on device..."
    adb shell "su -c 'kill -TERM \$(pidof oneos-ios-drm 2>/dev/null || true) 2>/dev/null || true'" 2>/dev/null || true
    sleep 2
    exit 0
}
trap on_host_int INT TERM

adb shell "chmod +x ${STAGE}/supervisor.sh && su -c '
    rm -f ${STAGE}/switch.log ${STAGE}/supervisor.pid
    setsid ${STAGE}/supervisor.sh > ${STAGE}/switch.log 2>&1 < /dev/null &
    i=0
    while [ ! -f ${STAGE}/switch.log ] && [ \$i -lt 50 ]; do sleep 0.1; i=\$((i+1)); done
    tail -n +1 -f ${STAGE}/switch.log &
    TPID=\$!
    sleep 1
    while [ -f ${STAGE}/supervisor.pid ] && kill -0 \$(cat ${STAGE}/supervisor.pid 2>/dev/null || echo 0) 2>/dev/null; do
        sleep 0.5
    done
    sleep 0.3
    kill \$TPID 2>/dev/null || true
'" || true
