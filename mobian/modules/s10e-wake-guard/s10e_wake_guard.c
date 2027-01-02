// SPDX-License-Identifier: GPL-2.0
/*
 * s10e_wake_guard - a deep sleep whose way down or up hangs ends in a restart, not in a dead phone.
 *
 * s3c2410_wdt stops the watchdog for a sleep and masks its reset in the PMU until its own resume, late on the way
 * up. A hang in between (1 of 246 armed sleeps of the S10e, 2026-12-29) then lasts until somebody holds the buttons,
 * and no call gets through. This runs as the last thing before the SoC goes down and among the first after it: it
 * lets the reset through and gives the way down and the way up guard_s seconds each. The SoC's sleep stops and
 * resets the watchdog, which counts from its reset value once the SoC is back, before any of our code runs: a hang
 * in the firmware's or the clock driver's part of the wake is covered too. s3c2410_wdt's resume puts its own values
 * back. Nothing here runs for s2idle, which has no syscore phase.
 */
#include <linux/bits.h>
#include <linux/io.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/syscore_ops.h>

#define WDT_CL0			0x10050000
#define WTCON			0x00
#define WTDAT			0x04
#define WTCNT			0x08
#define WTCON_RSTEN		BIT(0)
#define WTCON_ENABLE		BIT(5)
#define WTCON_DIV128		(3 << 3)
#define WTCON_PRESCALE_256	(0xff << 8)
#define TICKS_PER_S		(26000000 / 256 / 128)

#define PMU_NONCPU_INT_EN	(0x15860000 + 0x1244)	/* CLUSTER0's */
#define WDT_RESET_THROUGH	BIT(2)

static uint guard_s = 20;
module_param(guard_s, uint, 0644);
MODULE_PARM_DESC(guard_s, "Seconds for the way down and for the way up, 80 at most (0 = off)");

static bool test_hang;
module_param(test_hang, bool, 0644);
MODULE_PARM_DESC(test_hang, "Hang the next wake, to see the phone restart by itself");

static void __iomem *wdt, *int_en;

static void give_time(void)
{
	u32 ticks = min(READ_ONCE(guard_s), 80U) * TICKS_PER_S;

	writel(0, wdt + WTCON);
	writel(ticks, wdt + WTDAT);
	writel(ticks, wdt + WTCNT);
	writel(readl(int_en) | WDT_RESET_THROUGH, int_en);
	writel(WTCON_PRESCALE_256 | WTCON_DIV128 | WTCON_RSTEN | WTCON_ENABLE, wdt + WTCON);
}

static int guard_suspend(void *data)
{
	if (READ_ONCE(guard_s))
		give_time();
	return 0;
}

static void guard_resume(void *data)
{
	if (!READ_ONCE(guard_s))
		return;
	while (READ_ONCE(test_hang))
		cpu_relax();
	give_time();
}

static const struct syscore_ops guard_ops = {
	.suspend = guard_suspend,
	.resume = guard_resume,
};

static struct syscore guard_syscore = {
	.ops = &guard_ops,
};

static int __init guard_init(void)
{
	if (!of_machine_is_compatible("samsung,exynos9820"))
		return -ENODEV;
	wdt = ioremap(WDT_CL0, 0x10);
	int_en = ioremap(PMU_NONCPU_INT_EN, 4);
	if (!wdt || !int_en) {
		if (wdt)
			iounmap(wdt);
		if (int_en)
			iounmap(int_en);
		return -ENOMEM;
	}
	register_syscore(&guard_syscore);
	return 0;
}
module_init(guard_init);

static void __exit guard_exit(void)
{
	unregister_syscore(&guard_syscore);
	iounmap(int_en);
	iounmap(wdt);
}
module_exit(guard_exit);

MODULE_DESCRIPTION("Galaxy S10e: a deep sleep that hangs restarts the phone");
MODULE_LICENSE("GPL");
