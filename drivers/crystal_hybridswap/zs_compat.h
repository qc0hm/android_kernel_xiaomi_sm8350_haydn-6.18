/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _CRYSTAL_ZS_COMPAT_H
#define _CRYSTAL_ZS_COMPAT_H

#include <linux/percpu.h>
#include <linux/types.h>
#include <linux/zsmalloc.h>

struct crystal_zs_read_buf {
	u8 data[PAGE_SIZE];
};

DECLARE_PER_CPU(struct crystal_zs_read_buf, crystal_zs_read_buf);

void crystal_zs_read_copy(struct zs_pool *pool, unsigned long handle,
			  void *dst, size_t len);

#endif
