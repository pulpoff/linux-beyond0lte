// SPDX-License-Identifier: GPL-2.0
/*
 * Powers up the neural processor (NPU) of the Exynos 9820 and starts the firmware of its Cortex-M7.
 * The mailbox, buffers and doorbells belong to user space, which maps them: see npu_ioctl.h.
 *
 * Touching the block while it is unpowered, or powered but still locked by TrustZone, resets the phone, so:
 *  - a power domain notifier asks TrustZone to restore the protection registers right after every power-up,
 *    before the IOMMU driver writes its registers, and to save them before every power-down;
 *  - user mappings are torn down before the power goes;
 *  - every new kind of access is announced in the log first (step_ms= leaves time to send that line out).
 * One user at a time and one call at a time: two flag bits, no threads.
 *
 * Numbers come from Samsung's 4.14 tree: npu-system-soc.c, npu-config.h, flexpmu_cal_local_exynos9820.h, exynos9820.dts.
 */
#include <linux/arm-smccc.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include "exynos9820-npu.h"

static int stage = 4;
module_param(stage, int, 0444);
MODULE_PARM_DESC(stage, "1 look only, 2 +power, 3 +firmware, 4 +IOMMU and memory shared with user space");
static int step_ms;
module_param(step_ms, int, 0644);
MODULE_PARM_DESC(step_ms, "pause after each announced step, so that the log leaves the phone before a hang");
static int pool_mb = 1520;
module_param(pool_mb, int, 0444);
MODULE_PARM_DESC(pool_mb, "the most memory a program may share with the NPU, 1 to 1520 MB; taken when it asks, given back when it ends");
static bool option = true;
module_param(option, bool, 0644);
MODULE_PARM_DESC(option, "set automatic gating and power management in the NPU's clock controllers");
static char *fw = "NPU.bin";
module_param(fw, charp, 0444);
MODULE_PARM_DESC(fw, "firmware file of the Cortex-M7 (Samsung's, not part of the kernel)");

#define SMC_PD		0x82000410	/* prepare a power domain for off / on */
#define TZPC_NPU0	0x17920204	/* need_smc of pd-npu0 and pd-npu1 */
#define TZPC_NPU1	0x17a20204
#define PMU_PD		0x15861d00	/* NPU0 configuration, status; NPU1 at 0x80 */
#define PMU_CPU		0x15862f00	/* configuration; 0x20 = out: 1 release, 2 watchdog */
#define KHZ_MIN		167000
#define KHZ_MAX		933000

/* struct mailbox_sfr: groups of { generate, clear, mask, status, masked status } */
#define GRP(g, r)	(0x8 + 20 * (g) + 4 * (r))
enum { GEN, CLR, MSK, STS, MSTS };

enum { TCU, IDP, SFR0, SFR1, MBOX, AREAS };
static const struct { u32 phys, size; u64 off; } area[AREAS] = {
	{ NPU_TCU_PHYS, NPU_TCU_SIZE, NPU_MAP_TCU },	{ NPU_IDP_PHYS, NPU_IDP_SIZE, NPU_MAP_IDP },
	{ NPU_SFR0_PHYS, NPU_SFR0_SIZE, NPU_MAP_SFR0 },	{ NPU_SFR1_PHYS, NPU_SFR1_SIZE, NPU_MAP_SFR1 },
	{ NPU_MBOX_PHYS, NPU_MBOX_SIZE, NPU_MAP_MBOX },
};
#define HDR		(NPU_TCU_SIZE - 4 * 33)

/* clocks as { provider, index }: gates of the top controller and the two bus gates, then the rate the ACPM firmware sets */
static const struct { const char *of; u32 id; const char *name; } ck[] = {
	{ "samsung,exynos9820-cmu-top", 131, "npu0_cpu" },	{ "samsung,exynos9820-cmu-top", 171, "npu0_bus" },
	{ "samsung,exynos9820-cmu-top", 172, "npu1_bus" },	{ "samsung,exynos9820-cmu-busc", 27, "busc_d_npu" },
	{ "samsung,exynos9820-cmu-busc", 13, "busc_baaw_npu" },	{ "samsung,exynos9820-acpm-ipc", 5, "dvfs" },
};
#define GATES 5

enum { OPEN, BUSY };	/* bits of npu.flags */

