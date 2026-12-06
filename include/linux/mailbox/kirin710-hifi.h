/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MAILBOX_KIRIN710_HIFI_H
#define _LINUX_MAILBOX_KIRIN710_HIFI_H

#include <linux/types.h>

#define KIRIN710_VOS_RX_NORMAL 0x04000001U
#define KIRIN710_VOS_RX_URGENT 0x04000002U

struct sk_buff;
int kirin710_hifi_send_vos(u32 code, const void *buf, u32 len);
void kirin710_vos_receive(struct sk_buff *skb, u32 code);

#endif
