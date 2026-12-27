#!/bin/sh
# Stage 1 receive timing test. Needs the daemon streaming (play something, or just leave the Mbox 3 Pro selected).
# Run from the unzipped folder:  sudo sh rx-test.sh [seconds, default 60] [latency in bus cycles, default 4]
#                                 [bit rate Mbit/s, default 100] [return latency in bus cycles, default 64]
# Installs this folder's Mbox3FW.kext (replacing the stage 0 one), loads it, listens next to the daemon, prints the
# kernel's statistics every 10 s, then stops listening and unloads the kext.
set -u
ID=com.mbox3pro.driver.Mbox3FW
DST=/Library/Extensions/Mbox3FW.kext
SECS=${1:-60}
LAT=${2:-4}
BR=${3:-100}
RET=${4:-64}
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
here=$(cd "$(dirname "$0")" && pwd)
echo "macOS $(sw_vers -productVersion); kext $(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$here/Mbox3FW.kext/Contents/Info.plist")"
chan=$(grep -a "device TX stream on iso channel" /var/log/mbox3d.log | tail -n 1 | sed 's/.*iso channel \([0-9]*\).*/\1/')
[ -n "$chan" ] || { echo "no 'device TX stream on iso channel' line in /var/log/mbox3d.log: is the daemon streaming?"; exit 1; }
echo "device -> host stream on iso channel $chan (from the daemon log)"
kmutil unload -b "$ID" >/dev/null 2>&1
if ! cmp -s "$here/Mbox3FW.kext/Contents/MacOS/Mbox3FW" "$DST/Contents/MacOS/Mbox3FW" 2>/dev/null; then
  rm -rf "$DST"; ditto "$here/Mbox3FW.kext" "$DST"     # only when it is a different build (a new build needs approval + restart)
fi
xattr -dr com.apple.quarantine "$DST" 2>/dev/null
chown -R root:wheel "$DST"; chmod -R go-w "$DST"
echo "--- kmutil load"
if ! kmutil load -p "$DST"; then
  echo "Not loaded. If it says 'not approved', allow it in System Settings > Privacy & Security, restart, and run this again."
  exit 1
fi
kmutil showloaded 2>/dev/null | grep -i mbox3
sysctl -w debug.mbox3fw.latency="$LAT" >/dev/null
sysctl -w debug.mbox3fw.bitrate="$BR" >/dev/null
sysctl -w debug.mbox3fw.return_cycles="$RET" >/dev/null
if ! sysctl -w debug.mbox3fw.listen="$chan" >/dev/null; then
  echo "listen failed:"; log show --last 1m --predicate 'eventMessage CONTAINS "Mbox3FW"' --style compact 2>/dev/null | tail -5
  kmutil unload -b "$ID"; exit 1
fi
t=0
while [ "$t" -lt "$SECS" ]; do
  sleep 10; t=$((t + 10))
  echo "--- after $t s"; sysctl -n debug.mbox3fw.report
done
sysctl -w debug.mbox3fw.listen=-1 >/dev/null
kmutil unload -b "$ID" && echo "unloaded"
echo "--- daemon (for comparison)"
date; grep -a "rates over" /var/log/mbox3d.log | tail -n 2
echo "--- kernel log"
log show --last "$((SECS + 60))s" --predicate 'eventMessage CONTAINS "Mbox3FW"' --style compact 2>/dev/null | grep -v kernelmanagerd | tail -5