static struct npu {
	struct device *dev;
	struct miscdevice misc;
	void __iomem *a[AREAS], *pd, *cpu;
	struct clk *clk[ARRAY_SIZE(ck)];
	const struct firmware *fw;
	struct notifier_block nb;
	struct address_space *mapping;
	void *pool;
	dma_addr_t pool_iova;
	size_t pool_size;
	unsigned long flags;
	int irq[2];		/* response, report */
	u32 cnt[2], seen[2], up, khz;
	bool tz;		/* protection registers are open */
	bool hook;		/* the power domain notifier is in place */
	wait_queue_head_t wq;
} npu;

/* step_ms is for finding out where the phone stops: each step is said and waited for. Otherwise the log stays quiet, as
 * the NPU goes on and off with every question */
#define STEP(fmt, ...) do {					\
	if (step_ms) {						\
		pr_info("npu: next: " fmt "\n", ##__VA_ARGS__);	\
		msleep(step_ms);				\
	}							\
} while (0)

/* ---- power */

static void rmw(void __iomem *p, u32 clear, u32 set)
{
	writel((readl(p) & ~clear) | set, p);
}

static int tzpc(struct npu *n, bool restore)
{
	static const u32 id[2] = { TZPC_NPU0, TZPC_NPU1 };
	struct arm_smccc_res r;
	int i, ret = 0;

	for (i = 0; i < 2; i++) {
		u32 t = id[restore ? i : 1 - i];

		arm_smccc_smc(SMC_PD, restore, t, 2, 0, 0, 0, 0, &r);
		if (r.a0) {
			pr_err("npu: TrustZone %s of %x: %ld\n", restore ? "restore" : "save", t, (long)r.a0);
			ret = -EIO;
		}
	}
	return ret;
}

/* the block's own clock controllers start on the crystal; same values as npu_clk_init().
 * Without the two bits of 0x800 (automatic gating, power management) the block never agrees to a power-down */
static void cmu_init(struct npu *n)
{
	static const struct { u8 a; u16 reg; u32 clear, set; } c[] = {
		{ SFR0, 0x1804, ~0u, 0 }, { SFR0, 0x1800, ~0u, 3 }, { SFR0, 0x120, ~0u, 0x10 }, { SFR0, 0x100, ~0u, 0x10 },
		{ SFR1, 0x1800, ~0u, 1 }, { SFR1, 0x100, ~0u, 0x10 },
		{ SFR0, 0x800, 0, 0x30000000 }, { SFR1, 0x800, 0, 0x30000000 },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(c) - (option ? 0 : 2); i++) {
		void __iomem *p = n->a[c[i].a] + c[i].reg;
		u32 v, a = area[c[i].a].phys + c[i].reg;

		if (step_ms)
			STEP("read %08x", a);
		v = readl(p);
		if (step_ms)
			STEP("%08x was %08x, write", a, v);
		writel((v & ~c[i].clear) | c[i].set, p);
		if (step_ms)
			STEP("read %08x back", a);
		v = readl(p);
		if (step_ms)
			pr_info("npu: %08x is now %08x\n", a, v);
	}
}

static int opened(struct npu *n)
{
	int ret;

	STEP("TrustZone restores the protection registers");
	ret = tzpc(n, true);
	if (ret)
		return ret;
	STEP("first access to the clock controllers of the NPU");
	cmu_init(n);
	n->tz = true;
	return 0;
}

static int pd_event(struct notifier_block *nb, unsigned long ev, void *p)
{
	struct npu *n = container_of(nb, struct npu, nb);

	if (ev == GENPD_NOTIFY_ON) {
		opened(n);
	} else if (ev == GENPD_NOTIFY_PRE_OFF) {
		n->tz = false;
		if (tzpc(n, false))
			return NOTIFY_BAD;	/* stay on */
	}
	return NOTIFY_OK;
}

static int power_on(struct npu *n)
{
	int ret;

	STEP("power domains, status %x %x", readl(n->pd + 4), readl(n->pd + 0x84));
	ret = pm_runtime_resume_and_get(n->dev);
	if (ret)
		return ret;
	n->up |= NPU_UP_PD;
	if (!n->tz) {
		pm_runtime_put_sync(n->dev);
		n->up &= ~NPU_UP_PD;
		return -EIO;
	}
	n->up |= NPU_UP_TZPC;
	return 0;
}

