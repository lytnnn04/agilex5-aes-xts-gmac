#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/scatterlist.h>
#include <linux/mutex.h>
#include <linux/unaligned.h>
#include <linux/jiffies.h>
#include <linux/string.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/math64.h>
#include <crypto/internal/aead.h>
#include <crypto/internal/skcipher.h>
#include <crypto/engine.h>
#include <crypto/scatterwalk.h>
#include <crypto/xts.h>
#include <crypto/algapi.h>

#define DRV_NAME			"aes_xts_fpga"
#define HW_LBA_BYTE_REVERSED		1

/* ---- Register map (AES CSR) ---- */
#define REG_KEY1_0			0x00
#define REG_KEY2_0			0x10
#define REG_LBA_0			0x20
#define REG_STATUS			0x30
#define REG_DIRECTION			0x34
#define REG_TAG_0			0x38
#define REG_TAG_1			0x3c
#define REG_TAG_2			0x40
#define REG_TAG_3			0x44
#define REG_SEC_CTRL			0x48
#define REG_AAD_SECTOR_0		0x4c
#define REG_AAD_SECTOR_1		0x50

#define STATUS_KEY_LOADED		BIT(0)
#define STATUS_TWEAK_READY		BIT(1)
#define STATUS_PIPELINE_BUSY		BIT(2)
#define STATUS_BIST_DONE		BIT(3)
#define STATUS_BIST_ERROR		BIT(4)
#define STATUS_INTEGRITY_ERROR		BIT(5)
#define STATUS_KEY_WRITE_LOCKED		BIT(7)
#define STATUS_TAG_READY		BIT(8)

#define SEC_CTRL_RESET_GHASH		BIT(1)
#define SEC_CTRL_FINALIZE_GMAC		BIT(2)
#define SEC_CTRL_CLEAR_KEYS		BIT(3)
#define SEC_CTRL_DM_AEAD_MODE		BIT(4)

#define AES_XTS_FPGA_KEYSIZE		32
#define AES_XTS_FPGA_IVSIZE		16
#define AES_XTS_FPGA_BLOCK		16
#define AES_XTS_FPGA_AUTHSIZE		16
#define AES_XTS_FPGA_DM_ASSOCSIZE	24

#define FPGA_F2SDRAM_ADDR_BITS		32
#define FPGA_F2SDRAM_ADDR_MAX		DMA_BIT_MASK(FPGA_F2SDRAM_ADDR_BITS)
#define FPGA_DMA_WORD_BYTES		16
#define FPGA_DMA_TIMEOUT_MS		1000

#define AES_FPGA_PREALLOC_SG_ENTRIES	16

/*
 * Cách đo trên kit (drv/debug_read_ab.sh, chạy với profile_enable = 1):
 *   1. Script tắt thu thống kê và cho fio đọc làm nóng 5 giây.
 *   2. Script ghi 1 vào profile_reset, bật profile_enable rồi chạy fio
 *      đọc trực tiếp 30 giây (mỗi I/O 128 KiB, độ sâu hàng đợi 16).
 *   3. Script tắt thu thống kê và chép profile_stats vào profile.txt.
 *      fio.json ghi số byte/giây của ứng dụng trong toàn bộ lượt đọc.
 *
 * Driver đo từng yêu cầu Crypto API bằng đồng hồ ktime_get_ns() của Linux.
 * Trong lượt dm-crypt đã đo, 128 KiB ở fio tương ứng 32 yêu cầu 4 KiB
 * ở driver. Có thể kiểm tra cỡ yêu cầu trung bình bằng payload_bytes/requests.
 * Chế độ fast chỉ đổi cách chờ hai trạng thái tweak/tag; fio dùng cùng tải.
 * Việc đọc đồng hồ và cập nhật bộ đếm cũng tốn thời gian. Có thể chạy
 * lại với profiling tắt để đo riêng băng thông ứng dụng.
 */
/* Diagnostic controls: defaults preserve the existing polling behaviour. */
static bool profile_enable;
module_param(profile_enable, bool, 0644);
MODULE_PARM_DESC(profile_enable, "Collect per-request timing (disable for final throughput runs)");
static bool fast_status_poll;
module_param(fast_status_poll, bool, 0644);
MODULE_PARM_DESC(fast_status_poll, "Busy-poll tweak/tag only; retains 1000us timeout, may increase CPU use");

enum profile_stage {
	P_QUEUE, P_LOCK, P_KEY, P_AAD_COPY, P_IV, P_AUTH,
	P_MAP, P_SUBMIT, P_WAIT, P_UNMAP, P_FINALIZE, P_TAIL,
	P_SERVICE, P_ISSUE_RX, P_STAGES
};
static const char * const profile_names[P_STAGES] = {
	"queue", "lock", "key", "aad_copy", "iv_setup", "auth_setup",
	"sg_map", "dma_submit", "dma_wait", "sg_unmap", "finalize", "tail",
	"service_total", "dma_issue_to_rx"
};
struct request_profile {
	bool enabled, fast_poll;
	u64 generation, queued, start, last;
	u64 ns[P_STAGES];
	unsigned long seen;
	u64 tweak_reads, tag_reads;
};
struct profile_bucket { u64 count, total, max; };
struct profile_totals {
	u64 generation, requests, bytes, errors, decrypts, aeads, fast_requests;
	u64 tweak_reads, tag_reads, tweak_first_miss, tag_first_miss;
	struct profile_bucket stage[P_STAGES];
};
static DEFINE_SPINLOCK(profile_lock);
static struct profile_totals profile_totals;

static void profile_enqueue(struct request_profile *p)
{
	unsigned long flags;

	p->enabled = READ_ONCE(profile_enable);
	p->fast_poll = READ_ONCE(fast_status_poll);
	if (!p->enabled)
		return;
	memset(p->ns, 0, sizeof(p->ns));
	p->seen = 0;
	p->tweak_reads = p->tag_reads = 0;
	spin_lock_irqsave(&profile_lock, flags);
	p->generation = profile_totals.generation;
	spin_unlock_irqrestore(&profile_lock, flags);
	/* t0: yêu cầu chuẩn bị vào hàng đợi của crypto_engine. */
	p->queued = ktime_get_ns();
}

static void profile_begin(struct request_profile *p)
{
	if (!p->enabled)
		return;
	/*
	 * t1: worker bắt đầu phục vụ, ngay trước khi lấy mutex phần cứng.
	 * queue = t1 - t0. Nhiều yêu cầu có thể cùng chờ trong lúc worker
	 * phục vụ một yêu cầu khác, nên queue được thống kê riêng.
	 */
	p->start = p->last = ktime_get_ns();
	p->ns[P_QUEUE] = p->start - p->queued;
	p->seen |= BIT(P_QUEUE);
}

