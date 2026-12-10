#!/bin/sh
# Read-only benchmark of an EXISTING encrypted test file. Run as root.
set -eu
# Standalone original run, using the workload from debug_read_ab.sh.
if [ "$#" -gt 2 ]; then
    echo "Usage: sh $0 [/existing/test.dat [profile: 0|1]]" >&2
    exit 2
fi
fast=0
input=${1:-/mnt/secure_vdisk/test.dat}
profile=${2:-1}
case "$profile" in 0|1) ;; *) exit 2;; esac
[ "$(id -u)" = 0 ] || { echo "Run as root" >&2; exit 1; }
[ -f "$input" ] || { echo "Existing test file required" >&2; exit 1; }
bytes=$(wc -c < "$input")
[ "$bytes" -ge 125829120 ] || {
    echo "Test file must already contain at least 120 MiB" >&2; exit 1;
}
command -v fio >/dev/null
set -- /sys/module/*/parameters/profile_stats
[ "$#" = 1 ] && [ -r "$1" ] || {
    echo "Expected one loaded AES driver exposing profile_stats" >&2; exit 1;
}
params=${1%/profile_stats}
old_profile=$(cat "$params/profile_enable")
old_fast=$(cat "$params/fast_status_poll")
restore() {
    printf '%s\n' "$old_profile" > "$params/profile_enable"
    printf '%s\n' "$old_fast" > "$params/fast_status_poll"
}
trap restore EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
out=$(mktemp -d /tmp/xts-profile.XXXXXX)
echo "Results: $out"
printf 'params=%s\nfast_status_poll=%s\nprofile_enable=%s\ninput=%s\n' \
    "$params" "$fast" "$profile" "$input" > "$out/config.txt"
uname -a >> "$out/config.txt"
echo 0 > "$params/profile_enable"
echo "$fast" > "$params/fast_status_poll"
# Warm up separately, so its requests are excluded from the profile.
fio --name=warmup --filename="$input" --allow_file_create=0 --readonly \
    --ioengine=libaio --direct=1 --rw=read --bs=128k --iodepth=16 \
    --size=120M --time_based=1 --runtime=5 --group_reporting \
    --output-format=json --output="$out/warmup.json"
echo 1 > "$params/profile_reset"
echo "$profile" > "$params/profile_enable"
fio --name=fpga_read --filename="$input" --allow_file_create=0 --readonly \
    --ioengine=libaio --direct=1 --rw=read --bs=128k --iodepth=16 \
    --size=120M --time_based=1 --runtime=30 --group_reporting \
    --output-format=json --output="$out/fio.json"
echo 0 > "$params/profile_enable"
cat "$params/profile_stats" > "$out/profile.txt"
cat "$out/profile.txt"
echo "Saved fio.json, profile.txt and config.txt in $out"
