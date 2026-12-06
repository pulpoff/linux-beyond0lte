// SPDX-License-Identifier: GPL-2.0
//
// Exynos 9820 DECON0 "handover" KMS: page flips on the pipeline S-Boot left
// running (Galaxy S10e: S6E3FA7 in MIPI command mode, HW TE trigger left
// unmasked, so DECON fetches a frame on every TE).
//
// Nothing here initialises DECON, DSIM, the D-PHY, clocks or the power
// domain. A flip writes the GF0 IDMA base (a 32-bit IOVA of SysMMU_DPUD0)
// and the window's shadow-update request; FRAME_START is vblank.
// Disabling the CRTC hands the scanout back to S-Boot's framebuffer.
//
// With psr=1 (the default) the trigger is masked again once nothing wants a
// frame: the panel then refreshes itself from its own RAM, and DECON, the
// IDMA and the DSI link stop moving 9.8 MB a frame at 60 Hz. Every update,
// and every vblank reference, unmasks it (DPU-SPEC.md 3.1, 3.4).
//
// DSIM0 is used only as a MIPI DSI host for panel commands, through its
// command FIFO on the link S-Boot brought up. The panel (a child node) is
// driven through a panel bridge; the DRM device registers once it attaches.
//
// Registers: kit/display/DPU-SPEC.md 3.3; boot state: DPU-SPEC.md 7.

#include <linux/aperture.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/of_irq.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/seq_file.h>
#include <linux/workqueue.h>

#include <drm/clients/drm_client_setup.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_bridge.h>
#include <drm/drm_bridge_connector.h>
#include <drm/drm_connector.h>
#include <drm/drm_debugfs.h>
#include <drm/drm_drv.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fbdev_dma.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_mipi_dsi.h>
#include <video/mipi_display.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_of.h>
#include <drm/drm_panel.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>

#include "exynos9820-decon.h"
#include "exynos9820-dp.h"

/* DECON0 */
#define DECON_GLOBAL_CONTROL		0x0000
#define DECON_GLOBAL_RUN		(BIT(8) | BIT(4) | BIT(1) | BIT(0))
#define DECON_INTERRUPT_PENDING		0x004c
#define DECON_INT_FRAME_DONE		BIT(13)
#define DECON_INT_FRAME_START		BIT(12)
#define DECON_INT_EXTRA			BIT(4)
#define DECON_SHADOW_REG_UPDATE_REQ	0x0060
#define DECON_SHADOW_GLOBAL		BIT(31)
#define DECON_HW_SW_TRIG_CONTROL	0x0070
#define DECON_HW_TRIG_EN		BIT(0)
#define DECON_HW_TRIG_MASK_DECON	BIT(4)
#define DECON_HW_TE_CNT			0x0078	/* TE pulses from the panel, both halves */
#define DECON_FRAME_COUNT		0x02a0
#define DECON_BLENDER_BG_IMAGE_SIZE_0	0x0200
#define DECON_DATA_PATH_CONTROL_0	0x0214
#define DECON_DATA_PATH_CONTROL_1	0x0218
#define DECON_NR_WINDOWS		6

/* GF0 IDMA */
#define IDMA_IN_CON			0x0008
#define IDMA_IMG_FORMAT			GENMASK(16, 11)
#define IDMA_FMT_ARGB8888		0
#define IDMA_FMT_XRGB8888		4
#define IDMA_SRC_SIZE			0x0010
#define IDMA_IMG_SIZE			0x0018
#define IDMA_IN_BASE_ADDR_Y		0x0040

/* DSIM0 command FIFO */
#define DSIM_TIMEOUT			0x0028
#define DSIM_TIMEOUT_BTA		GENMASK(31, 16)	/* in escape clocks: 0xff (the vendor's) at boot */
#define DSIM_PKTHDR			0x0058
#define DSIM_PAYLOAD			0x005c
#define DSIM_RXFIFO			0x0060
#define DSIM_FIFOCTRL			0x0068
#define DSIM_EMPTY_RX			BIT(12)
#define DSIM_FULL_PH_SFR		BIT(11)
#define DSIM_EMPTY_PH_SFR		BIT(10)
#define DSIM_FULL_PL_SFR		BIT(9)
#define DSIM_PKTHDR_BTA			BIT(24)		/* the panel gets the bus after this packet */
#define DSIM_NINIT_CMD			(BIT(2) | BIT(1) | BIT(0))	/* the RX, payload and header FIFOs: 0
								   holds them in reset (set while running) */
#define DSIM_RX_FIFO_DEPTH		64


struct decon_kms {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;

	/* DECON2 + DPP VGRFS (DPUD0, our IOMMU domain) into the DP link */
	struct drm_simple_display_pipe dp_pipe;
	struct drm_bridge *dp_bridge;
	void __iomem *decon2;
	void __iomem *vgrfs_dma;
	void __iomem *vgrfs_dpp;
	int dp_irq;
	bool dp_running;
	/*
	 * System sleep powers the link and DECON2 down under us, and nothing in the atomic state changes to start them
	 * again (2026-11-20: "no signal" on the TV after every wake). They are stopped before the SysMMU suspends and
	 * started on resume. dp_lock orders that against the pipe's commits.
	 */
	struct mutex dp_lock;
	bool dp_sleeping;		/* between decon_pm_suspend and decon_pm_resume */
	bool dp_wake;			/* to start on resume, in dp_mode */
	struct drm_display_mode dp_mode;
	/* flip done once DECON2 has latched the buffer (event_lock) */
	struct drm_pending_vblank_event *dp_event;
	u32 dp_saved_270;

	void __iomem *decon;
	void __iomem *idma;
	void __iomem *dsim;
	unsigned int win;
	int irq;

	/* PSR: which frames the TE trigger still has to start (trig_lock) */
	spinlock_t trig_lock;
	unsigned int trig_frames;
	bool trig_vblank;
	bool trig_masked;
	/* the panel's command sequences under way, nested: no frame starts while not 0 (trig_lock) */
	unsigned int trig_held;
	ktime_t held_at;		/* when the outermost one began */
	/* system sleep, the SysMMU in bypass: no frame starts (trig_lock; decon_pm_suspend) */
	bool sleeping;
	/* frame interrupts that came anyway, since the hold took effect (trig_lock) */
	unsigned int held_frames;

	/*
	 * The frame watchdog (trig_lock). Frames wanted, nothing holding them back, and still no FRAME_START: on
	 * 2026-11-27 the first AOD after a boot left DECON starting none (one "vblank wait timed out", then a black
	 * screen until a reboot, with the shell waiting for a page flip for ever). stall_work reports what the trigger
	 * and the panel's TE do, and brings the frames back; see decon_stall_work().
	 */
	ktime_t armed_at;		/* the trigger last let frames start */
	ktime_t frame_at;		/* the last FRAME_START */
	ktime_t stalled_at;		/* when the stall being healed was seen */
	unsigned int heal_step;		/* 0: no stall; else the next step of decon_stall_work() */
	struct delayed_work stall_work;
	struct workqueue_struct *wq;	/* unbound (11-19: a per-CPU pool died) and frozen across system sleep */
	bool fault_lost_unmask;		/* the fault test: the next re-arm is not written */
	bool fault_skip_te_on;		/* the fault test: step 2 does not switch the panel's TE on */
	/* what the panel said about itself, for the report, and how it brings its TE back (recover_lock) */
	unsigned int panel_lpm;
	struct mutex recover_lock;
	int (*panel_recover)(void *priv, unsigned int level);
	void *panel_priv;

	struct mipi_dsi_host dsi_host;
	struct mutex dsi_lock;		/* one packet in the FIFO at a time */
	bool stuck_dumped;		/* the registers of the first stuck FIFO are in the log (dsi_lock) */
	bool link_dirty;		/* a packet got stuck since the panel's last init sequence (dsi_lock) */
	bool registered;

	/* what S-Boot was scanning out, restored (blacked) on disable */
	void *boot_fb;
	u32 boot_base;
	u32 boot_in_con;
	u32 boot_src_size;
	/* the panel size S-Boot programmed: 1080x2280 (S10e), 1440x3040 (S10) */
	u32 width, height;
};

static bool psr = true;
module_param(psr, bool, 0644);
MODULE_PARM_DESC(psr, "send frames only when the picture changes (default: 1)");

/* frames wanted and none started for this long is a stall; TE is 60 Hz, 30 Hz at the slowest in low power mode */
#define STALL_MS		500
/* the panel's longest held sequence is a side RAM upload, ~30 ms; one still held after this was never let go */
#define HOLD_MAX_MS		2000
/* once every step failed, they start over this often */
#define STALL_RETRY_MS		5000

static inline struct decon_kms *to_decon(struct drm_device *drm)
{
	return container_of(drm, struct decon_kms, drm);
}

static void rmw(void __iomem *base, u32 reg, u32 mask, u32 val)
{
	writel((readl(base + reg) & ~mask) | (val & mask), base + reg);
}

/* trig_lock held: no TE starts a frame */
static void decon_mask(struct decon_kms *dk)
{
	rmw(dk->decon, DECON_HW_SW_TRIG_CONTROL, DECON_HW_TRIG_MASK_DECON, DECON_HW_TRIG_MASK_DECON);
	dk->trig_masked = true;
}

/* trig_lock held: each TE starts a frame again */
static void decon_unmask(struct decon_kms *dk)
{
	if (unlikely(dk->fault_lost_unmask)) {
		dk->fault_lost_unmask = false;
		dev_warn(dk->drm.dev, "fault test: this re-arm of the TE trigger is not written\n");
	} else {
		rmw(dk->decon, DECON_HW_SW_TRIG_CONTROL, DECON_HW_TRIG_MASK_DECON, 0);
	}
	dk->trig_masked = false;
	dk->armed_at = ktime_get();
}

/* trig_lock held: frames are wanted, or soon will be: the watchdog looks at them */
static void decon_watch(struct decon_kms *dk)
{
	if (!delayed_work_pending(&dk->stall_work))
		mod_delayed_work(dk->wq, &dk->stall_work, msecs_to_jiffies(STALL_MS));
}

/*
 * Let the next TE start a frame, and keep going for @frames of them. Two
 * after an update: the first latches it, and the second is the vblank that
 * drm_atomic_helper_wait_for_vblanks() may only start counting after the
 * first one has already gone by.
 */
static void decon_trig_kick(struct decon_kms *dk, unsigned int frames)
{
	unsigned long flags;

	spin_lock_irqsave(&dk->trig_lock, flags);
	dk->trig_frames = max(dk->trig_frames, frames);
	if (dk->trig_masked && !dk->trig_held && !dk->sleeping)
		decon_unmask(dk);
	decon_watch(dk);
	spin_unlock_irqrestore(&dk->trig_lock, flags);
}

/* At FRAME_START: mask the trigger once no one wants the next frame. */
static void decon_trig_idle(struct decon_kms *dk)
{
	spin_lock(&dk->trig_lock);
	if (dk->trig_frames)
		dk->trig_frames--;
	if (READ_ONCE(psr) && !dk->trig_frames && !dk->trig_vblank &&
	    !dk->trig_masked &&
	    !readl(dk->decon + DECON_SHADOW_REG_UPDATE_REQ))
		decon_mask(dk);
	spin_unlock(&dk->trig_lock);
}

