# Debug throughput AES-XTS/GMAC

## Board results - 2026-11-11

The first profiled read comparison on the kit used the 30-second fio workload below.
The original run saved its output in `/tmp/xts-original.wmwr6H`, the fast run in
`/tmp/xts-fast.vR8AjQ`. The table combines fio JSON results and driver counters.

| Metric | Original | Fast |
|---|---:|---:|
| fio mean read bandwidth (bytes/s) | 115260042 | 115111041 |
| fio read IOPS (128 KiB) | 879.364339 | 878.227553 |
| fio runtime (ms) | 30016 | 30015 |
| Successful AEAD decrypt requests | 844640 | 843520 |
| Payload bytes | 3459645440 | 3455057920 |
| Payload bytes per request | 4096 | 4096 |
| Tweak / tag first-read misses | 0 / 0 | 0 / 0 |
| Fast-poll requests | 0 | 843520 |
| Mean service time (µs) | 32.132 | 32.169 |
| Mean DMA submit / wait (µs) | 5.868 / 12.187 | 5.867 / 12.229 |
| Mean SG map / unmap (µs) | 2.123 / 0.980 | 2.110 / 0.981 |

Both fio jobs and the driver reported zero errors. In each run the fio byte
total exactly matched the profiled payload. Fast polling differed by -0.13%
in this single comparison. Every tweak/tag poll completed on its
first read. Under the original mode the four DMA-related stages took 21.158 µs
out of 32.132 µs per request. DMA wait includes work done by the mSGDMA driver
while checking completion. The next measurement is the same read workload with
profiling disabled and original polling. Further DMA profiling can distinguish
descriptor submission from CPU-observed RX/TX completion.

`aes_drv.c` now exposes runtime module parameters. Rebuild with the board's
kernel source/config using the existing driver build procedure, then load the
new module. Stop I/O and close users of the old driver before replacing it;
do not unload a driver serving an active encrypted mapping. No RTL change is
needed. `aes_drv.c.pre-profile.bak` is the original source backup.

The module filename determines `/sys/module/<module>/parameters`; it is not
necessarily the platform driver name `aes_xts_fpga`.

| Parameter | Default | Purpose |
|---|---|---|
| `profile_enable` | 0 | Collect timings for newly enqueued requests |
| `fast_status_poll` | 0 | 0: existing sleep-capable polling; 1: tight polling for tweak/tag only |
| `profile_stats` | read-only | Counts and stage timings in nanoseconds |
| `profile_reset` | write-only | Write 1 to reset counters |

Both polling modes retain the existing 1000 us timeout. Tight polling can
occupy a CPU for the timeout duration on a malfunctioning device. Poll mode
and profiling enable are captured per request at enqueue. Change modes
between idle benchmark runs. Reset uses a generation counter: previously
queued requests cannot pollute the new counters. Stats are a locked snapshot.

## Run A/B on the HPS

Use a known-good, existing encrypted `test.dat` of at least 120 MiB.
If an earlier tamper test corrupted this volume, restore a known-good test
volume first. Do not run the format/tamper/cleanup commands in `content.txt`
as part of a performance comparison.

Run as root, with other I/O to this accelerator stopped:

```sh
sh debug_read_ab.sh original /mnt/secure_vdisk/test.dat 1
sh debug_read_ab.sh fast     /mnt/secure_vdisk/test.dat 1
```

Alternate A/B three times. Each invocation creates a unique `/tmp/xts-profile.*`
directory with `fio.json`, `profile.txt`, `config.txt` and a warmup result.
The helper only reads the existing file, refuses creation, restores both
module switches on exit, warms up for 5 seconds and measures for 30 seconds.
Ensure enough free space in `/tmp` for the small result files.

Repeat with the last argument `0` to measure throughput with profiling off.
Keep bitstream, CPU settings, sector size, workload and DMA driver identical.
If available, record CPU use separately with `mpstat -P ALL 1 40`.

## Read the results

Each row is `stage count total_ns avg_ns max_ns`; divide ns by 1000 for us.
`payload_bytes` counts attempted payload, including failed requests. Only
compare performance runs with zero driver and fio errors. Counters include
all profiled requests, not exclusively the fio file. `decrypts`, `aeads` and
`fast_poll_requests` help detect a mixed run. A normal 4 KiB-sector run should
have `payload_bytes / requests` close to 4096.

