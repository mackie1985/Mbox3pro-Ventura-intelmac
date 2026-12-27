#!/bin/sh
# Stage 2 test of the kernel audio engine (exp/kext). Needs the exp/kext package installed (daemon with engine mode).
# Run from the unzipped kext folder:
#   sudo sh engine-test.sh          load the kext, switch the daemon to the kernel engine, show the state
#   sudo sh engine-test.sh report   show the kext's statistics and the daemon's last lines
#   sudo sh engine-test.sh off      back to the normal (v0.4.1) path; also the first thing to do after a panic
#   sudo sh engine-test.sh tune OUT IN [OUTLAT INLAT]
#                                   set the output / input sample offsets (and the reported latencies) in frames,
#                                   then restart the daemon so the audio device is created again with them;
#                                   the values last until the kext is unloaded or the Mac restarts
# The kext is not loaded at boot: after a restart, run this again (without "off") to use the kernel engine.
set -u
ID=com.mbox3pro.driver.Mbox3FW
DST=/Library/Extensions/Mbox3FW.kext
CONF=/var/db/mbox3d.conf
LOG=/var/log/mbox3d.log
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)

report() {
  echo "--- kext"; sysctl -n debug.mbox3fw.report 2>/dev/null || echo "Mbox3FW is not loaded"
  echo "--- daemon log"; tail -n 12 "$LOG"
  echo "--- kernel log"; log show --last 5m --predicate 'eventMessage CONTAINS "Mbox3FW"' --style compact 2>/dev/null | grep -v kernelmanagerd | tail -n 12
}

case "${1:-on}" in
off)
  [ -f "$CONF" ] && sed -i '' '/^engine /d' "$CONF"
  launchctl kickstart -k system/com.mbox3pro.driver.daemon
  sleep 6
  kmutil unload -b "$ID" 2>/dev/null && echo "kext unloaded"
  echo "back to the normal path (no 'engine' line in $CONF)"; tail -n 5 "$LOG"
  exit 0 ;;
report)
  report; exit 0 ;;
tune)
  [ $# -ge 3 ] || { echo "usage: sudo sh engine-test.sh tune OUT IN [OUTLAT INLAT]   (defaults: 48 64 41 41, frames at 44.1 kHz)"; exit 1; }
  sysctl -n debug.mbox3fw.report >/dev/null 2>&1 || { echo "Mbox3FW is not loaded: run 'sudo sh engine-test.sh' first"; exit 1; }
  sysctl -w debug.mbox3fw.out_offset="$2" debug.mbox3fw.in_offset="$3" || exit 1
  if [ $# -ge 5 ]; then sysctl -w debug.mbox3fw.out_latency="$4" debug.mbox3fw.in_latency="$5" || exit 1; fi
  echo "--- restarting the daemon so the audio device is created with the new values"
  launchctl kickstart -k system/com.mbox3pro.driver.daemon
  sleep 10
  report
  echo
  echo "Pick \"Mbox 3 Pro (kernel)\" again if needed, measure, then run: sudo sh engine-test.sh report"
  exit 0 ;;
esac

echo "macOS $(sw_vers -productVersion); kext $(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$here/Mbox3FW.kext/Contents/Info.plist")"
# LC_ALL=C: with a UTF-8 locale, grep can miss text inside a binary file
LC_ALL=C grep -aq "kernel engine mode" /usr/local/libexec/mbox3d 2>/dev/null || \
  pkgutil --pkg-info com.mbox3pro.driver 2>/dev/null | grep -q 'version: .*kext' || \
  { echo "The installed daemon has no kernel engine mode: install the exp/kext package first."; exit 1; }
if ! cmp -s "$here/Mbox3FW.kext/Contents/MacOS/Mbox3FW" "$DST/Contents/MacOS/Mbox3FW" 2>/dev/null; then
  kmutil unload -b "$ID" >/dev/null 2>&1
  rm -rf "$DST"; ditto "$here/Mbox3FW.kext" "$DST"     # a new build needs approval + restart once
  xattr -dr com.apple.quarantine "$DST" 2>/dev/null
  chown -R root:wheel "$DST"; chmod -R go-w "$DST"
fi
if ! kmutil showloaded 2>/dev/null | grep -q "$ID"; then
  echo "--- kmutil load"
  if ! kmutil load -p "$DST"; then
    echo "Not loaded. If it says 'not approved', allow it in System Settings > Privacy & Security, restart, and run this again."
    exit 1
  fi
fi
kmutil showloaded 2>/dev/null | grep "$ID"
touch "$CONF"; sed -i '' '/^engine /d' "$CONF"; echo "engine 1" >> "$CONF"
echo "--- restarting the daemon in kernel engine mode"
launchctl kickstart -k system/com.mbox3pro.driver.daemon
sleep 10
report
echo
echo "Now pick \"Mbox 3 Pro (kernel)\" in Audio MIDI Setup and play something (any of 44.1, 48, 88.2 or 96 kHz)."
