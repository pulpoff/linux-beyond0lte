// SPDX-License-Identifier: GPL-2.0
/*
 * s10e_c2 - an experiment: the Exynos 9820's core power-down (C2) as a cpuidle state on a running phone.
 *
 * U-Boot's device tree has the three idle states, but "disabled", so cpuidle-psci registers WFI only and a
 * core that has nothing to do stays powered. This takes the kernel's WFI-only driver of each chosen CPU out and
 * registers the same states plus C2: cpu_pm_enter() (exynos-pmu arms the PMU for the core there), PSCI
 * CPU_SUSPEND with a power-down state, cpu_pm_exit(). Unloading puts the kernel's drivers back.
 *
 * Switch C2 off and on without unloading: /sys/devices/system/cpu/cpuN/cpuidle/state2/disable.
 */
#include <linux/cpu.h>
#include <linux/cpu_pm.h>
#include <linux/cpuidle.h>
#include <asm/cputype.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/sched/clock.h>
#include <linux/smp.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/percpu.h>
#include <linux/psci.h>
#include <linux/workqueue.h>

#define NCPU	8

static unsigned long cpus = 0xff;
module_param(cpus, ulong, 0444);
MODULE_PARM_DESC(cpus, "CPUs that get C2 (bit mask)");

static uint psci_state = 0x00010000;
module_param(psci_state, uint, 0444);
MODULE_PARM_DESC(psci_state, "PSCI power state of C2 (the device tree's arm,psci-suspend-param)");

/* little (A55), middle (A75), big (M4): entry + exit latency and the shortest stay worth it, in us: the
 * device tree's numbers, which are the stock kernel's */
static uint lat[3] = { 230, 340, 455 };
module_param_array(lat, uint, NULL, 0444);
static uint res[3] = { 2000, 2500, 3500 };
module_param_array(res, uint, NULL, 0444);

static bool start_off;
module_param(start_off, bool, 0444);
MODULE_PARM_DESC(start_off, "Register C2 switched off; switch it on with cpuN/cpuidle/state2/disable");

/* At most so many CPUs on their way down or down at once; one more waits in WFI. A test of whether the number
 * of cores that are down together is what matters. */
static int max_down = NCPU;
module_param(max_down, int, 0644);
static atomic_t down_now;
static unsigned long limited;

static bool s2idle;
module_param(s2idle, bool, 0444);
MODULE_PARM_DESC(s2idle, "C2 for suspend-to-idle too");

static int (*suspend_enter)(u32 state);		/* psci_cpu_suspend_enter() */
static struct cpuidle_driver drv[NCPU];
static struct cpuidle_driver *old[NCPU];
static bool mine[NCPU];

struct c2_count {
	unsigned long ok, early, veto, tries;
};

/* the first entries of every CPU go to the console at critical level: loglevel=3 lets only critical lines through to the
 * ramoops console, which outlives a reset, so a phone that dies says which core went down last */
static uint talk = 3;
module_param(talk, uint, 0644);
MODULE_PARM_DESC(talk, "Log the first entries of each CPU (0 = none)");
static DEFINE_PER_CPU(struct c2_count, c2_count);


/*
 * Who is where: 0 not in C2, 1 armed (cpu_pm_enter done), 2 in the firmware call. A timer on CPU0 looks every
 * 100 ms; a CPU that has been in the firmware call for over a second gets its power unit registers logged at
 * critical level (the ramoops console keeps that across the reset the hard-lockup panic ends in), then a kick
 * by IPI a second later, to see whether a second interrupt brings back a core that missed its wake-up.
 */
struct c2_track {
	u64 t_in;
	u32 phase;
	u32 told;
};
static struct c2_track track[NCPU];
static void __iomem *pmu, *intr, *mct, *gicd, *apm, *cl2sys;
static struct hrtimer mon, bomb, fast;
static bool guard_apm;
module_param(guard_apm, bool, 0444);
static unsigned long no_timer[NCPU], timer_due[NCPU], rearmed[NCPU];

/*
 * Who came back? The kernel takes a resuming core's identity from MPIDR_EL1; the GIC's banked ITARGETSR0 says which
 * CPU interface, so which physical core, is really executing. Counted and logged when they disagree.
 */
static u64 real_mpidr[NCPU];
static unsigned long swapped[NCPU];
static unsigned int swap_said;
static enum hrtimer_restart fast_fn(struct hrtimer *t);

/* A test of one suspicion: does an interrupt that arrives while a core is on its way down leave it stuck?
 * Every bomb_us (plus up to as much again, so the phase wanders) CPU0 sends an empty IPI to each CPU that has C2. */
static uint bomb_us;
module_param(bomb_us, uint, 0444);
MODULE_PARM_DESC(bomb_us, "Send IPIs to the C2 CPUs about every so many microseconds (0 = none)");
static call_single_data_t bomb_csd[NCPU];
static unsigned long bombs, bomb_rnd = 12345;
static call_single_data_t kick_csd[NCPU];
static const u16 cpu_base[NCPU] = { 0x1000, 0x1080, 0x1100, 0x1180, 0x1300, 0x1380, 0x1500, 0x1580 };

static void kick_fn(void *unused)
{
}

/*
 * Who writes a core's MCT timer: a kprobe on the driver's only write function keeps, per timer, the last writes of
 * its control, count and interrupt status registers with the CPU that made them and where from. A core found down
 * with a stopped timer gets its list logged; if no stop is in the list, no kernel code stopped it.
 */
