/* qppace.c - wall clock pacer, see qppace.h. ASCII only. */
#include "qppace.h"

/* How far behind the schedule a buffer may be handed over
 * before the schedule itself is shifted forward. Lateness
 * below this is caught up by handing the following buffers
 * over immediately (a bounded burst of at most this much
 * media); lateness above it is absorbed by shifting the
 * schedule, so a stall does not turn into a long burst.
 * 120 ms is about 4 video frames at 30 fps, well inside the
 * downstream queues. */
#define QP_PACE_MAX_LAG_US 120000

/* Lag below this counts as "caught up with the schedule":
 * a drift left over from an earlier stall is then forgiven
 * (the drift anchor is moved), so one-off stalls do not add
 * up to a skip. A pipeline that is steadily too slow never
 * gets its lag this low (it stays pinned at the cap above),
 * so its drift keeps growing and still triggers a skip. */
#define QP_PACE_CAUGHT_UP_US 20000

void
qp_pace_init (QpPacer * p, int64_t max_lag_us)
{
 p->last_media_us = 0;
 p->last_push_us = 0;
 p->have_anchor = 0;
 p->drift_media_us = 0;
 p->drift_wall_us = 0;
 p->have_drift = 0;
 p->max_lag_us = max_lag_us;
 p->last_lag_us = 0;
 p->drift_us = 0;
 p->total_lag_us = 0;
 p->resyncs = 0;
 p->skips = 0;
 p->catching_up = 0;
}

void
qp_pace_reset (QpPacer * p)
{
 p->have_anchor = 0;
 p->have_drift = 0;
 p->last_media_us = 0;
 p->last_push_us = 0;
 p->drift_media_us = 0;
 p->drift_wall_us = 0;
 p->drift_us = 0;
 p->last_lag_us = 0;
 p->catching_up = 0;
}

int64_t
qp_pace_target (QpPacer * p, int64_t media_us, int64_t now_us)
{
 int64_t target, effective;

 if (!p->have_anchor) {
 /* The first buffer starts the clock: it goes out now
 * and both the pacing and the drift are measured from
 * here. */
 p->have_anchor = 1;
 p->last_media_us = media_us;
 p->last_push_us = now_us;
 p->have_drift = 1;
 p->drift_media_us = media_us;
 p->drift_wall_us = now_us;
 p->drift_us = 0;
 p->last_lag_us = 0;
 return now_us;
 }

 /* The media rate spacing: the buffer goes out delta_media
 * after the previous one. last_push_us is the SCHEDULED
 * time of the previous buffer, not the time it actually
 * went out. */
 target = p->last_push_us + (media_us - p->last_media_us);
 if (now_us > target + QP_PACE_MAX_LAG_US) {
 /* Far behind the schedule (a stall, a late segment):
 * shift the schedule forward so that only the capped
 * part is caught up as a burst. The shifted amount
 * is absorbed; it is what total_lag_us accumulates. */
 int64_t shift = now_us - QP_PACE_MAX_LAG_US - target;
 target += shift;
 p->total_lag_us += shift;
 }
 /* Late by less than the cap: the target stays in the
 * past and the caller hands the buffer over immediately.
 * The following buffers keep their scheduled spacing, so
 * the lateness is caught up instead of being absorbed
 * into the schedule. This matters on a loaded device:
 * every wait overshoots a little and every push costs a
 * little, and absorbing each of those excesses shifted
 * the whole schedule later, so the drift grew steadily
 * (measured on device: about 0.65 s per 5 s on the DASH
 * demo) until it crossed max_lag and frames were skipped
 * to the next key frame every 16-32 s. Catching up keeps
 * the average rate at the media rate and the reference
 * chain intact. */
 effective = now_us > target ? now_us : target;
 p->last_lag_us = now_us > target ? now_us - target : 0;
 p->last_media_us = media_us;
 p->last_push_us = target;

 if (p->have_drift) {
 /* Drift: how much later than the ideal the media is
 * handed over. Positive means the picture is behind
 * the wall clock, negative means it runs ahead. */
 p->drift_us = (effective - p->drift_wall_us) -
 (media_us - p->drift_media_us);
 if (p->last_lag_us < QP_PACE_CAUGHT_UP_US &&
 p->drift_us > 0) {
 /* Caught up with the schedule again: forgive the
 * drift an earlier stall left behind, so one-off
 * stalls do not accumulate into a skip. A steadily
 * too slow pipeline keeps its lag pinned at the
 * cap and never reaches this, so its drift keeps
 * growing and still triggers a skip. */
 p->drift_media_us = media_us;
 p->drift_wall_us = effective;
 p->drift_us = 0;
 }
 }
 return target;
}

void
qp_pace_resync (QpPacer * p, int64_t media_us, int64_t now_us)
{
 p->have_anchor = 1;
 p->last_media_us = media_us;
 p->last_push_us = now_us;
 p->have_drift = 1;
 p->drift_media_us = media_us;
 p->drift_wall_us = now_us;
 p->drift_us = 0;
 p->last_lag_us = 0;
 p->resyncs++;
}

int
qp_pace_too_late (QpPacer * p)
{
 if (p->max_lag_us <= 0)
 return 0;
 return p->drift_us > p->max_lag_us ? 1 : 0;
}

int
qp_pace_accept (QpPacer * p, int64_t media_us, int64_t now_us, int is_key,
 int can_skip)
{
 if (p->catching_up) {
 if (!is_key) {
 p->skips++;
 return 0;
 }
 /* The key frame is where the media lands: it becomes
 * the new anchor and goes out now. */
 p->catching_up = 0;
 qp_pace_resync (p, media_us, now_us);
 return 2;
 }
 if (can_skip && qp_pace_too_late (p)) {
 if (!is_key) {
 /* The media is too far behind: everything up to the
 * next key frame is dropped, so the decoder gets a
 * clean start and the picture catches up with the
 * audio. */
 p->catching_up = 1;
 p->skips++;
 return 0;
 }
 /* The key frame is the next frame anyway, so nothing has
 * to be dropped: the media is not moved forward and the
 * clock keeps its drift. The lag is real (the source
 * stalled), it has to stay visible. */
 p->catching_up = 0;
 return 1;
 }
 return 1;
}

void
qp_pace_skip (QpPacer * p, int count)
{
 if (count > 0)
 p->skips += count;
}
