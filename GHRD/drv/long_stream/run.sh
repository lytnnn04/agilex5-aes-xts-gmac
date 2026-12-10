#!/bin/sh
set -eu
cd "$(dirname "$0")"
exe="$PWD/stream-arm64"
set -- /sys/module/*/parameters/profile_stats
[ "$#" = 1 ] && [ -r "$1" ] || { echo 'Missing FPGA profile_stats'; exit 1; }
stats=$1
enable=${stats%/*}/profile_enable
old=$(cat "$enable")
# AF_ALG charges scatterlist bookkeeping to this socket-memory limit.
limit=/proc/sys/net/core/optmem_max
old_limit=$(cat "$limit")
changed=0
restore() {
    echo "$old" > "$enable"
    if [ "$changed" = 1 ]; then echo "$old_limit" > "$limit"; fi
}
trap restore EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
if [ "$old_limit" -lt 262144 ]; then
    changed=1
    echo 262144 > "$limit"
fi
echo 1 > "$enable"
out=$(mktemp -d /tmp/xts-long-result.XXXXXX)
cd "$out"
echo "Results: $out"
"$exe" "$stats"
awk '
function reject(s) { print "INVALID: " s; exit 1 }
FNR == 1 { file++ }
/^generation=/ {
    for (i=1; i<=NF; i++) { split($i, a, "="); counter[file,a[1]]=a[2]+0 }
}
$1 == "sg_map" || $1 == "sg_unmap" || $1 == "dma_issue_to_rx" || $1 == "dma_submit" || $1 == "dma_wait" || $1 == "service_total" {
    count[file,$1]=$2; ns[file,$1]=$3
}
function delta(k) { return counter[2,k]-counter[1,k] }
function stage(k) {
    if (count[2,k]-count[1,k] != 32) reject("stage count " k)
    return ns[2,k]-ns[1,k]
}
function report(k,t) {
    if (t <= 0) reject("empty timer " k)
    printf "%s  mean_us=%.3f  payload_GB/s=%.4f\n",k,t/32/1000,bytes/t
}
END {
    bytes=delta("payload_bytes")
    if (delta("generation") || delta("requests") != 32 || bytes != 32*1048576 ||
        delta("decrypts") != 32 || delta("aeads") || delta("errors"))
        reject("requests split, unrelated FPGA I/O, reset or driver errors; see snapshots")
    print "VALID: 32 decrypt requests x 1048576 bytes"
    submit=stage("dma_submit")
    wait_ns=stage("dma_wait")
    total=submit+wait_ns
    printf "mean_us per request: sg_map=%.3f dma_submit=%.3f dma_wait=%.3f sg_unmap=%.3f\n",stage("sg_map")/32000,submit/32000,wait_ns/32000,stage("sg_unmap")/32000
    report("DMA_prep_submit_to_both_complete",total)
    report("driver_service",stage("service_total"))
    if ((2 SUBSEP "dma_issue_to_rx") in count) {
        t=stage("dma_issue_to_rx")
        report("DMA_first_issue_to_RX_complete",t)
        print (bytes>t ? "ABOVE" : "AT_OR_BELOW"),"1 GB/s on the CPU-observed issue-to-RX interval"
    } else if (bytes>total) {
        print "ABOVE 1 GB/s even including descriptor prep and TX completion"
    } else {
        print "Exact issue-to-RX timing unavailable in this driver; DMA result above includes prep and TX completion"
    }
}' before.txt after.txt