/* Point GF0 at a buffer and have DECON latch it at the next frame start. */
static void decon_scanout(struct decon_kms *dk, u32 base, u32 in_con,
			  u32 src_size)
{
	u32 val;

	/* the previous request must have been latched first (<= 1 frame) */
	if (readl_poll_timeout(dk->decon + DECON_SHADOW_REG_UPDATE_REQ, val,
			       !val, 100, 50000))
		drm_warn_once(&dk->drm, "shadow update stuck: 0x%08x\n", val);

	writel(in_con, dk->idma + IDMA_IN_CON);
	writel(src_size, dk->idma + IDMA_SRC_SIZE);
	writel(base, dk->idma + IDMA_IN_BASE_ADDR_Y);
	writel(DECON_SHADOW_GLOBAL | BIT(dk->win),
	       dk->decon + DECON_SHADOW_REG_UPDATE_REQ);
}

static int decon_pipe_check(struct drm_simple_display_pipe *pipe,
			    struct drm_plane_state *plane_state,
			    struct drm_crtc_state *crtc_state)
{
	struct decon_kms *dk = to_decon(pipe->crtc.dev);
	struct drm_framebuffer *fb = plane_state->fb;
	int ret;

	ret = drm_atomic_helper_check_plane_state(plane_state, crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  false, false);
	if (ret || !fb || !plane_state->visible)
		return ret;

	/* full-screen, unpanned, stride a whole number of pixels */
	if (plane_state->src.x1 || plane_state->src.y1 ||
	    fb->width < dk->width || fb->height < dk->height ||
	    fb->pitches[0] % 4 || fb->pitches[0] / 4 > 0xffff)
		return -EINVAL;

	return 0;
}

static void decon_pipe_update(struct drm_simple_display_pipe *pipe,
			      struct drm_plane_state *old_state)
{
	struct decon_kms *dk = to_decon(pipe->crtc.dev);
	struct drm_plane_state *state = pipe->plane.state;
	struct drm_crtc *crtc = &pipe->crtc;
	struct drm_pending_vblank_event *event;
	struct drm_framebuffer *fb = state->fb;
	unsigned long flags;

	if (fb && state->visible) {
		dma_addr_t addr = drm_fb_dma_get_gem_addr(fb, state, 0);
		u32 fmt = fb->format->format == DRM_FORMAT_ARGB8888 ?
			  IDMA_FMT_ARGB8888 : IDMA_FMT_XRGB8888;

		decon_scanout(dk, lower_32_bits(addr),
			      (dk->boot_in_con & ~IDMA_IMG_FORMAT) |
			      FIELD_PREP(IDMA_IMG_FORMAT, fmt),
			      (dk->height << 16) | (fb->pitches[0] / 4));
	}
	/* a damage-only commit (DirtyFB, fbdev) changes pixels in place */
	decon_trig_kick(dk, 2);

	event = crtc->state->event;
	if (!event)
		return;
	crtc->state->event = NULL;

	spin_lock_irqsave(&crtc->dev->event_lock, flags);
	if (drm_crtc_vblank_get(crtc) == 0)
		drm_crtc_arm_vblank_event(crtc, event);
	else
		drm_crtc_send_vblank_event(crtc, event);
	spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
}

static void decon_pipe_enable(struct drm_simple_display_pipe *pipe,
			      struct drm_crtc_state *crtc_state,
			      struct drm_plane_state *plane_state)
{
	/*
	 * The pipeline is already running; only the buffer changes. Vblank
	 * goes off as soon as no one holds it, so an idle screen sends nothing.
	 * Without a hardware counter the count only moves on real frames,
	 * which with PSR is what a vblank is.
	 */
	const struct drm_vblank_crtc_config config = {
		.offdelay_ms = 5000,
		.disable_immediate = true,
	};

	drm_crtc_vblank_on_config(&pipe->crtc, &config);
}

static void decon_pipe_disable(struct drm_simple_display_pipe *pipe)
{
	struct decon_kms *dk = to_decon(pipe->crtc.dev);

	drm_crtc_vblank_off(&pipe->crtc);
	/*
	 * Our buffers may be freed now: scan out S-Boot's reserved one again.
	 * The panel cannot be switched off yet (no DSI driver), so "off" is
	 * black, which on OLED is pixels off.
	 */
	memset(dk->boot_fb, 0, dk->width * dk->height * 4);
	wmb();
	decon_scanout(dk, dk->boot_base, dk->boot_in_con, dk->boot_src_size);
	decon_trig_kick(dk, 2);
}

/* FRAME_START comes only with a frame, so wanting vblanks means frames */
static int decon_pipe_enable_vblank(struct drm_simple_display_pipe *pipe)
{
	struct decon_kms *dk = to_decon(pipe->crtc.dev);
	unsigned long flags;

	spin_lock_irqsave(&dk->trig_lock, flags);
	dk->trig_vblank = true;
	spin_unlock_irqrestore(&dk->trig_lock, flags);
	decon_trig_kick(dk, 1);
	return 0;
}

static void decon_pipe_disable_vblank(struct drm_simple_display_pipe *pipe)
{
	struct decon_kms *dk = to_decon(pipe->crtc.dev);
	unsigned long flags;

	spin_lock_irqsave(&dk->trig_lock, flags);
	dk->trig_vblank = false;
	spin_unlock_irqrestore(&dk->trig_lock, flags);
}

static const struct drm_simple_display_pipe_funcs decon_pipe_funcs = {
	.check = decon_pipe_check,
	.update = decon_pipe_update,
	.enable = decon_pipe_enable,
	.disable = decon_pipe_disable,
	.enable_vblank = decon_pipe_enable_vblank,
	.disable_vblank = decon_pipe_disable_vblank,
};

static const u32 decon_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
};

/*
 * DECON2 for DisplayPort, after dpu20/cal_9820 decon_reg_init()/start()/
 * stop() for DECON_OUT_DP and dpp_reg_init()/configure_params(). DECON2 is
 * cold (S-Boot never starts it) and takes window 4 on channel VGRFS: VGRFS
 * sits behind SysMMU_DPUD0 like GF0, so our GEM buffers are already
 * mapped for it. The DP controller generates the timing.
 */
#define DECON2_BASE			0x19050000
#define VGRFS_DMA_BASE			0x19076000
#define VGRFS_DPP_BASE			0x19026000
#define DECON2_IRQ_FRAME_START		195	/* GIC SPI */

#define DP_WIN				4
#define DP_CH_VGRFS			1

#define DECON_GC_TEN_BPC		BIT(20)
#define DECON_GC_CMD_MODE		BIT(8)
#define DECON_GC_IDLE_STATUS		BIT(5)
#define DECON_GC_RUN_STATUS		BIT(4)
#define DECON_GC_EN			BIT(1)
#define DECON_GC_EN_F			BIT(0)
#define DECON_SRAM_SHARE_ENABLE		0x0030
#define DECON_SRAM1_3_SHARE		(BIT(16) | BIT(20) | BIT(24))
#define DECON_INTERRUPT_ENABLE		0x0040
#define DECON_INT_EN			BIT(0)
#define DECON_EXTRA_INT_PENDING		0x0050
#define DECON_SCALED_SIZE_CONTROL_0	0x00a0
#define DECON_CLOCK_CONTROL_0		0x00f0
#define DECON_CC_CG_QACTIVE_MASK	(0x11111 | BIT(24) | BIT(28))
#define DECON_OUTFIFO_SIZE_CONTROL_0	0x0120
#define DECON_OUTFIFO_TH_CONTROL_0	0x012c
#define DECON_OUTFIFO_DATA_ORDER	0x0130
#define DECON_OUTFIFO_SWAP_MASK		GENMASK(6, 4)
#define DECON_WIN_EN(w)			BIT(4 * (w))
#define DECON_WIN_MAPCOLOR_EN(w)	BIT(4 * (w) + 1)
#define DECON_WIN_CHMAP(w, ch)		(((ch) & 7) << (4 * (w)))
#define DECON_WIN_CHMAP_MASK(w)		(7 << (4 * (w)))
#define DECON_DATA_PATH_CONTROL_2	0x0230
#define DECON2_NOCOMP_DPIF		0x008
#define DECON_DP_CONNECTION_CONTROL	0x0270	/* DECON0 space */
#define DECON_SEL_DP0_MASK		GENMASK(2, 0)
#define DECON_WIN_CONTROL_0(w)		(0x1000 + (w) * 0x30)	/* DECON0 space */
#define DECON_WIN_CONTROL_1(w)		(0x1004 + (w) * 0x30)
#define DECON_WIN_START_POS(w)		(0x1008 + (w) * 0x30)
#define DECON_WIN_END_POS(w)		(0x100c + (w) * 0x30)
#define DECON_WIN_START_TIME(w)		(0x1018 + (w) * 0x30)

#define IDMA_ENABLE			0x0000
#define IDMA_CLOCK_GATE_EN		BIT(9)
#define IDMA_IRQ			0x0004
#define IDMA_ALL_IRQ_MASK		(0x3fb << 1)
#define IDMA_IRQ_ENABLE			BIT(0)
#define IDMA_OUT_CON			0x000c
#define IDMA_OUT_FRAME_ALPHA		GENMASK(31, 24)
#define IDMA_SRC_OFFSET			0x0014
#define IDMA_DYNAMIC_GATING_EN		0x0058
#define IDMA_IN_CON_DEFAULT		0x02000000	/* what S-Boot leaves in GF0 */

#define DPP_ENABLE			0x0000
#define DPP_CLOCK_GATE_EN		(7 << 8)
#define DPP_IRQ				0x0004
#define DPP_ALL_IRQ_MASK		(0x21 << 1)
#define DPP_IRQ_ENABLE			BIT(0)
#define DPP_IN_CON			0x0008
#define DPP_IMG_SIZE			0x0018
#define DPP_SCALED_IMG_SIZE		0x002c
#define DPP_MAIN_H_RATIO		0x0044
#define DPP_MAIN_V_RATIO		0x0048
#define DPP_V_COEF(n, s, x)		(0x200 + (n) * 0x4 + (s) * 0x24 + (x) * 0x200)
#define DPP_H_COEF(n, s, x)		(0x290 + (n) * 0x4 + (s) * 0x24 + (x) * 0x200)
#define DPP_VGRF_HDR_CON		0x0600
#define DPP_DYNAMIC_GATING_EN		0x0a54
#define DPP_LINECNT_CON			0x0d00

/* dpu20/dpp_coef.h, selection 0 (1:1): phases 0..8 */
static const s16 vgrfs_h_coef[9][8] = {
	{   0,   0,   0, 512,   0,   0,   0,   0 },
	{  -2,   8, -25, 509,  30,  -9,   2,  -1 },
	{  -4,  14, -46, 499,  64, -19,   5,  -1 },
	{  -5,  20, -62, 482, 101, -30,   8,  -2 },
	{  -6,  23, -73, 458, 142, -41,  12,  -3 },
	{  -6,  25, -80, 429, 185, -53,  15,  -3 },
	{  -6,  26, -83, 395, 228, -63,  19,  -4 },
	{  -6,  25, -82, 357, 273, -71,  21,  -5 },
	{  -5,  23, -78, 316, 316, -78,  23,  -5 },
};