static void profile_mark(struct request_profile *p, enum profile_stage stage)
{
	u64 now;

	if (!p->enabled)
		return;
	now = ktime_get_ns();
	/* Mỗi dấu mốc khép lại một chặng: lấy giờ hiện tại trừ mốc trước. */
	p->ns[stage] += now - p->last;
	p->seen |= BIT(stage);
	p->last = now;
}

static void profile_finish(struct request_profile *p, unsigned int bytes,
			   int ret, bool decrypt, bool aead)
{
	unsigned long flags;
	unsigned int i;

	if (!p->enabled)
		return;
	/*
	 * t2: worker vừa nhả mutex. service_total = t2 - t1 bao gồm cả
	 * thời gian CPU chuẩn bị, thời gian chờ DMA và xử lý tag.
	 * Sau mốc này mới cộng số liệu và gọi callback trả kết quả.
	 */
	p->ns[P_SERVICE] = ktime_get_ns() - p->start;
	p->seen |= BIT(P_SERVICE);
	spin_lock_irqsave(&profile_lock, flags);
	/* A reset discards requests already queued in the old measurement epoch. */
	if (p->generation != profile_totals.generation)
		goto out;
	profile_totals.requests++;
	profile_totals.bytes += bytes;
	profile_totals.errors += !!ret;
	profile_totals.decrypts += decrypt;
	profile_totals.aeads += aead;
	profile_totals.fast_requests += p->fast_poll;
	profile_totals.tweak_reads += p->tweak_reads;
	profile_totals.tag_reads += p->tag_reads;
	profile_totals.tweak_first_miss += p->tweak_reads > 1;
	profile_totals.tag_first_miss += p->tag_reads > 1;
	for (i = 0; i < P_STAGES; i++) {
		struct profile_bucket *b = &profile_totals.stage[i];

		if (!(p->seen & BIT(i)))
			continue;
		b->count++;
		b->total += p->ns[i];
		b->max = max(b->max, p->ns[i]);
	}
out:
	spin_unlock_irqrestore(&profile_lock, flags);
}

/*
 * Đọc một dòng profile_stats theo thứ tự: tên, số mẫu, tổng ns,
 * trung bình ns (chia nguyên), lớn nhất ns. Ví dụ lượt original:
 *   service_total 844640 27140482872 32132 510780
 * 27 140 482 872 ns / 844 640 yêu cầu / 1000 ≈ 32,1 µs/yêu cầu.
 * Tử số là tổng các khoảng worker phục vụ trong cửa sổ đo 30 giây.
 */
static int profile_stats_get(char *buf, const struct kernel_param *kp)
{
	struct profile_totals snapshot;
	unsigned long flags;
	unsigned int i;
	int len;

	spin_lock_irqsave(&profile_lock, flags);
	snapshot = profile_totals;
	spin_unlock_irqrestore(&profile_lock, flags);
	len = scnprintf(buf, PAGE_SIZE,
		"generation=%llu requests=%llu payload_bytes=%llu errors=%llu decrypts=%llu aeads=%llu fast_poll_requests=%llu\n"
		"tweak_reads=%llu tweak_first_miss=%llu tag_reads=%llu tag_first_miss=%llu\n"
		"stage count total_ns avg_ns max_ns\n",
		snapshot.generation, snapshot.requests, snapshot.bytes, snapshot.errors,
		snapshot.decrypts, snapshot.aeads, snapshot.fast_requests,
		snapshot.tweak_reads, snapshot.tweak_first_miss,
		snapshot.tag_reads, snapshot.tag_first_miss);
	for (i = 0; i < P_STAGES; i++) {
		struct profile_bucket *b = &snapshot.stage[i];

		len += scnprintf(buf + len, PAGE_SIZE - len, "%s %llu %llu %llu %llu\n",
			profile_names[i], b->count, b->total,
			b->count ? div64_u64(b->total, b->count) : 0, b->max);
	}
	return len;
}

static int profile_reset_set(const char *val, const struct kernel_param *kp)
{
	unsigned long flags;
	u64 generation;
	bool reset;
	int ret = kstrtobool(val, &reset);

	if (ret)
		return ret;
	if (!reset)
		return -EINVAL;
	spin_lock_irqsave(&profile_lock, flags);
	generation = profile_totals.generation + 1;
	memset(&profile_totals, 0, sizeof(profile_totals));
	profile_totals.generation = generation;
	spin_unlock_irqrestore(&profile_lock, flags);
	return 0;
}

static const struct kernel_param_ops profile_stats_ops = { .get = profile_stats_get };
static const struct kernel_param_ops profile_reset_ops = { .set = profile_reset_set };
module_param_cb(profile_stats, &profile_stats_ops, NULL, 0444);
MODULE_PARM_DESC(profile_stats, "Aggregate timings; service excludes queue and completion callback");
module_param_cb(profile_reset, &profile_reset_ops, NULL, 0200);
MODULE_PARM_DESC(profile_reset, "Write 1 to clear statistics; use between idle benchmark runs");

static u32 aes_xts_profile_readl(void __iomem *addr, u64 *reads)
{
	(*reads)++;
	return readl(addr);
}

static int aes_xts_fpga_poll_status(void __iomem *csr, u32 mask,
				  u32 *status, struct request_profile *p,
				  bool tweak)
{
	u64 reads = 0;
	u32 value;
	int ret;

	/* Count the actual macro reads, without adding an extra MMIO access. */
	if (p->enabled) {
		ret = read_poll_timeout(aes_xts_profile_readl, value,
			value & mask, p->fast_poll ? 0 : 1, 1000, false,
			csr + REG_STATUS, &reads);
		if (tweak)
			p->tweak_reads += reads;
		else
			p->tag_reads += reads;
	} else {
		ret = readl_poll_timeout(csr + REG_STATUS, value,
			value & mask, p->fast_poll ? 0 : 1, 1000);
	}
	*status = value;
	return ret;
}

struct aes_xts_fpga_dev {
	struct device		*dev;
	void __iomem		*csr;

	struct dma_chan		*chan_tx;	/* dma0: MM -> ST -> AES */
	struct dma_chan		*chan_rx;	/* dma1: AES -> ST -> MM */
	struct device		*tx_dma_dev;
	struct device		*rx_dma_dev;

	struct crypto_engine	*engine;
	struct mutex		hw_lock;