static int set_khz(struct npu *n, u32 khz)
{
	int ret;

	if (khz == n->khz)
		return 0;
	STEP("clock %u kHz", khz);
	ret = clk_set_rate(n->clk[GATES], khz * 1000UL);
	if (!ret)
		n->khz = clk_get_rate(n->clk[GATES]) / 1000;
	return ret;
}

/* ---- Cortex-M7 */

/* "workaround to prevent TCU hang": automatic clock gating off while it runs, on again before it stops */
static void gating(struct npu *n, bool on)
{
	static const u32 r[] = { 0xf45ec, 0xf4dec, 0xf40ec, 0xf48ec, 0xf58ec, 0xf5cec, 0xfc0ec, 0xf50ec, 0xf54ec };
	int i, k;

	rmw(n->a[SFR0] + 0x30c0, 7, on ? 2 : 6);
	rmw(n->a[SFR1] + 0x307c, 7, on ? 2 : 6);
	for (i = 0; i < ARRAY_SIZE(r); i++)
		for (k = SFR0; k <= SFR1; k++) {
			writel(on ? 0x3f0003 : 0x3f0002, n->a[k] + r[i]);
			writel(on ? 0x10000000 : 0x200000, n->a[k] + r[i] + 4);
		}
}

static irqreturn_t npu_irq(int irq, void *p)
{
	struct npu *n = p;
	int k = irq == n->irq[1];
	u32 v = readl(n->a[MBOX] + GRP(3 + k, MSTS));

	if (!v)
		return IRQ_NONE;
	writel(v, n->a[MBOX] + GRP(3 + k, CLR));
	n->cnt[k]++;
	wake_up_interruptible(&n->wq);
	return IRQ_HANDLED;
}

static void m7_stop(struct npu *n)
{
	if (n->up & NPU_UP_IRQ) {
		disable_irq(n->irq[0]);		/* also waits for a running handler */
		disable_irq(n->irq[1]);
		n->up &= ~NPU_UP_IRQ;
	}
	if (n->up & NPU_UP_CPU) {
		gating(n, true);
		rmw(n->a[SFR0] + 0x800, 0, 0x30000000);
		rmw(n->a[SFR1] + 0x800, 0, 0x30000000);
		rmw(n->cpu + 0x20, 1, 0);
		rmw(n->cpu, 1, 0);
		n->up &= ~NPU_UP_CPU;
	}
	n->up &= ~NPU_UP_FW;
}

static int m7_boot(struct npu *n)
{
	const __le32 *src;
	u32 i, bad = 0;
	int ret;

	if (!(n->up & NPU_UP_TZPC) || stage < 3)
		return -ENXIO;
	if (n->up & NPU_UP_CPU)
		return -EALREADY;
	if (!n->fw) {
		ret = request_firmware(&n->fw, fw, n->dev);
		if (ret)
			return ret;
	}
	if (n->fw->size < 1024 || n->fw->size > HDR)
		return -EFBIG;

	STEP("clear both SRAMs, copy %zu bytes of firmware", n->fw->size);
	for (i = 0; i < NPU_TCU_SIZE; i += 4)
		writel_relaxed(0, n->a[TCU] + i);
	for (i = 0; i < NPU_IDP_SIZE; i += 4)
		writel_relaxed(0, n->a[IDP] + i);
	src = (const __le32 *)n->fw->data;
	for (i = 0; i < n->fw->size / 4; i++)
		writel_relaxed(le32_to_cpu(src[i]), n->a[TCU] + 4 * i);
	if (n->fw->size & 3) {
		u32 v = 0;

		memcpy(&v, src + i, n->fw->size & 3);
		writel_relaxed(v, n->a[TCU] + 4 * i);
	}
	for (i = 0; i < n->fw->size / 4; i++)
		bad += readl_relaxed(n->a[TCU] + 4 * i) != le32_to_cpu(src[i]);
	if (bad) {
		pr_err("npu: %u of %u words of firmware are wrong in SRAM\n", bad, i);
		return -EIO;
	}
	n->up |= NPU_UP_FW;

	STEP("release the Cortex-M7, configuration %x out %x", readl(n->cpu), readl(n->cpu + 0x20));
	memset(n->cnt, 0, sizeof(n->cnt));
	memset(n->seen, 0, sizeof(n->seen));
	n->up |= NPU_UP_CPU;
	writel(0x3f79f, n->a[SFR0] + 0x1040c);		/* SysTick runs from 26 MHz */
	rmw(n->a[SFR0] + 0x800, 0x30000000, 0);
	rmw(n->a[SFR1] + 0x800, 0x30000000, 0);
	rmw(n->cpu, 0, 1);
	rmw(n->cpu + 0x20, 0, 1);
	rmw(n->cpu + 0x20, 0, 2);
	gating(n, false);
	for (i = 3; i < 5; i++)
		writel(~0u, n->a[MBOX] + GRP(i, CLR));
	n->up |= NPU_UP_IRQ;
	enable_irq(n->irq[0]);
	enable_irq(n->irq[1]);
	return 0;
}