static const s16 vgrfs_v_coef[9][4] = {
	{   0, 512,   0,   0 },
	{ -15, 508,  20,  -1 },
	{ -25, 495,  45,  -3 },
	{ -31, 473,  75,  -5 },
	{ -33, 443, 110,  -8 },
	{ -33, 408, 148, -11 },
	{ -31, 367, 190, -14 },
	{ -27, 324, 234, -19 },
	{ -23, 279, 279, -23 },
};

static inline struct decon_kms *dp_pipe_to_decon(struct drm_simple_display_pipe *pipe)
{
	return to_decon(pipe->crtc.dev);
}

/* dpp_reg_init() and the size-independent part of configure_params() */
static void vgrfs_init(struct decon_kms *dk)
{
	int i, j, k;

	rmw(dk->vgrfs_dma, IDMA_IRQ, IDMA_ALL_IRQ_MASK | IDMA_IRQ_ENABLE, IDMA_IRQ_ENABLE);
	rmw(dk->vgrfs_dma, IDMA_ENABLE, IDMA_CLOCK_GATE_EN, 0);
	writel(0, dk->vgrfs_dma + IDMA_DYNAMIC_GATING_EN);
	rmw(dk->vgrfs_dma, IDMA_OUT_CON, IDMA_OUT_FRAME_ALPHA, IDMA_OUT_FRAME_ALPHA);
	rmw(dk->vgrfs_dpp, DPP_IRQ, DPP_ALL_IRQ_MASK | DPP_IRQ_ENABLE, DPP_IRQ_ENABLE);
	rmw(dk->vgrfs_dpp, DPP_ENABLE, DPP_CLOCK_GATE_EN, 0);
	writel(0, dk->vgrfs_dpp + DPP_DYNAMIC_GATING_EN);
	rmw(dk->vgrfs_dpp, DPP_LINECNT_CON, 0x3, 0x1);

	writel(1 << 20, dk->vgrfs_dpp + DPP_MAIN_H_RATIO);
	writel(1 << 20, dk->vgrfs_dpp + DPP_MAIN_V_RATIO);
	for (i = 0; i < 9; i++)
		for (j = 0; j < 8; j++)
			for (k = 0; k < 2; k++)
				writel((u32)(s32)vgrfs_h_coef[i][j], dk->vgrfs_dpp + DPP_H_COEF(i, j, k));
	for (i = 0; i < 9; i++)
		for (j = 0; j < 4; j++)
			for (k = 0; k < 2; k++)
				writel((u32)(s32)vgrfs_v_coef[i][j], dk->vgrfs_dpp + DPP_V_COEF(i, j, k));
	writel(0, dk->vgrfs_dpp + DPP_VGRF_HDR_CON);
	writel(0, dk->vgrfs_dpp + DPP_IN_CON);
}

/* the buffer; latched with DECON2's next shadow update */
static void vgrfs_set_fb(struct decon_kms *dk, struct drm_plane_state *state)
{
	struct drm_framebuffer *fb = state->fb;
	u32 w = drm_rect_width(&state->dst), h = drm_rect_height(&state->dst);
	u32 x = state->src.x1 >> 16, y = state->src.y1 >> 16;
	u32 fmt = fb->format->format == DRM_FORMAT_ARGB8888 ?
		  IDMA_FMT_ARGB8888 : IDMA_FMT_XRGB8888;

	writel((y << 16) | x, dk->vgrfs_dma + IDMA_SRC_OFFSET);
	writel((fb->height << 16) | (fb->pitches[0] / 4), dk->vgrfs_dma + IDMA_SRC_SIZE);
	writel((h << 16) | w, dk->vgrfs_dma + IDMA_IMG_SIZE);
	writel((h << 16) | w, dk->vgrfs_dpp + DPP_IMG_SIZE);
	writel((h << 16) | w, dk->vgrfs_dpp + DPP_SCALED_IMG_SIZE);
	writel(lower_32_bits(drm_fb_dma_get_gem_addr(fb, state, 0)),
	       dk->vgrfs_dma + IDMA_IN_BASE_ADDR_Y);
	writel(IDMA_IN_CON_DEFAULT | FIELD_PREP(IDMA_IMG_FORMAT, fmt),
	       dk->vgrfs_dma + IDMA_IN_CON);
}

static int decon2_start(struct decon_kms *dk, const struct drm_display_mode *mode,
			struct drm_plane_state *state)
{
	void __iomem *d2 = dk->decon2, *d0 = dk->decon;
	u32 size = (mode->vdisplay << 16) | mode->hdisplay, v;
	int ret;

	vgrfs_init(dk);
	vgrfs_set_fb(dk, state);

	/* decon_reg_init(2); DECON0's CLOCK_CONTROL_0 bit 28 is already set */
	rmw(d2, DECON_CLOCK_CONTROL_0, DECON_CC_CG_QACTIVE_MASK, 0);
	writel(DECON_SRAM1_3_SHARE, d2 + DECON_SRAM_SHARE_ENABLE);
	rmw(d2, DECON_GLOBAL_CONTROL, DECON_GC_CMD_MODE, 0);
	writel(size, d2 + DECON_BLENDER_BG_IMAGE_SIZE_0);
	writel(size, d2 + DECON_SCALED_SIZE_CONTROL_0);
	rmw(d2, DECON_HW_SW_TRIG_CONTROL, DECON_HW_TRIG_EN, DECON_HW_TRIG_EN);
	rmw(d2, DECON_OUTFIFO_DATA_ORDER, DECON_OUTFIFO_SWAP_MASK, 0);	/* RGB for DP */
	rmw(d2, DECON_DATA_PATH_CONTROL_2, GENMASK(25, 24) | GENMASK(7, 0), DECON2_NOCOMP_DPIF);
	writel(size, d2 + DECON_OUTFIFO_SIZE_CONTROL_0);
	rmw(d2, DECON_OUTFIFO_TH_CONTROL_0, 0x7, 0x5);
	rmw(d2, DECON_GLOBAL_CONTROL, DECON_GC_TEN_BPC | DECON_GC_EN_F, 0);
	writel(DECON_INT_FRAME_DONE | DECON_INT_FRAME_START, d2 + DECON_INTERRUPT_PENDING);
	writel(BIT(8) | BIT(4), d2 + DECON_EXTRA_INT_PENDING);
	writel(DECON_INT_FRAME_START | DECON_INT_EN, d2 + DECON_INTERRUPT_ENABLE);
	dk->dp_saved_270 = readl(d0 + DECON_DP_CONNECTION_CONTROL);
	rmw(d0, DECON_DP_CONNECTION_CONTROL, DECON_SEL_DP0_MASK, 2);

	/* window 4 on VGRFS, full screen, blend "copy" like DECON0's window 5 */
	writel(0x102, d0 + DECON_WIN_CONTROL_0(DP_WIN));
	writel(0, d0 + DECON_WIN_CONTROL_1(DP_WIN));
	writel(0, d0 + DECON_WIN_START_POS(DP_WIN));
	writel(((mode->vdisplay - 1) << 16) | (mode->hdisplay - 1),
	       d0 + DECON_WIN_END_POS(DP_WIN));
	writel(0, d0 + DECON_WIN_START_TIME(DP_WIN));
	rmw(d2, DECON_DATA_PATH_CONTROL_1, DECON_WIN_CHMAP_MASK(DP_WIN),
	    DECON_WIN_CHMAP(DP_WIN, DP_CH_VGRFS));
	rmw(d2, DECON_DATA_PATH_CONTROL_0, DECON_WIN_EN(DP_WIN) | DECON_WIN_MAPCOLOR_EN(DP_WIN),
	    DECON_WIN_EN(DP_WIN));

	/* decon_reg_start(): the DP side already powered the LH channel */
	rmw(d2, DECON_GLOBAL_CONTROL, DECON_GC_EN | DECON_GC_EN_F, DECON_GC_EN | DECON_GC_EN_F);
	writel(DECON_SHADOW_GLOBAL | BIT(DP_WIN), d2 + DECON_SHADOW_REG_UPDATE_REQ);
	ret = readl_poll_timeout(d2 + DECON_GLOBAL_CONTROL, v, v & DECON_GC_RUN_STATUS, 10, 20000);
	if (ret)
		drm_err(&dk->drm, "DECON2 did not start (%08x)\n", v);
	return ret;
}

/* decon_reg_stop(): window off, per-frame off, wait for idle */
static void decon2_stop(struct decon_kms *dk)
{
	void __iomem *d2 = dk->decon2;
	u32 v;

	writel(0, d2 + DECON_INTERRUPT_ENABLE);
	rmw(d2, DECON_DATA_PATH_CONTROL_0, DECON_WIN_EN(DP_WIN), 0);
	writel(DECON_SHADOW_GLOBAL | BIT(DP_WIN), d2 + DECON_SHADOW_REG_UPDATE_REQ);
	rmw(d2, DECON_GLOBAL_CONTROL, DECON_GC_EN_F, 0);
	if (readl_poll_timeout(d2 + DECON_GLOBAL_CONTROL, v, !(v & DECON_GC_RUN_STATUS),
			       100, 100000))
		drm_err(&dk->drm, "DECON2 did not stop (%08x)\n", v);
	rmw(dk->decon, DECON_DP_CONNECTION_CONTROL, DECON_SEL_DP0_MASK, dk->dp_saved_270);
}

static int decon_dp_check(struct drm_simple_display_pipe *pipe,
			  struct drm_plane_state *plane_state,
			  struct drm_crtc_state *crtc_state)
{
	struct drm_framebuffer *fb = plane_state->fb;
	int ret;

	ret = drm_atomic_helper_check_plane_state(plane_state, crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  false, false);
	if (ret || !fb || !plane_state->visible)
		return ret;

	/* full-screen window, stride a whole number of pixels */
	if (drm_rect_width(&plane_state->dst) != crtc_state->mode.hdisplay ||
	    drm_rect_height(&plane_state->dst) != crtc_state->mode.vdisplay ||
	    fb->pitches[0] % 4 || fb->pitches[0] / 4 > 0xffff)
		return -EINVAL;
	return 0;
}

/*
 * The flip is done when DECON2 has taken the shadow registers, not at the
 * next FRAME_START: an update written just after a latch sees that frame's
 * FRAME_START first, and a client told then would draw into the buffer that
 * is still being scanned out (flicker in fullscreen games).
 */
static void decon_dp_send_event(struct decon_kms *dk, struct drm_crtc *crtc, bool armed)
{
	struct drm_pending_vblank_event *event = crtc->state->event;
	unsigned long flags;

	if (!event)
		return;
	crtc->state->event = NULL;
	spin_lock_irqsave(&crtc->dev->event_lock, flags);
	if (armed && !dk->dp_event && drm_crtc_vblank_get(crtc) == 0)
		dk->dp_event = event;
	else
		drm_crtc_send_vblank_event(crtc, event);
	spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
}

/* under event_lock: hand back the held flip event */
static void decon_dp_complete_event(struct decon_kms *dk)
{
	struct drm_crtc *crtc = &dk->dp_pipe.crtc;

	drm_crtc_send_vblank_event(crtc, dk->dp_event);
	drm_crtc_vblank_put(crtc);
	dk->dp_event = NULL;
}

/* dp_lock held */
static int decon_dp_start(struct decon_kms *dk, const struct drm_display_mode *mode,
			  struct drm_plane_state *plane_state)
{
	int ret;

