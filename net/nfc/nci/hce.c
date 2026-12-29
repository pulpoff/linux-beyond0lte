// SPDX-License-Identifier: GPL-2.0-only
/*
 * VibeOS Host Card Emulation (HCE) for NCI controllers.
 *
 * The controller is configured to route NFC-A listen-mode ISO-DEP traffic to
 * the device host (DH/NFCEE id 0). APDU commands from a reader are queued to
 * user space; responses written by user space are sent back as NCI RF data
 * packets.
 */

#include <linux/module.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/poll.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/nfc.h>
#include <net/nfc/nci.h>
#include <net/nfc/nci_core.h>

#include "../nfc.h"
#include "hce.h"

#define HCE_DH_ID 0x00
#define HCE_ROUTE_TAG_TECH 0x00
#define HCE_ROUTE_TAG_PROTO 0x01
#define HCE_ROUTE_TAG_AID 0x02
#define HCE_ROUTE_QUAL_LONG_SELECT 0x10
#define HCE_RF_TECHNOLOGY_A 0x00
#define HCE_PROTOCOL_ISO_DEP 0x04
#define HCE_ROUTE_PWR_ON 0x01

static struct nci_dev *hce_ndev;
static struct sk_buff_head hce_rx_q;
static DECLARE_WAIT_QUEUE_HEAD(hce_wait);
static DEFINE_MUTEX(hce_lock);
static bool hce_open;
static bool hce_active;
static bool hce_polling;

static int hce_set_routing(struct nci_dev *ndev)
{
	u8 buf[32];
	int n = 0;

	/* RF_SET_ROUTING payload: more, num_tlv, TLVs. */
	buf[n++] = 0x00;
	buf[n++] = 0x03;

	/* NFC-A listen mode routed to DH. */
	buf[n++] = HCE_ROUTE_TAG_TECH;
	buf[n++] = 0x03;
	buf[n++] = HCE_DH_ID;
	buf[n++] = HCE_ROUTE_PWR_ON;
	buf[n++] = HCE_RF_TECHNOLOGY_A;

	/* ISO-DEP protocol routed to DH. */
	buf[n++] = HCE_ROUTE_TAG_PROTO;
	buf[n++] = 0x03;
	buf[n++] = HCE_DH_ID;
	buf[n++] = HCE_ROUTE_PWR_ON;
	buf[n++] = HCE_PROTOCOL_ISO_DEP;

	/* Default AID route (empty AID, long-select qualifier) to DH. */
	buf[n++] = HCE_ROUTE_TAG_AID | HCE_ROUTE_QUAL_LONG_SELECT;
	buf[n++] = 0x02;
	buf[n++] = HCE_DH_ID;
	buf[n++] = HCE_ROUTE_PWR_ON;

	return nci_core_cmd(ndev, NCI_OP_RF_SET_ROUTING_CMD, n, buf);
}

bool hce_activated(struct nci_dev *ndev, __u8 rf_protocol, __u8 rf_interface,
		   __u8 rf_tech_and_mode)
{
	if (!hce_open || ndev != hce_ndev)
		return false;
	if (rf_protocol != NCI_RF_PROTOCOL_ISO_DEP)
		return false;
	if (rf_interface != NCI_RF_INTERFACE_ISO_DEP)
		return false;
	if (!(rf_tech_and_mode & NCI_RF_TECH_MODE_LISTEN_MASK))
		return false;

	hce_active = true;
	wake_up_interruptible(&hce_wait);
	return true;
}

void hce_deactivated(struct nci_dev *ndev)
{
	if (ndev != hce_ndev || !hce_active)
		return;

	hce_active = false;
	skb_queue_purge(&hce_rx_q);
	wake_up_interruptible(&hce_wait);
}

bool hce_handle_data(struct nci_dev *ndev, struct sk_buff *skb, __u8 conn_id,
		     int err)
{
	if (!hce_active || ndev != hce_ndev)
		return false;

	if (err || !skb) {
		if (skb)
			kfree_skb(skb);
		return true;
	}

	skb_queue_tail(&hce_rx_q, skb);
	wake_up_interruptible(&hce_wait);
	return true;
}

