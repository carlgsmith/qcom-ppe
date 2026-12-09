# SPDX-License-Identifier: GPL-2.0-only
#
# Makefile for the device driver of PPE (Packet Process Engine) in IPQ SoC
#

obj-$(CONFIG_QCOM_PPE) += qcom-ppe.o
qcom-ppe-objs := ppe.o ppe_config.o ppe_debugfs.o ppe_mac.o edma.o
qcom-ppe-$(CONFIG_QCOM_PPE_DSA) += ppe_dsa.o
qcom-ppe-$(CONFIG_QCOM_PPE_DIRECT) += ppe_port.o
qcom-ppe-objs += edmav1/edma.o edmav1/cfg_rx.o edmav1/cfg_tx.o edmav1/rx.o edmav1/tx.o
qcom-ppe-objs += edmav2/edma.o edmav2/cfg_rx.o edmav2/cfg_tx.o edmav2/rx.o edmav2/tx.o

# Native netmap support of the EDMA v1 conduit. NETMAP_DEVEL names a netmap
# development tree: the netmap headers, the Module.symvers of netmap.ko, and
# netmap.mk, which sets NETMAP_CFLAGS to the flags that netmap.ko was built
# with, because they change the layout of the netmap structures.
ifneq ($(NETMAP_DEVEL),)
ifneq ($(wildcard $(NETMAP_DEVEL)/netmap.mk),)
include $(NETMAP_DEVEL)/netmap.mk
ccflags-y += -DCONFIG_QCOM_PPE_NETMAP
CFLAGS_edmav1/netmap.o += $(NETMAP_CFLAGS)
KBUILD_EXTRA_SYMBOLS += $(NETMAP_DEVEL)/Module.symvers
qcom-ppe-objs += edmav1/netmap.o
else
$(warning $(NETMAP_DEVEL)/netmap.mk not found, building without netmap)
endif
endif