	/* downstream order: the DP stream and its LH channel first, then DECON2 */
	ret = exynos9820_dp_stream_on(dk->dp_bridge, mode);
	if (ret)
		return ret;
	ret = decon2_start(dk, mode, plane_state);
	if (ret) {
		decon2_stop(dk);
		exynos9820_dp_stream_off(dk->dp_bridge);
		return ret;
	}
	dk->dp_running = true;
	return 0;
}

/* dp_lock held: vblank off, the held flip handed back, DECON2 and the link stopped */
static void decon_dp_stop(struct decon_kms *dk)
{
	unsigned long flags;

	drm_crtc_vblank_off(&dk->dp_pipe.crtc);
	spin_lock_irqsave(&dk->drm.event_lock, flags);
	if (dk->dp_event)
		decon_dp_complete_event(dk);
	spin_unlock_irqrestore(&dk->drm.event_lock, flags);
	if (!dk->dp_running)
		return;
	decon2_stop(dk);
	exynos9820_dp_stream_off(dk->dp_bridge);
	dk->dp_running = false;
}

static void decon_dp_enable(struct drm_simple_display_pipe *pipe,
			    struct drm_crtc_state *crtc_state,
			    struct drm_plane_state *plane_state)
{
	struct decon_kms *dk = dp_pipe_to_decon(pipe);
	const struct drm_display_mode *mode = &crtc_state->adjusted_mode;

	guard(mutex)(&dk->dp_lock);
	drm_mode_copy(&dk->dp_mode, mode);
	if (dk->dp_sleeping) {
		/* a commit that ran on into the system sleep: the SysMMU is off, it starts on resume */
		dk->dp_wake = true;
		return;
	}
	if (decon_dp_start(dk, mode, plane_state))
		return;
	drm_info(&dk->drm, "DisplayPort: %s@%d\n", mode->name, drm_mode_vrefresh(mode));
	drm_crtc_vblank_on(&pipe->crtc);
}

static void decon_dp_disable(struct drm_simple_display_pipe *pipe)
{
	struct decon_kms *dk = dp_pipe_to_decon(pipe);

	guard(mutex)(&dk->dp_lock);
	dk->dp_wake = false;
	decon_dp_stop(dk);
}

/* before the SysMMU suspends */
static void decon_dp_suspend(struct decon_kms *dk)
{
	guard(mutex)(&dk->dp_lock);
	dk->dp_sleeping = true;
	if (!dk->dp_running)
		return;
	decon_dp_stop(dk);
	dk->dp_wake = true;
}

/* after the SysMMU has resumed: the same mode and buffer as before, the link trained again */
static void decon_dp_resume(struct decon_kms *dk)
{
	struct drm_plane_state *plane_state = dk->dp_pipe.plane.state;
	const struct drm_display_mode *mode = &dk->dp_mode;

	guard(mutex)(&dk->dp_lock);
	dk->dp_sleeping = false;
	if (!dk->dp_wake)
		return;
	dk->dp_wake = false;
	if (!plane_state || !plane_state->fb || !plane_state->visible ||
	    decon_dp_start(dk, mode, plane_state)) {
		drm_warn(&dk->drm, "DisplayPort: not started again after sleep\n");
		return;
	}
	drm_info(&dk->drm, "DisplayPort: %s@%d again after sleep\n", mode->name,
		 drm_mode_vrefresh(mode));
	drm_crtc_vblank_on(&dk->dp_pipe.crtc);
}

static void decon_dp_update(struct drm_simple_display_pipe *pipe,
			    struct drm_plane_state *old_state)
{
	struct decon_kms *dk = dp_pipe_to_decon(pipe);
	struct drm_plane_state *state = pipe->plane.state;
	u32 val;

	guard(mutex)(&dk->dp_lock);
	if (dk->dp_running && state->fb && state->visible) {
		if (readl_poll_timeout(dk->decon2 + DECON_SHADOW_REG_UPDATE_REQ, val,
				       !val, 100, 50000))
			drm_warn_once(&dk->drm, "DECON2 shadow update stuck: 0x%08x\n", val);
		vgrfs_set_fb(dk, state);
		writel(DECON_SHADOW_GLOBAL | BIT(DP_WIN),
		       dk->decon2 + DECON_SHADOW_REG_UPDATE_REQ);
	}
	decon_dp_send_event(dk, &pipe->crtc, dk->dp_running);
}

static int decon_dp_enable_vblank(struct drm_simple_display_pipe *pipe)
{
	return 0;	/* FRAME_START is on whenever DECON2 runs */
}

static void decon_dp_disable_vblank(struct drm_simple_display_pipe *pipe)
{
}

static const struct drm_simple_display_pipe_funcs decon_dp_pipe_funcs = {
	.check = decon_dp_check,
	.update = decon_dp_update,
	.enable = decon_dp_enable,
	.disable = decon_dp_disable,
	.enable_vblank = decon_dp_enable_vblank,
	.disable_vblank = decon_dp_disable_vblank,
};

static irqreturn_t decon2_irq(int irq, void *data)
{
	struct decon_kms *dk = data;
	u32 pend = readl(dk->decon2 + DECON_INTERRUPT_PENDING) &
		   (DECON_INT_FRAME_START | DECON_INT_FRAME_DONE | DECON_INT_EXTRA);

	if (!pend)
		return IRQ_NONE;
	writel(pend, dk->decon2 + DECON_INTERRUPT_PENDING);
	if (pend & DECON_INT_FRAME_START) {
		drm_crtc_handle_vblank(&dk->dp_pipe.crtc);
		spin_lock(&dk->drm.event_lock);
		if (dk->dp_event && !(readl(dk->decon2 + DECON_SHADOW_REG_UPDATE_REQ) &
				      (DECON_SHADOW_GLOBAL | BIT(DP_WIN))))
			decon_dp_complete_event(dk);
		spin_unlock(&dk->drm.event_lock);
	}
	return IRQ_HANDLED;
}

/* DECON2's FRAME_START has no node in our DT yet: map the GIC SPI here */
static int decon2_map_irq(struct decon_kms *dk)
{
	struct device_node *gic = of_irq_find_parent(dk->drm.dev->of_node);
	struct irq_fwspec spec = {
		.param_count = 3,
		.param = { 0 /* GIC_SPI */, DECON2_IRQ_FRAME_START, IRQ_TYPE_LEVEL_HIGH },
	};
	int irq;

	if (!gic)
		return -ENODEV;
	spec.fwnode = of_fwnode_handle(gic);
	irq = irq_create_fwspec_mapping(&spec);
	of_node_put(gic);
	return irq ?: -EINVAL;
}

static void decon_put_bridge(void *bridge)
{
	drm_bridge_put(bridge);
}

/* the DP output, if the DP controller is there; the panel works without it */
static int decon_dp_init(struct decon_kms *dk)
{
	struct drm_device *drm = &dk->drm;
	struct device *dev = drm->dev;
	struct drm_connector *connector;
	struct device_node *np;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "samsung,exynos9820-dp");
	if (!np || !of_device_is_available(np)) {
		of_node_put(np);
		return 0;
	}
	dk->dp_bridge = of_drm_find_and_get_bridge(np);
	of_node_put(np);
	if (!dk->dp_bridge) {
		drm_warn(drm, "DisplayPort controller not bound, no external output\n");
		return 0;
	}
	ret = devm_add_action_or_reset(dev, decon_put_bridge, dk->dp_bridge);
	if (ret)
		return ret;

	dk->decon2 = devm_ioremap(dev, DECON2_BASE, 0x1000);
	dk->vgrfs_dma = devm_ioremap(dev, VGRFS_DMA_BASE, 0x1000);
	dk->vgrfs_dpp = devm_ioremap(dev, VGRFS_DPP_BASE, 0x1000);
	if (!dk->decon2 || !dk->vgrfs_dma || !dk->vgrfs_dpp)
		return -ENOMEM;
	if (readl(dk->decon2 + DECON_GLOBAL_CONTROL) & DECON_GC_RUN_STATUS) {
		drm_warn(drm, "DECON2 already running, no external output\n");
		return 0;
	}

	ret = drm_simple_display_pipe_init(drm, &dk->dp_pipe, &decon_dp_pipe_funcs,
					   decon_formats, ARRAY_SIZE(decon_formats),
					   NULL, NULL);
	if (ret)
		return ret;
	ret = drm_bridge_attach(&dk->dp_pipe.encoder, dk->dp_bridge, NULL,
				DRM_BRIDGE_ATTACH_NO_CONNECTOR);
	if (ret)
		return ret;
	connector = drm_bridge_connector_init(drm, &dk->dp_pipe.encoder);
	if (IS_ERR(connector))
		return PTR_ERR(connector);
	ret = drm_connector_attach_encoder(connector, &dk->dp_pipe.encoder);
	if (ret)
		return ret;

	dk->dp_irq = decon2_map_irq(dk);
	if (dk->dp_irq < 0)
		return dk->dp_irq;
	return devm_request_irq(dev, dk->dp_irq, decon2_irq, 0, "decon2", dk);
}

/*
 * The link's error bits, logged and cleared: DSIM's (the vendor driver counts underruns) and DECON's extra
 * interrupt causes (it calls BUG() on a timeout). Neither has an interrupt of its own here, so they are read at
 * each frame start and around each held command sequence. After a hand upload sent in the middle of a frame
 * (2026-11-08) DSIM had UNDER_RUN and ABNRMAL_CMD_ST, DECON TIME_OUT, and no frame started again.
 */
#define DSIM_INTSRC			0x0050
#define DSIM_INTSRC_ERRORS		(BIT(27) | GENMASK(23, 19))	/* PH overflow, invalid SFR, abnormal
								   command, LPRX/BTA timeouts, underrun */
#define DECON_EXTRA_ERRORS		(BIT(8) | BIT(4))		/* resource conflict, timeout */
#define DSIM_INTSRC_LPRX_TOUT		BIT(21)
#define DSIM_INTSRC_BTA_TOUT		BIT(20)
#define DSIM_INTSRC_RX_DATA_DONE	BIT(18)
#define DSIM_INTSRC_RX_ECC		BIT(15)
#define DSIM_INTSRC_RX_CRC		BIT(14)
#define DSIM_INTSRC_RX			(DSIM_INTSRC_LPRX_TOUT | DSIM_INTSRC_BTA_TOUT | DSIM_INTSRC_RX_DATA_DONE | \
					 DSIM_INTSRC_RX_ECC | DSIM_INTSRC_RX_CRC)

static void decon_check_errors(struct decon_kms *dk, const char *when)
{
	u32 dsim = readl(dk->dsim + DSIM_INTSRC) & DSIM_INTSRC_ERRORS;
	u32 extra = readl(dk->decon + DECON_EXTRA_INT_PENDING) & DECON_EXTRA_ERRORS;

	if (!dsim && !extra)
		return;
	writel(dsim, dk->dsim + DSIM_INTSRC);
	writel(extra, dk->decon + DECON_EXTRA_INT_PENDING);
	dev_warn_ratelimited(dk->drm.dev, "link errors %s: DSIM 0x%08x, DECON 0x%03x\n", when, dsim, extra);
}

