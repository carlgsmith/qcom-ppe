// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Allied Telesis Labs Ltd.
 */

/* Native netmap adapter of the EDMA v1 conduit.
 *
 * Each RX queue of the EDMA is one netmap RX ring. A queue turns to netmap
 * when a netmap user opens its ring and back to pages when the last user
 * closes it, while the other queues keep delivering to the stack. The rings
 * are rebuilt for each change in the same way as for an MTU change, because
 * a reset is the only known way to clear the rxfill descriptors that the
 * engine has prefetched.
 *
 * A queue in netmap mode owns EDMAV1_NM_RX_BUFS netmap buffers of its own,
 * which are in its rxfill ring or spare. rxsync swaps each received buffer
 * with the buffer of the free netmap slot that it fills and gives that buffer
 * to the rxfill ring, as the mvpp2 adapter does. The netmap ring and the
 * rxfill ring are therefore independent, and the opaque word of the
 * preheader finds the buffer of a descriptor as it finds the page in the
 * native datapath.
 *
 * The engine writes the preheader at EDMAV1_NM_RX_OFS in the buffer and the
 * frame after it. The frame is handed over as the conduit receives it, with
 * the DSA tag of its source port after the MAC addresses: the MAC addresses
 * move into the end of the spent preheader and the tag follows them, so the
 * frame starts at EDMAV1_NM_FRAME_OFS, which is the slot's ll_ofs.
 *
 * The rxdesc interrupt only wakes the netmap user. It stays masked until
 * rxsync has emptied the rxdesc ring.
 *
 * Transmission stays with the stack: the adapter refuses the TX rings, and
 * netmap passes the frames of the stack to the native transmit.
 */

#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/hash.h>
#include <linux/if_vlan.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <linux/u64_stats_sync.h>

#include "edma.h"
#include "cfg_rx.h"
#include "cfg_tx.h"

#include <bsd_glue.h>
#include <net/netmap.h>
#include <netmap/netmap_kern.h>
#include <dev/netmap/netmap_mem2.h>

#ifndef ATL_CHANGE
#error "The adapter needs the ATL netmap slot fields (ATL_CHANGE)"
#endif

/* Where the engine writes the preheader, so that the frame starts at the
 * headroom that a netmap buffer keeps. It is a cache line into the buffer,
 * as NET_SKB_PAD is into a page.
 */
#define EDMAV1_NM_RX_OFS	(NETMAP_SLOT_HEADROOM - EDMAV1_RX_PREHDR_SIZE)
/* Where the frame with its DSA tag starts. */
#define EDMAV1_NM_FRAME_OFS	(EDMAV1_NM_RX_OFS + EDMAV1_RX_PREHDR_SIZE - \
				 EDMA_DSA_HLEN)
/* The netmap buffers of each queue in netmap mode. The rxfill ring has room
 * for one fewer than EDMAV1_RX_RING_SIZE.
 */
#define EDMAV1_NM_RX_BUFS	1024
/* The slots of each netmap ring. */
#define EDMAV1_NM_RING_SIZE	1024

struct edmav1_nm_queue {
	/* The netmap buffer of each rxfill descriptor, 0 for none. */
	u32 *store;
	/* The buffers of the queue that are not in the rxfill ring. */
	u32 *spare;
	u32 nspare;
	/* The rest of a frame that took several descriptors is dropped. */
	bool in_frag;
	/* The NAPI left the rxdesc interrupt masked for rxsync to unmask. */
	bool irq_masked;
};

struct edmav1_nm_adapter {
	struct netmap_hw_adapter up;
	struct edmav1 *priv;
	struct edmav1_nm_queue q[EDMAV1_NUM_RX_QUEUES_MAX];
};

static struct netmap_adapter *edmav1_nm_na(struct edmav1_nm_adapter *ena)
{
	return &ena->up.up;
}

static struct edmav1_nm_queue *edmav1_nm_queue(struct edmav1_rx_queue *rxq)
{
	return &rxq->priv->nm->q[rxq - rxq->priv->rxq];
}