	/* Bảng scatterlist tĩnh tránh kmalloc/kfree liên tục cho mỗi 4KB sector */
	struct scatterlist	tx_sgl_pool[AES_FPGA_PREALLOC_SG_ENTRIES];
	struct scatterlist	rx_sgl_pool[AES_FPGA_PREALLOC_SG_ENTRIES];

	/* Cache key trong phần cứng để giảm MMIO / key-expansion */
	bool			active_key_valid;
	u8			active_key[AES_XTS_FPGA_KEYSIZE];

	bool			dma_map_logged;
	bool			authenticated_mode;
	bool			active_key_aead_mode;
	u8			last_tag[AES_XTS_FPGA_AUTHSIZE];
};

struct aes_xts_fpga_tfm_ctx {
	struct aes_xts_fpga_dev	*dd;
	u8			key1[16];
	u8			key2[16];
};

struct aes_xts_fpga_req_ctx {
	bool			decrypt;
	struct request_profile profile;
};

struct aes_xts_fpga_aead_req_ctx {
	bool			decrypt;
	struct request_profile profile;
};

static struct aes_xts_fpga_dev *g_dd;

static void write_block16(void __iomem *csr, unsigned int off0, const u8 *b16)
{
	writel(get_unaligned_be32(b16 + 0),  csr + off0 + 0x00);
	writel(get_unaligned_be32(b16 + 4),  csr + off0 + 0x04);
	writel(get_unaligned_be32(b16 + 8),  csr + off0 + 0x08);
	writel(get_unaligned_be32(b16 + 12), csr + off0 + 0x0c);
}

static void read_block16(void __iomem *csr, unsigned int off0, u8 *b16)
{
	put_unaligned_be32(readl(csr + off0 + 0x00), b16 + 0);
	put_unaligned_be32(readl(csr + off0 + 0x04), b16 + 4);
	put_unaligned_be32(readl(csr + off0 + 0x08), b16 + 8);
	put_unaligned_be32(readl(csr + off0 + 0x0c), b16 + 12);
}

static u32 aes_xts_fpga_sec_value(struct aes_xts_fpga_dev *dd, u32 command)
{
	return command | (dd->authenticated_mode ? SEC_CTRL_DM_AEAD_MODE : 0);
}

static void aes_xts_fpga_sec_command(struct aes_xts_fpga_dev *dd, u32 command)
{
	writel(aes_xts_fpga_sec_value(dd, command), dd->csr + REG_SEC_CTRL);
	wmb();
}

static int aes_xts_fpga_clear_keys(struct aes_xts_fpga_dev *dd)
{
	u32 status;
	int ret;

	aes_xts_fpga_sec_command(dd, SEC_CTRL_CLEAR_KEYS);
	ret = readl_poll_timeout(dd->csr + REG_STATUS, status,
				 !(status & (STATUS_KEY_LOADED |
					     STATUS_KEY_WRITE_LOCKED)), 1, 1000);
	dd->active_key_valid = false;
	memzero_explicit(dd->active_key, sizeof(dd->active_key));
	return ret;
}

static void aes_xts_fpga_auth_reset(struct aes_xts_fpga_dev *dd)
{
	aes_xts_fpga_sec_command(dd, SEC_CTRL_RESET_GHASH);
}

static int aes_xts_fpga_auth_finalize(struct aes_xts_fpga_dev *dd, u8 *tag,
				      struct request_profile *p)
{
	u32 status;
	int ret;

	aes_xts_fpga_sec_command(dd, SEC_CTRL_FINALIZE_GMAC);
	ret = aes_xts_fpga_poll_status(dd->csr, STATUS_TAG_READY,
				       &status, p, false);
	if (ret)
		return ret;
	if (tag)
		read_block16(dd->csr, REG_TAG_0, tag);
	if (status & STATUS_INTEGRITY_ERROR)
		return -EBADMSG;
	return 0;
}

static int aes_xts_fpga_wait_not_busy(struct aes_xts_fpga_dev *dd)
{
	u32 status;

	return readl_poll_timeout(dd->csr + REG_STATUS, status,
				  !(status & STATUS_PIPELINE_BUSY), 1, 1000);
}

static int aes_xts_fpga_set_authenticated_mode(struct aes_xts_fpga_dev *dd,
						bool enable)
{
	u32 status;
	int ret;

	if (dd->authenticated_mode == enable)
		return 0;

	ret = aes_xts_fpga_wait_not_busy(dd);
	if (ret)
		return ret;

	status = readl(dd->csr + REG_STATUS);
	if (status & (STATUS_KEY_LOADED | STATUS_KEY_WRITE_LOCKED)) {
		ret = aes_xts_fpga_clear_keys(dd);
		if (ret)
			return ret;
	}

	dd->authenticated_mode = enable;
	dd->active_key_valid = false;
	aes_xts_fpga_sec_command(dd, 0);
	return 0;
}

static int aes_xts_fpga_load_keys(struct aes_xts_fpga_dev *dd,
				  const u8 *key1, const u8 *key2)
{
	void __iomem *csr = dd->csr;
	u8 key[AES_XTS_FPGA_KEYSIZE];
	u32 status;
	int ret;

	memcpy(key, key1, 16);
	memcpy(key + 16, key2, 16);

	ret = aes_xts_fpga_wait_not_busy(dd);
	if (ret)
		return ret;

	status = readl(csr + REG_STATUS);

	if (dd->active_key_valid &&
	    (status & STATUS_KEY_LOADED) &&
	    dd->active_key_aead_mode == dd->authenticated_mode &&
	    !memcmp(dd->active_key, key, sizeof(key)))
		return 0;

	if (status & (STATUS_KEY_LOADED | STATUS_KEY_WRITE_LOCKED)) {
		ret = aes_xts_fpga_clear_keys(dd);
		if (ret)
			return ret;
	}

	write_block16(csr, REG_KEY1_0, key1);
	write_block16(csr, REG_KEY2_0, key2);
	wmb();

	ret = readl_poll_timeout(csr + REG_STATUS, status,
				 (status & STATUS_KEY_LOADED) &&
				 (status & STATUS_KEY_WRITE_LOCKED), 1, 1000);
	if (ret) {
		dd->active_key_valid = false;
		dev_err(dd->dev, "timeout waiting for key_loaded, status=0x%08x\n",
			status);
		return ret;
	}

	memcpy(dd->active_key, key, sizeof(key));
	dd->active_key_valid = true;
	dd->active_key_aead_mode = dd->authenticated_mode;
	return 0;
}

