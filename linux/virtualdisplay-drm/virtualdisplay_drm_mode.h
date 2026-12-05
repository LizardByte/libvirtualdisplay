/* SPDX-License-Identifier: GPL-2.0+ */
#ifndef _VIRTUALDISPLAY_DRM_MODE_H_
#define _VIRTUALDISPLAY_DRM_MODE_H_

#include <linux/types.h>

#define VIRTUALDISPLAY_DRM_MIN_REFRESH_MILLIHZ 1000U
#define VIRTUALDISPLAY_DRM_MAX_REFRESH_MILLIHZ 1000000U

struct virtualdisplay_drm_requested_mode {
	__u32 width;
	__u32 height;
	__u32 refresh_millihz;
};

static inline int virtualdisplay_drm_requested_mode_valid(
	const struct virtualdisplay_drm_requested_mode *mode)
{
	return mode->width >= 64 && mode->width <= 8192 && mode->height >= 64 &&
	       mode->height <= 8192 &&
	       mode->refresh_millihz >=
		       VIRTUALDISPLAY_DRM_MIN_REFRESH_MILLIHZ &&
	       mode->refresh_millihz <= VIRTUALDISPLAY_DRM_MAX_REFRESH_MILLIHZ;
}

static inline int virtualdisplay_drm_doubled_mode(
	const struct virtualdisplay_drm_requested_mode *mode,
	struct virtualdisplay_drm_requested_mode *doubled)
{
	if (!virtualdisplay_drm_requested_mode_valid(mode) ||
	    mode->refresh_millihz > VIRTUALDISPLAY_DRM_MAX_REFRESH_MILLIHZ / 2)
		return 0;

	*doubled = *mode;
	doubled->refresh_millihz *= 2;
	return 1;
}

/* This virtual connector has no physical timing restriction. Fixed blanking
 * preserves exact client dimensions, unlike CVT's width alignment. Round only
 * the kHz pixel clock; the worst refresh error within the bounds is 0.021 Hz.
 */
static inline __u32 virtualdisplay_drm_requested_mode_clock_khz(
	const struct virtualdisplay_drm_requested_mode *mode)
{
	__u64 pixels = (__u64)(mode->width + 160) * (mode->height + 45);

	return (pixels * mode->refresh_millihz + 500000) / 1000000;
}

#endif