static void power_off(struct npu *n)
{
	int i;

	if (!(n->up & NPU_UP_PD))
		return;
	m7_stop(n);
	n->up &= ~(NPU_UP_PD | NPU_UP_TZPC);	/* the caller holds BUSY: no new mapping can appear */
	for (i = 0; n->mapping && i < AREAS; i++)
		unmap_mapping_range(n->mapping, area[i].off, area[i].size, 1);
	set_khz(n, KHZ_MIN);
	pm_runtime_put_sync(n->dev);
	STEP("off");
}

/* ---- user space */

static int npu_open(struct inode *i, struct file *f)
{
	if (test_and_set_bit_lock(OPEN, &npu.flags))
		return -EBUSY;
	npu.mapping = f->f_mapping;
	return nonseekable_open(i, f);
}

/* the memory a program shares with the NPU: once, and until it closes the device. With less than it asks for it gets
 * an error, and no other program is killed for it */
static int pool_take(struct npu *n, unsigned long bytes)
{
	size_t size = PAGE_ALIGN(bytes);
	void *pool;

	if (stage < 4)
		return -ENXIO;
	if (n->pool)
		return -EBUSY;
	if (!bytes || bytes > (unsigned long)clamp(pool_mb, 1, 1520) << 20)
		return -ERANGE;
	pool = dma_alloc_wc(n->dev, size, &n->pool_iova, GFP_KERNEL | __GFP_RETRY_MAYFAIL | __GFP_NOWARN);
	if (!pool)
		return -ENOMEM;
	n->pool_size = size;
	smp_store_release(&n->pool, pool);	/* npu_mmap() takes no lock */
	return 0;
}

static void pool_drop(struct npu *n)
{
	if (!n->pool)
		return;
	dma_free_wc(n->dev, n->pool_size, n->pool, n->pool_iova);
	n->pool = NULL;
	n->pool_size = 0;
	n->pool_iova = 0;
}

/* runs after the last mapping and the last call are gone, also when the user was killed */
static int npu_release(struct inode *i, struct file *f)
{
	power_off(&npu);
	pool_drop(&npu);		/* only now: without power nothing writes to it any more */
	npu.mapping = NULL;
	clear_bit_unlock(OPEN, &npu.flags);
	return 0;
}

static void __iomem *npu_reg(struct npu *n, u32 a)
{
	int i;

	if (a & 3 || !(n->up & NPU_UP_TZPC))
		return NULL;
	for (i = 0; i < AREAS; i++)
		if (a - area[i].phys < area[i].size)
			return n->a[i] + (a - area[i].phys);
	return NULL;
}

static int npu_wait(struct npu *n, struct npu_wait *w)
{
	unsigned long end = jiffies + msecs_to_jiffies(min(w->timeout_ms, 5000u)) + 1;
	void __iomem *p = npu_reg(n, w->addr);

	if (!p)
		return -ENXIO;
	for (;;) {
		w->last = readl(p);
		if ((w->last & w->mask) == w->value)
			return 0;
		if (time_after(jiffies, end))
			return -ETIMEDOUT;
		if (signal_pending(current))
			return -EINTR;
		usleep_range(200, 400);
	}
}