static dma_addr_t edmav1_nm_dma(struct netmap_adapter *na, u32 buf)
{
	return na->na_lut.plut[buf].paddr + EDMAV1_NM_RX_OFS;
}

/* The largest frame, from the MAC header, that a netmap buffer takes. */
static unsigned int edmav1_nm_max_frame(struct netmap_adapter *na)
{
	return NETMAP_BUF_SIZE(na) - EDMAV1_NM_RX_OFS - EDMAV1_RX_PREHDR_SIZE;
}

/* The same hash as the native datapath gives the stack. */
static u32 edmav1_nm_hash(u32 pre2)
{
	u8 flag;

	flag = (pre2 >> EDMAV1_RXPH_HASH_FLAG_SHIFT) & EDMAV1_RXPH_HASH_FLAG_MASK;
	if (flag != EDMAV1_RXPH_HASH_5TUPLE && flag != EDMAV1_RXPH_HASH_3TUPLE)
		return 0;

	return hash_32(pre2 & EDMAV1_RXPH_HASH_MASK, 32);
}

/* The buffers in the rxfill ring become spare. The engine is stopped. */
static void edmav1_nm_reclaim(struct edmav1_nm_queue *q)
{
	int i;

	if (!q->store)
		return;

	for (i = 0; i < EDMAV1_RX_RING_SIZE; i++) {
		if (!q->store[i])
			continue;

		if (!WARN_ON_ONCE(q->nspare >= EDMAV1_NM_RX_BUFS))
			q->spare[q->nspare++] = q->store[i];
		q->store[i] = 0;
	}

	q->in_frag = false;
}

/* Gives back the buffers of a queue that leaves netmap. Without @free_bufs
 * they are left to netmap, which takes them back when its allocator is
 * released: the driver cannot call netmap safely while it is detached.
 */
static void edmav1_nm_queue_put(struct edmav1_nm_adapter *ena,
				struct edmav1_nm_queue *q, bool free_bufs)
{
	struct netmap_adapter *na = edmav1_nm_na(ena);
	u32 i;

	edmav1_nm_reclaim(q);

	if (q->spare && free_bufs)
		for (i = 0; i < q->nspare; i++)
			netmap_ext_buf_free(na, q->spare[i]);

	kfree(q->spare);
	kfree(q->store);
	q->spare = NULL;
	q->store = NULL;
	q->nspare = 0;
}

/* Takes the buffers of a queue that turns to netmap. The descriptors hold
 * 32-bit addresses, so a buffer that ends above 4 GB is refused.
 */
static int edmav1_nm_queue_get(struct edmav1_nm_adapter *ena,
			       struct edmav1_nm_queue *q)
{
	struct netmap_adapter *na = edmav1_nm_na(ena);
	u32 i;

	q->store = kcalloc(EDMAV1_RX_RING_SIZE, sizeof(*q->store), GFP_KERNEL);
	q->spare = kcalloc(EDMAV1_NM_RX_BUFS, sizeof(*q->spare), GFP_KERNEL);
	q->nspare = 0;
	q->in_frag = false;
	q->irq_masked = false;
	if (!q->store || !q->spare)
		goto err;

	for (i = 0; i < EDMAV1_NM_RX_BUFS; i++) {
		u32 buf = netmap_ext_buf_malloc(na);

		/* 0 means that netmap has no free buffer. */
		if (!buf || buf >= na->na_lut.objtotal)
			goto err;

		if (upper_32_bits(na->na_lut.plut[buf].paddr +
				  NETMAP_BUF_SIZE(na) - 1)) {
			netmap_ext_buf_free(na, buf);
			goto err;
		}

		q->spare[q->nspare++] = buf;
	}

	return 0;

err:
	edmav1_nm_queue_put(ena, q, true);
	return -ENOMEM;
}

/* Rebuilds the rings with the queues of @mask in netmap mode. The
 * processing is paused.
 */
