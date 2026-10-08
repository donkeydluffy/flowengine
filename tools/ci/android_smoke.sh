#!/usr/bin/env bash
# Pushes the smoke executables of an Android build to a running emulator/device and runs
# them, then validates and runs the example Run Plan with the flowengine CLI when the build
# has it. Usage: android_smoke.sh <build-dir>
set -euo pipefail
build_dir=$1
here=$(cd "$(dirname "$0")" && pwd)
examples="$here/../../examples/basic_graph"
remote=/data/local/tmp/flowengine
adb wait-for-device
adb shell "rm -rf $remote && mkdir -p $remote"
adb shell getprop ro.product.cpu.abi
status=0

# Runs `$1` (a command line) in $remote; adb shell's own exit status is unreliable on old adb
# versions, so the command's exit code is echoed and checked instead.
run_remote() {
  local output code
  output=$(adb shell "cd $remote && $1; echo FE_EXIT=\$?")
  echo "$output"
  code=$(echo "$output" | sed -n 's/.*FE_EXIT=\([0-9]*\).*/\1/p' | tail -1)
  if [ "$code" != "0" ]; then
    echo "FAILED: $1 (exit ${code:-unknown})"
    status=1
  fi
}

while read -r target; do
  case "$target" in ''|'#'*) continue ;; esac
  if [ ! -f "$build_dir/$target" ]; then
    echo "skipped: $target (not built)"
    continue
  fi
  name=$(basename "$target")
  adb push "$build_dir/$target" "$remote/$name" >/dev/null
  echo "=== $name"
  run_remote "chmod 755 ./$name && ./$name"
done < "$here/smoke_targets.txt"

if [ -f "$build_dir/tools/cli/flowengine" ]; then
  adb push "$build_dir/tools/cli/flowengine" "$remote/flowengine" >/dev/null
  for file in "$examples"/*.json; do
    adb push "$file" "$remote/" >/dev/null
  done
  echo "=== flowengine"
  run_remote "chmod 755 ./flowengine && ./flowengine capabilities"
  run_remote "./flowengine validate basic_plan.json --profile basic_profile.json --run-config basic_run_config.json"
  run_remote "./flowengine run basic_plan.json --profile basic_profile.json --run-config basic_run_config.json"
fi
exit $status
