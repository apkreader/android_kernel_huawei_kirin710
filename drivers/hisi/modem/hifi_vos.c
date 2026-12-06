// SPDX-License-Identifier: GPL-2.0-only
#include <linux/kernel.h>
#include <linux/mailbox/kirin710-hifi.h>
#include <linux/mutex.h>
#include <linux/skbuff.h>
#include <linux/workqueue.h>
#include <drv_mailbox_cfg.h>

static_assert(KIRIN710_VOS_RX_NORMAL == MAILBOX_MAILCODE_HIFI_TO_ACPU_VOS_MSG_NORMAL);
static_assert(KIRIN710_VOS_RX_URGENT == MAILBOX_MAILCODE_HIFI_TO_ACPU_VOS_MSG_URGENT);

static struct {
	mb_msg_cb receive;
	void *context;
} vos_slots[2];
static DEFINE_MUTEX(vos_slot_lock);
static struct sk_buff_head vos_pending;
static bool vos_ready;

static void vos_deliver(struct work_struct *work)
{
	struct sk_buff *skb;

	while ((skb = skb_dequeue(&vos_pending))) {
		unsigned int slot = skb->priority - KIRIN710_VOS_RX_NORMAL;
		mb_msg_cb receive;
		void *context;

		mutex_lock(&vos_slot_lock);
		receive = vos_slots[slot].receive;
		context = vos_slots[slot].context;
		mutex_unlock(&vos_slot_lock);
		if (receive)
			receive(context, skb, skb->len);
		kfree_skb(skb);
	}
}
static DECLARE_WORK(vos_work, vos_deliver);

void kirin710_vos_receive(struct sk_buff *skb, u32 code)
{
	/* A single HiFi ring supplies both channels in wire order. */
	if (!smp_load_acquire(&vos_ready) ||
	    (code != KIRIN710_VOS_RX_NORMAL && code != KIRIN710_VOS_RX_URGENT) ||
	    skb_queue_len_lockless(&vos_pending) >= 64) {
		kfree_skb(skb);
		return;
	}
	skb->priority = code;
	skb_queue_tail(&vos_pending, skb);
	schedule_work(&vos_work);
}

unsigned int DRV_MAILBOX_REGISTERRECVFUNC(unsigned int code, mb_msg_cb receive,
					 void *context)
{
	unsigned int slot = code - KIRIN710_VOS_RX_NORMAL;

	if (slot >= ARRAY_SIZE(vos_slots) || !receive)
		return MAILBOX_ERRO;
	mutex_lock(&vos_slot_lock);
	if (!vos_ready) {
		skb_queue_head_init(&vos_pending);
		smp_store_release(&vos_ready, true);
	}
	vos_slots[slot].receive = receive;
	vos_slots[slot].context = context;
	mutex_unlock(&vos_slot_lock);
	return MAILBOX_OK;
}

unsigned int DRV_MAILBOX_READMAILDATA(void *mail, unsigned char *buf,
				     unsigned int *size)
{
	struct sk_buff *skb = mail;

	if (!skb || !buf || !size || *size < skb->len)
		return MAILBOX_ERRO;
	memcpy(buf, skb->data, skb->len);
	*size = skb->len;
	return MAILBOX_OK;
}

unsigned int DRV_MAILBOX_SENDMAIL(unsigned int code, void *data, unsigned int len)
{
	if (code != MAILBOX_MAILCODE_ACPU_TO_HIFI_VOS_MSG_NORMAL &&
	    code != MAILBOX_MAILCODE_ACPU_TO_HIFI_VOS_MSG_URGENT)
		return MAILBOX_ERRO;
	return kirin710_hifi_send_vos(code, data, len) ? MAILBOX_ERRO : MAILBOX_OK;
}