static irqreturn_t decon_irq(int irq, void *data)
{
	struct decon_kms *dk = data;
	u32 pend = readl(dk->decon + DECON_INTERRUPT_PENDING) &
		   (DECON_INT_FRAME_START | DECON_INT_FRAME_DONE |
		    DECON_INT_EXTRA);

	/*
	 * The line is FRAME_START's alone (SPI 183; FRAME_DONE and EXTRA have 184 and 189, not wired here), so the
	 * other two bits are only cleared along with it, and whether a frame is running is DECON's own idle status
	 * (decon_frame_running()). Until 2026-11-08 the FRAME_DONE cleared here, always the frame before's, was
	 * taken for this one's: a hold never waited for the frame under way.
	 */
	if (!(pend & DECON_INT_FRAME_START))
		return IRQ_NONE;
	writel(pend, dk->decon + DECON_INTERRUPT_PENDING);

	drm_crtc_handle_vblank(&dk->pipe.crtc);
	decon_trig_idle(dk);
	decon_check_errors(dk, "at a frame start");

	spin_lock(&dk->trig_lock);
	dk->frame_at = ktime_get();
	if (dk->trig_held)
		dk->held_frames++;
	spin_unlock(&dk->trig_lock);
	return IRQ_HANDLED;
}

static const struct drm_mode_config_funcs decon_mode_config_funcs = {
	/* front-buffer writers (fbdev, DirtyFB) must commit to get a frame */
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

DEFINE_DRM_GEM_DMA_FOPS(decon_fops);

static const struct drm_driver decon_driver = {
	.driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	/* "exynos": Mesa's kmsro then renders with panfrost into our buffers */
	.name = "exynos",
	.desc = "Exynos 9820 DECON handover",
	.major = 1,
	.minor = 0,
	.fops = &decon_fops,
	DRM_GEM_DMA_DRIVER_OPS,
	DRM_FBDEV_DMA_DRIVER_OPS,
};

/*
 * DECON0 and DSIM0 as they are, for comparing one boot with another: after Android rebooted into this kernel
 * (2026-11-08), the link stopped at the first low power mode, every warm boot after it too, and a power-off cured
 * it. Eight words to a line, lines of zeros left out; the counters are read again 50 ms on, to show whether the
 * panel still sends TE and DECON still starts frames. The ranges are Stage A's (DPU-SPEC.md 7), read the same way
 * without harm, except DSIM's FIFO ports: reading RXFIFO pops it.
 */
static void decon_print_regs(struct decon_kms *dk, struct drm_printer *p, const char *why)
{
	static const struct {
		const char *name;
		bool dsim;
		u32 start, end;
	} blocks[] = {
		{ "decon", false, 0x0000, 0x02a8 },
		{ "decon", false, 0x1000, 0x1120 },
		{ "dsim", true, 0x0000, 0x0100 },
	};
	unsigned int b, i;
	u32 te, frames, off, v[8];

	for (b = 0; b < ARRAY_SIZE(blocks); b++) {
		void __iomem *base = blocks[b].dsim ? dk->dsim : dk->decon;

		for (off = blocks[b].start; off < blocks[b].end; off += sizeof(v)) {
			bool any = false;

			for (i = 0; i < ARRAY_SIZE(v); i++) {
				u32 reg = off + 4 * i;

				v[i] = reg >= blocks[b].end ||
				       (blocks[b].dsim && reg >= DSIM_PKTHDR && reg <= DSIM_RXFIFO) ?
				       0 : readl(base + reg);
				any |= v[i];
			}
			if (any)
				drm_printf(p, "%s%s+%04x %08x %08x %08x %08x %08x %08x %08x %08x\n", why,
					   blocks[b].name, off, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
		}
	}

	te = readl(dk->decon + DECON_HW_TE_CNT);
	frames = readl(dk->decon + DECON_FRAME_COUNT);
	msleep(50);
	drm_printf(p, "%sTE %08x -> %08x, frames %08x -> %08x in 50 ms\n", why, te,
		   readl(dk->decon + DECON_HW_TE_CNT), frames, readl(dk->decon + DECON_FRAME_COUNT));
}

static int decon_regs_show(struct seq_file *m, void *data)
{
	struct drm_debugfs_entry *entry = m->private;
	struct drm_printer p = drm_seq_file_printer(m);

	decon_print_regs(to_decon(entry->dev), &p, "");
	return 0;
}

/* Refuse anything but the state S-Boot is known to leave (DPU-SPEC.md 7). */
static int decon_check_handover(struct decon_kms *dk)
{
	struct device *dev = dk->drm.dev;
	struct drm_printer p = drm_info_printer(dev);
	u32 ctrl, trig, path0, path1;
	unsigned int w, nwin = 0;
	u32 size;

	decon_print_regs(dk, &p, "handover: ");
	decon_check_errors(dk, "at the handover");
	ctrl = readl(dk->decon + DECON_GLOBAL_CONTROL);
	trig = readl(dk->decon + DECON_HW_SW_TRIG_CONTROL);
	path0 = readl(dk->decon + DECON_DATA_PATH_CONTROL_0);
	path1 = readl(dk->decon + DECON_DATA_PATH_CONTROL_1);

	if ((ctrl & DECON_GLOBAL_RUN) != DECON_GLOBAL_RUN ||
	    (trig & (DECON_HW_TRIG_EN | DECON_HW_TRIG_MASK_DECON)) !=
	    DECON_HW_TRIG_EN) {
		dev_err(dev, "DECON not running continuously (0x%08x 0x%08x)\n",
			ctrl, trig);
		return -ENODEV;
	}

	for (w = 0; w < DECON_NR_WINDOWS; w++) {
		if (path0 & BIT(4 * w)) {
			dk->win = w;
			nwin++;
		}
	}
	if (nwin != 1 || ((path1 >> (4 * dk->win)) & 7) != 0) {
		dev_err(dev, "expected one window on GF0 (0x%08x 0x%08x)\n",
			path0, path1);
		return -ENODEV;
	}

	dk->boot_in_con = readl(dk->idma + IDMA_IN_CON);
	dk->boot_src_size = readl(dk->idma + IDMA_SRC_SIZE);
	dk->boot_base = readl(dk->idma + IDMA_IN_BASE_ADDR_Y);
	/* (height << 16) | width, as S-Boot set it up for the panel it lit */
	size = readl(dk->decon + DECON_BLENDER_BG_IMAGE_SIZE_0);
	dk->width = size & 0xffff;
	dk->height = size >> 16;
	/* only the panels of the S10 family: S10e 1080x2280, S10 and S10+ 1440x3040 */
	if (readl(dk->idma + IDMA_IMG_SIZE) != size ||
	    (size != ((2280 << 16) | 1080) && size != ((3040 << 16) | 1440)) ||
	    FIELD_GET(IDMA_IMG_FORMAT, dk->boot_in_con) != IDMA_FMT_ARGB8888) {
		dev_err(dev, "unexpected boot scanout (size 0x%08x, IN_CON 0x%08x)\n",
			size, dk->boot_in_con);
		return -ENODEV;
	}

	dev_info(dev, "taking over window %u, GF0 at 0x%08x, %ux%u\n", dk->win,
		 dk->boot_base, dk->width, dk->height);
	return 0;
}

/* DSI host on S-Boot's link: short and long writes through the command FIFO */

/*
 * IDLE_STATUS is what the vendor driver waits for before partial-update commands ("previous frame data must be
 * finished to transfer"). It was set with the trigger masked in low power mode, clear at the handover with frames
 * running at 60 Hz. A FRAME_START not handled yet counts too.
 */
static bool decon_frame_running(struct decon_kms *dk)
{
	return !(readl(dk->decon + DECON_GLOBAL_CONTROL) & DECON_GC_IDLE_STATUS) ||
	       (readl(dk->decon + DECON_INTERRUPT_PENDING) & DECON_INT_FRAME_START);
}

/**
 * exynos9820_decon_hold_frames - keep frames off the link around a command sequence
 * @host: the panel's DSI host
 * @hold: true before the sequence, false after it
 *
 * Commands go out through the command FIFO as they come, and a frame (2Ch/3Ch) can reach the panel between two of
 * them. Most sequences do not mind. Two on the S6E3FA7 do: a B0h offset is taken by whatever packet comes next, and
 * a side RAM upload (75h, then 4Ch/5Ch) kept only its first third while the shell drew (2026-11-08). While held,
 * the TE trigger stays masked, and holding waits for a frame already under way to end; letting go starts the
 * frames that were wanted meanwhile.
 *
 * Return: when letting go, how many frame interrupts came while held, which should be none: any is a frame that
 * reached the link inside the sequence, and the caller may send it again. 0 when holding.
 */
unsigned int exynos9820_decon_hold_frames(struct mipi_dsi_host *host, bool hold)
{
	struct decon_kms *dk = container_of(host, struct decon_kms, dsi_host);
	unsigned long flags;
	unsigned int frames;
	bool running;

	spin_lock_irqsave(&dk->trig_lock, flags);
	frames = dk->held_frames;
	if (hold) {
		if (!dk->trig_held++) {
			dk->held_at = ktime_get();
			dk->held_frames = 0;
			frames = 0;
			if (!dk->trig_masked)
				decon_mask(dk);
		}
	} else if (WARN_ON_ONCE(!dk->trig_held)) {
		frames = 0;
	} else if (!--dk->trig_held) {
		dk->held_frames = 0;
		/*
		 * Letting go always starts frames again, two as after an update, whatever was wanted meanwhile: a
		 * commit that landed in the hold may have been counted off by a frame that got in, and on 2026-11-27
		 * the frames never came back after the first AOD's side RAM upload. Two frames of the same picture cost
		 * the link ~33 ms; the trigger then masks itself again once nothing wants more.
		 */
		dk->trig_frames = max(dk->trig_frames, 2u);
		if (dk->trig_masked && !dk->sleeping)
			decon_unmask(dk);
		decon_watch(dk);
	}
	spin_unlock_irqrestore(&dk->trig_lock, flags);

	if (!hold) {
		decon_check_errors(dk, "in a held sequence");
		return frames;
	}

	if (READ_ONCE(dk->trig_held) > 1)
		return 0;
	decon_check_errors(dk, "before a held sequence");
	if (read_poll_timeout(decon_frame_running, running, !running, 100, 50000, false, dk))
		dev_warn_ratelimited(dk->drm.dev, "a frame did not end in 50 ms\n");
	/* from here on: the frame waited for is not one that got in, a frame still running is */
	spin_lock_irqsave(&dk->trig_lock, flags);
	dk->held_frames = running;
	spin_unlock_irqrestore(&dk->trig_lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(exynos9820_decon_hold_frames);

/**
 * exynos9820_decon_note_lpm - what the panel's low power mode is now, for the stall report
 * @host: the panel's DSI host
 * @nits: 0 for the normal mode, else the low power mode's level
 */
/*
 * Whether nothing has gone to the panel for at least ms: the trigger masked, no hold, no frame since. For work the
 * panel driver would rather do between pictures than inside one, such as a side RAM upload.
 */
bool exynos9820_decon_idle(struct mipi_dsi_host *host, unsigned int ms)
{
	struct decon_kms *dk = container_of(host, struct decon_kms, dsi_host);
	unsigned long flags;
	bool idle;

	spin_lock_irqsave(&dk->trig_lock, flags);
	idle = dk->trig_masked && !dk->trig_held && !dk->sleeping &&
	       ktime_ms_delta(ktime_get(), dk->frame_at) >= ms;
	spin_unlock_irqrestore(&dk->trig_lock, flags);
	return idle;
}
EXPORT_SYMBOL_GPL(exynos9820_decon_idle);

void exynos9820_decon_note_lpm(struct mipi_dsi_host *host, unsigned int nits)
{
	struct decon_kms *dk = container_of(host, struct decon_kms, dsi_host);

	WRITE_ONCE(dk->panel_lpm, nits);
}
EXPORT_SYMBOL_GPL(exynos9820_decon_note_lpm);

/**
 * exynos9820_decon_set_recover - how the panel brings its TE back, when the frame watchdog finds it quiet
 * @host: the panel's DSI host
 * @recover: called with a level (0: the fault test, stop TE; 1: TE on again; 2: the panel's whole init sequence),
 *	     from process context; NULL when the panel goes away (it then waits for a call under way)
 * @priv: for @recover
 */
void exynos9820_decon_set_recover(struct mipi_dsi_host *host, int (*recover)(void *priv, unsigned int level),
				  void *priv)
{
	struct decon_kms *dk = container_of(host, struct decon_kms, dsi_host);

	guard(mutex)(&dk->recover_lock);
	dk->panel_recover = recover;
	dk->panel_priv = priv;
}
EXPORT_SYMBOL_GPL(exynos9820_decon_set_recover);

static int decon_panel_recover(struct decon_kms *dk, unsigned int level)
{
	guard(mutex)(&dk->recover_lock);
	return dk->panel_recover ? dk->panel_recover(dk->panel_priv, level) : -ENODEV;
}

/*
 * The stall report: everything that says which side stopped, read the way the handover reads it (no FIFO port).
 * Returns whether the panel's TE counter moved in 50 ms.
 */
static bool decon_stall_report(struct decon_kms *dk, unsigned int step, s64 ms)
{
	u32 te0, te1, fc0, fc1, trig, shadow, pend, fifo;
	unsigned int frames, held;
	bool vblank, masked, idle;
	unsigned long flags;

	te0 = readl(dk->decon + DECON_HW_TE_CNT);
	fc0 = readl(dk->decon + DECON_FRAME_COUNT);
	msleep(50);
	te1 = readl(dk->decon + DECON_HW_TE_CNT);
	fc1 = readl(dk->decon + DECON_FRAME_COUNT);
	trig = readl(dk->decon + DECON_HW_SW_TRIG_CONTROL);
	shadow = readl(dk->decon + DECON_SHADOW_REG_UPDATE_REQ);
	pend = readl(dk->decon + DECON_INTERRUPT_PENDING);
	idle = readl(dk->decon + DECON_GLOBAL_CONTROL) & DECON_GC_IDLE_STATUS;
	fifo = readl(dk->dsim + DSIM_FIFOCTRL);

	spin_lock_irqsave(&dk->trig_lock, flags);
	frames = dk->trig_frames;
	vblank = dk->trig_vblank;
	masked = dk->trig_masked;
	held = dk->trig_held;
	spin_unlock_irqrestore(&dk->trig_lock, flags);

	dev_warn(dk->drm.dev,
		 "no frame for %lld ms with frames wanted (step %u): TE %08x -> %08x in 50 ms (%s), frame count %08x -> %08x (%s), trigger %08x (%s, driver: %s), shadow %08x, %s, pending %08x, DSIM FIFO %08x; wanted: frames %u, vblank %d, psr %d; held %u; panel lpm %u\n",
		 ms, step, te0, te1, te0 != te1 ? "the panel sends TE" : "NO TE from the panel",
		 fc0, fc1, fc0 != fc1 ? "frames run, no FRAME_START seen" : "no frames",
		 trig, trig & DECON_HW_TRIG_MASK_DECON ? "masked" : "unmasked", masked ? "masked" : "unmasked",
		 shadow, idle ? "idle" : "busy", pend, fifo, frames, vblank, READ_ONCE(psr), held,
		 READ_ONCE(dk->panel_lpm));
	decon_check_errors(dk, "in a stall");
	return te0 != te1;
}

/* the trigger masked and let go again, as the hardware sees it, whatever the driver thought it was */
static void decon_rearm(struct decon_kms *dk, bool shadow)
{
	unsigned long flags;

	spin_lock_irqsave(&dk->trig_lock, flags);
	decon_mask(dk);
	if (shadow)
		writel(DECON_SHADOW_GLOBAL | BIT(dk->win), dk->decon + DECON_SHADOW_REG_UPDATE_REQ);
	if (!dk->trig_held && !dk->sleeping)
		decon_unmask(dk);
	spin_unlock_irqrestore(&dk->trig_lock, flags);
}

/*
 * Frames wanted (an update, a vblank reference, psr=0), nothing holding them back, and no FRAME_START for STALL_MS:
 * reported (decon_stall_report: whether the panel's TE moves says which side stopped), then healed a step at a time,
 * STALL_MS apart, until a frame starts:
 *   1. the trigger masked and let go again (a re-arm that did not reach the hardware);
 *   2. no TE: the panel's TE on again; then the trigger again, with a fresh shadow update request;
 *   3. no TE: the panel's whole init sequence (it leaves its low power mode); then the trigger again;
 *   4. the frames wanted are dropped and pending vblank events completed without a frame, so the compositor goes on
 *      (it was waiting for a page flip for ever); its next update starts the watch over.
 * Until a frame starts, the steps go on in that order, every STALL_RETRY_MS after the fourth, each reported until then
 * and once a minute after. A hold that was never let go is let go first. "frames are back" says after which step.
 */
static void decon_stall_work(struct work_struct *work)
{
	struct decon_kms *dk = container_of(to_delayed_work(work), struct decon_kms, stall_work);
	unsigned int step, next_ms = STALL_MS;
	ktime_t now = ktime_get(), last;
	unsigned long flags;
	bool want, te;
	u32 te0;
	s64 ms;

	spin_lock_irqsave(&dk->trig_lock, flags);
	if (dk->heal_step && ktime_after(dk->frame_at, dk->stalled_at)) {
		dev_info(dk->drm.dev, "frames are back, %lld ms after the stall was seen, after step %u\n",
			 ktime_ms_delta(dk->frame_at, dk->stalled_at), dk->heal_step);
		dk->heal_step = 0;
	}
	if (dk->trig_held && ktime_ms_delta(now, dk->held_at) > HOLD_MAX_MS) {
		dev_warn(dk->drm.dev, "a held sequence (%u deep) was not let go in %lld ms: let go\n",
			 dk->trig_held, ktime_ms_delta(now, dk->held_at));
		dk->trig_held = 0;
		dk->trig_frames = max(dk->trig_frames, 2u);
		if (!dk->sleeping)
			decon_unmask(dk);
	}
	want = dk->trig_frames || dk->trig_vblank || !READ_ONCE(psr);
	if (!want || dk->trig_held || dk->sleeping) {
		/*
		 * The next update, vblank reference, release or resume watches again; a hold is watched until let go.
		 * A stall being healed stays one until a frame starts: its steps go on with the next update.
		 */
		if (want && dk->trig_held)
			decon_watch(dk);
		spin_unlock_irqrestore(&dk->trig_lock, flags);
		return;
	}
	last = ktime_after(dk->frame_at, dk->armed_at) ? dk->frame_at : dk->armed_at;
	if (ktime_ms_delta(now, last) < STALL_MS) {
		mod_delayed_work(dk->wq, &dk->stall_work,
				 msecs_to_jiffies(STALL_MS - ktime_ms_delta(now, last) + 1));
		spin_unlock_irqrestore(&dk->trig_lock, flags);
		return;
	}
	if (!dk->heal_step)
		dk->stalled_at = now;
	step = ++dk->heal_step;
	ms = ktime_ms_delta(now, dk->frame_at);
	spin_unlock_irqrestore(&dk->trig_lock, flags);

	/* steps 1-4 each reported; after that the cycle every STALL_RETRY_MS, reported once a minute */
	if (step <= 4 || !((step - 5) % (4 * 60000 / (STALL_RETRY_MS + 3 * STALL_MS)))) {
		te = decon_stall_report(dk, step, ms);
	} else {
		te0 = readl(dk->decon + DECON_HW_TE_CNT);
		msleep(50);
		te = te0 != readl(dk->decon + DECON_HW_TE_CNT);
	}

	switch ((step - 1) % 4 + 1) {
	case 1:
		decon_rearm(dk, false);
		break;
	case 2:
		if (!te && READ_ONCE(dk->fault_skip_te_on)) {
			WRITE_ONCE(dk->fault_skip_te_on, false);
			dev_warn(dk->drm.dev, "fault test: the panel's TE is not switched on in this step\n");
		} else if (!te) {
			decon_panel_recover(dk, 1);
		}
		decon_rearm(dk, true);
		break;
	case 3:
		if (!te)
			dev_warn(dk->drm.dev, "the panel's init sequence again: %d\n", decon_panel_recover(dk, 2));
		decon_rearm(dk, true);
		break;
	default:
		if (step == 4)
			dev_warn(dk->drm.dev, "still no frame: the frames wanted are dropped, vblank events completed\n");
		spin_lock_irqsave(&dk->trig_lock, flags);
		dk->trig_frames = 0;
		spin_unlock_irqrestore(&dk->trig_lock, flags);
		local_irq_save(flags);
		drm_crtc_handle_vblank(&dk->pipe.crtc);
		local_irq_restore(flags);
		next_ms = STALL_RETRY_MS;
		break;
	}
	mod_delayed_work(dk->wq, &dk->stall_work, msecs_to_jiffies(next_ms));
}

/*
 * fault: tests of the frame watchdog, on the phone, with someone watching the screen. 1: the next re-arm of the TE
 * trigger is not written (the driver thinks it is unmasked, as on 2026-11-27 if the trigger side failed); 2: the
 * panel stops its TE (as if the panel side failed). The watchdog should report the stall within STALL_MS of the next
 * update and bring the frames back ("frames are back"). Reads back 0.
 */
static void decon_dsi_reset_fifos(struct decon_kms *dk, const char *why);

static struct decon_kms *decon_one;
static DEFINE_MUTEX(decon_one_lock);

static int decon_fault_set(const char *val, const struct kernel_param *kp)
{
	struct decon_kms *dk;
	unsigned long flags;
	unsigned int f;
	int ret;

	ret = kstrtouint(val, 0, &f);
	if (ret)
		return ret;
	guard(mutex)(&decon_one_lock);
	dk = decon_one;
	if (!dk)
		return -ENODEV;
	switch (f) {
	case 0:
		return 0;
	case 1:
		spin_lock_irqsave(&dk->trig_lock, flags);
		dk->fault_lost_unmask = true;
		spin_unlock_irqrestore(&dk->trig_lock, flags);
		dev_warn(dk->drm.dev, "fault test: the next re-arm of the TE trigger will not be written\n");
		return 0;
	case 2:
	case 3:
		/* 3: as 2, and step 2 leaves the TE off, so that step 3's init sequence is what heals (01:25 at boot) */
		WRITE_ONCE(dk->fault_skip_te_on, f == 3);
		ret = decon_panel_recover(dk, 0);
		dev_warn(dk->drm.dev, "fault test: the panel's TE off%s: %d\n",
			 f == 3 ? ", and not on again in step 2" : "", ret);
		return ret;
	case 4:
		scoped_guard(mutex, &dk->dsi_lock)
			decon_dsi_reset_fifos(dk, "fault test");
		return 0;
	default:
		return -EINVAL;
	}
}

static int decon_fault_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "0\n");
}

static const struct kernel_param_ops decon_fault_ops = {
	.set = decon_fault_set,
	.get = decon_fault_get,
};
module_param_cb(fault, &decon_fault_ops, NULL, 0644);
MODULE_PARM_DESC(fault, "test the frame watchdog: 1 loses the next trigger re-arm, 2 stops the panel's TE, "
		 "3 stops it so that only the init sequence brings it back, 4 empties the DSI command FIFOs");

static int dsim_wait_clear(struct decon_kms *dk, u32 bits)
{
	u32 val;

	return readl_poll_timeout(dk->dsim + DSIM_FIFOCTRL, val, !(val & bits),
				  10, 100000);
}

/*
 * The command FIFOs emptied (dsi_lock), as mainline's samsung-dsim does at link init: their nInit bits cleared, then
 * set again. After a packet that got stuck part way, its payload words stay in the FIFO, and the next packet's header
 * takes them for its own: every packet after it is shifted, and with the level 2 key open, image bytes as command
 * bytes write the DDI's registers (0xff and 0xcc in the hands). The link is then marked dirty until the panel's
 * next init sequence: the panel sends no hands upload over it meanwhile.
 */
static void decon_dsi_reset_fifos(struct decon_kms *dk, const char *why)
{
	u32 before = readl(dk->dsim + DSIM_FIFOCTRL);

	writel(before & ~DSIM_NINIT_CMD, dk->dsim + DSIM_FIFOCTRL);
	usleep_range(1000, 2000);
	writel(before | DSIM_NINIT_CMD, dk->dsim + DSIM_FIFOCTRL);
	usleep_range(1000, 2000);
	dk->link_dirty = true;
	dev_warn(dk->drm.dev, "DSI command FIFOs emptied (%s): FIFOCTRL 0x%08x -> 0x%08x; the link is dirty\n",
		 why, before, readl(dk->dsim + DSIM_FIFOCTRL));
}

bool exynos9820_decon_link_dirty(struct mipi_dsi_host *host, bool clear)
{
	struct decon_kms *dk = container_of(host, struct decon_kms, dsi_host);
	bool dirty;

	guard(mutex)(&dk->dsi_lock);
	dirty = dk->link_dirty;
	if (clear)
		dk->link_dirty = false;
	return dirty;
}
EXPORT_SYMBOL_GPL(exynos9820_decon_link_dirty);

/* one packet into the command FIFO (dsi_lock): its payload, then its header, then until the header has gone */
static int decon_dsi_send(struct decon_kms *dk, const struct mipi_dsi_packet *pkt, bool bta)
{
	u32 val;
	size_t i;
	int ret;

	ret = dsim_wait_clear(dk, DSIM_FULL_PH_SFR);
	for (i = 0; !ret && i < pkt->payload_length; i += 4) {
		size_t n = min_t(size_t, 4, pkt->payload_length - i);

		val = 0;
		memcpy(&val, pkt->payload + i, n);
		ret = dsim_wait_clear(dk, DSIM_FULL_PL_SFR);
		if (!ret)
			writel(le32_to_cpu((__force __le32)val),
			       dk->dsim + DSIM_PAYLOAD);
	}
	if (!ret) {
		writel(pkt->header[0] | pkt->header[1] << 8 | pkt->header[2] << 16 |
		       (bta ? DSIM_PKTHDR_BTA : 0), dk->dsim + DSIM_PKTHDR);
		ret = readl_poll_timeout(dk->dsim + DSIM_FIFOCTRL, val,
					 val & DSIM_EMPTY_PH_SFR, 10, 100000);
	}
	if (ret) {
		dev_warn_ratelimited(dk->drm.dev,
				     "DSIM FIFO stuck (FIFOCTRL 0x%08x)\n",
				     readl(dk->dsim + DSIM_FIFOCTRL));
		if (!dk->stuck_dumped) {
			struct drm_printer p = drm_info_printer(dk->drm.dev);

			dk->stuck_dumped = true;
			decon_print_regs(dk, &p, "stuck: ");
		}
		decon_dsi_reset_fifos(dk, "a stuck packet");
	}
	return ret;
}

/*
 * What the panel sent back after a bus turnaround, as the vendor's dsim_read_data() parses it: an error report
 * (its bits kept for the caller), an EoTp, a short read response of 1 or 2 bytes, or a long one, its payload in the
 * words after its header. Returns the bytes read into buf (at most len), or a negative error.
 */
static ssize_t decon_dsi_rx(struct decon_kms *dk, u8 *buf, size_t len, u16 *err_report)
{
	unsigned int depth = DSIM_RX_FIFO_DEPTH;
	ssize_t got = -ENODATA;
	u32 w, n, i;

	*err_report = 0;
	do {
		w = readl(dk->dsim + DSIM_RXFIFO);
		switch (w & 0xff) {
		case MIPI_DSI_RX_ACKNOWLEDGE_AND_ERROR_REPORT:
			*err_report |= (w >> 8) & 0xffff;
			break;
		case MIPI_DSI_RX_END_OF_TRANSMISSION:
			break;
		case MIPI_DSI_RX_DCS_SHORT_READ_RESPONSE_1BYTE:
		case MIPI_DSI_RX_GENERIC_SHORT_READ_RESPONSE_1BYTE:
			if (len >= 1)
				buf[0] = (w >> 8) & 0xff;
			got = min_t(size_t, len, 1);
			break;
		case MIPI_DSI_RX_DCS_SHORT_READ_RESPONSE_2BYTE:
		case MIPI_DSI_RX_GENERIC_SHORT_READ_RESPONSE_2BYTE:
			for (i = 0; i < 2 && i < len; i++)
				buf[i] = (w >> (8 + 8 * i)) & 0xff;
			got = min_t(size_t, len, 2);
			break;
		case MIPI_DSI_RX_DCS_LONG_READ_RESPONSE:
		case MIPI_DSI_RX_GENERIC_LONG_READ_RESPONSE:
			n = (w >> 8) & 0xffff;
			for (i = 0; i < n; i++) {
				if (!(i % 4))
					w = readl(dk->dsim + DSIM_RXFIFO);
				if (i < len)
					buf[i] = (w >> (8 * (i % 4))) & 0xff;
			}
			got = min_t(size_t, len, n);
			break;
		default:
			dev_warn_ratelimited(dk->drm.dev, "DSI read: an unknown packet 0x%08x\n", w);
			return -EPROTO;
		}
	} while (!(readl(dk->dsim + DSIM_FIFOCTRL) & DSIM_EMPTY_RX) && --depth);
	if (!depth)
		return -EOVERFLOW;
	return got;
}

/*
 * One read (dsi_lock): the largest answer allowed, then the request with the bus turned over, as the vendor does.
 * On 2026-11-28 02:00:59, right after a low power mode entry, the panel answered 0Ah and 05h after the turnaround
 * timeout (BTA_TOUT, the vendor's 0xff escape clocks): its answer to 0Ah was in the RX FIFO when 0Dh was read. A late
 * answer can meet the next packet on the link. So the timeout is at its largest for a read, and after one the read
 * waits here for a late answer, with the link still the read's (dsi_lock, and the frames held by the caller).
 */
static ssize_t decon_dsi_read_once(struct decon_kms *dk, const struct mipi_dsi_msg *msg,
				   const struct mipi_dsi_packet *max, const struct mipi_dsi_packet *pkt,
				   unsigned int *late_us)
{
	u8 cmd = msg->tx_len ? ((const u8 *)msg->tx_buf)[0] : 0;
	unsigned int stale = 0;
	u32 val, fifo;
	u16 report;
	ssize_t got;
	ktime_t t0;
	int ret;

	*late_us = 0;
	/* nothing left over from an earlier read, and the RX causes cleared */
	while (!(readl(dk->dsim + DSIM_FIFOCTRL) & DSIM_EMPTY_RX) && stale < DSIM_RX_FIFO_DEPTH) {
		readl(dk->dsim + DSIM_RXFIFO);
		stale++;
	}
	if (stale)
		dev_warn_ratelimited(dk->drm.dev, "DSI read %02x: %u stale words in the RX FIFO\n", cmd, stale);
	writel(DSIM_INTSRC_RX, dk->dsim + DSIM_INTSRC);

	ret = decon_dsi_send(dk, max, false);
	if (!ret)
		ret = decon_dsi_send(dk, pkt, true);
	if (ret)
		return ret;
	ret = readl_poll_timeout(dk->dsim + DSIM_INTSRC, val,
				 val & (DSIM_INTSRC_RX_DATA_DONE | DSIM_INTSRC_BTA_TOUT | DSIM_INTSRC_LPRX_TOUT),
				 10, 100000);
	if (!ret && !(val & DSIM_INTSRC_RX_DATA_DONE)) {
		/* a timeout: the answer may still come, into the RX FIFO */
		t0 = ktime_get();
		if (!readl_poll_timeout(dk->dsim + DSIM_FIFOCTRL, fifo, !(fifo & DSIM_EMPTY_RX), 20, 10000)) {
			/* the rest of a long answer is a few words behind its header */
			readl_poll_timeout(dk->dsim + DSIM_INTSRC, val, val & DSIM_INTSRC_RX_DATA_DONE, 10, 1000);
			*late_us = max_t(s64, 1, ktime_us_delta(ktime_get(), t0));
			val |= DSIM_INTSRC_RX_DATA_DONE;
		}
	}
	writel(val & DSIM_INTSRC_RX, dk->dsim + DSIM_INTSRC);
	if (ret || !(val & DSIM_INTSRC_RX_DATA_DONE)) {
		dev_warn_ratelimited(dk->drm.dev, "DSI read %02x: no answer (INTSRC 0x%08x)\n", cmd, val);
		return ret ?: -ETIMEDOUT;
	}
	if (*late_us)
		dev_warn_ratelimited(dk->drm.dev, "DSI read %02x: the answer came %u us after the turnaround timeout (INTSRC 0x%08x)\n",
				     cmd, *late_us, val);
	got = decon_dsi_rx(dk, msg->rx_buf, msg->rx_len, &report);
	if (report || (val & (DSIM_INTSRC_RX_ECC | DSIM_INTSRC_RX_CRC)))
		dev_warn_ratelimited(dk->drm.dev, "DSI read %02x: the panel reports errors 0x%04x (INTSRC 0x%08x)\n",
				     cmd, report, val);
	return got;
}

/* a read, and once more a frame later if no answer came at all (dsi_lock) */
static ssize_t decon_dsi_read(struct decon_kms *dk, const struct mipi_dsi_msg *msg,
			      const struct mipi_dsi_packet *pkt)
{
	struct mipi_dsi_packet max;
	struct mipi_dsi_msg mmsg = {
		.channel = msg->channel,
		.type = MIPI_DSI_SET_MAXIMUM_RETURN_PACKET_SIZE,
		.tx_len = 2,
		.tx_buf = (u8 []){ msg->rx_len & 0xff, msg->rx_len >> 8 },
	};
	u32 tout = readl(dk->dsim + DSIM_TIMEOUT);
	unsigned int late_us;
	ssize_t got;
	int ret;

	ret = mipi_dsi_create_packet(&max, &mmsg);
	if (ret)
		return ret;
	writel(tout | DSIM_TIMEOUT_BTA, dk->dsim + DSIM_TIMEOUT);
	got = decon_dsi_read_once(dk, msg, &max, pkt, &late_us);
	if (got == -ETIMEDOUT) {
		usleep_range(20000, 25000);
		got = decon_dsi_read_once(dk, msg, &max, pkt, &late_us);
		dev_warn_ratelimited(dk->drm.dev, "DSI read %02x: once more: %zd\n",
				     msg->tx_len ? ((const u8 *)msg->tx_buf)[0] : 0, got);
	}
	writel(tout, dk->dsim + DSIM_TIMEOUT);
	return got;
}

static ssize_t decon_dsi_transfer(struct mipi_dsi_host *host,
				  const struct mipi_dsi_msg *msg)
{
	struct decon_kms *dk = container_of(host, struct decon_kms, dsi_host);
	struct mipi_dsi_packet pkt;
	int ret;

	ret = mipi_dsi_create_packet(&pkt, msg);
	if (ret)
		return ret;

	guard(mutex)(&dk->dsi_lock);
	if (msg->rx_len)
		return decon_dsi_read(dk, msg, &pkt);
	ret = decon_dsi_send(dk, &pkt, false);
	return ret ?: msg->tx_len;
}

static int decon_drm_init(struct decon_kms *dk, struct drm_bridge *bridge)
{
	struct drm_device *drm = &dk->drm;
	struct device *dev = drm->dev;
	int ret;

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
	/* the panel's pipe checks its own size; the DP output goes to 4096x2160 */
	drm->mode_config.min_width = 640;
	drm->mode_config.max_width = 4096;
	drm->mode_config.min_height = 480;
	drm->mode_config.max_height = 4096;
	drm->mode_config.preferred_depth = 24;
	drm->mode_config.funcs = &decon_mode_config_funcs;

	ret = drm_simple_display_pipe_init(drm, &dk->pipe, &decon_pipe_funcs,
					   decon_formats,
					   ARRAY_SIZE(decon_formats), NULL,
					   NULL);
	if (ret)
		return ret;
	drm_plane_enable_fb_damage_clips(&dk->pipe.plane);

	/* the panel bridge creates the DSI connector */
	ret = drm_simple_display_pipe_attach_bridge(&dk->pipe, bridge);
	if (ret)
		return ret;

	ret = decon_dp_init(dk);
	if (ret)
		drm_warn(drm, "no DisplayPort output: %d\n", ret);

	ret = drm_vblank_init(drm, drm->mode_config.num_crtc);
	if (ret)
		return ret;

	ret = devm_request_irq(dev, dk->irq, decon_irq, 0, dev_name(dev), dk);
	if (ret)
		return ret;

	drm_mode_config_reset(drm);

	/* enables the DP bridge's HPD, so plugging in a monitor sends a uevent */
	drmm_kms_helper_poll_init(drm);

	drm_debugfs_add_file(drm, "decon_regs", decon_regs_show, NULL);

	/* evict simpledrm from S-Boot's framebuffer */
	ret = aperture_remove_conflicting_devices(dk->boot_base,
						  dk->width * dk->height * 4,
						  decon_driver.name);
	if (ret)
		return ret;

	ret = drm_dev_register(drm, 0);
	if (ret)
		return ret;
	dk->registered = true;
	scoped_guard(mutex, &decon_one_lock)
		decon_one = dk;

	drm_client_setup(drm, NULL);
	return 0;
}

static int decon_dsi_attach(struct mipi_dsi_host *host,
			    struct mipi_dsi_device *dsi)
{
	struct decon_kms *dk = container_of(host, struct decon_kms, dsi_host);
	struct device *dev = dk->drm.dev;
	struct drm_bridge *bridge;
	struct drm_panel *panel;
	int ret;

	if (dk->registered)
		return -EBUSY;	/* one panel, and no re-init after a detach */

	panel = of_drm_find_panel(dsi->dev.of_node);
	if (IS_ERR(panel))
		return PTR_ERR(panel);

	bridge = devm_drm_panel_bridge_add_typed(dev, panel,
						 DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(bridge))
		return PTR_ERR(bridge);

	ret = decon_drm_init(dk, bridge);
	if (ret)
		dev_err(dev, "DRM init failed: %d\n", ret);
	return ret;
}

static int decon_dsi_detach(struct mipi_dsi_host *host,
			    struct mipi_dsi_device *dsi)
{
	struct decon_kms *dk = container_of(host, struct decon_kms, dsi_host);

	if (dk->registered) {
		scoped_guard(mutex, &decon_one_lock)
			decon_one = NULL;
		drm_dev_unplug(&dk->drm);
		drm_atomic_helper_shutdown(&dk->drm);
		cancel_delayed_work_sync(&dk->stall_work);
	}
	return 0;
}

static const struct mipi_dsi_host_ops decon_dsi_host_ops = {
	.attach = decon_dsi_attach,
	.detach = decon_dsi_detach,
	.transfer = decon_dsi_transfer,
};

static void decon_destroy_wq(void *wq)
{
	destroy_workqueue(wq);
}

static int decon_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct decon_kms *dk;
	int ret;

	dk = devm_drm_dev_alloc(dev, &decon_driver, struct decon_kms, drm);
	if (IS_ERR(dk))
		return PTR_ERR(dk);
	platform_set_drvdata(pdev, dk);
	spin_lock_init(&dk->trig_lock);
	mutex_init(&dk->recover_lock);
	INIT_DELAYED_WORK(&dk->stall_work, decon_stall_work);
	dk->armed_at = ktime_get();
	dk->wq = alloc_workqueue("decon-stall", WQ_UNBOUND | WQ_FREEZABLE, 0);
	if (!dk->wq)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, decon_destroy_wq, dk->wq);
	if (ret)
		return ret;

	dk->decon = devm_platform_ioremap_resource_byname(pdev, "decon");
	if (IS_ERR(dk->decon))
		return PTR_ERR(dk->decon);
	dk->idma = devm_platform_ioremap_resource_byname(pdev, "idma-gf0");
	if (IS_ERR(dk->idma))
		return PTR_ERR(dk->idma);
	dk->dsim = devm_platform_ioremap_resource_byname(pdev, "dsim");
	if (IS_ERR(dk->dsim))
		return PTR_ERR(dk->dsim);

	ret = decon_check_handover(dk);
	if (ret)
		return ret;

	dk->boot_fb = devm_memremap(dev, dk->boot_base,
				    dk->width * dk->height * 4, MEMREMAP_WC);
	if (IS_ERR(dk->boot_fb))
		return PTR_ERR(dk->boot_fb);

	/* IDMA base registers are 32-bit, so are the IOVAs */
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	/*
	 * S-Boot left SysMMU_DPUD0 in bypass. The first runtime resume turns
	 * translation on (through the IOMMU's device link) with S-Boot's
	 * buffer already mapped 1:1 from the reserved-memory iommu-addresses,
	 * so the running scanout never faults. The reference is never
	 * dropped: a suspended SysMMU goes back to bypass under our IOVAs.
	 */
	if (device_iommu_mapped(dev)) {
		ret = devm_pm_runtime_enable(dev);
		if (ret)
			return ret;
		ret = pm_runtime_resume_and_get(dev);
		if (ret)
			return ret;
	}

	dk->irq = platform_get_irq(pdev, 0);
	if (dk->irq < 0)
		return dk->irq;

	ret = devm_mutex_init(dev, &dk->dsi_lock);
	if (ret)
		return ret;
	ret = devm_mutex_init(dev, &dk->dp_lock);
	if (ret)
		return ret;

	/* the panel's probe attaches to this host, which registers the DRM device */
	dk->dsi_host.dev = dev;
	dk->dsi_host.ops = &decon_dsi_host_ops;
	return mipi_dsi_host_register(&dk->dsi_host);
}

