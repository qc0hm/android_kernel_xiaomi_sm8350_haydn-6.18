/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef _ZCOMP_COMPAT_H_
#define _ZCOMP_COMPAT_H_

#include <linux/mutex.h>
#include <linux/types.h>

#define ZCOMP_PARAM_NOT_SET	INT_MIN

struct deflate_params {
	s32 winbits;
};

struct zcomp_params {
	void *dict;
	size_t dict_sz;
	s32 level;
	union {
		struct deflate_params deflate;
	};
	void *drv_data;
};

struct zcomp_ctx {
	void *context;
};

struct zcomp_req {
	const unsigned char *src;
	const size_t src_len;
	unsigned char *dst;
	size_t dst_len;
};

struct zcomp_ops {
	int (*compress)(struct zcomp_params *params, struct zcomp_ctx *ctx,
			struct zcomp_req *req);
	int (*decompress)(struct zcomp_params *params, struct zcomp_ctx *ctx,
			  struct zcomp_req *req);
	int (*create_ctx)(struct zcomp_params *params, struct zcomp_ctx *ctx);
	void (*destroy_ctx)(struct zcomp_ctx *ctx);
	int (*setup_params)(struct zcomp_params *params);
	void (*release_params)(struct zcomp_params *params);
	const char *name;
};

#endif