#define NEV	14
struct mct_ev {
	u64 t;
	unsigned long lr;
	u32 val;
	u16 off;
	u16 by;
};
static struct mct_ev evring[NCPU][NEV];
static atomic_t evpos[NCPU];
static unsigned long stolen[NCPU];
static unsigned int stolen_said;

static int mctw_pre(struct kprobe *p, struct pt_regs *regs)
{
	unsigned long off = regs->regs[1];
	u32 r = off & 0xff;
	int t;

	if (off < 0x300 || off >= 0xb00 || (r != 0x20 && r != 0x30 && r != 0x08))
		return 0;
	t = (off - 0x300) >> 8;
	if (t < NCPU) {
		struct mct_ev *e = &evring[t][(unsigned int)atomic_inc_return(&evpos[t]) % NEV];

		e->t = local_clock();
		e->lr = regs->regs[30];
		e->val = regs->regs[0];
		e->off = r;
		e->by = raw_smp_processor_id();
		/* a core's timer stopped by another core: its interrupt went to the wrong core. What does the GIC say? */
		if (r == 0x20 && !(e->val & 3) && e->by != t) {
			unsigned int irq = 502 + t, w = irq / 32 * 4, bit = irq % 32;

			stolen[t]++;
			if (stolen_said++ < 6)
				pr_crit("s10e_c2: timer%d stopped by cpu%u (running on the core with GIC interface %02x, MPIDR %llx) from %pS | irq %u target %02x pending %u active %u | core%d STATUS %x INT_IN %x INT_EN %x phase %u, in the call %lld us\n",
					t, e->by, readl_relaxed(gicd + 0x800) & 0xff, read_cpuid_mpidr() & 0xffffff, (void *)e->lr, irq,
					readb_relaxed(gicd + 0x800 + irq),
					(readl_relaxed(gicd + 0x200 + w) >> bit) & 1, (readl_relaxed(gicd + 0x300 + w) >> bit) & 1,
					t, readl_relaxed(pmu + cpu_base[t] + 4), readl_relaxed(pmu + cpu_base[t] + 0x40),
					readl_relaxed(pmu + cpu_base[t] + 0x44), track[t].phase,
					div_s64((s64)(e->t - track[t].t_in), 1000));
		}
	}
	return 0;
}

static struct kprobe mctw_kp = {
	.symbol_name = "exynos4_mct_write",
	.pre_handler = mctw_pre,
};
static bool mctw_on;

static void dump_ring(int cpu)
{
	unsigned int pos = atomic_read(&evpos[cpu]), i;
	u64 now = local_clock();

	for (i = 1; i <= NEV; i++) {
		struct mct_ev *e = &evring[cpu][(pos + i) % NEV];

		if (!e->t)
			continue;
		pr_crit("s10e_c2: timer%d %s = %x by cpu%u, %lld us ago (went in %lld us ago), from %pS\n", cpu,
			e->off == 0x20 ? "TCON" : e->off == 0x30 ? "INT_CSTAT" : "ICNTB", e->val, e->by,
			div_s64((s64)(now - e->t), 1000), div_s64((s64)(now - track[cpu].t_in), 1000), (void *)e->lr);
	}
}

static void dump_cpu(int cpu, u64 ms, const char *what)
{
	char buf[600];
	int c, n = 0;

	/* every CPU that has C2: phase, tries/ok, and the power unit's STATUS, INT_IN and INT_EN of the core */
	for (c = 0; c < NCPU; c++) {
		struct c2_count *k = per_cpu_ptr(&c2_count, c);
		void __iomem *b = pmu + cpu_base[c];

		if (!mine[c])
			continue;
		n += scnprintf(buf + n, sizeof(buf) - n, " [%d ph%u %lu/%lu st%x in%x en%x inf%x nt%lu due%lu re%lu]", c,
			       track[c].phase, k->tries, k->ok, readl_relaxed(b + 4) & 0xf, readl_relaxed(b + 0x40),
			       readl_relaxed(b + 0x44), readl_relaxed(pmu + 0x860 + 4 * c), no_timer[c], timer_due[c],
			       rearmed[c]);
	}
	pr_crit("s10e_c2: cpu%d %s, %llu ms in the call |%s | GRP1 en %08x pend %08x GRP2 en %08x pend %08x | down %d\n",
		cpu, what, ms, buf, readl_relaxed(intr + 0x100), readl_relaxed(intr + 0x108),
		readl_relaxed(intr + 0x200), readl_relaxed(intr + 0x208), atomic_read(&down_now));
	{
		/* the core's own MCT timer (its wake-up in C2) and that timer's interrupt in the GIC distributor */
		void __iomem *l = mct + 0x300 + 0x100 * cpu;
		unsigned int irq = 502 + cpu, w = irq / 32 * 4, bit = irq % 32;

		pr_crit("s10e_c2: cpu%d timer: TCNTB %x TCNTO %x TCON %x INT_CSTAT %x INT_ENB %x | irq %u: enabled %u pending %u active %u target %02x\n",
			cpu, readl_relaxed(l), readl_relaxed(l + 4), readl_relaxed(l + 0x20), readl_relaxed(l + 0x30),
			readl_relaxed(l + 0x34), irq, (readl_relaxed(gicd + 0x100 + w) >> bit) & 1,
			(readl_relaxed(gicd + 0x200 + w) >> bit) & 1, (readl_relaxed(gicd + 0x300 + w) >> bit) & 1,
			readb_relaxed(gicd + 0x800 + irq));
	}
}