static void decon_remove(struct platform_device *pdev)
{
	struct decon_kms *dk = platform_get_drvdata(pdev);

	mipi_dsi_host_unregister(&dk->dsi_host);
	cancel_delayed_work_sync(&dk->stall_work);
}

static void decon_shutdown(struct platform_device *pdev)
{
	struct decon_kms *dk = platform_get_drvdata(pdev);

	if (dk->registered)
		drm_atomic_helper_shutdown(&dk->drm);
}

/*
 * System sleep. SysMMU_DPUD0 is force-suspended on every system suspend (pm_runtime_force_suspend ignores our runtime
 * reference): translation off, so bypass, and its clocks off. This pipeline is not stopped (nothing here could start
 * it again), and a frame the TE trigger starts in that window fetches our IOVAs as physical addresses. The panel then
 * shows that noise from its own RAM until the next update after waking (2026-11-15: now and then after the screen
 * went off, until the power key). So the trigger stays masked from before the SysMMU suspends until after it resumes:
 * the IOMMU's device link puts our callbacks on the right side of its.
 */
static int decon_pm_suspend(struct device *dev)
{
	struct decon_kms *dk = dev_get_drvdata(dev);
	unsigned long flags;
	bool running;

	decon_dp_suspend(dk);

	spin_lock_irqsave(&dk->trig_lock, flags);
	dk->sleeping = true;
	if (!dk->trig_masked)
		decon_mask(dk);
	spin_unlock_irqrestore(&dk->trig_lock, flags);

	/* a frame under way still reads through the SysMMU: it ends first */
	if (read_poll_timeout(decon_frame_running, running, !running, 100, 50000, false, dk))
		dev_warn(dev, "a frame did not end in 50 ms before sleep\n");
	return 0;
}

