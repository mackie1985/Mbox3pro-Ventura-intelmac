#!/bin/sh
# Stage 0 load test of Mbox3FW.kext (does nothing but log). Run from the unzipped folder:
#   sudo sh load-test.sh          load it
#   sudo sh load-test.sh unload   unload it and remove it from /Library/Extensions
# The kext has no matching personalities, so it is never loaded at boot and never touches the Mbox 3 Pro.
set -u
ID=com.mbox3pro.driver.Mbox3FW
DST=/Library/Extensions/Mbox3FW.kext
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
echo "macOS $(sw_vers -productVersion), $(uname -m)"; csrutil status
if [ "${1:-}" = unload ]; then
  kmutil unload -b "$ID" 2>&1
  rm -rf "$DST"
  kmutil showloaded 2>/dev/null | grep -i mbox3 || echo "Mbox3FW is not loaded"
  echo "removed $DST (the next restart drops it from the kernel collection)"
  exit 0
fi
here=$(cd "$(dirname "$0")" && pwd)
rm -rf "$DST"; ditto "$here/Mbox3FW.kext" "$DST"
xattr -dr com.apple.quarantine "$DST" 2>/dev/null
chown -R root:wheel "$DST"; chmod -R go-w "$DST"
echo "--- kmutil load"
kmutil load -p "$DST" 2>&1
echo "--- loaded?"
kmutil showloaded 2>/dev/null | grep -i mbox3 || echo "not loaded"
echo "--- kernel log"
log show --last 2m --predicate 'eventMessage CONTAINS "Mbox3FW"' --style compact 2>/dev/null | tail -5
