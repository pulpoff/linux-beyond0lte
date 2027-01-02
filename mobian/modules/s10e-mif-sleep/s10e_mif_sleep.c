// SPDX-License-Identifier: GPL-2.0
/*
 * s10e_mif_sleep - MIF (DRAM) at its lowest level while the Exynos 9820 sleeps,
 * and at a low one while the phone is awake with nothing to do.
 *
 * s2idle keeps the DRAM controller where mainline put it at boot, 2093 MHz:
 * the meter reads ~130 mW on buck1m there against ~22 mW at 421 MHz, and the
 * DRAM I/O rail (ldo4m) drops ~19 mA too, on a sleep that draws ~1 W in all.
 * Nothing scans out or computes while asleep (s10e-sleepd sleeps only with
 * the screen saver up), so ask ACPM for sleep_mhz just before the tasks
 * freeze and give the old rate back once they run again.
 *
 * Awake, nothing in mainline ever lowers it either. When all CPU clusters have
 * run at their lowest frequency for rest_hold ms, ask for rest_mhz. The first
 * cluster that is about to go faster brings the boot rate back before it does.
 * At rest that saves about 130 mW of 1.8 W; 421 MHz saves no more than 676,
 * and leaves half the bandwidth.
 */
#include <linux/clk.h>
#include <linux/cpufreq.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

#define MHZ		1000000UL
#define ACPM_MIF	0

static unsigned int sleep_mhz = 421;
module_param(sleep_mhz, uint, 0644);
MODULE_PARM_DESC(sleep_mhz, "MIF while asleep, in MHz (0 = leave it alone)");

static unsigned int rest_mhz = 676;
module_param(rest_mhz, uint, 0644);
MODULE_PARM_DESC(rest_mhz, "MIF while awake and idle, in MHz (0 = leave it alone)");

static unsigned int rest_hold = 5;
module_param(rest_hold, uint, 0644);
MODULE_PARM_DESC(rest_hold, "All CPUs at their lowest frequency for this long, in ms, before MIF goes down");

static unsigned long nr_sleeps, nr_failed;
static unsigned long nr_rests, rest_ms, up_us_max;
static ktime_t rest_since;

static int stats_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%lu sleeps at low MIF, %lu failed; awake: %lu rests, %lu ms in all, back up in %lu us at most\n",
			  nr_sleeps, nr_failed, nr_rests, rest_ms, up_us_max);
}

static const struct kernel_param_ops stats_ops = {
	.get = stats_get,
};
module_param_cb(stats, &stats_ops, NULL, 0444);

static struct clk *mif;
static unsigned long awake_rate;	/* to give back, 0 = nothing was changed */

static unsigned long full_rate;		/* as mainline leaves it at boot */
static unsigned long busy;		/* one bit per cluster, by its first CPU: faster than its lowest */
static atomic_t resting;		/* MIF is at rest_mhz, or about to be */
static bool asleep;

static void mif_up(void)
{
	ktime_t t = ktime_get();
	unsigned long us;

	if (atomic_xchg(&resting, 0) != 1)
		return;
	if (clk_set_rate(mif, full_rate))
		nr_failed++;
	us = ktime_us_delta(ktime_get(), t);
	if (us > up_us_max)
		up_us_max = us;
	rest_ms += ktime_ms_delta(t, rest_since);
}

/*
 * Without a lock: a cluster that speeds up sets its bit and then looks at
 * "resting", this sets "resting" and then looks at the bits. One of the two
 * always sees the other, and a rate that was lowered too late is undone here.
 */
static void mif_rest_fn(struct work_struct *work)
{
	unsigned int mhz = READ_ONCE(rest_mhz);

	if (!mhz || mhz * MHZ >= full_rate || READ_ONCE(asleep) || READ_ONCE(busy))
		return;
	if (atomic_cmpxchg(&resting, 0, 1))
		return;
	rest_since = ktime_get();
	smp_mb();	/* pairs with the one in mif_cpufreq() */
	if (!READ_ONCE(busy)) {
		if (clk_set_rate(mif, mhz * MHZ))
			nr_failed++;
		else
			nr_rests++;
	}
	if (READ_ONCE(busy)) {
		atomic_set(&resting, 1);
		mif_up();
	}
}
static DECLARE_DELAYED_WORK(rest_work, mif_rest_fn);

