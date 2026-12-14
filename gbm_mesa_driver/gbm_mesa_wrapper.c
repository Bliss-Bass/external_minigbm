/*
 * Copyright (C) 2021-2022 Roman Stratiienko (r.stratiienko@gmail.com)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "GBM-MESA-WRAPPER"

#include <gbm.h>

#include "gbm_mesa_wrapper.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <log/log.h>
#include <sys/mman.h>

#define ARRAY_SIZE(A) (sizeof(A) / sizeof(*(A)))
#define DRM_TO_GBM_FORMAT(A)                                                                       \
	{                                                                                          \
		DRM_##A, GBM_##A                                                                   \
	}

/* List of the formats that has mesa3d DRI_ equivalent, therefore can be allocated directly */
static const struct {
	uint32_t drm_format;
	uint32_t gbm_format;
} drm_to_gbm_image_formats[] = {
	DRM_TO_GBM_FORMAT(FORMAT_R8),
	DRM_TO_GBM_FORMAT(FORMAT_GR88),
	DRM_TO_GBM_FORMAT(FORMAT_ARGB1555),
	DRM_TO_GBM_FORMAT(FORMAT_RGB565),
	DRM_TO_GBM_FORMAT(FORMAT_XRGB8888),
	DRM_TO_GBM_FORMAT(FORMAT_ARGB8888),
	DRM_TO_GBM_FORMAT(FORMAT_XBGR8888),
	DRM_TO_GBM_FORMAT(FORMAT_ABGR8888),
	DRM_TO_GBM_FORMAT(FORMAT_XRGB2101010),
	DRM_TO_GBM_FORMAT(FORMAT_XBGR2101010),
	DRM_TO_GBM_FORMAT(FORMAT_ARGB2101010),
	DRM_TO_GBM_FORMAT(FORMAT_ABGR2101010),
	DRM_TO_GBM_FORMAT(FORMAT_XBGR16161616F),
	DRM_TO_GBM_FORMAT(FORMAT_ABGR16161616F),
	/*
	 * Note: do NOT list NV12/P010 here on Bass/i915 — Mesa GBM rejects
	 * gbm_bo_create*_with_modifiers for NV12, which broke all Intel C2
	 * output allocs. Linear YUV stays on the R8 1D spoof path in
	 * gbm_mesa_bo_create2; tiled props attempt a one-shot NV12 create
	 * before that spoof (see gbm_mesa_internals.cpp).
	 */
};

static uint32_t get_gbm_mesa_format(uint32_t drm_format)
{
	uint32_t i;
	for (i = 0; i < ARRAY_SIZE(drm_to_gbm_image_formats); i++) {
		if (drm_to_gbm_image_formats[i].drm_format == drm_format)
			return drm_to_gbm_image_formats[i].gbm_format;
	}

	return 0;
}

static struct gbm_device *gbm_mesa_dev_create(int fd)
{
	struct gbm_device *gbm = gbm_create_device(fd);
	if (!gbm)
		ALOGE("Unable to create gbm device");

	return gbm;
}

static void gbm_mesa_dev_destroy(struct gbm_device *gbm)
{
	gbm_device_destroy(gbm);
}

