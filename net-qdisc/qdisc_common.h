/* SPDX-License-Identifier: GPL-2.0 */
#ifndef RG_QDISC_COMMON_H
#define RG_QDISC_COMMON_H

#define NET_XMIT_SUCCESS 0x00
#define NET_XMIT_DROP 0x01

struct bpf_sk_buff_ptr;

static struct qdisc_skb_cb *qdisc_skb_cb(const struct sk_buff *skb)
{
	return (struct qdisc_skb_cb *)skb->cb;
}

static inline unsigned int qdisc_pkt_len(const struct sk_buff *skb)
{
	return qdisc_skb_cb(skb)->pkt_len;
}

#endif