/* the power controller's view: its per-core state bytes, sequence status, current sequence, interrupt and mode words */
static void dump_apm(const char *when)
{
	void __iomem *d = apm + 0xc00;
	u32 w[8];
	int i;

	for (i = 0; i < 8; i++)
		w[i] = readl_relaxed(d + 0x1f8 + 0x10 * i);
	pr_crit("s10e_c2: controller %s: cpu_stat %08x %08x seq_stat %08x %08x cur_seq0 %08x %08x cur_seq1 %08x %08x | IRQ_stat %08x %08x IRQ_data %08x %08x | mode %08x %08x | CPUInm %08x %08x %08x %08x %08x %08x %08x %08x | INTREG %x %x %x %x %x %x %x %x\n",
		when, readl_relaxed(d + 0x08), readl_relaxed(d + 0x0c), readl_relaxed(d + 0x18), readl_relaxed(d + 0x1c),
		readl_relaxed(d + 0x28), readl_relaxed(d + 0x2c), readl_relaxed(d + 0x38), readl_relaxed(d + 0x3c),
		readl_relaxed(d + 0xb8), readl_relaxed(d + 0xbc), readl_relaxed(d + 0xc8), readl_relaxed(d + 0xcc),
		readl_relaxed(d + 0x1a8), readl_relaxed(d + 0x1ac),
		readl_relaxed(d + 0x1b8), readl_relaxed(d + 0x1bc), readl_relaxed(d + 0x1c8), readl_relaxed(d + 0x1cc),
		readl_relaxed(d + 0x1d8), readl_relaxed(d + 0x1dc), readl_relaxed(d + 0x1e8), readl_relaxed(d + 0x1ec),
		w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
}

static enum hrtimer_restart mon_fn(struct hrtimer *t)
{
	u64 now = local_clock();
	int cpu;

	for (cpu = 0; cpu < NCPU; cpu++) {
		struct c2_track *k = &track[cpu];
		u64 t_in, ms;

		if (READ_ONCE(k->phase) != 2)
			continue;
		t_in = READ_ONCE(k->t_in);
		if (now < t_in)		/* it went in after this timer read the clock */
			continue;
		ms = div_u64(now - t_in, NSEC_PER_MSEC);
		if (ms > 1000 && k->told == 0) {
			k->told = 1;
			dump_cpu(cpu, ms, "does not come back");
			dump_ring(cpu);
			dump_apm("now");
		} else if (ms > 2000 && k->told == 1) {
			k->told = 2;
			dump_cpu(cpu, ms, "gets an IPI now");
			smp_call_function_single_async(cpu, &kick_csd[cpu]);
		} else if (ms > 3000 && k->told == 2) {
			k->told = 3;
			dump_cpu(cpu, ms, "after the IPI");
			dump_apm("2 s later");
		}
	}
	hrtimer_forward_now(t, ms_to_ktime(100));
	return HRTIMER_RESTART;
}

static enum hrtimer_restart bomb_fn(struct hrtimer *t)
{
	int cpu;

	for (cpu = 1; cpu < NCPU; cpu++)
		if (mine[cpu] && !smp_call_function_single_async(cpu, &bomb_csd[cpu]))
			bombs++;
	bomb_rnd = bomb_rnd * 1103515245 + 12345;
	hrtimer_forward_now(t, ns_to_ktime((u64)(bomb_us + (bomb_rnd >> 16) % bomb_us) * NSEC_PER_USEC));
	return HRTIMER_RESTART;
}

static long mon_start(void *unused)
{
	if (bomb_us) {
		hrtimer_setup(&bomb, bomb_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED);
		hrtimer_start(&bomb, ms_to_ktime(500), HRTIMER_MODE_REL_PINNED);
	}
	hrtimer_setup(&mon, mon_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED);
	hrtimer_start(&mon, ms_to_ktime(100), HRTIMER_MODE_REL_PINNED);
	hrtimer_setup(&fast, fast_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED);
	if (guard_apm)		/* 500 wake-ups a second on CPU0: only when that guard is asked for */
		hrtimer_start(&fast, ms_to_ktime(2), HRTIMER_MODE_REL_PINNED);
	return 0;
}

/*
 * Two guards, each a test of a suspected cause (both can be switched off):
 *
 * guard_timer: a core must not go down while its own MCT timer, which is its wake-up in C2, is stopped. If it is,
 * the core stays up this time and the timer gets a minimal shot, so its interrupt runs the kernel's handler.
 *
 * guard_apm: a core that has asked for its power-down (armed, in WFI) but is still on a few milliseconds later was
 * overlooked by the power controller. CPU0 takes the request back and makes it again (INT_EN bit 3 off and on,
 * with the PMU's atomic bit writes), which raises a fresh event for the controller.
 */
static bool guard_timer;
module_param(guard_timer, bool, 0644);

#define MCT_L(cpu)	(mct + 0x300 + 0x100 * (cpu))

static void mct_write_wait(int cpu, u32 val, u32 off, u32 wbit)
{
	int i;

	writel_relaxed(val, MCT_L(cpu) + off);
	for (i = 0; i < 100000; i++)
		if (readl_relaxed(MCT_L(cpu) + 0x40) & wbit) {
			writel_relaxed(wbit, MCT_L(cpu) + 0x40);
			return;
		}
}

/* as exynos4_mct_tick_start() with the smallest count */
static void mct_shot(int cpu)
{
	mct_write_wait(cpu, BIT(31) | 0xf, 0x08, BIT(1));
	writel_relaxed(1, MCT_L(cpu) + 0x34);
	mct_write_wait(cpu, readl_relaxed(MCT_L(cpu) + 0x20) | 7, 0x20, BIT(3));
}

static enum hrtimer_restart fast_fn(struct hrtimer *t)
{
	u64 now = local_clock();
	int cpu;

	for (cpu = 1; cpu < NCPU; cpu++) {
		struct c2_track *k = &track[cpu];
		void __iomem *b = pmu + cpu_base[cpu];
		u64 t_in;

		if (!mine[cpu] || READ_ONCE(k->phase) != 2)
			continue;
		t_in = READ_ONCE(k->t_in);
		if (now < t_in || now - t_in < 3 * NSEC_PER_MSEC)
			continue;
		/* still on, in WFI, its request armed */
		if (!(readl_relaxed(b + 4) & 1) || (readl_relaxed(b + 0x40) & BIT(3)) ||
		    !(readl_relaxed(b + 0x44) & BIT(3)))
			continue;
		if (!READ_ONCE(guard_apm))
			continue;
		writel_relaxed(3, pmu + ((cpu_base[cpu] + 0x44) | 0x8000));
		writel_relaxed(3, pmu + ((cpu_base[cpu] + 0x44) | 0xc000));
		rearmed[cpu]++;
	}
	hrtimer_forward_now(t, ms_to_ktime(2));
	return HRTIMER_RESTART;
}

/*
 * One thing at a time for the power controller. A core asks for its power-down only when no other core's request is
 * still in the controller's hands: none armed, none asked and still on, none running again while the controller
 * still lists it as off, and no wake-up or power-down event pending in the interrupt generator. A test of what the
 * records show: the controller stuck in one core's power-down sequence while another core's wake-up was not done.
 */
static bool gate_on;
module_param(gate_on, bool, 0644);
static DEFINE_RAW_SPINLOCK(gate);
static unsigned long gated[NCPU];

static bool controller_busy(int self)
{
	int c;

	if (readl_relaxed(intr + 0x108) & 0xffff)	/* a wake-up asked for, not served yet */
		return true;
	if (readl_relaxed(intr + 0x208) & 0xff)		/* a power-down asked for, not served yet */
		return true;
	for (c = 0; c < NCPU; c++) {
		u32 on;

		if (c == self || !mine[c])
			continue;
		on = readl_relaxed(pmu + cpu_base[c] + 4) & 1;
		switch (READ_ONCE(track[c].phase)) {
		case 1:		/* armed, about to ask */
			return true;
		case 2:		/* asked and still on, or on again and not back in the kernel yet */
			if (on)
				return true;
			break;
		default:	/* running, but the controller has not finished its wake-up */
			if (!on)
				return true;
		}
	}
	return false;
}

/*
 * The levels above C2, as Samsung's exynos-cpupm and flexpmu tables have them; for trying, each behind "deeper".
 *
 * Cluster power-down (CPD): the last core of a power cluster (CPUs 0 to 5, or 6 and 7) goes down while all its
 * siblings are down and every one of them has at least deep_us left until its own timer. It says so with the hint
 * CPD in its CPU_INFORM and the cluster level in the PSCI state (0x01000000); the firmware takes the cluster down
 * with it. Whichever core of the cluster is back first does what stock does for the cluster on the way up.
 *
 * System idle (SICD): the same, for the last core of all, a core of the first cluster: hint SICD, wake-up masks as
 * stock's device tree has them, CP_INT_EN bit 6, the idle-IP masks (which nothing on mainline keeps, so all are
 * masked: only try this with the phone at rest), PSCI state id 1. The power controller counts its system idles
 * itself (apcntSI, mifcntSI in its status words): that count going up is the proof that one happened.
 *
 * deeper: 0 none, 1 CPD for the big cluster, 2 CPD for both, 3 SICD as well.
 */
static int deeper;
module_param(deeper, int, 0644);
static uint deep_us = 10000;
module_param(deep_us, uint, 0644);

enum { DEEP_CPD = 1, DEEP_SICD = 2 };
static int (*arch_cpu_suspend)(unsigned long arg, int (*fn)(unsigned long));
static struct psci_operations *kpsci;
static unsigned long resume_pa;
static bool cluster_down[2], sicd_down;
static u32 sicd_saved[7];
static unsigned long n_cpd[2], n_cpd_early[2], n_sicd, n_sicd_early;

#define HINT_CPD	2
#define HINT_SICD	3
#define PSCI_CLUSTER	0x01000000
#define PSCI_SYS_IDLE	0x00000001

static int deep_finisher(unsigned long state)
{
	return kpsci->cpu_suspend(state, resume_pa);
}

/* how long until this core's own timer, its wake-up in C2: the MCT interrupt counter, 13 counts a microsecond */
static u64 timer_left_us(int cpu)
{
	if (readl_relaxed(MCT_L(cpu) + 0x30) & 1)
		return 0;			/* it has fired */
	if (!(readl_relaxed(MCT_L(cpu) + 0x20) & 3))
		return U64_MAX;			/* no timer: it sleeps until something else wakes it */
	return div_u64(readl_relaxed(MCT_L(cpu) + 0x0c), 13);
}

/* all other cores of first..last are down, stay down long enough, and no wake-up is asked for any of them */
static bool all_down(int self, int first, int last)
{
	int c;

	for (c = first; c <= last; c++) {
		if (c == self)
			continue;
		if (!cpu_online(c))
			continue;		/* a core taken offline is off */
		if (!mine[c] || READ_ONCE(track[c].phase) != 2)
			return false;
		if (readl_relaxed(pmu + cpu_base[c] + 4) & 1)
			return false;
		if (readl_relaxed(intr + 0x108) & (BIT(c) | BIT(c + 8)))
			return false;
		if (timer_left_us(c) < deep_us)
			return false;
	}
	return true;
}

/* called with gate held, on the core that is about to ask for its power-down */
static int deep_mode(int cpu)
{
	int cl = cpu >= 6, mode = 0;

	if (!deeper || timer_left_us(cpu) < deep_us)
		return 0;
	if (cl ? !all_down(cpu, 6, 7) : (deeper < 2 || !all_down(cpu, 0, 5)))
		return 0;
	mode = DEEP_CPD;
	if (deeper >= 3 && !cl && all_down(cpu, 6, 7) && !sicd_down)
		mode |= DEEP_SICD;
	return mode;
}

static void deep_prepare(int cpu, int mode)
{
	int i;

	if (mode & DEEP_SICD) {
		sicd_saved[0] = readl_relaxed(pmu + 0x3944);
		sicd_saved[1] = readl_relaxed(pmu + 0x3964);
		sicd_saved[2] = readl_relaxed(pmu + 0x3044);
		for (i = 0; i < 4; i++) {
			sicd_saved[3 + i] = readl_relaxed(pmu + 0x3f0 + 4 * i);
			writel_relaxed(~0u, pmu + 0x3f0 + 4 * i);
		}
		writel_relaxed(0x7ff81fff, pmu + 0x3944);
		writel_relaxed(0, pmu + 0x3964);
		writel_relaxed(HINT_SICD, pmu + 0x860 + 4 * cpu);
		writel_relaxed(6, pmu + (0x3044 | 0xc000));
		sicd_down = true;
		n_sicd++;
	} else {
		writel_relaxed(HINT_CPD, pmu + 0x860 + 4 * cpu);
	}
	cluster_down[cpu >= 6] = true;
	n_cpd[cpu >= 6]++;
}

static void clear_pend(u32 grp, u32 mask)
{
	writel_relaxed(readl_relaxed(intr + grp * 0x100 + 8) & mask, intr + grp * 0x100 + 0xc);
}

/* called with gate held by every core that comes back: the first one back undoes what is still standing */
static void deep_undo(int cpu, int mode, bool early)
{
	int i, cl = cpu >= 6;

	if (sicd_down) {
		if (!(sicd_saved[2] & BIT(6)))
			writel_relaxed(6, pmu + (0x3044 | 0x8000));
		writel_relaxed(sicd_saved[0], pmu + 0x3944);
		writel_relaxed(sicd_saved[1], pmu + 0x3964);
		clear_pend(26, BIT(6));
		clear_pend(27, ~0u);
		clear_pend(31, ~0u);
		if (early && (mode & DEEP_SICD)) {
			writel_relaxed(readl_relaxed(pmu + 0x3a10) & ~BIT(14), pmu + 0x3a10);
			clear_pend(4, BIT(0));
			n_sicd_early++;
		}
		for (i = 0; i < 4; i++)
			writel_relaxed(sicd_saved[3 + i], pmu + 0x3f0 + 4 * i);
		sicd_down = false;
	}
	if (cluster_down[cl]) {
		if (cl)		/* stock's cluster2_on: the bus components' dynamic clock gating of CPUCL2 */
			writel_relaxed(~0u, cl2sys + 0x104);
		cluster_down[cl] = false;
		if (early && (mode & DEEP_CPD))
			n_cpd_early[cl]++;
	}
}

static __cpuidle int c2_enter(struct cpuidle_device *dev, struct cpuidle_driver *d, int idx)
{
	struct c2_track *k = &track[dev->cpu];
	int ret, mode = 0;

	{
		u32 tcon = readl_relaxed(MCT_L(dev->cpu) + 0x20);

		if (readl_relaxed(MCT_L(dev->cpu) + 0x30) & 1)
			timer_due[dev->cpu]++;
		if (!(tcon & 3)) {
			no_timer[dev->cpu]++;
			if (READ_ONCE(guard_timer)) {
				mct_shot(dev->cpu);
				return -1;
			}
		}
	}
	if (atomic_inc_return(&down_now) > READ_ONCE(max_down)) {
		atomic_dec(&down_now);
		limited++;
		return -1;
	}
	raw_spin_lock(&gate);
	if (READ_ONCE(gate_on) && controller_busy(dev->cpu)) {
		raw_spin_unlock(&gate);
		atomic_dec(&down_now);
		gated[dev->cpu]++;
		return -1;
	}
	WRITE_ONCE(k->phase, 1);
	raw_spin_unlock(&gate);
	/* exynos-pmu says no during a hotplug, a reboot and a system suspend */
	if (cpu_pm_enter()) {
		WRITE_ONCE(k->phase, 0);
		atomic_dec(&down_now);
		__this_cpu_inc(c2_count.veto);
		return -1;
	}
	if (__this_cpu_inc_return(c2_count.tries) <= talk)
		pr_crit("s10e_c2: cpu%d down (try %lu)\n", dev->cpu, __this_cpu_read(c2_count.tries));
	if (READ_ONCE(deeper)) {
		raw_spin_lock(&gate);
		mode = deep_mode(dev->cpu);
		if (mode)
			deep_prepare(dev->cpu, mode);
		raw_spin_unlock(&gate);
	}
	WRITE_ONCE(k->t_in, local_clock());
	WRITE_ONCE(k->phase, 2);
	if (mode)
		ret = arch_cpu_suspend(((mode & DEEP_CPD) ? PSCI_CLUSTER : 0) | ((mode & DEEP_SICD) ? PSCI_SYS_IDLE : 0),
				       deep_finisher);
	else
		ret = suspend_enter(psci_state);
	if (READ_ONCE(deeper)) {
		raw_spin_lock(&gate);
		deep_undo(dev->cpu, mode, ret != 0);
		raw_spin_unlock(&gate);
	}
	{
		u32 iface = readl_relaxed(gicd + 0x800) & 0xff;
		u64 mpidr = read_cpuid_mpidr() & MPIDR_HWID_BITMASK;

		if (iface != BIT(dev->cpu) || mpidr != real_mpidr[dev->cpu]) {
			swapped[dev->cpu]++;
			if (swap_said++ < 8)
				pr_crit("s10e_c2: WRONG CORE: the kernel's cpu%d (smp_processor_id %d) is running on the core with GIC interface %02x, MPIDR %llx, ret %d, try %lu\n",
					dev->cpu, raw_smp_processor_id(), iface, mpidr, ret, __this_cpu_read(c2_count.tries));
		}
	}
	WRITE_ONCE(k->phase, 0);
	if (k->told) {
		pr_crit("s10e_c2: cpu%d came back after all, %d (told %u)\n", dev->cpu, ret, k->told);
		k->told = 0;
	}
	cpu_pm_exit();
	atomic_dec(&down_now);
	if (__this_cpu_read(c2_count.tries) <= talk)
		pr_crit("s10e_c2: cpu%d back, %d\n", dev->cpu, ret);
	if (ret) {
		/* the firmware came back without taking the core down: something was pending */
		__this_cpu_inc(c2_count.early);
		return -1;
	}
	__this_cpu_inc(c2_count.ok);
	return idx;
}

static __cpuidle int c2_enter_s2idle(struct cpuidle_device *dev, struct cpuidle_driver *d, int idx)
{
	c2_enter(dev, d, idx);
	return 0;
}

static int count_get(char *buf, const struct kernel_param *kp)
{
	int cpu, n = 0;

	for_each_possible_cpu(cpu) {
		struct c2_count *c = per_cpu_ptr(&c2_count, cpu);

		n += sysfs_emit_at(buf, n, "cpu%d %s tries %lu ok %lu early %lu veto %lu | timer stopped %lu, timer due %lu, asked again %lu, waited %lu\n", cpu,
				   cpu < NCPU && mine[cpu] ? "c2" : "--", c->tries, c->ok, c->early, c->veto,
				   cpu < NCPU ? no_timer[cpu] : 0, cpu < NCPU ? timer_due[cpu] : 0, cpu < NCPU ? rearmed[cpu] : 0,
				   cpu < NCPU ? gated[cpu] : 0);
	}
	n += sysfs_emit_at(buf, n, "ipis sent %lu, held back by max_down %lu, down now %d\n", bombs, limited, atomic_read(&down_now));
	n += sysfs_emit_at(buf, n, "deeper %d: cluster 0-5 down %lu (early %lu), big cluster down %lu (early %lu), system idle %lu (early %lu); the controller counts: AP system idles %u, MIF system idles %u, MIF held by %02x\n",
			   deeper, n_cpd[0], n_cpd_early[0], n_cpd[1], n_cpd_early[1], n_sicd, n_sicd_early,
			   apm ? readl_relaxed(apm + 0xc00 + 0x18c) : 0, apm ? readl_relaxed(apm + 0xc00 + 0x19c) : 0,
			   apm ? (readl_relaxed(apm + 0xc00 + 0xac) >> 16) & 0xff : 0);
	n += sysfs_emit_at(buf, n, "came back as the wrong core: %lu %lu %lu %lu %lu %lu %lu %lu\n", swapped[0], swapped[1], swapped[2], swapped[3], swapped[4], swapped[5], swapped[6], swapped[7]);
	n += sysfs_emit_at(buf, n, "timers stopped by another core: %lu %lu %lu %lu %lu %lu %lu %lu\n", stolen[0], stolen[1], stolen[2], stolen[3], stolen[4], stolen[5], stolen[6], stolen[7]);
	return n;
}

static const struct kernel_param_ops count_ops = {
	.get = count_get,
};
module_param_cb(count, &count_ops, NULL, 0444);

static unsigned long lookup(const char *name)
{
	static unsigned long (*kln)(const char *name);

	if (!kln) {
		struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };

		if (register_kprobe(&kp))
			return 0;
		kln = (void *)kp.addr;
		unregister_kprobe(&kp);
	}
	return kln(name);
}