static int aes_xts_fpga_load_iv(struct aes_xts_fpga_dev *dd, const u8 *iv,
				bool decrypt, struct request_profile *p)
{
	void __iomem *csr = dd->csr;
	u8 lba[16];
	u32 status;
	int ret;

#if HW_LBA_BYTE_REVERSED
	int i;

	for (i = 0; i < 16; i++)
		lba[i] = iv[15 - i];
#else
	memcpy(lba, iv, 16);
#endif

	writel(decrypt ? 1 : 0, csr + REG_DIRECTION);
	write_block16(csr, REG_LBA_0, lba);
	wmb();

	ret = aes_xts_fpga_poll_status(csr, STATUS_TWEAK_READY,
				       &status, p, true);
	if (ret)
		dev_err(dd->dev,
			"timeout waiting for tweak_ready, status=0x%08x\n",
			status);

	return ret;
}

static void aes_xts_fpga_load_dm_aad_sector(struct aes_xts_fpga_dev *dd,
					     const u8 *aad)
{
	writel(get_unaligned_be32(aad + 0), dd->csr + REG_AAD_SECTOR_0);
	writel(get_unaligned_be32(aad + 4), dd->csr + REG_AAD_SECTOR_1);
	wmb();
}

static int aes_xts_fpga_clone_sg_fast(struct aes_xts_fpga_dev *dd,
				      struct scatterlist *src,
				      unsigned int skip,
				      unsigned int nbytes,
				      struct sg_table *dst,
				      struct scatterlist *pool,
				      bool *is_dynamic)
{
	struct scatterlist *s, *d;
	unsigned int remaining = nbytes;
	unsigned int first_offset;
	int nents, i, ret;

	*is_dynamic = false;

	while (src && skip >= src->length) {
		skip -= src->length;
		src = sg_next(src);
	}
	if (!src)
		return -EINVAL;

	first_offset = skip;
	nents = sg_nents_for_len(src, nbytes + first_offset);
	if (nents < 0)
		return nents;

	if (nents <= AES_FPGA_PREALLOC_SG_ENTRIES) {
		sg_init_table(pool, nents);
		dst->sgl = pool;
		dst->orig_nents = nents;
		dst->nents = nents;
	} else {
		ret = sg_alloc_table(dst, nents, GFP_ATOMIC);
		if (ret)
			return ret;
		*is_dynamic = true;
	}

	s = src;
	d = dst->sgl;

	for (i = 0; i < nents; i++) {
		unsigned int len;
		unsigned int entry_skip = i ? 0 : first_offset;

		if (!s || !d) {
			ret = -EINVAL;
			goto err_free;
		}

		if (entry_skip >= s->length) {
			ret = -EINVAL;
			goto err_free;
		}
		len = min_t(unsigned int, s->length - entry_skip, remaining);
		sg_set_page(d, sg_page(s), len, s->offset + entry_skip);
		remaining -= len;

		if (!remaining)
			break;

		s = sg_next(s);
		d = sg_next(d);
	}

	if (remaining) {
		ret = -EINVAL;
		goto err_free;
	}

	return 0;

err_free:
	if (*is_dynamic)
		sg_free_table(dst);
	return ret;
}

static int aes_xts_fpga_validate_dma_sg(struct aes_xts_fpga_dev *dd,
					struct scatterlist *sgl,
					int dma_nents,
					const char *name)
{
	struct scatterlist *sg;
	int i;

	for_each_sg(sgl, sg, dma_nents, i) {
		dma_addr_t addr = sg_dma_address(sg);
		u64 len = sg_dma_len(sg);
		u64 end;

		if (!len) {
			dev_err(dd->dev, "%s SG[%d] has zero DMA length\n", name, i);
			return -EINVAL;
		}

		end = (u64)addr + len - 1;
		if (end > FPGA_F2SDRAM_ADDR_MAX) {
			dev_err(dd->dev,
				"%s DMA address outside 32-bit F2SDRAM aperture: addr=%pad len=%llu end=0x%llx\n",
				name, &addr, len, end);
			return -EOVERFLOW;
		}

		if (((u64)addr & (FPGA_DMA_WORD_BYTES - 1)) ||
		    (len & (FPGA_DMA_WORD_BYTES - 1))) {
			dev_err(dd->dev,
				"%s SG[%d] not %u-byte aligned: addr=%pad len=%llu\n",
				name, i, FPGA_DMA_WORD_BYTES, &addr, len);
			return -EINVAL;
		}
	}

	return 0;
}

/*
 * KIẾN TRÚC PURE-POLLING SIÊU TỐC QUA F2SDRAM:
 * - Không yêu cầu ngắt phần cứng (Không dùng DMA_PREP_INTERRUPT).
 * - Không dùng completion IRQ cho DMA; chờ CSR có thể ngủ ở chế độ mặc định.
 * - Thăm dò trực tiếp hàm dma_async_is_tx_complete().
 * - Kết hợp driver altera-msgdma tối ưu đọc trực tiếp thanh ghi MSGDMA_CSR_STATUS.
 */
