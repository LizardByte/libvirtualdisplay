/* SPDX-License-Identifier: GPL-2.0+ */

#ifndef _VIRTUALDISPLAY_DRM_PRESENT_H_
#define _VIRTUALDISPLAY_DRM_PRESENT_H_

#ifndef __KERNEL__
#include <stdbool.h>
#endif

#include "virtualdisplay_drm_uapi.h"

#define VIRTUALDISPLAY_DRM_PRESENT_MAX_WAITERS 64U

/* Per-commit timing, never the output's mutable last-vblank timestamp. */
struct virtualdisplay_drm_present_timing {
	__u64 timestamp_ns;
	bool pending;
};

static inline void virtualdisplay_drm_present_timing_arm(
	struct virtualdisplay_drm_present_timing *timing)
{
	timing->timestamp_ns = 0;
	timing->pending = true;
}

static inline bool virtualdisplay_drm_present_timing_complete(
	struct virtualdisplay_drm_present_timing *timing, bool flip_complete,
	__u64 event_timestamp_ns)
{
	if (!timing->pending || !flip_complete || !event_timestamp_ns)
		return false;
	timing->timestamp_ns = event_timestamp_ns;
	timing->pending = false;
	return true;
}

static inline __u64 virtualdisplay_drm_present_timing_finish(
	struct virtualdisplay_drm_present_timing *timing,
	__u64 fallback_timestamp_ns)
{
	/* Disarm even on a flip timeout; a later event must not alter this frame. */
	timing->pending = false;
	return timing->timestamp_ns ? timing->timestamp_ns :
				      fallback_timestamp_ns;
}

enum virtualdisplay_drm_present_wait_decision_e {
	VIRTUALDISPLAY_DRM_PRESENT_RETURN_CURRENT,
	VIRTUALDISPLAY_DRM_PRESENT_REGISTER_WAITER,
	VIRTUALDISPLAY_DRM_PRESENT_REJECT_BUSY,
};

static inline bool virtualdisplay_drm_present_request_valid(
	const struct virtualdisplay_drm_wait_present *request)
{
	return request->abi_version == VIRTUALDISPLAY_DRM_PRESENT_ABI_VERSION &&
	       request->timeout_ms <=
		       VIRTUALDISPLAY_DRM_PRESENT_MAX_TIMEOUT_MS &&
	       !request->reserved[0] && !request->reserved[1];
}

static inline enum virtualdisplay_drm_present_wait_decision_e
virtualdisplay_drm_present_decide_wait(
	const struct virtualdisplay_drm_wait_present *request,
	__u64 current_sequence, unsigned int waiter_count)
{
	/*
	 * A completed sequence is immediately consumable even when a newer atomic
	 * commit is pending. The exported framebuffer is pinned at completion, so
	 * waiting for the entire producer queue to drain only turns closely spaced
	 * presentations into avoidable frame gaps.
	 */
	if (!request->timeout_ms || current_sequence != request->sequence)
		return VIRTUALDISPLAY_DRM_PRESENT_RETURN_CURRENT;
	if (waiter_count >= VIRTUALDISPLAY_DRM_PRESENT_MAX_WAITERS)
		return VIRTUALDISPLAY_DRM_PRESENT_REJECT_BUSY;
	return VIRTUALDISPLAY_DRM_PRESENT_REGISTER_WAITER;
}

static inline void virtualdisplay_drm_present_complete_response(
	struct virtualdisplay_drm_wait_present *request,
	__u64 requested_sequence, __u64 current_sequence, __u64 timestamp_ns,
	bool presentation_pending)
{
	request->sequence = current_sequence;
	request->timestamp_ns = timestamp_ns;
	request->flags = current_sequence != requested_sequence ?
				 VIRTUALDISPLAY_DRM_PRESENT_CHANGED :
				 VIRTUALDISPLAY_DRM_PRESENT_TIMEOUT;
	if (presentation_pending)
		request->flags |= VIRTUALDISPLAY_DRM_PRESENT_PENDING;
}

#endif /* _VIRTUALDISPLAY_DRM_PRESENT_H_ */