/*
 * The cause, and its repair on a running kernel.
 *
 * arm64 keeps the context of a CPU that powers down in sleep_save_stash[], indexed by a hash of MPIDR_EL1, and the
 * resuming core finds its context again by the same hash (sleep.S). The hash is built from cpu_logical_map(), so
 * from the device tree's cpu "reg" values. On this phone those are the numbers Samsung's PSCI wants (0, 1, 2, 3, 4,
 * 5, 0x100, 0x101), not what the cores read in MPIDR_EL1 (0x000, 0x100, 0x200, 0x300, ...). Hashed with the mask of
 * the first set, the real values of CPUs 0, 2 and 4 fall on one slot and those of 1, 3 and 5 on another: two of
 * them down together, and the one that wakes first takes the other's context.
 *
 * fix_hash builds the hash from the MPIDR_EL1 each core really has (as smp_build_mpidr_hash() does from the logical
 * map) and writes it over the kernel's, while no CPU is down. It fits the table the kernel allocated or is refused.
 */
struct mpidr_hash_copy {
	u64 mask;
	u32 shift_aff[4];
	u32 bits;
};
static bool fix_hash = true;
module_param(fix_hash, bool, 0444);
static struct mpidr_hash_copy *khash, hash_old;
static bool hash_fixed;