static int edmav1_nm_rebuild(struct edmav1 *priv, unsigned long mask)
{
	int i;

	edmav1_hw_stop(priv);
	edmav1_rx_rings_drain(priv);
	edmav1_tx_rings_drain(priv);

	for (i = 0; i < priv->num_rx_queues; i++) {
		priv->rxq[i].netmap = test_bit(i, &mask);
		priv->nm->q[i].irq_masked = false;
	}

	return edmav1_hw_init(priv);
}

/* Puts the queues of @mask in netmap mode and the others in page mode. */
static int edmav1_nm_reconfigure(struct edmav1_nm_adapter *ena,
				 unsigned long mask, bool free_bufs)
{
	struct edmav1 *priv = ena->priv;
	struct edma *edma = priv->edma;
	struct net_device *netdev = edmav1_nm_na(ena)->ifp;
	bool running = netif_running(netdev);
	unsigned long old = 0;
	int i, ret = 0, restore;

	ASSERT_RTNL();

	for (i = 0; i < priv->num_rx_queues; i++)
		if (priv->rxq[i].netmap)
			__set_bit(i, &old);

	if (mask == old)
		return 0;

	for (i = 0; i < priv->num_rx_queues; i++) {
		if (!test_bit(i, &mask) || test_bit(i, &old))
			continue;

		ret = edmav1_nm_queue_get(ena, &ena->q[i]);
		if (ret) {
			mask = old;
			goto put;
		}
	}

	/* As for an MTU change: the poll wakes a stopped queue when it
	 * completes a frame, so the queues are stopped again once the poll
	 * is stopped.
	 */
	if (running)
		netif_tx_disable(netdev);
	edma_pause(edma);
	if (running)
		netif_tx_disable(netdev);

	ret = edmav1_nm_rebuild(priv, mask);
	if (ret) {
		dev_err(edma->dev, "failed to rebuild the rings for netmap: %d\n",
			ret);
		mask = old;
		restore = edmav1_nm_rebuild(priv, mask);
		if (restore)
			dev_err(edma->dev, "failed to restore the rings: %d\n",
				restore);
	}

	edma_resume(edma);
	if (running)
		netif_tx_start_all_queues(netdev);

put:
	for (i = 0; i < priv->num_rx_queues; i++)
		if (!test_bit(i, &mask) && ena->q[i].store)
			edmav1_nm_queue_put(ena, &ena->q[i], free_bufs);

	return ret;
}

int edmav1_netmap_rx_fill(struct edmav1_rx_queue *rxq)
{
	struct edmav1 *priv = rxq->priv;
	struct netmap_adapter *na = edmav1_nm_na(priv->nm);
	struct edmav1_nm_queue *q = edmav1_nm_queue(rxq);
	struct edmav1_ring *rxfill_ring = &rxq->rxfill_ring;
	u32 size = NETMAP_BUF_SIZE(na) - EDMAV1_NM_RX_OFS;
	u8 ring = rxq->rxfill_ring_index;
	u16 prod, cons, next;
	u16 filled = 0;
	u32 val;

	edma_read(priv->edma, EDMAV1_REG_RXFILL_PROD_IDX(ring), &val);
	prod = val & EDMAV1_RXFILL_PROD_IDX_MASK & (rxfill_ring->count - 1);

	edma_read(priv->edma, EDMAV1_REG_RXFILL_CONS_IDX(ring), &val);
	cons = val & EDMAV1_RXFILL_CONS_IDX_MASK & (rxfill_ring->count - 1);

	while (q->nspare) {
		struct edmav1_rxfill_desc *rxfill_desc;
		struct edmav1_rx_preheader *rxph;
		dma_addr_t dma;
		u32 buf;

		next = prod + 1;
		if (next == rxfill_ring->count)
			next = 0;

		if (next == cons)
			break;
		/* The buffer may still be prefetched inside EDMA. */
		if (unlikely(q->store[prod]))
			break;

		buf = q->spare[--q->nspare];
		dma = edmav1_nm_dma(na, buf);
		rxph = na->na_lut.lut[buf].vaddr + EDMAV1_NM_RX_OFS;
		rxph->opaque = cpu_to_le32(prod);
		/* A netmap user may have written anywhere in the buffer, so
		 * all that the engine writes is cleaned from the cache. netmap
		 * maps its buffers bidirectionally.
		 */
		dma_sync_single_for_device(priv->edma->dev, dma, size,
					   DMA_BIDIRECTIONAL);
		q->store[prod] = buf;

		rxfill_desc = EDMAV1_RXFILL_DESC(rxfill_ring, prod);
		rxfill_desc->buffer_addr = cpu_to_le32(dma);
		rxfill_desc->word1 = cpu_to_le32(size &
						 EDMAV1_RXFILL_BUF_SIZE_MASK);

		filled++;
		prod = next;
	}

	if (filled) {
		/* The descriptors are visible before the producer index. */
		wmb();
		edma_write(priv->edma, EDMAV1_REG_RXFILL_PROD_IDX(ring),
			   prod & EDMAV1_RXFILL_PROD_IDX_MASK);
	}

	return filled;
}