static int decon_pm_resume(struct device *dev)
{
	struct decon_kms *dk = dev_get_drvdata(dev);
	unsigned long flags;

	spin_lock_irqsave(&dk->trig_lock, flags);
	dk->sleeping = false;
	/* frames wanted meanwhile (a commit, a vblank reference) start now */
	if (dk->trig_masked && !dk->trig_held &&
	    (dk->trig_frames || dk->trig_vblank || !READ_ONCE(psr)))
		decon_unmask(dk);
	/* the time asleep is no stall */
	dk->armed_at = ktime_get();
	decon_watch(dk);
	spin_unlock_irqrestore(&dk->trig_lock, flags);

	decon_dp_resume(dk);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(decon_pm_ops, decon_pm_suspend, decon_pm_resume);

static const struct of_device_id decon_of_match[] = {
	{ .compatible = "samsung,exynos9820-decon-handover" },
	{ }
};
MODULE_DEVICE_TABLE(of, decon_of_match);

static struct platform_driver decon_platform_driver = {
	.driver = {
		.name = "exynos9820-decon-kms",
		.of_match_table = decon_of_match,
		.pm = pm_sleep_ptr(&decon_pm_ops),
	},
	.probe = decon_probe,
	.remove = decon_remove,
	.shutdown = decon_shutdown,
};
module_platform_driver(decon_platform_driver);

MODULE_SOFTDEP("pre: exynos9820-dp");
MODULE_DESCRIPTION("Exynos 9820 DECON0 handover KMS and DSI command host");
MODULE_LICENSE("GPL");