static long read_mpidr(void *arg)
{
	*(u64 *)arg = read_cpuid_mpidr() & MPIDR_HWID_BITMASK;
	return 0;
}

static u32 hash_of(const struct mpidr_hash_copy *h, u64 mpidr)
{
	u64 m = mpidr & h->mask;

	return ((m & 0xff) >> h->shift_aff[0]) | ((m & 0xff00) >> h->shift_aff[1]) |
	       ((m & 0xff0000) >> h->shift_aff[2]) | ((m & 0xff00000000ULL) >> h->shift_aff[3]);
}

static int hash_repair(void)
{
	struct mpidr_hash_copy n = {};
	u32 fs[4], bits[4], i, ls, aff, seen = 0;
	int cpu;

	khash = (void *)lookup("mpidr_hash");
	if (!khash)
		return -ENOENT;
	for_each_online_cpu(cpu)
		if (cpu < NCPU)
			work_on_cpu(cpu, read_mpidr, &real_mpidr[cpu]);
	pr_info("s10e_c2: MPIDR_EL1 of the cores: %llx %llx %llx %llx %llx %llx %llx %llx; the kernel's hash: mask %llx shifts %u %u %u %u, %u bits\n",
		real_mpidr[0], real_mpidr[1], real_mpidr[2], real_mpidr[3], real_mpidr[4], real_mpidr[5], real_mpidr[6],
		real_mpidr[7], khash->mask, khash->shift_aff[0], khash->shift_aff[1], khash->shift_aff[2],
		khash->shift_aff[3], khash->bits);
	for (cpu = 0; cpu < NCPU; cpu++)
		pr_info("s10e_c2: cpu%d: slot %u with the kernel's hash\n", cpu, hash_of(khash, real_mpidr[cpu]));
	if (!fix_hash)
		return 0;

	for (cpu = 1; cpu < NCPU; cpu++)
		n.mask |= real_mpidr[cpu] ^ real_mpidr[0];
	for (i = 0; i < 4; i++) {
		aff = i < 3 ? (n.mask >> (8 * i)) & 0xff : (n.mask >> 32) & 0xff;
		ls = fls(aff);
		fs[i] = aff ? ffs(aff) - 1 : 0;
		bits[i] = ls - fs[i];
	}
	n.shift_aff[0] = 0 + fs[0];
	n.shift_aff[1] = 8 + fs[1] - bits[0];
	n.shift_aff[2] = 16 + fs[2] - (bits[1] + bits[0]);
	n.shift_aff[3] = 32 + fs[3] - (bits[2] + bits[1] + bits[0]);
	n.bits = bits[3] + bits[2] + bits[1] + bits[0];
	if (n.bits > khash->bits) {
		pr_err("s10e_c2: the repaired hash needs %u bits, the kernel's table has %u\n", n.bits, khash->bits);
		return -ENOSPC;
	}
	/* cpu1 and cpu6 read the same MPIDR_EL1 but for the MT bit, which the hash cannot use: only CPUs that get C2
	 * here have to be apart (Samsung's kernel shifts an MT core's MPIDR by one level in sleep.S instead) */
	for (cpu = 0; cpu < NCPU; cpu++) {
		u32 h = hash_of(&n, real_mpidr[cpu]);

		if (!(cpus & BIT(cpu)))
			continue;
		if (h >= (1u << khash->bits) || (seen & BIT(h))) {
			pr_err("s10e_c2: the repaired hash collides at cpu%d (slot %u)\n", cpu, h);
			return -EINVAL;
		}
		seen |= BIT(h);
	}
	hash_old = *khash;
	n.bits = khash->bits;		/* the table keeps its size */
	*khash = n;
	hash_fixed = true;
	pr_info("s10e_c2: hash repaired: mask %llx shifts %u %u %u %u; slots %u %u %u %u %u %u %u %u\n", n.mask,
		n.shift_aff[0], n.shift_aff[1], n.shift_aff[2], n.shift_aff[3], hash_of(&n, real_mpidr[0]),
		hash_of(&n, real_mpidr[1]), hash_of(&n, real_mpidr[2]), hash_of(&n, real_mpidr[3]),
		hash_of(&n, real_mpidr[4]), hash_of(&n, real_mpidr[5]), hash_of(&n, real_mpidr[6]),
		hash_of(&n, real_mpidr[7]));
	return 0;
}