| Stage | Scope |
|---|---|
| queue | Enqueue to worker entry; overlaps other requests' execution |
| lock | Worker entry through acquisition of the hardware mutex |
| key | Mode/key readiness and cached-key checks |
| aad_copy | AEAD metadata copy/validation before IV setup |
| iv_setup | Direction/LBA writes and tweak readiness polling |
| auth_setup | AAD CSR writes, GHASH reset, expected tag on decrypt |
| sg_map | SG cloning, mapping, validation, initial DMA log if applicable |
| dma_submit | DMA prep, submit, issue for RX and TX |
| dma_wait | CPU-observed DMA completion, including poll/bookkeeping overhead |
| sg_unmap | DMA unmap and dynamic SG cleanup |
| finalize | Finalize command, tag polling and tag MMIO reads |
| tail | Successful-request work after finalize |
| service_total | Worker entry through unlock; excludes queue, stats aggregation and crypto completion callback |

Stage counts can differ on failures; failed partial stages may only appear in
`service_total`. Do not sum `queue` into serial service time, or add
`service_total` to its own constituent stages. Queue latency is not throughput.
`service_total` also includes small timing-call/cleanup overhead outside the
named stages. Instrumentation increases request-context size and adds timing
calls and one aggregation lock, so use profiling-off runs for final bandwidth.

`tweak_first_miss` and `tag_first_miss` count requests with more than one poll
read. They indicate the first read was not ready; they are not context-switch
counts. Read counters include timeout rechecks. No extra MMIO read is added.

If `iv_setup`/`finalize` shrink with fast polling and fio improves, sleep-capable
polling is a contributor. If map/submit dominates, inspect software/DMA setup.
If DMA wait dominates, inspect DDR and streaming backpressure. If service is
short but fio remains slow, measure gaps and the rest of the block stack.

The patch deliberately does not change DMA completion/error recovery or
batching. It does not establish hardware throughput or fix those separate
issues. The original driver's `xts(aes)` path still computes/finalizes a tag;
it is not a pure-AES baseline.

## Long transfers on the same bitstream

Board run `/tmp/xts-long-result.HNSQRZ` passed the reference checks and all
32 full-buffer comparisons. The interval contained 32 successful 1 MiB
skcipher decrypt requests, zero AEAD requests, and zero errors. Differences
of the two snapshots' total_ns columns, divided by 32, give these means:

| Stage | µs / 1 MiB request |
|---|---:|
| SG map and validation | 598.000 |
| DMA prepare, submit and issue, RX and TX | 1169.074 |
| DMA wait after both issue calls | 153.177 |
| SG unmap and cleanup | 207.254 |
| Driver service total | 2136.407 |

DMA submit plus wait delivered 0.7930 decimal GB/s; driver service delivered
0.4908 GB/s. DMA can already be transferring during the issue calls, so the
wait stage alone cannot give the accelerator throughput. There was no
issue-to-RX timer in the loaded module. The next targeted comparison is a
single contiguous mapped segment per channel versus the existing scatterlists,
with the same payload and verification. Record actual post-map TX/RX segment
and hardware descriptor counts before attributing the submit cost to fragmentation.

Leave the board at an idle root prompt and release its serial port. On the
Windows host run `python drv/long_stream/run_on_kit.py COM26` from GHRD
(requires pyserial). The loader verifies both uploaded files with SHA-256.
The target needs AF_ALG skcipher support, BusyBox shell tools, and the
profile-enabled FPGA driver. Stop competing FPGA I/O during this test.
The script temporarily enables profiling and raises the socket option memory
limit if needed, restoring both on exit.

The static AArch64 program binds explicitly to `xts-aes-fpga`, encrypts a
1 MiB test pattern, compares two ciphertext blocks to an independent XTS
reference, and verifies the entire decrypted buffer on every run. The driver
computes a tag on this path but the program does not validate a disk AEAD tag.
Before/after counters must show 32 decryptions of 1 MiB each without errors.
This exercises DMA via kernel scatterlists; one Crypto API request can use
multiple hardware descriptors. `driver_service` includes setup and finalize.
The original profiled driver measures descriptor preparation through completion
of both channels. If that whole interval exceeds 1 GB/s in throughput, the
shorter issue-to-RX interval exceeds the target too. A slower result on that
driver is inconclusive for the shorter interval. With the additional
`dma_issue_to_rx` counter the runner reports that interval directly; it
overlaps `dma_submit` and `dma_wait`. All rates are decimal payload GB/s.

Rebuild the static binary with an AArch64 Linux toolchain, for example
`zig cc -target aarch64-linux-musl -Os -s -static stream.c -o stream-arm64`
inside `drv/long_stream`.
