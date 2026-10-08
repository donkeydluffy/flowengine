#!/usr/bin/env bash
# Pushes the smoke executables of an Android build to a running emulator/device and runs
# them, then validates and runs the example Run Plan with the flowengine CLI. Every target
# in smoke_targets.txt and the CLI must exist in the build (a default-module build).
# Usage: android_smoke.sh <build-dir>
set -euo pipefail
build_dir=$1
here=$(cd "$(dirname "$0")" && pwd)
examples="$here/../../examples/basic_graph"
remote=/data/local/tmp/flowengine
status=0
ran=0

# Targets are read up front: adb forwards stdin, so it must never share the loop's input.
targets=()
while read -r target; do
  case "$target" in ''|'#'*) continue ;; esac
  targets+=("$target")
done < "$here/smoke_targets.txt"

adb wait-for-device </dev/null
adb shell "rm -rf $remote && mkdir -p $remote" </dev/null
adb shell getprop ro.product.cpu.abi </dev/null

# Runs `$1` (a command line) in $remote. adb shell's own exit status is unreliable on old
# adb versions, so the command's exit code is echoed and checked instead.
run_remote() {
  local output code
  output=$(adb shell "cd $remote && $1; echo FE_EXIT=\$?" </dev/null)
  echo "$output"
  code=$(echo "$output" | sed -n 's/.*FE_EXIT=\([0-9]*\).*/\1/p' | tail -1)
  ran=$((ran + 1))
  if [ "$code" != "0" ]; then
    echo "FAILED: $1 (exit ${code:-unknown})"
    status=1
  fi
}

for target in "${targets[@]}" tools/cli/flowengine; do
  if [ ! -f "$build_dir/$target" ]; then
    echo "FAILED: $target is missing from $build_dir"
    status=1
    continue
  fi
  adb push "$build_dir/$target" "$remote/$(basename "$target")" </dev/null >/dev/null
done

for target in "${targets[@]}"; do
  name=$(basename "$target")
  echo "=== $name"
  run_remote "chmod 755 ./$name && ./$name"
done

for file in "$examples"/*.json; do
  adb push "$file" "$remote/" </dev/null >/dev/null
done
echo "=== flowengine"
run_remote "chmod 755 ./flowengine && ./flowengine capabilities"
run_remote "./flowengine validate basic_plan.json --profile basic_profile.json --run-config basic_run_config.json"
run_remote "./flowengine run basic_plan.json --profile basic_profile.json --run-config basic_run_config.json"

echo "ran $ran commands"
exit $status