/* cpuidle_get_driver() answers for the CPU it runs on */
static long get_drv(void *arg)
{
	*(struct cpuidle_driver **)arg = cpuidle_get_driver();
	return 0;
}

static void put_back(void)
{
	int cpu;

	for (cpu = 0; cpu < NCPU; cpu++) {
		if (!mine[cpu])
			continue;
		cpuidle_unregister(&drv[cpu]);
		mine[cpu] = false;
		if (cpuidle_register(old[cpu], NULL))
			pr_err("s10e_c2: cpu%d: the kernel's driver did not go back\n", cpu);
	}
}

static int __init c2_init(void)
{
	int cpu, ret;

	suspend_enter = (void *)lookup("psci_cpu_suspend_enter");
	if (!suspend_enter)
		return -ENOENT;
	arch_cpu_suspend = (void *)lookup("cpu_suspend");
	kpsci = (void *)lookup("psci_ops");
	resume_pa = lookup("cpu_resume");
	if (!arch_cpu_suspend || !kpsci || !resume_pa)
		return -ENOENT;
	resume_pa = __pa_symbol(resume_pa);
	pmu = ioremap(0x15860000, 0x10000);	/* with the atomic set and clear aliases at 0xc000 and 0x8000 */
	intr = ioremap(0x15870000, 0x2000);	/* groups 26, 27 and 31 lie past the first page */
	cl2sys = ioremap(0x1d100000, 0x1000);
	mct = ioremap(0x10040000, 0x1000);
	gicd = ioremap(0x10101000, 0x1000);
	apm = ioremap(0x0204b000, 0x1000);	/* the power controller's own status words (flexpmu-dbg at 0xc00) */
	if (!pmu || !intr || !mct || !gicd || !apm || !cl2sys)
		return -ENOMEM;
	for (cpu = 0; cpu < NCPU; cpu++)
		INIT_CSD(&kick_csd[cpu], kick_fn, NULL);
	for (cpu = 0; cpu < NCPU; cpu++)
		INIT_CSD(&bomb_csd[cpu], kick_fn, NULL);
	ret = hash_repair();
	if (ret)
		return ret;
	mctw_on = !register_kprobe(&mctw_kp);
	work_on_cpu(0, mon_start, NULL);

	for_each_online_cpu(cpu) {
		struct cpuidle_driver *d;
		struct cpuidle_state *s;
		int cl = cpu < 4 ? 0 : cpu < 6 ? 1 : 2;

		if (cpu >= NCPU || !(cpus & BIT(cpu)))
			continue;
		ret = work_on_cpu(cpu, get_drv, &old[cpu]);
		if (ret || !old[cpu] || old[cpu]->state_count != 2) {
			pr_err("s10e_c2: cpu%d: not the WFI-only driver (%d states)\n", cpu,
			       old[cpu] ? old[cpu]->state_count : -1);
			ret = -ENODEV;
			goto fail;
		}

		d = &drv[cpu];
		d->name = "s10e_c2";
		/* no owner: cpuidle would hold the module while a device is registered, and unloading is how
		 * the kernel's drivers come back */
		d->owner = NULL;
		d->cpumask = (struct cpumask *)cpumask_of(cpu);
		d->states[0] = old[cpu]->states[0];
		d->states[1] = old[cpu]->states[1];
		s = &d->states[2];
		strscpy(s->name, "c2");
		strscpy(s->desc, "core power-down (PSCI)");
		s->exit_latency = lat[cl];
		s->exit_latency_ns = 0;
		s->target_residency = res[cl];
		s->target_residency_ns = 0;
		s->power_usage = 0;
		s->flags = CPUIDLE_FLAG_RCU_IDLE | CPUIDLE_FLAG_TIMER_STOP | (start_off ? CPUIDLE_FLAG_OFF : 0);
		s->enter = c2_enter;
		if (s2idle)
			s->enter_s2idle = c2_enter_s2idle;
		d->state_count = 3;

		cpuidle_unregister(old[cpu]);
		ret = cpuidle_register(d, NULL);
		if (ret) {
			pr_err("s10e_c2: cpu%d: %d\n", cpu, ret);
			if (cpuidle_register(old[cpu], NULL))
				pr_err("s10e_c2: cpu%d: the kernel's driver did not go back\n", cpu);
			goto fail;
		}
		mine[cpu] = true;
	}
	pr_info("s10e_c2: C2 (PSCI %#x) on CPUs %#lx%s\n", psci_state, cpus, s2idle ? ", s2idle too" : "");
	return 0;
fail:
	put_back();
	hrtimer_cancel(&mon);
	hrtimer_cancel(&fast);
	if (mctw_on)
		unregister_kprobe(&mctw_kp);
	return ret;
}

static void __exit c2_exit(void)
{
	if (bomb_us)
		hrtimer_cancel(&bomb);
	put_back();
	hrtimer_cancel(&mon);
	hrtimer_cancel(&fast);
	if (mctw_on)
		unregister_kprobe(&mctw_kp);
	if (hash_fixed)
		*khash = hash_old;
	iounmap(pmu);
	iounmap(intr);
}

module_init(c2_init);
module_exit(c2_exit);
MODULE_DESCRIPTION("Experiment: PSCI core power-down as a cpuidle state on the Galaxy S10e");
MODULE_LICENSE("GPL");
