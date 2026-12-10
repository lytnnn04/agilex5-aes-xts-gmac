"""Host tests for the actual profiling helpers; not a kernel/module build.

Run with Python 3 and gcc (e.g. WSL). Kernel timing/locking/MMIO are stubbed.
"""
from pathlib import Path
import subprocess
import tempfile

source = Path(__file__).with_name("aes_drv.c").read_text(encoding="utf-8")
helpers = source.split("/* Diagnostic controls:", 1)[1]
helpers = "/* Diagnostic controls:" + helpers.split("struct aes_xts_fpga_dev {", 1)[0]
preamble = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned long long u64;
typedef unsigned int u32;
#define __iomem
#define BIT(n) (1UL << (n))
#define PAGE_SIZE 4096
#define EINVAL 22
#define REG_STATUS 0x30
#define READ_ONCE(v) (v)
#define max(a,b) ((a) > (b) ? (a) : (b))
#define scnprintf snprintf
#define DEFINE_SPINLOCK(n) int n
#define spin_lock_irqsave(l,f) do { (void)(l); (f)=0; } while(0)
#define spin_unlock_irqrestore(l,f) do { (void)(l); (void)(f); } while(0)
#define module_param(a,b,c)
#define module_param_cb(a,b,c,d)
#define MODULE_PARM_DESC(a,b)
struct kernel_param { int unused; };
struct kernel_param_ops {
 int (*get)(char *, const struct kernel_param *);
 int (*set)(const char *, const struct kernel_param *);
};
static u64 clock_ns;
static u64 ktime_get_ns(void) { return clock_ns += 100; }
static u64 div64_u64(u64 a, u64 b) { return a/b; }
static int kstrtobool(const char *v, bool *b) {
 if (!strcmp(v,"1")) { *b=true; return 0; }
 if (!strcmp(v,"0")) { *b=false; return 0; }
 return -EINVAL;
}
static unsigned mock_reads, ready_after, last_sleep;
static u32 readl(void *addr) {
 (void)addr;
 return (++mock_reads >= ready_after) ? 1 : 0;
}
#define read_poll_timeout(op,value,cond,sleep,timeout,before,...) ({ \
 int result=-110; (void)(timeout); (void)(before); last_sleep=(sleep); \
 for (int i=0;i<4;i++) { \
   (value)=op(__VA_ARGS__); \
   if (cond) { result=0; break; } \
 } (void)(cond); result; })
#define readl_poll_timeout(addr,value,cond,sleep,timeout) ({ \
 int result=-110; (void)(addr); (void)(timeout); last_sleep=(sleep); \
 for (int i=0;i<4;i++) { \
   (value)=(++mock_reads >= ready_after) ? 1 : 0; \
   if (cond) { result=0; break; } \
 } result; })
'''
tests = r'''
int main(void) {
 struct request_profile p={0};
 char output[PAGE_SIZE], csr[128]={0};
 u32 status;
 profile_enable=true;
 assert(profile_reset_set("1",NULL)==0);
 profile_enqueue(&p);
 profile_begin(&p);
 profile_mark(&p,P_LOCK);
 profile_mark(&p,P_KEY);
 profile_finish(&p,4096,0,true,true);
 assert(profile_totals.requests==1 && profile_totals.bytes==4096);
 assert(profile_totals.stage[P_QUEUE].total==100);
 assert(profile_totals.stage[P_LOCK].total==100);
 assert(profile_totals.stage[P_SERVICE].total==300);
 assert(profile_totals.stage[P_MAP].count==0);
 assert(profile_stats_get(output,NULL)>0);
 assert(strstr(output,"payload_bytes=4096"));
 assert(strstr(output,"service_total 1 300 300 300"));
 /* Reset must exclude queued/inflight requests from the previous epoch. */
 profile_enqueue(&p); profile_begin(&p);
 assert(profile_reset_set("1",NULL)==0);
 profile_finish(&p,4096,0,false,true);
 assert(profile_totals.requests==0);
 assert(profile_reset_set("bad",NULL)==-EINVAL);
 assert(profile_reset_set("0",NULL)==-EINVAL);
 /* Switches are captured at enqueue, not changed mid-request. */
 fast_status_poll=false; profile_enqueue(&p); fast_status_poll=true;
 mock_reads=0; ready_after=3;
 assert(aes_xts_fpga_poll_status(csr,1,&status,&p,true)==0);
 assert(last_sleep==1 && p.tweak_reads==3 && status==1);
 profile_begin(&p); profile_finish(&p,4096,-5,false,true);
 assert(profile_totals.errors==1 && profile_totals.tweak_first_miss==1);
 profile_enqueue(&p);
 mock_reads=0; ready_after=1;
 assert(aes_xts_fpga_poll_status(csr,1,&status,&p,false)==0);
 assert(last_sleep==0 && p.tag_reads==1);
 mock_reads=0; ready_after=99;
 assert(aes_xts_fpga_poll_status(csr,1,&status,&p,true)==-110);
 assert(status==0);
 /* Disabled profiling collects nothing but preserves selected poll mode. */
 profile_enable=false; profile_enqueue(&p);
 u64 before=clock_ns, count=profile_totals.requests;
 profile_begin(&p); profile_mark(&p,P_KEY);
 profile_finish(&p,4096,0,false,false);
 assert(clock_ns==before && profile_totals.requests==count);
 mock_reads=0; ready_after=1;
 assert(aes_xts_fpga_poll_status(csr,1,&status,&p,false)==0);
 assert(last_sleep==0);
 puts("PASS: timing, stage counts, snapshots, reset epochs, poll modes, errors, disabled profiling");
 return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="xts-profile-test-") as directory:
    root = Path(directory)
    (root / "test.c").write_text(preamble + helpers + tests)
    subprocess.run([
        "gcc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter", "-Wno-unused-const-variable",
        str(root / "test.c"), "-o", str(root / "test"),
    ], check=True)
    subprocess.run([str(root / "test")], check=True)
