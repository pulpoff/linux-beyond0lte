/* SPDX-License-Identifier: GPL-2.0-only */
/* What the Galaxy S10e's panel driver needs from the DECON handover driver, its DSI host */
#ifndef __EXYNOS9820_DECON_H
#define __EXYNOS9820_DECON_H

#include <linux/types.h>

struct mipi_dsi_host;

unsigned int exynos9820_decon_hold_frames(struct mipi_dsi_host *host, bool hold);
void exynos9820_decon_note_lpm(struct mipi_dsi_host *host, unsigned int nits);
/* a packet got stuck since the panel's last init sequence; clear: the panel has just sent it */
bool exynos9820_decon_link_dirty(struct mipi_dsi_host *host, bool clear);
void exynos9820_decon_set_recover(struct mipi_dsi_host *host, int (*recover)(void *priv, unsigned int level),
				  void *priv);

#endif