void edmav1_netmap_rx_drain(struct edmav1_rx_queue *rxq)
{
	edmav1_nm_reclaim(edmav1_nm_queue(rxq));
}

/* The buffer of a descriptor, found as edmav1_rx_page_take() finds a page.
 * Returns 0 for a buffer that the queue does not have.
 */
static u32 edmav1_nm_take(struct edmav1 *priv, struct netmap_adapter *na,
			  struct edmav1_nm_queue *q, u32 store_idx,
			  u32 desc_addr)
{
	u32 buf;
	int i;

	if (likely(store_idx < EDMAV1_RX_RING_SIZE)) {
		buf = q->store[store_idx];
		if (likely(buf && edmav1_nm_dma(na, buf) == desc_addr)) {
			q->store[store_idx] = 0;
			return buf;
		}
	}

	for (i = 0; i < EDMAV1_RX_RING_SIZE; i++) {
		buf = q->store[i];
		if (!buf || edmav1_nm_dma(na, buf) != desc_addr)
			continue;

		q->store[i] = 0;
		dev_warn_ratelimited(priv->edma->dev,
				     "netmap rx buffer has invalid store index %u, expected %d\n",
				     store_idx, i);
		return buf;
	}

	dev_warn_ratelimited(priv->edma->dev,
			     "netmap rx buffer %#x with store index %u is not tracked\n",
			     desc_addr, store_idx);
	return 0;
}

static void edmav1_nm_stats_add(struct net_device *netdev, u32 packets,
				u64 bytes)
{
	struct pcpu_sw_netstats *tstats;

	tstats = get_cpu_ptr(netdev->tstats);
	u64_stats_update_begin(&tstats->syncp);
	u64_stats_add(&tstats->rx_packets, packets);
	u64_stats_add(&tstats->rx_bytes, bytes);
	u64_stats_update_end(&tstats->syncp);
	put_cpu_ptr(netdev->tstats);
}