// ALLOCATOR_ONLY!
static int gbm_mesa_alloc(struct alloc_args *args)
{
	struct gbm_bo *bo = NULL;

	uint32_t gbm_format = get_gbm_mesa_format(args->drm_format);
	/* Tiled-prop probes pass DRM NV12/P010 even when not in the RGB table. */
	if (!gbm_format && (args->force_y_tiled || args->force_4_tiled) &&
	    (args->drm_format == DRM_FORMAT_NV12
#ifdef DRM_FORMAT_P010
	     || args->drm_format == DRM_FORMAT_P010
#endif
	     )) {
		gbm_format = args->drm_format;
	}
	int usage = 0;

	if (args->use_scanout)
		usage |= GBM_BO_USE_SCANOUT;

	/*
	 * Hardware video (c2.ffmpeg VA-API DRM-prime) sets force_linear.
	 * GBM_BO_USE_LINEAR + gbm_bo_create() often yields DRM_FORMAT_MOD_INVALID
	 * even when the BO is linear; importing that into VA-API scrambles YUV.
	 * Prefer an explicit LINEAR modifier (Waydroid/AG fix for MTL+ scramble).
	 *
	 * Intel MediaSDK C2 sets force_y_tiled for NV12/P010 (HAL 0x100) so the
	 * BO matches I915_FORMAT_MOD_Y_TILED used at VA DRM_PRIME import.
	 */
	if (args->force_linear) {
		uint64_t modifiers[] = { DRM_FORMAT_MOD_LINEAR };
		bo = gbm_bo_create_with_modifiers2(args->gbm, args->width, args->height,
						   gbm_format, modifiers, 1, usage);
		if (!bo) {
			ALOGV("gbm_bo_create_with_modifiers2(LINEAR) failed; "
			      "falling back to GBM_BO_USE_LINEAR");
			bo = gbm_bo_create(args->gbm, args->width, args->height, gbm_format,
					   usage | GBM_BO_USE_LINEAR);
		}
	} else if (args->force_y_tiled || args->force_4_tiled) {
		/*
		 * Order depends on debug.minigbm.hwcodec_modifier (y_tiled vs 4_tiled).
		 * Do NOT silently fall back to LINEAR here — that made the prop look like
		 * a no-op (mapper still reported mod=0). Fail closed so callers/logs see it.
		 */
		uint64_t try_mods[2];
		size_t n = 0;
		if (args->force_4_tiled) {
			try_mods[n++] = I915_FORMAT_MOD_4_TILED;
			try_mods[n++] = I915_FORMAT_MOD_Y_TILED;
		} else {
			try_mods[n++] = I915_FORMAT_MOD_Y_TILED;
			try_mods[n++] = I915_FORMAT_MOD_4_TILED;
		}
		/*
		 * Try with current usage first, then RENDER, then SCANOUT.
		 * i915 Mesa often rejects Y_TILED NV12 with RENDER-only.
		 */
		const uint32_t usage_tries[] = {
			usage,
			usage | GBM_BO_USE_RENDERING,
			usage | GBM_BO_USE_SCANOUT,
			usage | GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT,
		};
		for (size_t u = 0; u < ARRAY_SIZE(usage_tries) && !bo; u++) {
		uint32_t try_usage = usage_tries[u];
		for (size_t i = 0; i < n && !bo; i++) {
			uint64_t modifiers[] = { try_mods[i] };
			bo = gbm_bo_create_with_modifiers2(args->gbm, args->width, args->height,
							   gbm_format, modifiers, 1, try_usage);
			if (!bo) {
				ALOGE("gbm_mesa: modifier 0x%llx create failed (%dx%d fmt=%u "
				      "usage=0x%x); trying next",
				      (unsigned long long)try_mods[i], args->width, args->height,
				      gbm_format, try_usage);
				continue;
			}
			/* Some GBM stacks return a BO whose actual modifier is LINEAR
			 * even when Y/Tile4 was requested — reject and try next. */
			{
				uint64_t got = gbm_bo_get_modifier(bo);
				if (got != try_mods[i] &&
				    !(try_mods[i] == DRM_FORMAT_MOD_LINEAR &&
				      (got == DRM_FORMAT_MOD_LINEAR ||
				       got == DRM_FORMAT_MOD_INVALID))) {
					ALOGE("gbm_mesa: wanted mod 0x%llx got 0x%llx; "
					      "destroying and trying next",
					      (unsigned long long)try_mods[i],
					      (unsigned long long)got);
					gbm_bo_destroy(bo);
					bo = NULL;
				}
			}
		}
		} /* usage_tries */
		if (!bo) {
			ALOGE("gbm_mesa: requested tiled modifiers failed; not falling back "
			      "to LINEAR (set debug.minigbm.hwcodec_modifier=linear|auto)");
			return -EINVAL;
		}
	} else {
		bo = gbm_bo_create(args->gbm, args->width, args->height, gbm_format, usage);
	}

	if (!bo) {
		ALOGE("Unable to create BO, size=%dx%d, fmt=%d", args->width, args->height,
		      args->drm_format);
		return -EINVAL;
	}

	/* gbm_mesa will create new fd, therefore it's our responsibility to close it once we don't
	 * need the buffer */
	args->out_fd = gbm_bo_get_fd(bo);

	args->out_stride = gbm_bo_get_stride(bo);
	args->out_modifier = gbm_bo_get_modifier(bo);
	if (args->force_linear && args->out_modifier == DRM_FORMAT_MOD_INVALID) {
		/* Still report LINEAR so DRM-prime consumers (VA-API) match the BO. */
		args->out_modifier = DRM_FORMAT_MOD_LINEAR;
	}

	/* Buffer is now handled through the system via out_fd, we can now destroy gbm_mesa bo */
	gbm_bo_destroy(bo);

#if defined(__x86_64__) || defined(__i386__)
	if (args->needs_map_stride) {
		/* At least on Intel and nouveau the map_stride after calling gbm_create is
		 * different from map_stride after calling gbm_import, We care only about map_stride
		 * after importing. Issue does not affect arm systems. */

		struct gbm_import_fd_modifier_data data = {
			.width = args->width,
			.height = args->height,
			.format = gbm_format,
			.num_fds = 1,
			.fds[0] = args->out_fd,
			.strides[0] = (int)args->out_stride,
			.modifier = args->out_modifier,
		};
		void *addr = NULL;
		void *map_data = NULL;

		bo = gbm_bo_import(args->gbm, GBM_BO_IMPORT_FD_MODIFIER, &data, 0);
		if (!bo) {
			ALOGE("Failed to import BO during map_stride query");
			return -EINVAL;
		}

		int flags = GBM_BO_TRANSFER_READ | GBM_BO_TRANSFER_WRITE;

		addr = gbm_bo_map(bo, 0, 0, args->width, args->height, flags, &args->out_map_stride,
				  &map_data);
		if (addr == MAP_FAILED) {
			ALOGE("Failed to map the buffer at %s:%d", __FILE__, __LINE__);
		} else {
			gbm_bo_unmap(bo, map_data);
		}

		gbm_bo_destroy(bo);
	}
#endif

	return 0;
}

