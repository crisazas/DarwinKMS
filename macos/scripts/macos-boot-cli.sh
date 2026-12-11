#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Boot macOS 27.2.1 /sbin/launchd in pruned CLI mode on the Galaxy S25 (/data/local/tmp/macos),
# run a verification probe (sw_vers, uname, live launchctl list), and cleanly tear down all
# guest processes on completion or Ctrl-C.
# Does NOT touch One UI, SurfaceFlinger, DRM, or /data/local/tmp/idroid.
set -euo pipefail

DST="/data/local/tmp/macos"
TIMEOUT="${MACOS_BOOT_TIMEOUT:-20}"
PROBE_CMD="${MACOS_PROBE_CMD:-echo \"=== MACOS 27.2.1 LAUNCHD LIVE ===\"; /usr/bin/sw_vers; /usr/bin/uname -a; /bin/launchctl list | /usr/bin/grep -v \"^-\"; echo \"=== PROBE OK ===\"}"

echo "==> Pruning LaunchDaemons (mode=cli) with verification probe..."
adb shell "${DST}/macprep prune-launchd -mode cli -probe-cmd $(printf '%q' "${PROBE_CMD}") ${DST}/root"

echo "==> Booting /sbin/launchd on S25 (${DST}, timeout=${TIMEOUT}s)..."
adb shell "
rm -rf ${DST}/scratch ${DST}/root/private/tmp/macos-probe.out ${DST}/root/private/tmp/macos-probe.err ${DST}/launchd.log
mkdir -p ${DST}/scratch
${DST}/ikernel --root ${DST}/root --scratch ${DST}/scratch --panel-port 0 --log load,missing,fault,signal,proc /sbin/launchd > ${DST}/launchd.log 2>&1 &
LPID=\$!
for i in \$(seq 1 ${TIMEOUT}); do
  sleep 1
  if grep -q 'PROBE OK' ${DST}/root/private/tmp/macos-probe.out 2>/dev/null; then
    echo \"==> Probe finished at \${i}s\"
    break
  fi
done
echo '=== PROBE OUTPUT ==='
cat ${DST}/root/private/tmp/macos-probe.out 2>/dev/null || echo '(no output)'
if [ -s ${DST}/root/private/tmp/macos-probe.err ]; then
  echo '=== PROBE STDERR ==='
  cat ${DST}/root/private/tmp/macos-probe.err
fi
kill -TERM \$LPID 2>/dev/null || true
sleep 1
for p in \$(ps -ef | grep \"ikernel --root ${DST}/root\" | grep -v grep | awk '{print \$2}'); do
  kill -9 \$p 2>/dev/null || true
done
"
