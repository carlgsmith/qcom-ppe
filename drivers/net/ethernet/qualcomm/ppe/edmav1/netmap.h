/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Allied Telesis Labs Ltd.
 */

/* The native netmap adapter of the EDMA v1. The datapath calls these hooks,
 * which reduce to nothing when the driver is built without netmap.
 */

#ifndef __EDMAV1_NETMAP_H__
#define __EDMAV1_NETMAP_H__

#include <linux/types.h>

struct edma;
struct edmav1;
struct edmav1_nm_adapter;
struct edmav1_rx_queue;
struct net_device;

#ifdef CONFIG_QCOM_PPE_NETMAP

#define edmav1_netmap_on(rxq) unlikely((rxq)->netmap)

int edmav1_netmap_attach(struct edma *edma, struct net_device *netdev);
void edmav1_netmap_detach(struct edma *edma, struct net_device *netdev);
int edmav1_netmap_rx_fill(struct edmav1_rx_queue *rxq);
int edmav1_netmap_rx_napi(struct edmav1_rx_queue *rxq, int budget);
void edmav1_netmap_rx_drain(struct edmav1_rx_queue *rxq);
int edmav1_netmap_check_frame(struct edmav1 *priv, unsigned int frame_size);
void edmav1_netmap_rings_stop(struct edmav1 *priv);
void edmav1_netmap_rings_start(struct edmav1 *priv);

#else

#define edmav1_netmap_on(rxq) false

static inline int edmav1_netmap_rx_fill(struct edmav1_rx_queue *rxq)
{
	return 0;
}

static inline int edmav1_netmap_rx_napi(struct edmav1_rx_queue *rxq,
					int budget)
{
	return 0;
}

static inline void edmav1_netmap_rx_drain(struct edmav1_rx_queue *rxq)
{
}

static inline int edmav1_netmap_check_frame(struct edmav1 *priv,
					    unsigned int frame_size)
{
	return 0;
}

static inline void edmav1_netmap_rings_stop(struct edmav1 *priv)
{
}

static inline void edmav1_netmap_rings_start(struct edmav1 *priv)
{
}

#endif /* CONFIG_QCOM_PPE_NETMAP */

#endif /* __EDMAV1_NETMAP_H__ */