static int edmav1_nm_rxsync(struct netmap_kring *kring, int flags)
{
	struct netmap_adapter *na = kring->na;
	struct edmav1_nm_adapter *ena = (struct edmav1_nm_adapter *)na;
	struct edmav1 *priv = ena->priv;
	struct edmav1_rx_queue *rxq = &priv->rxq[kring->ring_id];
	struct edmav1_nm_queue *q = &ena->q[kring->ring_id];
	struct net_device *netdev = na->ifp;
	struct netmap_ring *ring = kring->ring;
	u_int const lim = kring->nkr_num_slots - 1;
	u_int const head = kring->rhead;
	int force_update = (flags & NAF_FORCE_READ) ||
			   (kring->nr_kflags & NKR_PENDINTR);
	bool bad_slot = false;
	u_int nm_i;

	if (unlikely(head > lim))
		return netmap_ring_reinit(kring);

	/* The ring has not turned yet, or has turned back. */
	if (unlikely(!rxq->netmap))
		return 0;

	/* First part: import the frames that the engine has received. */
	if (netmap_no_pendintr || force_update) {
		struct edmav1_ring *rxdesc_ring = &rxq->rxdesc_ring;
		struct device *dev = priv->edma->dev;
		u_int stop = nm_prev(kring->nr_hwcur, lim);
		u8 hw_ring = rxq->ring_index;
		u32 max_len = edmav1_nm_max_frame(na);
		u32 ifindex = netdev->ifindex;
		u32 packets = 0;
		u64 bytes = 0;
		u16 prod, cons;
		bool reaped = false;
		u32 val;

		edma_read(priv->edma, EDMAV1_REG_RXDESC_PROD_IDX(hw_ring), &val);
		prod = val & EDMAV1_RXDESC_PROD_IDX_MASK;

		edma_read(priv->edma, EDMAV1_REG_RXDESC_CONS_IDX(hw_ring), &val);
		cons = val & EDMAV1_RXDESC_CONS_IDX_MASK;

		nm_i = kring->nr_hwtail;
		while (cons != prod && nm_i != stop) {
			struct edmav1_rxdesc *rxdesc;
			struct edmav1_rx_preheader *rxph;
			struct netmap_slot *slot;
			u32 desc_addr, desc_status;
			u32 buf, old, src_port, len;
			bool more;
			u8 *frame;

			rxdesc = EDMAV1_RXDESC_DESC(rxdesc_ring, cons);
			desc_addr = le32_to_cpu(rxdesc->buffer_addr);
			desc_status = le32_to_cpu(rxdesc->status);
			len = desc_status & EDMAV1_RXDESC_PACKET_LEN_MASK;
			more = desc_status & EDMAV1_RXDESC_MORE;

			if (++cons == rxdesc_ring->count)
				cons = 0;
			reaped = true;

			dma_sync_single_for_cpu(dev, desc_addr,
						EDMAV1_RX_PREHDR_SIZE +
						min(len, max_len),
						DMA_BIDIRECTIONAL);
			/* No IOMMU: the native datapath finds its pages
			 * in the same way.
			 */
			rxph = phys_to_virt(desc_addr);
			buf = edmav1_nm_take(priv, na, q,
					     le32_to_cpu(rxph->opaque),
					     desc_addr);
			if (unlikely(!buf)) {
				priv->stats.rx_untracked_page++;
				EDMAV1_DEV_STATS_INC(priv, rx_errors);
				continue;
			}

			/* The buffers are sized for the largest frame that
			 * netmap accepts, so this is not expected.
			 */
			if (unlikely(more || q->in_frag)) {
				if (!q->in_frag) {
					priv->stats.rx_split_frame++;
					EDMAV1_DEV_STATS_INC(priv,
							     rx_length_errors);
				}
				q->in_frag = more;
				goto drop;
			}

			src_port = rxph->src_info & EDMAV1_SRC_PORT_MASK;
			if (unlikely(EDMAV1_RXPH_SRC_INFO_TYPE_GET(rxph) !=
				     EDMAV1_PREHDR_DSTINFO_PORTID_IND ||
				     src_port >= EDMA_MAX_PORTS)) {
				priv->stats.rx_bad_src_info++;
				EDMAV1_DEV_STATS_INC(priv, rx_errors);
				goto drop;
			}

			if (unlikely(len < ETH_HLEN || len > max_len)) {
				EDMAV1_DEV_STATS_INC(priv, rx_length_errors);
				goto drop;
			}

			slot = &ring->slot[nm_i];
			old = slot->buf_idx;
			if (unlikely(old < 2 || old >= na->na_lut.objtotal)) {
				bad_slot = true;
				q->spare[q->nspare++] = buf;
				break;
			}

			/* The tag goes where edma_rx_tag_insert() puts it. */
			frame = na->na_lut.lut[buf].vaddr + EDMAV1_NM_FRAME_OFS;
			slot->hash = edmav1_nm_hash(le32_to_cpu(rxph->rx_pre2));
			memmove(frame, frame + EDMA_DSA_HLEN, 2 * ETH_ALEN);
			edma_rx_dsa_tag(frame + 2 * ETH_ALEN, src_port);

			slot->buf_idx = buf;
			slot->len = len + EDMA_DSA_HLEN;
			slot->ll_ofs = EDMAV1_NM_FRAME_OFS;
			slot->flags = 0;
			slot->mark = 0;
			slot->iif = ifindex;
			slot->protocol = 0;

			/* The buffer that the user gave back refills the
			 * engine.
			 */
			q->spare[q->nspare++] = old;

			packets++;
			bytes += len;
			nm_i = nm_next(nm_i, lim);
			continue;
drop:
			q->spare[q->nspare++] = buf;
		}

		kring->nr_hwtail = nm_i;

		if (reaped) {
			edmav1_netmap_rx_fill(rxq);

			/* The descriptors are read before the consumer index
			 * frees them.
			 */
			wmb();
			edma_write(priv->edma,
				   EDMAV1_REG_RXDESC_CONS_IDX(hw_ring), cons);
		}

		if (packets)
			edmav1_nm_stats_add(netdev, packets, bytes);

		/* The engine has nothing more, so the next frame interrupts.
		 * A full netmap ring leaves the interrupt masked: the user
		 * syncs again once it has made room.
		 */
		if (cons == prod) {
			kring->nr_kflags &= ~NKR_PENDINTR;
			if (READ_ONCE(q->irq_masked)) {
				WRITE_ONCE(q->irq_masked, false);
				edmav1_rxdesc_irq_unmask_one(priv, hw_ring);
			}
		}
	}

	if (unlikely(bad_slot))
		return netmap_ring_reinit(kring);

	/* Second part: the user gave back the slots up to head. Their buffers
	 * go to the engine as the slots take new frames.
	 */
	kring->nr_hwcur = head;

	return 0;
}