static long call(struct npu *n, unsigned int cmd, unsigned long arg)
{
	union { struct npu_info i; struct npu_wait w; struct npu_reg r; } u = {};
	void __user *p = (void __user *)arg;
	void __iomem *a;
	int i, ret;

	switch (cmd) {
	case NPU_IOC_INFO:
		u.i = (struct npu_info){
			.abi = NPU_ABI, .stage = stage, .up = n->up | NPU_UP_CLK, .khz = n->khz, .irq = { n->cnt[0], n->cnt[1] },
			.pmu = { readl(n->pd + 4), readl(n->pd + 0x84), readl(n->cpu), readl(n->cpu + 0x20) },
			.pool_iova = n->pool_iova, .pool_size = n->pool_size,
		};
		for (i = 0; n->up & NPU_UP_TZPC && i < 33; i++)
			u.i.hdr[i] = readl(n->a[TCU] + HDR + 4 * i);
		return copy_to_user(p, &u.i, sizeof(u.i)) ? -EFAULT : 0;

	case NPU_IOC_POWER:
		if (!arg) {
			power_off(n);
			return 0;
		}
		if (arg < KHZ_MIN || arg > KHZ_MAX)
			return -ERANGE;
		ret = n->up & NPU_UP_PD ? 0 : power_on(n);
		return ret ?: set_khz(n, arg);

	case NPU_IOC_BOOT:
		return m7_boot(n);

	case NPU_IOC_POOL:
		return pool_take(n, arg);

	case NPU_IOC_WAIT:
		if (copy_from_user(&u.w, p, sizeof(u.w)))
			return -EFAULT;
		ret = npu_wait(n, &u.w);
		return copy_to_user(p, &u.w, sizeof(u.w)) ? -EFAULT : ret;

	case NPU_IOC_SHUTDOWN:
		if (n->up & NPU_UP_TZPC)
			m7_stop(n);
		return 0;

	case NPU_IOC_PEEK:
	case NPU_IOC_POKE:
		if (copy_from_user(&u.r, p, sizeof(u.r)))
			return -EFAULT;
		a = npu_reg(n, u.r.addr);
		if (!a)
			return -ENXIO;
		if (cmd == NPU_IOC_POKE) {
			writel(u.r.val, a);
			return 0;
		}
		u.r.val = readl(a);
		return copy_to_user(p, &u.r, sizeof(u.r)) ? -EFAULT : 0;
	}
	return -ENOTTY;
}

static long npu_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	long ret;

	if (test_and_set_bit_lock(BUSY, &npu.flags))
		return -EBUSY;
	ret = call(&npu, cmd, arg);
	clear_bit_unlock(BUSY, &npu.flags);
	return ret;
}

/* only reached once the power is gone: power_off() removed the page table entries */
static vm_fault_t dead_fault(struct vm_fault *vmf)
{
	return VM_FAULT_SIGBUS;
}

static const struct vm_operations_struct reg_vm_ops = { .fault = dead_fault };

static int npu_mmap(struct file *f, struct vm_area_struct *vma)
{
	struct npu *n = &npu;
	void *pool = smp_load_acquire(&n->pool);
	u64 off = (u64)vma->vm_pgoff << PAGE_SHIFT, len = vma->vm_end - vma->vm_start;
	int i, ret = -EINVAL;

	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;
	if (off >= NPU_MAP_CACHED && off < area[TCU].off) {	/* the same pages through the CPU's caches: user space cleans and invalidates (dc cvac, dc civac) */
		off -= NPU_MAP_CACHED;
		if (!pool || off > n->pool_size || len > n->pool_size - off)
			return -ENXIO;
		vm_flags_set(vma, VM_DONTCOPY);
		for (ret = 0; len && !ret; len -= PAGE_SIZE, off += PAGE_SIZE)
			ret = remap_pfn_range(vma, vma->vm_end - len, vmalloc_to_pfn(pool + off), PAGE_SIZE, vma->vm_page_prot);
		return ret;
	}
	if (off < area[TCU].off)	/* stays mapped without power: it is ordinary memory */
		return pool ? dma_mmap_wc(n->dev, vma, pool, n->pool_iova, n->pool_size) : -ENXIO;
	bool gather = off >= NPU_MAP_IDP_WC && off < NPU_MAP_IDP_WC + NPU_IDP_SIZE;	/* the engines' SRAM as ordinary memory: writes are bundled */

	if (gather)
		off += NPU_MAP_IDP - NPU_MAP_IDP_WC;
	if (test_and_set_bit_lock(BUSY, &n->flags))
		return -EBUSY;
	for (i = 0; i < AREAS; i++)
		if (off >= area[i].off && off - area[i].off < area[i].size && len <= area[i].size - (off - area[i].off))
			break;
	if (i < AREAS) {
		ret = -ENXIO;
		if (n->up & NPU_UP_TZPC) {
			vm_flags_set(vma, VM_DONTCOPY);		/* a forked child gets no second set of entries */
			vma->vm_ops = &reg_vm_ops;
			ret = io_remap_pfn_range(vma, vma->vm_start, PHYS_PFN(area[i].phys + (off - area[i].off)), len,
						 gather ? pgprot_writecombine(vma->vm_page_prot) : pgprot_device(vma->vm_page_prot));
		}
	}
	clear_bit_unlock(BUSY, &n->flags);
	return ret;
}

