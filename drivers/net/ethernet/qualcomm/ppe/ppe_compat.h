/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Compatibility with older kernels.
 *
 * The driver is written against current kernel APIs. Each shim below only
 * takes effect on a kernel that lacks the API it covers, so on current
 * kernels this header changes nothing. Where the kernel headers give us
 * something to test for, the shim keys off that instead of the version.
 */

#ifndef __PPE_COMPAT_H__
#define __PPE_COMPAT_H__

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/netdevice.h>
#include <linux/typecheck.h>
#include <linux/version.h>

/* FIELD_MODIFY() was added in Linux 6.17. This is the upstream definition. */
#ifndef FIELD_MODIFY
#define FIELD_MODIFY(_mask, _reg_p, _val)						\
	({										\
		typecheck_pointer(_reg_p);						\
		__BF_FIELD_CHECK(_mask, *(_reg_p), _val, "FIELD_MODIFY: ");		\
		*(_reg_p) &= ~(_mask);							\
		*(_reg_p) |= (((typeof(_mask))(_val) << __bf_shf(_mask)) & (_mask));	\
	})
#endif

/* Older kernels lack field_prep(), the FIELD_PREP() for non-constant masks. */
#ifndef field_prep
#define field_prep(mask, val)	(((typeof(mask))(val) << __ffs(mask)) & (mask))
#endif

/*
 * Linux 6.13 renamed devm_clk_bulk_get_all_enable() and made it return the
 * number of clocks rather than 0. Callers here only check for errors.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 13, 0)
#define devm_clk_bulk_get_all_enabled	devm_clk_bulk_get_all_enable
#endif

/*
 * Before Linux 6.17, dev_set_threaded() took a bool rather than an
 * enum netdev_napi_threaded.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 17, 0)
#define NETDEV_NAPI_THREADED_ENABLED	true
#endif

#endif /* __PPE_COMPAT_H__ */