static int aes_xts_fpga_do_dma(struct aes_xts_fpga_dev *dd,
			       struct scatterlist *src,
			       struct scatterlist *dst,
			       unsigned int src_skip,
			       unsigned int dst_skip,
			       unsigned int nbytes, struct request_profile *p)
{
	struct dma_async_tx_descriptor *desc_tx = NULL, *desc_rx = NULL;
	struct sg_table tx_sgt = { 0 }, rx_sgt = { 0 };
	dma_cookie_t cookie_tx, cookie_rx;
	int tx_dma_nents = 0, rx_dma_nents = 0;
	bool tx_mapped = false, rx_mapped = false;
	bool rx_submitted = false, tx_submitted = false;
	bool tx_dynamic = false, rx_dynamic = false;
	ktime_t deadline;
	u64 issue_start = 0;
	int ret;

	/* 1. Chuẩn bị SG Table từ pool tĩnh */
	ret = aes_xts_fpga_clone_sg_fast(dd, src, src_skip, nbytes, &tx_sgt,
					 dd->tx_sgl_pool, &tx_dynamic);
	if (ret)
		return ret;

	ret = aes_xts_fpga_clone_sg_fast(dd, dst, dst_skip, nbytes, &rx_sgt,
					 dd->rx_sgl_pool, &rx_dynamic);
	if (ret)
		goto out_free_tx;

	/* 2. Map DMA buffers */
	tx_dma_nents = dma_map_sg(dd->tx_dma_dev, tx_sgt.sgl,
				  tx_sgt.orig_nents, DMA_TO_DEVICE);
	if (!tx_dma_nents) {
		ret = -EIO;
		dev_err(dd->dev, "TX dma_map_sg failed\n");
		goto out_free_rx;
	}
	tx_mapped = true;

	rx_dma_nents = dma_map_sg(dd->rx_dma_dev, rx_sgt.sgl,
				  rx_sgt.orig_nents, DMA_FROM_DEVICE);
	if (!rx_dma_nents) {
		ret = -EIO;
		dev_err(dd->dev, "RX dma_map_sg failed\n");
		goto out_unmap_tx;
	}
	rx_mapped = true;

	ret = aes_xts_fpga_validate_dma_sg(dd, tx_sgt.sgl, tx_dma_nents, "TX");
	if (ret)
		goto out_unmap;

	ret = aes_xts_fpga_validate_dma_sg(dd, rx_sgt.sgl, rx_dma_nents, "RX");
	if (ret)
		goto out_unmap;

	if (!dd->dma_map_logged) {
		dma_addr_t tx_addr = sg_dma_address(tx_sgt.sgl);
		dma_addr_t rx_addr = sg_dma_address(rx_sgt.sgl);

		dev_info(dd->dev,
			 "Direct F2SDRAM Pure-Polling DMA active: TX=%pad, RX=%pad, len=%u\n",
			 &tx_addr, &rx_addr, nbytes);
		dd->dma_map_logged = true;
	}

	/* sg_map kết thúc khi danh sách vùng nhớ TX/RX đã map và kiểm tra xong. */
	profile_mark(p, P_MAP);

	/*
	 * 3. CHẾ ĐỘ THUẦN POLLING:
	 * Chỉ dùng DMA_CTRL_ACK, TUYỆT ĐỐI KHÔNG DÙNG DMA_PREP_INTERRUPT.
	 * Không đăng ký callback. Phần cứng mSGDMA sẽ không phát xung ngắt IRQ.
	 */
	desc_rx = dmaengine_prep_slave_sg(dd->chan_rx, rx_sgt.sgl,
					  rx_dma_nents, DMA_DEV_TO_MEM,
					  DMA_CTRL_ACK);
	if (!desc_rx) {
		ret = -EIO;
		dev_err(dd->dev, "dmaengine_prep_slave_sg RX failed\n");
		goto out_unmap;
	}

	desc_tx = dmaengine_prep_slave_sg(dd->chan_tx, tx_sgt.sgl,
					  tx_dma_nents, DMA_MEM_TO_DEV,
					  DMA_CTRL_ACK);
	if (!desc_tx) {
		ret = -EIO;
		dev_err(dd->dev, "dmaengine_prep_slave_sg TX failed\n");
		goto out_unmap;
	}

	desc_rx->callback = NULL;
	desc_tx->callback = NULL;

	cookie_rx = dmaengine_submit(desc_rx);
	ret = dma_submit_error(cookie_rx);
	if (ret) {
		dev_err(dd->dev, "RX dmaengine_submit failed: %d\n", ret);
		goto out_unmap;
	}
	rx_submitted = true;

	cookie_tx = dmaengine_submit(desc_tx);
	ret = dma_submit_error(cookie_tx);
	if (ret) {
		dev_err(dd->dev, "TX dmaengine_submit failed: %d\n", ret);
		goto out_terminate;
	}
	tx_submitted = true;

	if (p->enabled)
		issue_start = ktime_get_ns();
	dma_async_issue_pending(dd->chan_rx);
	dma_async_issue_pending(dd->chan_tx);
	/* dma_submit gồm chuẩn bị descriptor, submit và issue cả hai kênh. */
	profile_mark(p, P_SUBMIT);

	/*
	 * 4. PURE-POLLING VÒNG LẶP:
	 * dma_async_is_tx_complete kích hoạt msgdma_tx_status() thăm dò trực tiếp
	 * thanh ghi phần cứng mSGDMA CSR Status.
	 * Thời gian gồm MMIO, DMAengine bookkeeping và truyền dữ liệu; cần đo trên board.
	 */
	deadline = ktime_add_ms(ktime_get(), FPGA_DMA_TIMEOUT_MS);

	while (dma_async_is_tx_complete(dd->chan_rx, cookie_rx, NULL, NULL) != DMA_COMPLETE) {
		cpu_relax();
		if (unlikely(ktime_after(ktime_get(), deadline))) {
			ret = -ETIMEDOUT;
			dev_err(dd->dev, "RX DMA Pure-Polling timeout (%u bytes), AES_STATUS=0x%08x\n",
				nbytes, readl(dd->csr + REG_STATUS));
			goto out_terminate;
		}
	}

	/* Independent interval overlapping submit/wait, not an additive stage. */
	if (p->enabled) {
		p->ns[P_ISSUE_RX] = ktime_get_ns() - issue_start;
		p->seen |= BIT(P_ISSUE_RX);
	}
	while (dma_async_is_tx_complete(dd->chan_tx, cookie_tx, NULL, NULL) != DMA_COMPLETE) {
		cpu_relax();
		if (unlikely(ktime_after(ktime_get(), deadline))) {
			ret = -ETIMEDOUT;
			dev_err(dd->dev, "TX DMA Pure-Polling timeout (%u bytes), AES_STATUS=0x%08x\n",
				nbytes, readl(dd->csr + REG_STATUS));
			goto out_terminate;
		}
	}

	/*
	 * dma_wait: từ sau hai lệnh issue đến khi CPU thấy cả RX và TX xong.
	 * DMA có thể đã truyền ngay trong chặng dma_submit. Bộ đếm riêng
	 * dma_issue_to_rx ở trên chồng lấp hai chặng này.
	 */
	profile_mark(p, P_WAIT);
	ret = 0;
	goto out_unmap;

out_terminate:
	if (tx_submitted)
		dmaengine_terminate_sync(dd->chan_tx);
	if (rx_submitted)
		dmaengine_terminate_sync(dd->chan_rx);
	dd->active_key_valid = false;

out_unmap:
	if (tx_mapped)
		dma_unmap_sg(dd->tx_dma_dev, tx_sgt.sgl,
			     tx_sgt.orig_nents, DMA_TO_DEVICE);
	if (rx_mapped)
		dma_unmap_sg(dd->rx_dma_dev, rx_sgt.sgl,
			     rx_sgt.orig_nents, DMA_FROM_DEVICE);

	if (rx_dynamic)
		sg_free_table(&rx_sgt);
out_free_tx:
	if (tx_dynamic)
		sg_free_table(&tx_sgt);
	/* Failed partial stages are represented by service_total/errors only. */
	if (!ret)
		profile_mark(p, P_UNMAP);
	return ret;

out_unmap_tx:
	if (tx_mapped)
		dma_unmap_sg(dd->tx_dma_dev, tx_sgt.sgl,
			     tx_sgt.orig_nents, DMA_TO_DEVICE);
out_free_rx:
	if (rx_dynamic)
		sg_free_table(&rx_sgt);
	goto out_free_tx;
}