static __poll_t npu_poll(struct file *f, poll_table *pt)
{
	poll_wait(f, &npu.wq, pt);
	return READ_ONCE(npu.cnt[0]) != npu.seen[0] || READ_ONCE(npu.cnt[1]) != npu.seen[1] ? EPOLLIN | EPOLLRDNORM : 0;
}

static ssize_t npu_read(struct file *f, char __user *buf, size_t len, loff_t *pos)
{
	struct npu_event e = { READ_ONCE(npu.cnt[0]), READ_ONCE(npu.cnt[1]) };

	if (len < sizeof(e))
		return -EINVAL;
	npu.seen[0] = e.response;
	npu.seen[1] = e.report;
	return copy_to_user(buf, &e, sizeof(e)) ? -EFAULT : sizeof(e);
}

static const struct file_operations npu_fops = {
	.owner = THIS_MODULE,
	.open = npu_open,
	.release = npu_release,
	.unlocked_ioctl = npu_ioctl,
	.mmap = npu_mmap,
	.poll = npu_poll,
	.read = npu_read,
};

/* ---- device */

static int npu_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct npu *n = &npu;
	int i, ret;

	if (!n->hook)
		return -ENODEV;
	n->dev = dev;
	init_waitqueue_head(&n->wq);
	for (i = 0; i < 2; i++) {
		n->irq[i] = platform_get_irq(pdev, i);
		if (n->irq[i] < 0)
			return n->irq[i];
		ret = devm_request_irq(dev, n->irq[i], npu_irq, IRQF_NO_AUTOEN, i ? "npu-report" : "npu-response", n);
		if (ret)
			return ret;
	}
	if (stage >= 4) {
		/* the firmware takes addresses from 0x80000000 to 0xdfffffff; they are handed out from the top */
		dev->bus_dma_limit = 0xdfffffff;
		ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
		if (ret)
			return ret;
	}
	pm_runtime_enable(dev);
	n->misc = (struct miscdevice){ .minor = MISC_DYNAMIC_MINOR, .name = "npu0", .fops = &npu_fops, .parent = dev };
	ret = misc_register(&n->misc);
	if (ret)
		goto err_rpm;
	pr_info("npu: ready, stage %d\n", stage);
	return 0;
err_rpm:
	pm_runtime_disable(dev);
	return ret;
}

/* the open file holds the module, so nobody uses the device here */
static void npu_remove(struct platform_device *pdev)
{
	struct npu *n = &npu;

	misc_deregister(&n->misc);
	power_off(n);
	pm_runtime_disable(n->dev);
	release_firmware(n->fw);
	n->fw = NULL;
}

static int npu_suspend(struct device *dev)
{
	power_off(&npu);	/* user space is frozen; its next access gets SIGBUS */
	return 0;
}

static void npu_shutdown(struct platform_device *pdev)
{
	int i;

	for (i = 0; i < 6000 && test_and_set_bit_lock(BUSY, &npu.flags); i++)
		usleep_range(1000, 1100);
	power_off(&npu);	/* BUSY stays set: nobody turns it on again */
}

/* The first device on the power domains owns the notifier: when the IOMMU's device is made, the domains go on and off once,
 * and a power-down without TrustZone's save and the bits of cmu_init() fails and leaves a block that hangs the phone later */
static int power_probe(struct platform_device *pdev)
{
	int ret;

	npu.nb.notifier_call = pd_event;
	ret = dev_pm_genpd_add_notifier(&pdev->dev, &npu.nb);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "power domain\n");
	/* attaching this device has already switched the domains on, before the notifier was there */
	pr_info("npu: power domain status %x %x\n", readl(npu.pd + 4), readl(npu.pd + 0x84));
	if (readl(npu.pd + 0x84) & 1) {
		ret = opened(&npu);
		if (ret)
			dev_pm_genpd_remove_notifier(&pdev->dev);
	}
	npu.hook = !ret;
	return ret;
}

/* on again for the detach: the save is done here, the domains go off after it */
static void power_remove(struct platform_device *pdev)
{
	npu.hook = false;
	dev_pm_genpd_remove_notifier(&pdev->dev);
	if (npu.tz)
		tzpc(&npu, false);
	npu.tz = false;
}