static int mif_cpufreq(struct notifier_block *nb, unsigned long event, void *data)
{
	struct cpufreq_freqs *f = data;
	unsigned int cpu = f->policy->cpu;

	if (event == CPUFREQ_PRECHANGE && f->new > f->policy->cpuinfo.min_freq) {
		set_bit(cpu, &busy);
		smp_mb();	/* pairs with the one in mif_rest_fn() */
		if (atomic_read(&resting))
			mif_up();
	} else if (event == CPUFREQ_POSTCHANGE && f->new <= f->policy->cpuinfo.min_freq) {
		clear_bit(cpu, &busy);
		if (!READ_ONCE(busy) && !READ_ONCE(asleep))
			mod_delayed_work(system_freezable_wq, &rest_work,
					 msecs_to_jiffies(READ_ONCE(rest_hold)));
	}
	return NOTIFY_OK;
}

static struct notifier_block mif_cpufreq_nb = {
	.notifier_call = mif_cpufreq,
};

static int mif_sleep_pm(struct notifier_block *nb, unsigned long event, void *data)
{
	unsigned int mhz = READ_ONCE(sleep_mhz);
	int ret;

	switch (event) {
	case PM_SUSPEND_PREPARE:
		WRITE_ONCE(asleep, true);
		cancel_delayed_work_sync(&rest_work);
		mif_up();
		awake_rate = 0;
		if (!mhz)
			break;
		awake_rate = clk_get_rate(mif);
		if (awake_rate <= mhz * MHZ) {
			awake_rate = 0;
			break;
		}
		ret = clk_set_rate(mif, mhz * MHZ);
		if (ret) {
			pr_warn_ratelimited("s10e_mif_sleep: %u MHz: %d\n", mhz, ret);
			awake_rate = 0;
			nr_failed++;
		} else {
			nr_sleeps++;
		}
		break;
	case PM_POST_SUSPEND:
		if (awake_rate) {
			ret = clk_set_rate(mif, awake_rate);
			if (ret)
				pr_warn_ratelimited("s10e_mif_sleep: back to %lu MHz: %d\n",
						    awake_rate / MHZ, ret);
			awake_rate = 0;
		}
		WRITE_ONCE(asleep, false);
		if (!READ_ONCE(busy))
			mod_delayed_work(system_freezable_wq, &rest_work,
					 msecs_to_jiffies(READ_ONCE(rest_hold)));
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block mif_sleep_nb = {
	.notifier_call = mif_sleep_pm,
};

static int __init mif_sleep_init(void)
{
	struct of_phandle_args spec = { .args_count = 1, .args = { ACPM_MIF } };
	int cpu, ret;

	spec.np = of_find_compatible_node(NULL, NULL, "samsung,exynos9820-acpm-ipc");
	if (!spec.np)
		return -ENODEV;
	mif = of_clk_get_from_provider(&spec);
	of_node_put(spec.np);
	if (IS_ERR(mif))
		return PTR_ERR(mif);

	ret = register_pm_notifier(&mif_sleep_nb);
	if (ret) {
		clk_put(mif);
		return ret;
	}
	full_rate = clk_get_rate(mif);
	/* clusters that are fast now and say so only when they change */
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *p = cpufreq_cpu_get(cpu);

		if (!p)
			continue;
		if (cpu == p->cpu && p->cur > p->cpuinfo.min_freq)
			set_bit(cpu, &busy);
		cpufreq_cpu_put(p);
	}
	ret = cpufreq_register_notifier(&mif_cpufreq_nb, CPUFREQ_TRANSITION_NOTIFIER);
	if (ret) {
		unregister_pm_notifier(&mif_sleep_nb);
		clk_put(mif);
		return ret;
	}
	pr_info("s10e_mif_sleep: MIF %lu MHz awake, %u MHz at rest, %u MHz asleep\n",
		full_rate / MHZ, rest_mhz, sleep_mhz);
	return 0;
}

static void __exit mif_sleep_exit(void)
{
	cpufreq_unregister_notifier(&mif_cpufreq_nb, CPUFREQ_TRANSITION_NOTIFIER);
	unregister_pm_notifier(&mif_sleep_nb);
	cancel_delayed_work_sync(&rest_work);
	mif_up();
	clk_put(mif);
}

module_init(mif_sleep_init);
module_exit(mif_sleep_exit);
MODULE_DESCRIPTION("Exynos 9820: low MIF level at rest, the lowest during s2idle");
MODULE_LICENSE("GPL");
