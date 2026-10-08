#!/usr/bin/env bash
# Boots an available iPhone simulator and runs the smoke executables of an iOS simulator
# build in it (xcrun simctl spawn), then validates and runs the example Run Plan with the
# flowengine CLI when the build has it. Usage: ios_smoke.sh <build-dir>
set -euo pipefail
build_dir=$(cd "$1" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
examples=$(cd "$here/../../examples/basic_graph" && pwd)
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

run_sim() {
  if ! xcrun simctl spawn "$udid" "$@"; then
    echo "FAILED: $*"
    status=1
  fi
}

while read -r target; do
  case "$target" in ''|'#'*) continue ;; esac
  if [ ! -f "$build_dir/$target" ]; then
    echo "skipped: $target (not built)"
    continue
  fi
  echo "=== $(basename "$target")"
  run_sim "$build_dir/$target"
done < "$here/smoke_targets.txt"

cli="$build_dir/tools/cli/flowengine"
if [ -f "$cli" ]; then
  echo "=== flowengine"
  run_sim "$cli" capabilities
  run_sim "$cli" validate "$examples/basic_plan.json" --profile "$examples/basic_profile.json" \
    --run-config "$examples/basic_run_config.json"
  run_sim "$cli" run "$examples/basic_plan.json" --profile "$examples/basic_profile.json" \
    --run-config "$examples/basic_run_config.json"
fi
xcrun simctl shutdown "$udid" || true
exit $status