static const struct of_device_id power_match[] = { { .compatible = "samsung,exynos9820-npu-power" }, {} };
static struct platform_driver power_driver = {
	.probe = power_probe,
	.remove = power_remove,
	.driver = { .name = "exynos9820-npu-power", .of_match_table = power_match, .suppress_bind_attrs = true },
};

static const struct of_device_id npu_match[] = { { .compatible = "samsung,exynos9820-npu-direct" }, {} };
static DEFINE_SIMPLE_DEV_PM_OPS(npu_pm, npu_suspend, NULL);
static struct platform_driver npu_driver = {
	.probe = npu_probe,
	.remove = npu_remove,
	.shutdown = npu_shutdown,
	.driver = {
		.name = "exynos9820-npu",
		.of_match_table = npu_match,
		.pm = pm_sleep_ptr(&npu_pm),
		.suppress_bind_attrs = true,
	},
};

/* ---- the phone's device tree has no NPU and no IOMMU for it, so both nodes are made here */

static struct of_changeset cs, pw;

static u32 handle(struct device_node *np)
{
	struct device_node *other;
	u32 h;

	if (!np)
		return 0;
	for (h = 0x7000; !np->phandle; h++) {	/* nothing refers to it yet, so dtc gave it no number */
		other = of_find_node_by_phandle(h);
		if (!other)
			np->phandle = h;
		of_node_put(other);
	}
	return np->phandle;
}

static struct device_node *domain(const char *label)
{
	struct device_node *np;
	const char *s;

	for_each_compatible_node(np, NULL, "samsung,exynos9820-pd")
		if (!of_property_read_string(np, "label", &s) && !strcmp(s, label))
			return np;
	return NULL;
}

static int make_iommu(struct device_node *soc, u32 pd, u32 *mmu)
{
	static const u32 reg[] = { 0x17930000, 0x9000 }, irq[] = { 0, 447, 4 }, ver[] = { 7, 3 };
	struct device_node *np = of_get_child_by_name(soc, "iommu-npu");
	static struct of_changeset c;		/* stays: the IOMMU driver cannot be unbound */
	int ret;

	if (!np) {
		of_changeset_init(&c);
		np = of_changeset_create_node(&c, soc, "iommu-npu");
		ret = np ? 0 : -ENOMEM;
		ret = ret ?: of_changeset_add_prop_string(&c, np, "compatible", "samsung,exynos-sysmmu");
		ret = ret ?: of_changeset_add_prop_u32_array(&c, np, "reg", reg, 2);
		ret = ret ?: of_changeset_add_prop_u32_array(&c, np, "interrupts", irq, 3);
		ret = ret ?: of_changeset_add_prop_u32_array(&c, np, "samsung,sysmmu-version", ver, 2);
		ret = ret ?: of_changeset_add_prop_u32(&c, np, "#iommu-cells", 0);
		ret = ret ?: of_changeset_add_prop_u32(&c, np, "power-domains", pd);
		ret = ret ?: of_changeset_apply(&c);
		if (ret) {
			of_changeset_destroy(&c);
			return ret;
		}
	}
	*mmu = handle(np);
	return 0;
}

static int make_node(struct of_changeset *c, struct device_node *soc, const char *name, const char *compatible, u32 pd, u32 mmu)
{
	static const u32 reg[] = { NPU_SFR0_PHYS, NPU_SFR0_SIZE }, irq[] = { 0, 432, 4, 0, 433, 4 };
	struct device_node *np;
	int ret;

	STEP("node %s", name);
	of_changeset_init(c);
	np = of_changeset_create_node(c, soc, name);
	ret = np ? 0 : -ENOMEM;
	ret = ret ?: of_changeset_add_prop_string(c, np, "compatible", compatible);
	ret = ret ?: of_changeset_add_prop_u32(c, np, "power-domains", pd);
	if (c == &cs) {
		ret = ret ?: of_changeset_add_prop_u32_array(c, np, "reg", reg, 2);
		ret = ret ?: of_changeset_add_prop_u32_array(c, np, "interrupts", irq, 6);
	}
	if (mmu)
		ret = ret ?: of_changeset_add_prop_u32(c, np, "iommus", mmu);
	/* the kernel's own notifier turns the new node into a platform device, which probes at once */
	ret = ret ?: of_changeset_apply(c);
	if (ret)
		of_changeset_destroy(c);
	return ret;
}