static int hce_file_open(struct inode *inode, struct file *file)
{
	struct nfc_dev *nfc;
	int rc;

	rc = mutex_lock_interruptible(&hce_lock);
	if (rc)
		return rc;

	if (hce_open) {
		mutex_unlock(&hce_lock);
		return -EBUSY;
	}

	nfc = nfc_get_device(0);
	if (!nfc) {
		mutex_unlock(&hce_lock);
		return -ENODEV;
	}

	hce_ndev = nfc_get_drvdata(nfc);
	nfc_put_device(nfc);
	if (!hce_ndev || !hce_ndev->nfc_dev) {
		hce_ndev = NULL;
		mutex_unlock(&hce_lock);
		return -ENODEV;
	}

	if (!hce_ndev->nfc_dev->dev_up) {
		rc = nfc_dev_up(hce_ndev->nfc_dev);
		if (rc && rc != -EALREADY) {
			hce_ndev = NULL;
			mutex_unlock(&hce_lock);
			return rc;
		}
	}

	if (hce_ndev->nfc_dev->polling) {
		nfc_stop_poll(hce_ndev->nfc_dev);
	}

	hce_open = true;
	hce_active = false;
	hce_polling = false;
	skb_queue_purge(&hce_rx_q);

	rc = hce_set_routing(hce_ndev);
	if (rc) {
		hce_open = false;
		hce_ndev = NULL;
		mutex_unlock(&hce_lock);
		return rc;
	}

	rc = nfc_start_poll(hce_ndev->nfc_dev, 0, NFC_PROTO_ISO14443_MASK);
	if (rc) {
		hce_open = false;
		hce_ndev = NULL;
		mutex_unlock(&hce_lock);
		return rc;
	}

	hce_polling = true;
	mutex_unlock(&hce_lock);
	return 0;
}

static int hce_release(struct inode *inode, struct file *file)
{
	mutex_lock(&hce_lock);
	if (hce_polling && hce_ndev && hce_ndev->nfc_dev) {
		nfc_stop_poll(hce_ndev->nfc_dev);
		hce_polling = false;
	}
	hce_active = false;
	skb_queue_purge(&hce_rx_q);
	hce_open = false;
	hce_ndev = NULL;
	wake_up_interruptible(&hce_wait);
	mutex_unlock(&hce_lock);
	return 0;
}

static ssize_t hce_read(struct file *file, char __user *buf, size_t count,
			loff_t *ppos)
{
	struct sk_buff *skb;
	size_t n;
	int rc;

	if (count == 0)
		return 0;

	if (file->f_flags & O_NONBLOCK) {
		if (skb_queue_empty(&hce_rx_q))
			return -EAGAIN;
	} else {
		rc = wait_event_interruptible(hce_wait,
					      !skb_queue_empty(&hce_rx_q) ||
					      !hce_open);
		if (rc)
			return rc;
	}

	skb = skb_dequeue(&hce_rx_q);
	if (!skb)
		return 0;

	n = min_t(size_t, count, skb->len);
	if (copy_to_user(buf, skb->data, n)) {
		kfree_skb(skb);
		return -EFAULT;
	}
	kfree_skb(skb);
	return n;
}

static ssize_t hce_write(struct file *file, const char __user *buf, size_t count,
			 loff_t *ppos)
{
	struct sk_buff *skb;
	void *p;
	int rc;

	if (!hce_open || !hce_ndev)
		return -ENODEV;
	if (!hce_active)
		return -ENOTCONN;
	if (count == 0)
		return 0;

	skb = alloc_skb(count, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	p = skb_put(skb, count);
	if (copy_from_user(p, buf, count)) {
		kfree_skb(skb);
		return -EFAULT;
	}

	rc = nci_send_data(hce_ndev, NCI_STATIC_RF_CONN_ID, skb);
	if (rc)
		return rc;
	return count;
}

static unsigned int hce_poll(struct file *file, poll_table *wait)
{
	unsigned int mask = 0;

	poll_wait(file, &hce_wait, wait);
	if (!skb_queue_empty(&hce_rx_q))
		mask |= EPOLLIN;
	if (hce_active)
		mask |= EPOLLOUT;
	return mask;
}

static const struct file_operations hce_fops = {
	.owner = THIS_MODULE,
	.open = hce_file_open,
	.release = hce_release,
	.read = hce_read,
	.write = hce_write,
	.poll = hce_poll,
	.llseek = noop_llseek,
};

static struct miscdevice hce_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "vibeos_hce",
	.fops = &hce_fops,
	.mode = 0666,
};

static int __init hce_init(void)
{
	skb_queue_head_init(&hce_rx_q);
	return misc_register(&hce_misc);
}

static void __exit hce_exit(void)
{
	misc_deregister(&hce_misc);
}

module_init(hce_init);
module_exit(hce_exit);