/* nm_register refuses the TX rings, so this is never called. */
static int edmav1_nm_txsync(struct netmap_kring *kring, int flags)
{
	return EOPNOTSUPP;
}

int edmav1_netmap_rx_napi(struct edmav1_rx_queue *rxq, int budget)
{
	struct edmav1 *priv = rxq->priv;
	struct edmav1_nm_queue *q = edmav1_nm_queue(rxq);
	u_int work_done = 0;

	if (!budget)
		return 0;

	/* Set before the user is woken, so that its rxsync unmasks. The
	 * rxfill interrupt of rxq[0] stays masked until the rings are
	 * rebuilt: rxsync refills the ring.
	 */
	WRITE_ONCE(q->irq_masked, true);
	netmap_rx_irq(edmav1_nm_na(priv->nm)->ifp, rxq - priv->rxq,
		      &work_done);
	napi_complete_done(&rxq->napi, 0);

	return 0;
}

static int edmav1_nm_register(struct netmap_adapter *na, int onoff)
{
	struct edmav1_nm_adapter *ena = (struct edmav1_nm_adapter *)na;
	struct edmav1 *priv = ena->priv;
	unsigned long mask = 0;
	int i, ret;

	if (onoff) {
		for (i = 0; i < na->num_tx_rings; i++) {
			if (!nm_kring_pending_on(na->tx_rings[i]))
				continue;

			nm_prerr("%s: netmap cannot transmit natively on the conduit",
				 na->name);
			return EOPNOTSUPP;
		}
	}

	/* Each queue follows the mode that its ring is going to. */
	for (i = 0; i < priv->num_rx_queues; i++)
		if (na->rx_rings[i]->nr_pending_mode == NKR_NETMAP_ON)
			__set_bit(i, &mask);

	if (onoff)
		nm_set_native_flags(na);

	ret = edmav1_nm_reconfigure(ena, mask, true);
	if (ret) {
		if (onoff)
			nm_clear_native_flags(na);
		return -ret;
	}

	if (!onoff)
		nm_clear_native_flags(na);

	/* netmap_reset() commits the mode of each ring. */
	for (i = 0; i < na->num_rx_rings; i++)
		netmap_reset(na, NR_RX, i, 0);
	for (i = 0; i < na->num_tx_rings; i++)
		netmap_reset(na, NR_TX, i, 0);

	return 0;
}

