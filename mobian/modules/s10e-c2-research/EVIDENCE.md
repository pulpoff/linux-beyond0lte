Why a second core in C2 locked the Galaxy S10e up: claims, tests, weights
=========================================================================

Night of 1 to 2 January 2027, kernel 7.2.15-s10e-4, test module `s10e_c2`.

How the weights are meant. Each test is scored as an e-value: the factor by which the outcome speaks against the
hypothesis it was set up to refute, 1 / P(outcome | that hypothesis), with the hypothesis made as kind to itself as the
earlier runs allow. By Ville's inequality a true hypothesis reaches a product of e-values of 1/a or more with
probability at most a, whatever the order and number of tests, so the factors of one line of tests may be multiplied
and a test may be stopped when it has said enough. Two cautions that the numbers do not carry: the hazards were fixed
after seeing the earlier runs, not before, and runs on one phone in one night are not independent in every respect
(same boot firmware, same room, same background load).

Unit of exposure: one idle entry into C2 ("power-down"). Before the fix, every run in which two cores of one hash slot
had C2 ended in a lock-up after 1, 2, 2, 3, 4, 59, about 800 and about 1,000 entries of the core that hung (12 runs of
12). Kind to the refuted side, "a lock-up within 1,000 entries" is given probability 1/2 only.

| # | Hypothesis put to the test | Test | Outcome | e-value against it |
|---|---|---|---|---|
| 1 | C2 through PSCI does not work on this phone at all | cpu3 alone, memory check | 3,707 power-downs, PMU shows the core off 85 % of the time, 0 bad words | decisive by construction (one success refutes "never") |
| 2 | A core loses what it wrote when it powers down | write, sleep, verify on another core: 96 KB and 1 MB, every core | 0 bad words in more than 40,000 rounds | at a loss rate of 1 in 1,000 rounds: e^40, about 10^17 |
| 3 | An interrupt that arrives while a core is on its way down leaves it stuck | one core, an IPI from CPU0 about every 450 us | 45,947 power-downs under 132,392 IPIs on cpus 1, 2, 3, none stuck | hazard 1 in 1,000 entries: e^46, about 10^20 |
| 4 | The power controller misses a request when it is busy | one core, 7,420 clock changes in 16 s | 3,201 power-downs, none stuck | hazard 1 in 1,000: e^3.2, about 25 (weak, one run) |
| 5 | Samsung's boot-time low-power registers (pmucal_lpm_init) are what is missing | applied 15, then 19 of the 36 that differ, then cpus 1+3 and 1+2+3 | locked up in 5 runs of 5 | if they cured it, a lock-up had at most probability 1/2 per run: 2^5 = 32 |
| 6 | ... and C2 needs them once the real cause is fixed | all undone, six cores | 20,282 power-downs, none stuck | hazard 1/2 per 1,000: 2^20, about 10^6 |
| 7 | Three cores down at the same time is the trigger | at most two down at once (max_down=2), cpus 1+2+3 | locked up at the first entries | 1 run; refutes as stated |
| 8 | Overlapping transitions are the trigger | a core asks only when no other request is in the controller's hands | locked up, controller stuck in core 3's sequence | 1 run; refutes as stated |
| 9 | A stopped wake-up timer is the cause | guard: never go down with the MCT timer stopped | timer was running at entry, stopped afterwards by another core's handler | shown to be a consequence (see 11) |
| 10 | The interrupt controller or a hypervisor delivers interrupts to the wrong core | GIC-400, ITARGETSR one-hot and correct, GICH disabled with empty list registers | nothing wrong found | not a refutation by count; removed the only other explanation of 11 |
| 11 | **A resuming core takes another core's context (MPIDR hash collision)** | after every return from the firmware: compare the kernel's CPU number with the GIC's banked ITARGETSR0 and MPIDR_EL1 | "the kernel's cpu1 is running on the core with GIC interface 08, MPIDR 300" at the 4th entry | an observation of the claimed event itself |
| 12 | ... predicted from it, before looking: the cores' MPIDR_EL1 and the slots | read on each core; slots computed with the kernel's own hash | 0 100 200 300 400 500 100 101; slots 0 8 0 8 0 8 8 9 | matches every earlier run: 1+2 and 2+3 fine, 1+3 and 0+2 fatal, singles fine (7 patterns of 7) |
| 13 | **Survivor test: the hash is the only cause** (so repairing it is enough) | hash rewritten so the cores with C2 have their own slots; formerly fatal sets 2+4, 3+5, 0+2+4, 3+5+6 together | more than 80,000 power-downs in 6 runs, none stuck, 0 wrong-core events, 0 bad words | by runs, with a lock-up probability of 0.78 per run if the repair did nothing (the lower 95 % bound from 12 of 12): 1 / 0.22^6, about 8,800. By entries, hazard 1/2 per 1,000: 2^80 |

What the survivor does not cover
--------------------------------
- CPUs 1 and 6 in C2 together: they read the same MPIDR_EL1 but for the MT bit, which the run-time repair cannot use.
  Only the change in sleep.S separates them; it has not run.
- A kernel built with the change has not been booted.
- Suspend-to-idle, deep sleep and CPU hotplug with C2 on.

What it bought, and what it did not
-----------------------------------
Power at rest, screen off, with and without by turns (charger chip's system current times system voltage, 18 to 20 s
each): six cores 1,666 / 1,679 mW without, 1,610 / 1,608 mW with; seven cores on a higher base load 1,982 / 1,882 /
1,920 without, 1,814 / 1,846 / 1,874 with. About 65 mW of about 1,650 mW. The hypothesis "the cores that never power
down are where the idle power goes" is thereby refuted too: they are 4 % of it.

Predicted, not tested (no phone at hand)
----------------------------------------
- Galaxy S9 (Exynos 9810, linux-starlte): cpu reg 0 to 3 and 0x100 to 0x103, no idle states in the device tree.
- Galaxy S20 FE (Exynos 990, linux-r8s): cpu reg 0 to 7, node names @100, @101, @200, @201, no idle states.
Both number their cores for the firmware as the S10e does. If their Cortex-A55 cores read 0x000, 0x100, 0x200, 0x300
in MPIDR_EL1, adding idle states there locks up the same way and the same change cures it. To check: read MPIDR_EL1
on every core. The Galaxy S22 (Exynos 2200, linux-r0s) uses the real values and already has its idle states.