static int aes_xts_fpga_do_one_request(struct crypto_engine *engine, void *areq)
{
	struct skcipher_request *req = container_of(areq, struct skcipher_request, base);
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	struct aes_xts_fpga_tfm_ctx *ctx = crypto_skcipher_ctx(tfm);
	struct aes_xts_fpga_dev *dd = ctx->dd;
	struct aes_xts_fpga_req_ctx *rctx = skcipher_request_ctx(req);
	struct request_profile *p = &rctx->profile;
	int ret;

	profile_begin(p);
	mutex_lock(&dd->hw_lock);
	profile_mark(p, P_LOCK);

	ret = aes_xts_fpga_set_authenticated_mode(dd, false);
	if (ret)
		goto unlock;

	ret = aes_xts_fpga_load_keys(dd, ctx->key1, ctx->key2);
	if (ret)
		goto unlock;
	profile_mark(p, P_KEY);

	ret = aes_xts_fpga_load_iv(dd, req->iv, rctx->decrypt, p);
	if (ret)
		goto unlock;

	profile_mark(p, P_IV);
	aes_xts_fpga_auth_reset(dd);
	profile_mark(p, P_AUTH);
	ret = aes_xts_fpga_do_dma(dd, req->src, req->dst, 0, 0, req->cryptlen, p);
	if (!ret) {
		ret = aes_xts_fpga_auth_finalize(dd, dd->last_tag, p);
		profile_mark(p, P_FINALIZE);
	}

unlock:
	if (!ret)
		profile_mark(p, P_TAIL);
	mutex_unlock(&dd->hw_lock);
	profile_finish(p, req->cryptlen, ret, rctx->decrypt, false);
	crypto_finalize_skcipher_request(dd->engine, req, ret);
	return 0;
}
static inline int xts_verify_aead_key(struct crypto_aead *tfm, const u8 *key, unsigned int keylen)
{
   
    if (keylen != 32 && keylen != 64)
        return -EINVAL;

    if (!crypto_memneq(key, key + (keylen / 2), keylen / 2))
        return -EINVAL;

    return 0;
}
static int aes_xts_fpga_setkey(struct crypto_skcipher *tfm, const u8 *key,
			       unsigned int keylen)
{
	struct aes_xts_fpga_tfm_ctx *ctx = crypto_skcipher_ctx(tfm);

	if (keylen != AES_XTS_FPGA_KEYSIZE)
		return -EINVAL;
	if (xts_verify_key(tfm, key, keylen))
		return -EINVAL;

	memcpy(ctx->key1, key, 16);
	memcpy(ctx->key2, key + 16, 16);
	return 0;
}

static int aes_xts_fpga_crypt(struct skcipher_request *req, bool decrypt)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	struct aes_xts_fpga_tfm_ctx *ctx = crypto_skcipher_ctx(tfm);
	struct aes_xts_fpga_req_ctx *rctx = skcipher_request_ctx(req);

	if (!req->cryptlen)
		return 0;
	if (req->cryptlen % AES_XTS_FPGA_BLOCK)
		return -EINVAL;

	rctx->decrypt = decrypt;
	profile_enqueue(&rctx->profile);
	return crypto_transfer_skcipher_request_to_engine(ctx->dd->engine, req);
}

static int aes_xts_fpga_encrypt(struct skcipher_request *req)
{
	return aes_xts_fpga_crypt(req, false);
}

static int aes_xts_fpga_decrypt(struct skcipher_request *req)
{
	return aes_xts_fpga_crypt(req, true);
}

static int aes_xts_fpga_init_tfm(struct crypto_skcipher *tfm)
{
	struct aes_xts_fpga_tfm_ctx *ctx = crypto_skcipher_ctx(tfm);

	if (!g_dd)
		return -ENODEV;

	ctx->dd = g_dd;
	crypto_skcipher_set_reqsize(tfm, sizeof(struct aes_xts_fpga_req_ctx));
	return 0;
}

static void aes_xts_fpga_exit_tfm(struct crypto_skcipher *tfm)
{
	struct aes_xts_fpga_tfm_ctx *ctx = crypto_skcipher_ctx(tfm);

	memzero_explicit(ctx->key1, sizeof(ctx->key1));
	memzero_explicit(ctx->key2, sizeof(ctx->key2));
}

