/* SPDX-License-Identifier: GPL-2.0+ */
#ifndef VIRTUALDISPLAY_DRM_CAPTURE_H
#define VIRTUALDISPLAY_DRM_CAPTURE_H
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif
#define VIRTUALDISPLAY_CAPTURE_MAX_READERS 4U
/* All state transitions are serialized by the output's present_lock. */
struct virtualdisplay_capture_state {
	unsigned int readers;
	unsigned int retiring;
};
static inline bool
virtualdisplay_capture_acquire(struct virtualdisplay_capture_state *state,
			       bool stopping)
{
	if (stopping || state->retiring ||
	    state->readers >= VIRTUALDISPLAY_CAPTURE_MAX_READERS)
		return false;
	state->readers++;
	return true;
}
static inline bool
virtualdisplay_capture_release(struct virtualdisplay_capture_state *state)
{
	if (!state->readers)
		return false;
	state->readers--;
	return true;
}
static inline bool
virtualdisplay_capture_retire(struct virtualdisplay_capture_state *state,
			      bool nonblock)
{
	if (state->readers && !nonblock)
		return false;
	state->retiring++;
	return true;
}
static inline bool
virtualdisplay_capture_publish(struct virtualdisplay_capture_state *state)
{
	if (!state->retiring)
		return false;
	state->retiring--;
	return true;
}
#endif
