/* qppace.h - wall clock pacer shared by the custom sources.
 *
 * The video sinks on this device run with sync=false, so the
 * picture advances at the rate at which buffers ARRIVE, not at
 * the rate of the media clock. A source that hands over a burst
 * of frames (TCP batching, RTP jitter, a segment that arrives
 * late) is therefore rendered as fast forward, and the gap in
 * front of the burst as a freeze.
 *
 * QpPacer hands the buffers over at the rate of the MEDIA
 * timeline: the buffer that carries media time T goes out
 * delta_media after the previous one, and never before it has
 * actually arrived. Consequences:
 *
 * - a burst is spread out at the media rate, so the picture
 * never plays back faster than the media says;
 * - a gap stays a gap (there is no data to show), but the
 * picture does not run ahead either;
 * - nothing is dropped by the pacer itself, so the decoder
 * keeps its reference chain and the frame counter on screen
 * never jumps.
 *
 * Two clocks have to be kept apart:
 *
 * - the pacing clock above, which only knows the media
 * timeline;
 * - the drift, the distance between the media that has been
 * handed over and the wall clock. A source that delivers
 * less content per second than its timestamps claim (a slow
 * CDN, a CPU that cannot keep up) makes the drift grow. The
 * drift is what says "we are falling behind"; the picture
 * can then be moved forward to the next key frame so that
 * the audio (played by a real time device) and the picture
 * stay together.
 *
 * The pacer never throws a frame away on its own. A frame that
 * is a little late (up to a 120 ms cap) is caught up: it and
 * the following frames go out at once until the schedule is
 * reached again, so the decoder reference chain stays intact
 * and the average rate stays the media rate. Lateness beyond
 * the cap shifts the schedule forward (absorbed), so a stall
 * does not turn into a long burst. Absorbing every small
 * excess instead (the previous behaviour) let wait overshoot
 * and push cost on a loaded device accumulate into a steadily
 * growing drift, which crossed max_lag_us every few tens of
 * seconds and skipped frames periodically. Only when the
 * drift grows past max_lag_us the caller is told to move the
 * media forward (qp_pace_accept): the frames up to the next
 * key frame are dropped and the key frame becomes the new
 * anchor. The jump costs at most one GOP, so max_lag_us has
 * to be larger than a GOP to be worth it - 2 s is used by the
 * elements.
 *
 * Plain C, no GStreamer, no allocation: usable from every
 * element. ASCII only.
 */
#ifndef QPPACE_H
#define QPPACE_H

#include <stdint.h>

typedef struct {
 /* Pacing clock: the media time and the wall time of the
 * last buffer that was handed over. */
 int64_t last_media_us;
 int64_t last_push_us;
 int have_anchor;
 /* Drift anchor: the media time and the wall time at which
 * the drift is measured from. It is only moved by an
 * explicit resync, so a steadily growing drift stays
 * visible. */
 int64_t drift_media_us;
 int64_t drift_wall_us;
 int have_drift;
 int64_t max_lag_us; /* drift that is still absorbed, us */
 int64_t last_lag_us; /* lateness of the last buffer, us */
 int64_t drift_us; /* current drift, us */
 int64_t total_lag_us; /* accumulated lateness, us */
 int64_t resyncs; /* number of clock resyncs */
 int64_t skips; /* number of skipped buffers */
 int catching_up; /* waiting for the next key frame */
} QpPacer;

/* max_lag_us: how much drift is still absorbed before the
 * media has to be moved forward (see qp_pace_accept).
 * 0 means "never move the media forward". */
void qp_pace_init (QpPacer * p, int64_t max_lag_us);

/* Forget the clock: the next buffer starts a new one. Used
 * when the media timeline jumps (a new stream, a reconnect).
 * The counters (resyncs, skips, total_lag_us) are kept. */
void qp_pace_reset (QpPacer * p);

/* Wall clock time (us, same base as now_us) at which the buffer
 * with media time media_us may be handed over. The caller waits
 * until then and pushes the buffer. Updates the drift and the
 * lateness counters. */
int64_t qp_pace_target (QpPacer * p, int64_t media_us, int64_t now_us);

/* Pull the media clock back to the wall clock: media_us counts
 * as "now" and the following buffers keep the media rate. Also
 * resets the drift, so it is the right call after the media has
 * been moved forward. */
void qp_pace_resync (QpPacer * p, int64_t media_us, int64_t now_us);

/* 1 when the drift is more than max_lag: the pipeline cannot
 * keep up with the media rate, and the media has to be moved
 * forward (to the next key frame) instead of being played out
 * late. */
int qp_pace_too_late (QpPacer * p);

/* Called for every buffer after qp_pace_target, with is_key set
 * for a video key frame. The return value tells the caller
 * what to do with the buffer:
 *
 * 0 the buffer has to be skipped, the media is too far
 * behind and the picture is moved forward to the next key
 * frame (the skip is counted in skips);
 * 1 the buffer goes out at the time qp_pace_target gave;
 * 2 the buffer goes out now: it is the key frame the media
 * was moved forward to (the frames in between were
 * dropped), and the clock has been re-anchored on it.
 *
 * The audio of the same stream has to be asked about as well
 * (is_key = 0): it is skipped together with the video so that
 * the audio and the picture stay on the same media time.
 *
 * can_skip tells the pacer whether the media may be moved
 * forward at all. It is 0 when there is no backlog to remove:
 * a source that delivers less media per second than its
 * timestamps claim cannot be caught up by dropping frames (the
 * frames are simply not there yet), so dropping them would only
 * lose content. The caller knows the difference: a segmented
 * source has a queue of unplayed segments, a live source is at
 * the real time rate by definition.
 */
int qp_pace_accept (QpPacer * p, int64_t media_us, int64_t now_us,
 int is_key, int can_skip);

/* Count skipped buffers (a media that was moved forward). */
void qp_pace_skip (QpPacer * p, int count);

#endif /* QPPACE_H */