// MAPPER ONLY!
static struct gbm_bo *gbm_import(struct gbm_device *gbm, int buf_fd, uint32_t width,
				 uint32_t height, uint32_t stride, uint64_t modifier,
				 uint32_t drm_format)
{
	struct gbm_bo *bo = NULL;
	struct gbm_import_fd_modifier_data data = {
		.width = width,
		.height = height,
		.format = get_gbm_mesa_format(drm_format),
		.num_fds = 1,
		.fds[0] = buf_fd,
		.strides[0] = (int)stride,
		.modifier = modifier,
	};

	bo = gbm_bo_import(gbm, GBM_BO_IMPORT_FD_MODIFIER, &data, 0);

	return bo;
}

static void gbm_free(struct gbm_bo *bo)
{
	gbm_bo_destroy(bo);
}

static void gbm_map(struct gbm_bo *bo, int w, int h, void **addr, void **map_data)
{
	int flags = GBM_BO_TRANSFER_READ | GBM_BO_TRANSFER_WRITE;

	uint32_t stride = 0;
	*addr = gbm_bo_map(bo, 0, 0, w, h, flags, &stride, map_data);
	if (addr == MAP_FAILED) {
		ALOGE("Failed to map the buffer at %s:%d", __FILE__, __LINE__);
	}
}

static void gbm_unmap(struct gbm_bo *bo, void *map_data)
{
	gbm_bo_unmap(bo, map_data);
}

struct gbm_ops gbm_ops = {
	.get_gbm_format = get_gbm_mesa_format,
	.dev_create = gbm_mesa_dev_create,
	.dev_destroy = gbm_mesa_dev_destroy,
	.alloc = gbm_mesa_alloc,
	.import = gbm_import,
	.free = gbm_free,
	.map = gbm_map,
	.unmap = gbm_unmap,
};

__attribute__((visibility("default"))) struct gbm_ops *get_gbm_ops()
{
	return &gbm_ops;
}
