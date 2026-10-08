#!/usr/bin/env bash
# Boots an available iPhone simulator and runs the smoke executables of an iOS simulator
# build in it (xcrun simctl spawn). Usage: ios_smoke.sh <build-dir>
set -euo pipefail
build_dir=$(cd "$1" && pwd)
list="$(dirname "$0")/smoke_targets.txt"
udid=$(xcrun simctl list devices available -j | python3 -c '
import json, sys
devices = json.load(sys.stdin)["devices"]
for runtime in sorted(devices, reverse=True):
    if "iOS" not in runtime:
        continue
    for device in devices[runtime]:
        if device["name"].startswith("iPhone"):
            print(device["udid"])
            sys.exit(0)
sys.exit("no available iPhone simulator")
')
echo "simulator: $udid"
xcrun simctl boot "$udid" 2>/dev/null || true
xcrun simctl bootstatus "$udid" -b
status=0
while read -r target; do
  case "$target" in ''|'#'*) continue ;; esac
  echo "=== $(basename "$target")"
  if ! xcrun simctl spawn "$udid" "$build_dir/$target"; then
    echo "FAILED: $target"
    status=1
  fi
done < "$list"
xcrun simctl shutdown "$udid" || true
exit $status