/* The devices stay for good, only the drivers come and go: removing a device that has an IOMMU breaks the list of
 * device links in the kernel. A second load finds them and the drivers bind to them at registration. */
static int make_nodes(void)
{
	struct device_node *soc = of_find_node_by_path("/soc@0"), *np;
	u32 pd = handle(domain("NPU1")), mmu = 0;
	int ret;

	if (!soc || !pd)
		return -ENODEV;
	np = of_get_child_by_name(soc, "npu-direct");
	of_node_put(np);
	if (np)
		return 0;
	ret = make_node(&pw, soc, "npu-power", power_match[0].compatible, pd, 0);
	if (!ret && !npu.hook)
		ret = -EIO;
	if (!ret) {
		STEP("IOMMU node");
		ret = make_iommu(soc, pd, &mmu);
	}
	return ret ?: make_node(&cs, soc, "npu-direct", npu_match[0].compatible, pd, mmu);
}

static void put_clocks(int gates)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(ck); i++) {
		if (i < gates)
			clk_disable_unprepare(npu.clk[i]);
		if (!IS_ERR_OR_NULL(npu.clk[i]))
			clk_put(npu.clk[i]);
		npu.clk[i] = NULL;
	}
}

static int get_clocks(void)
{
	int i, ret = 0, on = 0;

	for (i = 0; !ret && i < ARRAY_SIZE(ck); i++) {
		struct of_phandle_args a = { .np = of_find_compatible_node(NULL, NULL, ck[i].of), .args_count = 1, .args = { ck[i].id } };

		npu.clk[i] = of_clk_get_from_provider(&a);
		of_node_put(a.np);
		ret = PTR_ERR_OR_ZERO(npu.clk[i]);
		if (ret)
			pr_err("npu: clock %s: %d\n", ck[i].name, ret);
		else
			pr_info("npu: clock %-13s = %s, %lu Hz\n", ck[i].name, __clk_get_name(npu.clk[i]), clk_get_rate(npu.clk[i]));
	}
	if (!ret && stage >= 2) {
		STEP("clock gates");
		for (; !ret && on < GATES; on += !ret)
			ret = clk_prepare_enable(npu.clk[on]);
	}
	if (ret)
		put_clocks(on);
	return ret;
}

static void unmap(void)
{
	int i;

	for (i = 0; i < AREAS; i++)
		iounmap(npu.a[i]);
	iounmap(npu.pd);
	iounmap(npu.cpu);
}

static int __init npu_init(void)
{
	int i, ret;

	if (!of_machine_is_compatible("samsung,exynos9820"))
		return -ENODEV;
	npu.khz = KHZ_MIN;
	npu.pd = ioremap(PMU_PD, 0x100);
	npu.cpu = ioremap(PMU_CPU, 0x100);
	ret = npu.pd && npu.cpu ? 0 : -ENOMEM;
	for (i = 0; i < AREAS; i++) {
		npu.a[i] = ioremap(area[i].phys, area[i].size);
		if (!npu.a[i])
			ret = -ENOMEM;
	}
	if (ret) {
		unmap();
		return ret;
	}
	STEP("read the power management unit");
	pr_info("npu: NPU0 %x/%x, NPU1 %x/%x, CPU %x, out %x\n", readl(npu.pd), readl(npu.pd + 4),
		readl(npu.pd + 0x80), readl(npu.pd + 0x84), readl(npu.cpu), readl(npu.cpu + 0x20));
	ret = get_clocks();
	if (!ret && stage < 2)
		return 0;
	if (!ret) {
		ret = platform_driver_register(&power_driver);
		if (!ret) {
			ret = platform_driver_register(&npu_driver);
			if (!ret) {
				ret = make_nodes();
				if (ret)
					platform_driver_unregister(&npu_driver);
			}
			if (ret)
				platform_driver_unregister(&power_driver);
		}
		if (ret)
			put_clocks(GATES);
	}
	if (ret)
		unmap();
	return ret;
}

/*
 * No module_exit(): the module stays until the phone restarts. Unloading once left the power domain without its
 * TrustZone hook and a lock held, after which nobody could log in any more.
 */
module_init(npu_init);
MODULE_DESCRIPTION("Exynos 9820 NPU: power, firmware, and windows for user space");
MODULE_LICENSE("GPL");
