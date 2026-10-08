#!/usr/bin/env bash
# Pushes the smoke executables of an Android build to a running emulator/device and runs
# them. Usage: android_smoke.sh <build-dir>
set -euo pipefail
build_dir=$1
list="$(dirname "$0")/smoke_targets.txt"
remote=/data/local/tmp/flowengine
adb wait-for-device
adb shell "rm -rf $remote && mkdir -p $remote"
adb shell getprop ro.product.cpu.abi
status=0
while read -r target; do
  case "$target" in ''|'#'*) continue ;; esac
  name=$(basename "$target")
  adb push "$build_dir/$target" "$remote/$name" >/dev/null
  echo "=== $name"
  # adb shell's own exit status is unreliable on old adb versions; echo the code instead.
  output=$(adb shell "cd $remote && chmod 755 ./$name && ./$name; echo FE_EXIT=\$?")
  echo "$output"
  code=$(echo "$output" | sed -n 's/.*FE_EXIT=\([0-9]*\).*/\1/p' | tail -1)
  if [ "$code" != "0" ]; then
    echo "FAILED: $name (exit ${code:-unknown})"
    status=1
  fi
done < "$list"
exit $status
