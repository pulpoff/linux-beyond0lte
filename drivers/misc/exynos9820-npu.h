/* SPDX-License-Identifier: GPL-2.0 */
/* /dev/npu0 on the Exynos 9820: the kernel powers the block, starts its Cortex-M7 and counts interrupts;
 * mailbox rings, buffers and doorbells belong to user space, which maps them */
#ifndef EXYNOS9820_NPU_H
#define EXYNOS9820_NPU_H
#include <linux/ioctl.h>
#include <linux/types.h>

#define NPU_ABI 2		/* 2: the pool is taken with NPU_IOC_POOL, no longer when the module is loaded */

/* mmap offsets. Everything but the pool can be mapped only while powered; those mappings die with the power (SIGBUS) */
#define NPU_MAP_POOL 0x000000000UL	/* DMA pool, after NPU_IOC_POOL, write-combined; the NPU sees it at npu_info.pool_iova */
#define NPU_MAP_CACHED 0x080000000UL	/* the pool again, cached: the caller keeps it coherent with dc cvac / dc civac */
#define NPU_MAP_TCU  0x100000000UL	/* 0x80000: SRAM of the Cortex-M7, its address 0; mailbox header at the end */
#define NPU_MAP_IDP  0x200000000UL	/* 0x100000: SRAM of the engines */
#define NPU_MAP_IDP_WC 0x280000000UL	/* the same SRAM, writes gathered */
#define NPU_MAP_MBOX 0x300000000UL	/* 0x1000: struct mailbox_sfr */
#define NPU_MAP_SFR0 0x400000000UL	/* 0x100000 */
#define NPU_MAP_SFR1 0x500000000UL	/* 0x100000 */

#define NPU_TCU_PHYS  0x19200000
#define NPU_TCU_SIZE  0x80000
#define NPU_IDP_PHYS  0x19300000
#define NPU_IDP_SIZE  0x100000
#define NPU_SFR0_PHYS 0x17900000
#define NPU_SFR0_SIZE 0x100000
#define NPU_SFR1_PHYS 0x17a00000
#define NPU_SFR1_SIZE 0x100000
#define NPU_MBOX_PHYS 0x178b0000
#define NPU_MBOX_SIZE 0x1000

/* npu_info.up */
#define NPU_UP_CLK   0x01	/* clocks of the top controller */
#define NPU_UP_PD    0x02	/* both power domains on */
#define NPU_UP_TZPC  0x04	/* protection registers restored: the block may be touched */
#define NPU_UP_FW    0x08	/* firmware copied into the TCU SRAM */
#define NPU_UP_CPU   0x10	/* Cortex-M7 released */
#define NPU_UP_IRQ   0x20	/* interrupts armed */

struct npu_info {
	__u32 abi, stage, up, khz;
	__u32 irq[2];			/* response, report */
	__u32 pmu[4];			/* NPU0, NPU1 status; CPU configuration, CPU out */
	__u32 hdr[33];			/* struct mailbox_hdr, 0 while unpowered */
	__u32 pad;
	__u64 pool_iova, pool_size;
};
struct npu_wait { __u32 addr, mask, value, timeout_ms, last; };	/* until (*addr & mask) == value */
struct npu_reg { __u32 addr, val; };				/* physical address inside one of the areas above */
struct npu_event { __u32 response, report; };			/* read(): interrupt counts; re-arms poll() */

#define NPU_IOC_INFO     _IOR('N', 0, struct npu_info)
#define NPU_IOC_POWER    _IO('N', 1)			/* arg: clock in kHz, 0 = off */
#define NPU_IOC_BOOT     _IO('N', 2)			/* copies the firmware and releases the Cortex-M7 */
#define NPU_IOC_WAIT     _IOWR('N', 3, struct npu_wait)
#define NPU_IOC_SHUTDOWN _IO('N', 4)			/* stops the Cortex-M7, power stays */
#define NPU_IOC_PEEK     _IOWR('N', 5, struct npu_reg)
#define NPU_IOC_POKE     _IOW('N', 6, struct npu_reg)
#define NPU_IOC_POOL     _IO('N', 7)			/* arg: bytes. Once; the pool goes back when the file is closed */
#endif
