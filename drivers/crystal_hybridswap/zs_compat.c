// SPDX-License-Identifier: GPL-2.0
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/percpu.h>
#include <linux/string.h>
#include <linux/zsmalloc.h>

#include "zs_compat.h"

DEFINE_PER_CPU(struct crystal_zs_read_buf, crystal_zs_read_buf);

void crystal_zs_read_copy(struct zs_pool *pool, unsigned long handle,
			  void *dst, size_t len)
{
	struct crystal_zs_read_buf *buf;
	void *src;

	if (WARN_ON_ONCE(len > PAGE_SIZE))
		return;

	preempt_disable();
	buf = this_cpu_ptr(&crystal_zs_read_buf);
	src = zs_obj_read_begin(pool, handle, buf->data);
	memcpy(dst, src, len);
	zs_obj_read_end(pool, handle, src);
	preempt_enable();
}
