#!/usr/bin/env bash
# Boots an available iPhone simulator and runs the smoke executables of an iOS simulator
# build in it (xcrun simctl spawn), then validates and runs the example Run Plan with the
# flowengine CLI. Every target in smoke_targets.txt and the CLI must exist in the build (a
# default-module build). Usage: ios_smoke.sh <build-dir>
set -euo pipefail
build_dir=$(cd "$1" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
examples=$(cd "$here/../../examples/basic_graph" && pwd)
cli="$build_dir/tools/cli/flowengine"
status=0
ran=0

# Targets are read up front so no spawned process can consume the loop's input.
targets=()
while read -r target; do
  case "$target" in ''|'#'*) continue ;; esac
  targets+=("$target")
done < "$here/smoke_targets.txt"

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
xcrun simctl boot "$udid" </dev/null 2>/dev/null || true
xcrun simctl bootstatus "$udid" -b </dev/null

run_sim() {
  ran=$((ran + 1))
  if [ ! -f "$1" ]; then
    echo "FAILED: $1 is missing"
    status=1
  elif ! xcrun simctl spawn "$udid" "$@" </dev/null; then
    echo "FAILED: $*"
    status=1
  fi
}

for target in "${targets[@]}"; do
  echo "=== $(basename "$target")"
  run_sim "$build_dir/$target"
done

echo "=== flowengine"
run_sim "$cli" capabilities
run_sim "$cli" validate "$examples/basic_plan.json" --profile "$examples/basic_profile.json" \
  --run-config "$examples/basic_run_config.json"
run_sim "$cli" run "$examples/basic_plan.json" --profile "$examples/basic_profile.json" \
  --run-config "$examples/basic_run_config.json"

xcrun simctl shutdown "$udid" </dev/null || true
echo "ran $ran commands"
exit $status