static int aes_xts_fpga_aead_do_one_request(struct crypto_engine *engine,
					    void *areq)
{
	struct aead_request *req = container_of(areq, struct aead_request, base);
	struct crypto_aead *tfm = crypto_aead_reqtfm(req);
	struct aes_xts_fpga_tfm_ctx *ctx = crypto_aead_ctx(tfm);
	struct aes_xts_fpga_dev *dd = ctx->dd;
	struct aes_xts_fpga_aead_req_ctx *rctx = aead_request_ctx(req);
	unsigned int authsize = crypto_aead_authsize(tfm);
	unsigned int data_len = rctx->decrypt ? req->cryptlen - authsize : req->cryptlen;
	u8 expected[AES_XTS_FPGA_AUTHSIZE];
	u8 calculated[AES_XTS_FPGA_AUTHSIZE];
	u8 aad[AES_XTS_FPGA_DM_ASSOCSIZE];
	int dst_nents;
	struct request_profile *p = &rctx->profile;
	int ret;

	/*
	 * Đường đọc ổ dm-crypt đi qua worker AEAD này. Theo các mốc bên dưới:
	 * lock đo thời gian lấy mutex; key gồm chọn chế độ và kiểm tra khóa;
	 * aad_copy đo sao chép/kiểm tra metadata; iv_setup đo nạp IV và chờ tweak;
	 * auth_setup gồm ghi AAD, reset GHASH và nạp tag kỳ vọng khi giải mã.
	 * Các mốc map/submit/wait/unmap nằm trong aes_xts_fpga_do_dma().
	 * finalize đo lệnh chốt GMAC, chờ trạng thái và lấy kết quả tag.
	 */
	profile_begin(p);
	mutex_lock(&dd->hw_lock);
	profile_mark(p, P_LOCK);

	ret = aes_xts_fpga_set_authenticated_mode(dd, true);
	if (ret)
		goto unlock;

	ret = aes_xts_fpga_load_keys(dd, ctx->key1, ctx->key2);
	if (ret)
		goto unlock;
	profile_mark(p, P_KEY);

	scatterwalk_map_and_copy(aad, req->src, 0, sizeof(aad), 0);
	if (memcmp(aad + sizeof(u64), req->iv, AES_XTS_FPGA_IVSIZE)) {
		ret = -EINVAL;
		goto unlock;
	}
	scatterwalk_map_and_copy(aad, req->dst, 0, sizeof(aad), 1);

	profile_mark(p, P_AAD_COPY);
	ret = aes_xts_fpga_load_iv(dd, aad + sizeof(u64), rctx->decrypt, p);
	if (ret)
		goto unlock;
	profile_mark(p, P_IV);
	aes_xts_fpga_load_dm_aad_sector(dd, aad);

	aes_xts_fpga_auth_reset(dd);
	if (rctx->decrypt) {
		scatterwalk_map_and_copy(expected, req->src,
					 req->assoclen + data_len,
					 authsize, 0);
		write_block16(dd->csr, REG_TAG_0, expected);
		wmb();
	}

	profile_mark(p, P_AUTH);
	ret = aes_xts_fpga_do_dma(dd, req->src, req->dst,
				  req->assoclen, req->assoclen, data_len, p);
	if (ret)
		goto unlock;

	ret = aes_xts_fpga_auth_finalize(dd, calculated, p);
	profile_mark(p, P_FINALIZE);
	memcpy(dd->last_tag, calculated, sizeof(dd->last_tag));
	if (ret) {
		dst_nents = sg_nents_for_len(req->dst, req->assoclen + data_len);
		if (dst_nents > 0)
			sg_zero_buffer(req->dst, dst_nents, data_len, req->assoclen);
		goto unlock;
	}

	if (!rctx->decrypt)
		scatterwalk_map_and_copy(calculated, req->dst,
					 req->assoclen + data_len,
					 authsize, 1);

unlock:
	if (!ret)
		profile_mark(p, P_TAIL);
	memzero_explicit(expected, sizeof(expected));
	memzero_explicit(calculated, sizeof(calculated));
	memzero_explicit(aad, sizeof(aad));
	mutex_unlock(&dd->hw_lock);
	profile_finish(p, data_len, ret, rctx->decrypt, true);
	crypto_finalize_aead_request(dd->engine, req, ret);
	return 0;
}

static int aes_xts_fpga_aead_setkey(struct crypto_aead *tfm, const u8 *key,
				     unsigned int keylen)
{
	struct aes_xts_fpga_tfm_ctx *ctx = crypto_aead_ctx(tfm);

	if (keylen != AES_XTS_FPGA_KEYSIZE)
		return -EINVAL;

	/*
	 * Chuẩn IEEE 1619: Khóa XTS bị coi là Weak Key khi Key1 == Key2.
	 * Hardware cố định AES-128-XTS (32 bytes: 16 bytes Key1 + 16 bytes Key2).
	 */
	if (!crypto_memneq(key, key + 16, 16))
		return -EINVAL;

	memcpy(ctx->key1, key, 16);
	memcpy(ctx->key2, key + 16, 16);
	return 0;
}

static int aes_xts_fpga_aead_setauthsize(struct crypto_aead *tfm,
					 unsigned int authsize)
{
	return authsize == AES_XTS_FPGA_AUTHSIZE ? 0 : -EINVAL;
}

static int aes_xts_fpga_aead_crypt(struct aead_request *req, bool decrypt)
{
	struct crypto_aead *tfm = crypto_aead_reqtfm(req);
	struct aes_xts_fpga_tfm_ctx *ctx = crypto_aead_ctx(tfm);
	struct aes_xts_fpga_aead_req_ctx *rctx = aead_request_ctx(req);
	unsigned int authsize = crypto_aead_authsize(tfm);
	unsigned int data_len;

	if (req->assoclen != AES_XTS_FPGA_DM_ASSOCSIZE)
		return -EINVAL;
	if (decrypt && req->cryptlen < authsize)
		return -EINVAL;

	data_len = decrypt ? req->cryptlen - authsize : req->cryptlen;
	if (!data_len || data_len % AES_XTS_FPGA_BLOCK)
		return -EINVAL;

	rctx->decrypt = decrypt;
	profile_enqueue(&rctx->profile);
	return crypto_transfer_aead_request_to_engine(ctx->dd->engine, req);
}

static int aes_xts_fpga_aead_encrypt(struct aead_request *req)
{
	return aes_xts_fpga_aead_crypt(req, false);
}

static int aes_xts_fpga_aead_decrypt(struct aead_request *req)
{
	return aes_xts_fpga_aead_crypt(req, true);
}

static int aes_xts_fpga_aead_init_tfm(struct crypto_aead *tfm)
{
	struct aes_xts_fpga_tfm_ctx *ctx = crypto_aead_ctx(tfm);

	if (!g_dd)
		return -ENODEV;

	ctx->dd = g_dd;
	crypto_aead_set_reqsize(tfm, sizeof(struct aes_xts_fpga_aead_req_ctx));
	return 0;
}

static void aes_xts_fpga_aead_exit_tfm(struct crypto_aead *tfm)
{
	struct aes_xts_fpga_tfm_ctx *ctx = crypto_aead_ctx(tfm);

	memzero_explicit(ctx->key1, sizeof(ctx->key1));
	memzero_explicit(ctx->key2, sizeof(ctx->key2));
}

static struct skcipher_engine_alg aes_xts_fpga_alg = {
	.base = {
		.base = {
			.cra_name		= "xts(aes)",
			.cra_driver_name	= "xts-aes-fpga",
			.cra_priority		= 500,
			.cra_flags		= CRYPTO_ALG_ASYNC,
			.cra_blocksize		= AES_XTS_FPGA_BLOCK,
			.cra_ctxsize		= sizeof(struct aes_xts_fpga_tfm_ctx),
			.cra_alignmask		= 0,
			.cra_module		= THIS_MODULE,
		},
		.min_keysize	= AES_XTS_FPGA_KEYSIZE,
		.max_keysize	= AES_XTS_FPGA_KEYSIZE,
		.ivsize		= AES_XTS_FPGA_IVSIZE,
		.setkey		= aes_xts_fpga_setkey,
		.encrypt	= aes_xts_fpga_encrypt,
		.decrypt	= aes_xts_fpga_decrypt,
		.init		= aes_xts_fpga_init_tfm,
		.exit		= aes_xts_fpga_exit_tfm,
	},
	.op = {
		.do_one_request = aes_xts_fpga_do_one_request,
	},
};

