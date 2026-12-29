/* SPDX-License-Identifier: GPL-2.0-only */
/* VibeOS Host Card Emulation (HCE) support for NCI controllers. */
#ifndef __NCI_HCE_H
#define __NCI_HCE_H

#include <linux/types.h>
#include <linux/skbuff.h>

struct nci_dev;

/* Called from NCI notification processing when an ISO-DEP listen activation
 * arrives. Returns true when the host accepted it as HCE. */
bool hce_activated(struct nci_dev *ndev, __u8 rf_protocol,
		   __u8 rf_interface, __u8 rf_tech_and_mode);

/* Called when the RF link is deactivated. */
void hce_deactivated(struct nci_dev *ndev);

/* Called for NCI data packets when HCE is active. Returns true if the packet
 * was consumed (queued to user space); false lets normal NCI data handling
 * continue. */
bool hce_handle_data(struct nci_dev *ndev, struct sk_buff *skb,
		     __u8 conn_id, int err);

#endif