static int edmav1_nm_config(struct netmap_adapter *na,
			    struct nm_config_info *info)
{
	struct edmav1 *priv = ((struct edmav1_nm_adapter *)na)->priv;

	/* netmap also asks before it has given the adapter its allocator,
	 * and then keeps what it has.
	 */
	if (!na->na_lut.objsize)
		return EINVAL;

	info->num_tx_rings = priv->num_tx_queues;
	info->num_rx_rings = priv->num_rx_queues;
	info->num_tx_descs = EDMAV1_NM_RING_SIZE;
	info->num_rx_descs = EDMAV1_NM_RING_SIZE;
	/* netmap compares it with the MTU. */
	info->rx_buf_maxsize = edmav1_nm_max_frame(na) - ETH_HLEN -
			       2 * VLAN_HLEN;

	return 0;
}

int edmav1_netmap_check_frame(struct edmav1 *priv, unsigned int frame_size)
{
	int i;

	if (!priv->nm)
		return 0;

	for (i = 0; i < priv->num_rx_queues; i++) {
		if (priv->rxq[i].netmap &&
		    frame_size > edmav1_nm_max_frame(edmav1_nm_na(priv->nm)))
			return -EINVAL;
	}

	return 0;
}

void edmav1_netmap_rings_stop(struct edmav1 *priv)
{
	if (priv->nm)
		netmap_disable_all_rings(edmav1_nm_na(priv->nm)->ifp);
}

void edmav1_netmap_rings_start(struct edmav1 *priv)
{
	if (priv->nm)
		netmap_enable_all_rings(edmav1_nm_na(priv->nm)->ifp);
}

int edmav1_netmap_attach(struct edma *edma, struct net_device *netdev)
{
	struct edmav1 *priv = edma->priv;
	struct netmap_adapter *na;
	int ret;

	BUILD_BUG_ON(EDMAV1_NM_RX_BUFS >= EDMAV1_RX_RING_SIZE);
	BUILD_BUG_ON(!IS_ALIGNED(EDMAV1_NM_RX_OFS, SMP_CACHE_BYTES));

	/* Only a template, which netmap copies. */
	na = kzalloc(sizeof(*na), GFP_KERNEL);
	if (!na)
		return -ENOMEM;

	na->ifp = netdev;
	na->pdev = edma->dev;
	na->num_tx_desc = EDMAV1_NM_RING_SIZE;
	na->num_rx_desc = EDMAV1_NM_RING_SIZE;
	na->num_tx_rings = priv->num_tx_queues;
	na->num_rx_rings = priv->num_rx_queues;
	/* Replaced by edmav1_nm_config() once the buffer size is known. */
	na->rx_buf_maxsize = ETH_DATA_LEN;
	na->nm_register = edmav1_nm_register;
	na->nm_config = edmav1_nm_config;
	na->nm_txsync = edmav1_nm_txsync;
	na->nm_rxsync = edmav1_nm_rxsync;

	/* With override_reg, netmap calls nm_register under the RTNL lock. */
	ret = netmap_attach_ext(na, sizeof(struct edmav1_nm_adapter), 1);
	kfree(na);
	if (ret)
		return -ret;

	((struct edmav1_nm_adapter *)NA(netdev))->priv = priv;
	priv->nm = (struct edmav1_nm_adapter *)NA(netdev);

	netdev_info(netdev, "native netmap support, %d RX rings\n",
		    priv->num_rx_queues);

	return 0;
}

void edmav1_netmap_detach(struct edma *edma, struct net_device *netdev)
{
	struct edmav1 *priv = edma->priv;
	struct edmav1_nm_adapter *ena = priv->nm;

	if (!ena)
		return;

	/* Users that are still open find the adapter gone. */
	netmap_disable_all_rings(netdev);
	rtnl_lock();
	edmav1_nm_reconfigure(ena, 0, false);
	priv->nm = NULL;
	rtnl_unlock();

	netmap_detach(netdev);
}