static struct aead_engine_alg aes_xts_gmac_fpga_alg = {
	.base = {
		.setkey		= aes_xts_fpga_aead_setkey,
		.setauthsize	= aes_xts_fpga_aead_setauthsize,
		.encrypt	= aes_xts_fpga_aead_encrypt,
		.decrypt	= aes_xts_fpga_aead_decrypt,
		.init		= aes_xts_fpga_aead_init_tfm,
		.exit		= aes_xts_fpga_aead_exit_tfm,
		.ivsize		= AES_XTS_FPGA_IVSIZE,
		.maxauthsize	= AES_XTS_FPGA_AUTHSIZE,
		.chunksize	= AES_XTS_FPGA_BLOCK,
		.base = {
			.cra_name		= "xtsgmac(aes)",
			.cra_driver_name	= "xts-gmac-aes-fpga",
			.cra_priority		= 600,
			.cra_flags		= CRYPTO_ALG_ASYNC,
			.cra_blocksize		= AES_XTS_FPGA_BLOCK,
			.cra_ctxsize		= sizeof(struct aes_xts_fpga_tfm_ctx),
			.cra_alignmask		= 0,
			.cra_module		= THIS_MODULE,
		},
	},
	.op = {
		.do_one_request = aes_xts_fpga_aead_do_one_request,
	},
};

static int aes_xts_fpga_probe(struct platform_device *pdev)
{
	struct aes_xts_fpga_dev *dd;
	u32 hw_status;
	int ret;

	dd = devm_kzalloc(&pdev->dev, sizeof(*dd), GFP_KERNEL);
	if (!dd)
		return -ENOMEM;

	dd->dev = &pdev->dev;
	mutex_init(&dd->hw_lock);

	dd->csr = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(dd->csr))
		return PTR_ERR(dd->csr);

	ret = readl_poll_timeout(dd->csr + REG_STATUS, hw_status,
				 hw_status & STATUS_BIST_DONE, 1, 1000);
	if (ret || (hw_status & STATUS_BIST_ERROR))
		return dev_err_probe(&pdev->dev, -ENODEV,
			"Hardware BIST failed/not done, status=0x%08x\n", hw_status);

	dev_info(&pdev->dev, "Hardware BIST passed, status=0x%08x\n", hw_status);

	dd->chan_tx = dma_request_chan(&pdev->dev, "tx");
	if (IS_ERR(dd->chan_tx))
		return dev_err_probe(&pdev->dev, PTR_ERR(dd->chan_tx),
				     "TX DMA channel request failed\n");

	dd->chan_rx = dma_request_chan(&pdev->dev, "rx");
	if (IS_ERR(dd->chan_rx)) {
		ret = PTR_ERR(dd->chan_rx);
		dma_release_channel(dd->chan_tx);
		return dev_err_probe(&pdev->dev, ret,
				     "RX DMA channel request failed\n");
	}

	dd->tx_dma_dev = dmaengine_get_dma_device(dd->chan_tx);
	dd->rx_dma_dev = dmaengine_get_dma_device(dd->chan_rx);
	if (!dd->tx_dma_dev || !dd->rx_dma_dev) {
		ret = -ENODEV;
		dev_err(&pdev->dev, "Cannot resolve DMA mapping devices\n");
		goto err_dma;
	}

	dev_info(&pdev->dev,
		 "DMA channels ready (Pure Polling): tx=%s, rx=%s\n",
		 dev_name(dd->tx_dma_dev), dev_name(dd->rx_dma_dev));

	dd->engine = crypto_engine_alloc_init(&pdev->dev, true);
	if (!dd->engine) {
		ret = -ENOMEM;
		goto err_dma;
	}

	ret = crypto_engine_start(dd->engine);
	if (ret)
		goto err_engine;

	platform_set_drvdata(pdev, dd);
	g_dd = dd;

	ret = crypto_engine_register_skcipher(&aes_xts_fpga_alg);
	if (ret) {
		dev_err(&pdev->dev, "skcipher registration failed: %d\n", ret);
		goto err_started_engine;
	}

	ret = crypto_engine_register_aead(&aes_xts_gmac_fpga_alg);
	if (ret) {
		dev_err(&pdev->dev, "AEAD registration failed: %d\n", ret);
		goto err_unregister_skcipher;
	}

	dev_info(&pdev->dev,
		 "AES-XTS + GMAC FPGA ready: Zero-IRQ Pure-Polling F2SDRAM SG DMA\n");
	return 0;

err_unregister_skcipher:
	crypto_engine_unregister_skcipher(&aes_xts_fpga_alg);
err_started_engine:
	g_dd = NULL;
	crypto_engine_stop(dd->engine);
err_engine:
	crypto_engine_exit(dd->engine);
err_dma:
	dma_release_channel(dd->chan_rx);
	dma_release_channel(dd->chan_tx);
	return ret;
}

static void aes_xts_fpga_remove(struct platform_device *pdev)
{
	struct aes_xts_fpga_dev *dd = platform_get_drvdata(pdev);

	mutex_lock(&dd->hw_lock);
	aes_xts_fpga_sec_command(dd, SEC_CTRL_CLEAR_KEYS);
	memzero_explicit(dd->active_key, sizeof(dd->active_key));
	dd->active_key_valid = false;
	mutex_unlock(&dd->hw_lock);

	crypto_engine_unregister_aead(&aes_xts_gmac_fpga_alg);
	crypto_engine_unregister_skcipher(&aes_xts_fpga_alg);
	crypto_engine_stop(dd->engine);
	crypto_engine_exit(dd->engine);
	dma_release_channel(dd->chan_rx);
	dma_release_channel(dd->chan_tx);
	g_dd = NULL;
}

static const struct of_device_id aes_xts_fpga_of_match[] = {
	{ .compatible = "ptit,aes-xts-hw" },
	{ }
};
MODULE_DEVICE_TABLE(of, aes_xts_fpga_of_match);

static struct platform_driver aes_xts_fpga_driver = {
	.probe  = aes_xts_fpga_probe,
	.remove = aes_xts_fpga_remove,
	.driver = {
		.name           = DRV_NAME,
		.of_match_table = aes_xts_fpga_of_match,
	},
};
module_platform_driver(aes_xts_fpga_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("AES-XTS + GMAC FPGA driver - Pure Polling Edition");

