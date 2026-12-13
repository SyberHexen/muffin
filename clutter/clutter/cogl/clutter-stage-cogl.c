/*
 * Clutter.
 *
 * An OpenGL based 'interactive canvas' library.
 *
 * Copyright (C) 2007,2008,2009,2010,2011  Intel Corporation.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library. If not, see <http://www.gnu.org/licenses/>.

 * Authors:
 *  Matthew Allum
 *  Robert Bragg
 *  Neil Roberts
 *  Emmanuele Bassi
 */

#include "clutter-build-config.h"

#define CLUTTER_ENABLE_EXPERIMENTAL_API

#include "clutter-config.h"

#include "clutter-stage-cogl.h"

#include <stdlib.h>
#include <math.h>

#include "clutter-actor-private.h"
#include "clutter-backend-private.h"
#include "clutter-damage-history.h"
#include "clutter-debug.h"
#include "clutter-event.h"
#include "clutter-enum-types.h"
#include "clutter-feature.h"
#include "clutter-main.h"
#include "clutter-private.h"
#include "clutter-stage-private.h"
#include "clutter-stage-view-private.h"

#define MAX_STACK_RECTS 256

/* Frames whose render time the estimate covers */
#define RENDER_TIME_SAMPLES 16

typedef struct _ClutterStageViewCoglPrivate
{
  /* Damage history, in stage view render target framebuffer coordinate space.
   */
  ClutterDamageHistory *damage_history;

  /* The view's own frame timing: each monitor is drawn on its own refresh
   * cycle, timed by its last frame shown */
  float refresh_rate;
  int64_t last_presentation_time;
  int64_t update_time;
  int64_t last_update_time;
  int64_t next_presentation_time;
  /* The refresh the frame on its way was timed for, -1 if not known */
  int64_t pending_presentation_time;
  /* When update_time was decided, and the render time it allowed (-1 when
   * not timed by the view's render times) */
  int64_t update_timed_at;
  int64_t update_render_budget_us;

  /* An extra margin while frames drawn in the time their render times
   * allow aren't ready for their refresh */
  int64_t late_margin_us;
  int on_time_frames;

  /* How long its frames take, from the start of their redraw until the
   * GPU finished them (see measure_frame_start()) */
  struct {
    int64_t next_start_us;        /* the frame being drawn was due */
    int64_t next_deadline_us;     /* and its refresh, if timed by render times */
    int64_t next_budget_us;       /* and the time it was to have for it */
    int64_t next_max_budget_us;   /* the time it had, started as early as can be */
    int64_t start_us;             /* the frame measured was due (CPU clock) */
    int64_t deadline_us;          /* its refresh, or -1 */
    int64_t budget_us;            /* the time it was to have, from its start */
    int64_t max_budget_us;
    int64_t swapped_us;           /* its swap was done (the page flip queued) */
    int64_t gpu_to_cpu_us;        /* CPU minus GPU clock, at the query */
    CoglTimestampQuery *done;     /* the GPU finished the frame */
  } frame_timing;
  int64_t render_times_us[RENDER_TIME_SAMPLES];
  int n_render_times;
  int next_render_time;

  /* MUFFIN_DEBUG_FRAME_TIMING=1 */
  struct {
    int64_t window_start_us;
    int frames;
    int unmeasured;
    int64_t sum_us;
    int64_t max_us;
    int late;
  } frame_timing_stats;
} ClutterStageViewCoglPrivate;

G_DEFINE_TYPE_WITH_PRIVATE (ClutterStageViewCogl, clutter_stage_view_cogl,
                            CLUTTER_TYPE_STAGE_VIEW)

static void
clutter_stage_window_iface_init (ClutterStageWindowInterface *iface);

G_DEFINE_TYPE_WITH_CODE (ClutterStageCogl,
                         _clutter_stage_cogl,
                         G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (CLUTTER_TYPE_STAGE_WINDOW,
                                                clutter_stage_window_iface_init));

enum
{
  PROP_0,
  PROP_WRAPPER,
  PROP_BACKEND,
  PROP_LAST
};

static void
clutter_stage_cogl_schedule_update (ClutterStageWindow *stage_window,
                                    gint                sync_delay);

static void
clutter_stage_cogl_unrealize (ClutterStageWindow *stage_window)
{
  CLUTTER_NOTE (BACKEND, "Unrealizing Cogl stage [%p]", stage_window);
}

/* Views due within this much of each other are drawn together (monitors
 * with the same refresh rate and phase) */
#define VIEW_DUE_SLACK_US 1000

/* Time a frame needs after its render time to be shown at the refresh it's
 * drawn for (the page flip must be committed and latched before it), and
 * the variation of render times the estimate doesn't show */
#define RENDER_TIME_MARGIN_US 1500

/* A frame ready later than this before its refresh missed it */
#define LATCH_TIME_US 500

/* The extra margin a frame ready too late adds, and how it decreases again
 * with frames ready in time (by this much every this many seconds) */
#define LATE_MARGIN_STEP_US 1000
#define LATE_MARGIN_DECAY_US 250
#define LATE_MARGIN_DECAY_SECONDS 2

static ClutterStageViewCoglPrivate *
view_timing (ClutterStageView *view)
{
  if (!CLUTTER_IS_STAGE_VIEW_COGL (view))
    return NULL;

  return clutter_stage_view_cogl_get_instance_private (CLUTTER_STAGE_VIEW_COGL (view));
}

/* When to start drawing a frame for a monitor refreshing at @refresh_rate
 * that last showed a frame at @last_presentation_time, for it to be shown
 * at the monitor's next refresh (returned in @next_presentation_time_out;
 * -1 if unknown). A frame starts as late as @render_budget_us, the time its
 * monitor's frames need to be drawn and shown, allows; if that isn't known
 * (-1), as early as @sync_delay allows. */
static int64_t
compute_update_time (float     refresh_rate,
                     int64_t   last_presentation_time,
                     int64_t   last_update_time,
                     gboolean  vrr_active,
                     int       sync_delay,
                     int64_t   render_budget_us,
                     int64_t   now,
                     int64_t  *next_presentation_time_out)
{
  int64_t refresh_interval;
  int64_t min_render_time_allowed;
  int64_t max_render_time_allowed;
  int64_t next_presentation_time;
  int64_t update_time;

  *next_presentation_time_out = -1;

  if (refresh_rate <= 0.0)
    refresh_rate = clutter_get_default_frame_rate ();

  refresh_interval = (int64_t) (0.5 + G_USEC_PER_SEC / refresh_rate);
  if (refresh_interval == 0)
    return now;

  /* A monitor that varies its refresh rate shows a frame when it's ready,
   * no faster than it can: draw at once instead of at the next point of a
   * fixed rhythm, at most one frame per refresh interval (an update that
   * draws nothing would otherwise be scheduled again at once) */
  if (vrr_active)
    {
      update_time = MAX (now, last_update_time + refresh_interval);
      *next_presentation_time_out = update_time + refresh_interval;
      return update_time;
    }

  min_render_time_allowed = refresh_interval / 2;
  max_render_time_allowed = refresh_interval - 1000 * MAX (sync_delay, 0);

  /* Be robust in the case of incredibly bogus refresh rate */
  if (max_render_time_allowed <= 0)
    {
      g_warning ("Unsupported monitor refresh rate detected. "
                 "(Refresh rate: %.3f, refresh interval: %" G_GINT64_FORMAT ")",
                 refresh_rate,
                 refresh_interval);
      return now;
    }

  if (render_budget_us >= 0)
    max_render_time_allowed = MIN (max_render_time_allowed,
                                   MAX (render_budget_us, 1));

  if (min_render_time_allowed > max_render_time_allowed)
    min_render_time_allowed = max_render_time_allowed;

  next_presentation_time = last_presentation_time + refresh_interval;

  /* Get next_presentation_time closer to its final value, to reduce
   * the number of while iterations below.
   */
  if (next_presentation_time < now)
    {
      int64_t last_virtual_presentation_time = now - now % refresh_interval;
      int64_t hardware_clock_phase =
        last_presentation_time % refresh_interval;

      next_presentation_time =
        last_virtual_presentation_time + hardware_clock_phase;
    }

  while (next_presentation_time < now + min_render_time_allowed)
    next_presentation_time += refresh_interval;

  update_time = next_presentation_time - max_render_time_allowed;

  if (update_time == last_update_time)
    {
      update_time += refresh_interval;
      next_presentation_time += refresh_interval;
    }

  *next_presentation_time_out = next_presentation_time;
  return update_time;
}

static int64_t view_get_render_time_estimate (ClutterStageViewCoglPrivate *view_priv);

/* How long before its refresh a view's frame is to be started: its render
 * time and a margin; -1 while its render times aren't known */
static int64_t
view_get_render_budget (ClutterStageView *view)
{
  ClutterStageViewCoglPrivate *view_priv = view_timing (view);
  int64_t estimate;

  if (!view_priv)
    return -1;

  estimate = view_get_render_time_estimate (view_priv);
  if (estimate < 0)
    return -1;

  return estimate + RENDER_TIME_MARGIN_US + view_priv->late_margin_us;
}

/* Gives a view the time of its next frame, on its own monitor's refresh
 * cycle, unless it has one */
static void
view_schedule_update (ClutterStageCogl *stage_cogl,
                      ClutterStageView *view,
                      int64_t           now)
{
  ClutterStageViewCoglPrivate *view_priv = view_timing (view);

  if (!view_priv || view_priv->update_time != -1)
    return;

  /* A view that tears shows its frames as soon as they're drawn: no
   * rhythm to wait for */
  view_priv->update_timed_at = now;
  view_priv->update_render_budget_us = -1;

  if (clutter_stage_view_is_tearing (view))
    {
      view_priv->update_time = now;
      view_priv->next_presentation_time = now;
      return;
    }

  if (!clutter_stage_view_is_vrr_active (view))
    view_priv->update_render_budget_us = view_get_render_budget (view);

  view_priv->update_time =
    compute_update_time (view_priv->refresh_rate,
                         view_priv->last_presentation_time,
                         view_priv->last_update_time,
                         clutter_stage_view_is_vrr_active (view),
                         stage_cogl->last_sync_delay,
                         view_priv->update_render_budget_us,
                         now,
                         &view_priv->next_presentation_time);
}

/**
 * clutter_stage_view_get_next_presentation_time: (skip)
 *
 * @refresh_interval_out: (out) (optional): the view's refresh interval, in
 *   microseconds
 *
 * Returns: when the next frame @view would draw from now on would be shown
 *   at the earliest, in microseconds of the monotonic clock; 0 if unknown
 */
int64_t
clutter_stage_view_get_next_presentation_time (ClutterStageView *view,
                                               int64_t          *refresh_interval_out)
{
  ClutterStageViewCoglPrivate *view_priv = view_timing (view);
  int64_t next_presentation_time;
  int64_t refresh_interval;
  int64_t update_time;

  if (!view_priv || view_priv->refresh_rate <= 0.0)
    return 0;

  refresh_interval = (int64_t) (0.5 + G_USEC_PER_SEC / view_priv->refresh_rate);
  if (refresh_interval_out)
    *refresh_interval_out = refresh_interval;

  /* A view that tears shows its next frame as soon as it's drawn */
  if (clutter_stage_view_is_tearing (view))
    return g_get_monotonic_time ();

  /* Its next frame is timed already; with VRR it is shown about as soon as
   * it's drawn */
  if (view_priv->update_time != -1)
    {
      if (clutter_stage_view_is_vrr_active (view))
        return view_priv->update_time;
      return MAX (view_priv->next_presentation_time, 0);
    }

  update_time = compute_update_time (view_priv->refresh_rate,
                                     view_priv->last_presentation_time,
                                     view_priv->last_update_time,
                                     clutter_stage_view_is_vrr_active (view),
                                     0,
                                     view_get_render_budget (view),
                                     g_get_monotonic_time (),
                                     &next_presentation_time);
  if (clutter_stage_view_is_vrr_active (view))
    return update_time;

  if (next_presentation_time <= 0)
    return 0;

  /* A frame still on its way is shown at the refresh it was timed for, or
   * else the first one from now on (the monitor may have been idle since
   * the last frame shown); the next one comes a refresh after it. Once
   * that refresh has passed, it is on the screen, even if the page flip
   * event isn't handled yet. */
  if (clutter_stage_view_has_pending_frame (view))
    {
      int64_t now = g_get_monotonic_time ();
      int64_t pending_presentation_time = view_priv->pending_presentation_time;

      if (pending_presentation_time <= 0 &&
          view_priv->last_presentation_time > 0)
        {
          int64_t since_last = now - view_priv->last_presentation_time;
          int64_t refreshes = MAX ((since_last + refresh_interval - 1) /
                                   refresh_interval, 1);

          pending_presentation_time =
            view_priv->last_presentation_time + refreshes * refresh_interval;
        }

      if (pending_presentation_time > 0 &&
          now < pending_presentation_time + refresh_interval / 4)
        next_presentation_time = MAX (next_presentation_time,
                                      pending_presentation_time +
                                      refresh_interval);
    }

  return next_presentation_time;
}

/**
 * _clutter_stage_cogl_view_presented: (skip)
 *
 * A frame event of @view's monitor: its frame was handed over (SYNC) or
 * shown (COMPLETE). The view's next frames are timed from it.
 */
void
_clutter_stage_cogl_view_presented (ClutterStageCogl *stage_cogl,
                                    ClutterStageView *view,
                                    CoglFrameEvent    frame_event,
                                    ClutterFrameInfo *frame_info)
{
  ClutterStageViewCoglPrivate *view_priv = view ? view_timing (view) : NULL;

  if (frame_event == COGL_FRAME_EVENT_COMPLETE && view_priv)
    {
      gint64 presentation_time_cogl = frame_info->presentation_time;

      if (presentation_time_cogl != 0)
        {
          ClutterBackend *backend = stage_cogl->backend;
          CoglContext *context = clutter_backend_get_cogl_context (backend);
          gint64 current_time_cogl = cogl_get_clock_time (context);
          gint64 now = g_get_monotonic_time ();

          view_priv->last_presentation_time =
            now + (presentation_time_cogl - current_time_cogl) / 1000;

        }

      view_priv->refresh_rate = frame_info->refresh_rate;

      /* A stage update timed by the monitors' old rhythm is timed again */
      if (!stage_cogl->update_immediately)
        stage_cogl->update_time = -1;
    }

  frame_info->view = view;
  _clutter_stage_presented (stage_cogl->wrapper, frame_event, frame_info);
}

/* A frame event without its view (a stage with a single one) */
void
_clutter_stage_cogl_presented (ClutterStageCogl *stage_cogl,
                               CoglFrameEvent    frame_event,
                               ClutterFrameInfo *frame_info)
{
  GList *views =
    _clutter_stage_window_get_views (CLUTTER_STAGE_WINDOW (stage_cogl));

  _clutter_stage_cogl_view_presented (stage_cogl,
                                      views ? views->data : NULL,
                                      frame_event,
                                      frame_info);
}

static gboolean
clutter_stage_cogl_realize (ClutterStageWindow *stage_window)
{
  ClutterBackend *backend;

  CLUTTER_NOTE (BACKEND, "Realizing stage '%s' [%p]",
                G_OBJECT_TYPE_NAME (stage_window),
                stage_window);

  backend = clutter_get_default_backend ();

  if (backend->cogl_context == NULL)
    {
      g_warning ("Failed to realize stage: missing Cogl context");
      return FALSE;
    }

  return TRUE;
}

static void
clutter_stage_cogl_schedule_update (ClutterStageWindow *stage_window,
                                    gint                sync_delay)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);

  if (stage_cogl->update_time != -1)
    return;

  /* Its frame is shown as soon as it's drawn. The presentation time must
   * be set with the update time: the master clock only updates stages due
   * by the presentation time it ticks for, and a time left from a missed
   * frame would keep the stage from ever being updated (the main loop then
   * runs the master clock without a pause and nothing is drawn). */
  if (sync_delay < 0)
    {
      stage_cogl->update_immediately = TRUE;
      stage_cogl->update_time = g_get_monotonic_time ();
      stage_cogl->next_presentation_time = stage_cogl->update_time;
      return;
    }

  stage_cogl->last_sync_delay = sync_delay;

  /* The stage update is timed when it's asked for (in get_update_time),
   * by the monitors that can take a frame then */
  stage_cogl->update_wanted = TRUE;
}

/* Times a stage update that no view's damage times (an animation's next
 * step, a relayout, events): by the fastest monitor that can take a frame,
 * so animations advance at its rate. None while every monitor waits for
 * its last frame to be shown. */
static void
ensure_stage_update_time (ClutterStageCogl *stage_cogl,
                          int64_t           now)
{
  ClutterStageView *fastest = NULL;
  ClutterStageViewCoglPrivate *fastest_priv = NULL;
  GList *views, *l, *tick_views;
  gboolean restricted = FALSE;

  if (!stage_cogl->update_wanted || stage_cogl->update_time != -1)
    return;

  views = _clutter_stage_window_get_views (CLUTTER_STAGE_WINDOW (stage_cogl));

  /* Animations tick with the monitors they're on, if those are known */
  tick_views = _clutter_stage_get_tick_views (stage_cogl->wrapper);
  for (l = views; l && tick_views && !restricted; l = l->next)
    restricted = g_list_find (tick_views, l->data) != NULL;

  for (l = views; l; l = l->next)
    {
      ClutterStageView *view = l->data;
      ClutterStageViewCoglPrivate *view_priv = view_timing (view);

      if (restricted && !g_list_find (tick_views, view))
        continue;

      if (clutter_stage_view_has_pending_frame (view))
        continue;

      if (!fastest ||
          (view_priv &&
           (!fastest_priv || view_priv->refresh_rate > fastest_priv->refresh_rate)))
        {
          fastest = view;
          fastest_priv = view_priv;
        }
    }

  if (views && !fastest)
    return;

  stage_cogl->update_time =
    compute_update_time (fastest_priv ? fastest_priv->refresh_rate : 0.0,
                         fastest_priv ? fastest_priv->last_presentation_time : 0,
                         stage_cogl->last_update_time,
                         fastest && clutter_stage_view_is_vrr_active (fastest),
                         stage_cogl->last_sync_delay,
                         fastest ? view_get_render_budget (fastest) : -1,
                         now,
                         &stage_cogl->next_presentation_time);
}

/* Each monitor (view) is drawn on its own refresh cycle: the stage is
 * updated at the earliest time a view with damage is due, or a stage
 * update is. A view waiting for its last frame to be shown isn't drawn
 * (that would wait for its page flip and hold back the others); it gets
 * its time once the frame is shown. */
static gint64
clutter_stage_cogl_get_update_time (ClutterStageWindow *stage_window)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);
  int64_t now = g_get_monotonic_time ();
  int64_t earliest = -1;
  int64_t earliest_presentation_time = -1;
  gboolean any_free = FALSE;
  GList *views, *l;

  views = _clutter_stage_window_get_views (stage_window);
  for (l = views; l; l = l->next)
    {
      ClutterStageView *view = l->data;
      ClutterStageViewCoglPrivate *view_priv = view_timing (view);

      if (clutter_stage_view_has_pending_frame (view))
        continue;

      any_free = TRUE;

      if (!view_priv || !clutter_stage_view_has_queued_redraw (view))
        continue;

      /* Missed its time (something blocked): time it again */
      if (view_priv->next_presentation_time > 0 &&
          view_priv->next_presentation_time <= now)
        view_priv->update_time = -1;

      view_schedule_update (stage_cogl, view, now);

      if (earliest == -1 || view_priv->update_time < earliest)
        {
          earliest = view_priv->update_time;
          earliest_presentation_time = view_priv->next_presentation_time;
        }
    }

  /* Every monitor waits for its last frame to be shown */
  if (views && !any_free)
    {
      stage_cogl->earliest_presentation_time = -1;
      return -1; /* in the future, indefinite */
    }

  if (!stage_cogl->update_immediately &&
      stage_cogl->next_presentation_time > 0 &&
      stage_cogl->next_presentation_time <= now)
    {
      CLUTTER_NOTE (BACKEND,
                    "Missed some frames. Something blocked for over "
                    "%" G_GINT64_FORMAT "ms.",
                    (now - stage_cogl->next_presentation_time) / 1000);
      stage_cogl->update_time = -1;
      stage_cogl->next_presentation_time = -1;
    }

  ensure_stage_update_time (stage_cogl, now);

  if (stage_cogl->update_time != -1 &&
      (earliest == -1 || stage_cogl->update_time < earliest))
    {
      earliest = stage_cogl->update_time;
      earliest_presentation_time = stage_cogl->next_presentation_time;
    }

  stage_cogl->earliest_presentation_time = earliest_presentation_time;

  return earliest;
}

static void
clutter_stage_cogl_clear_update_time (ClutterStageWindow *stage_window)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);

  if (stage_cogl->update_time != -1 &&
      stage_cogl->update_time <= g_get_monotonic_time ())
    stage_cogl->last_update_time = stage_cogl->update_time;

  stage_cogl->update_time = -1;
  stage_cogl->next_presentation_time = -1;
  stage_cogl->update_wanted = FALSE;
  stage_cogl->update_immediately = FALSE;
}

static int64_t
clutter_stage_cogl_get_next_presentation_time (ClutterStageWindow *stage_window)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);

  clutter_stage_cogl_get_update_time (stage_window);

  return stage_cogl->earliest_presentation_time;
}

static ClutterActor *
clutter_stage_cogl_get_wrapper (ClutterStageWindow *stage_window)
{
  return CLUTTER_ACTOR (CLUTTER_STAGE_COGL (stage_window)->wrapper);
}

static void
clutter_stage_cogl_show (ClutterStageWindow *stage_window,
			 gboolean            do_raise)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);

  clutter_actor_map (CLUTTER_ACTOR (stage_cogl->wrapper));
}

static void
clutter_stage_cogl_hide (ClutterStageWindow *stage_window)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);

  clutter_actor_unmap (CLUTTER_ACTOR (stage_cogl->wrapper));
}

static void
clutter_stage_cogl_resize (ClutterStageWindow *stage_window,
                           gint                width,
                           gint                height)
{
}

static void
paint_damage_region (ClutterStageWindow *stage_window,
                     ClutterStageView   *view,
                     cairo_region_t     *swap_region,
                     cairo_region_t     *queued_redraw_clip)
{
  CoglFramebuffer *framebuffer = clutter_stage_view_get_framebuffer (view);
  CoglContext *ctx = cogl_framebuffer_get_context (framebuffer);
  static CoglPipeline *overlay_blue = NULL;
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);
  ClutterActor *actor = CLUTTER_ACTOR (stage_cogl->wrapper);
  CoglMatrix transform;
  int n_rects, i;

  cogl_framebuffer_push_matrix (framebuffer);
  clutter_actor_get_transform (actor, &transform);
  cogl_framebuffer_transform (framebuffer, &transform);

  /* Blue for the swap region */
  if (G_UNLIKELY (overlay_blue == NULL))
    {
      overlay_blue = cogl_pipeline_new (ctx);
      cogl_pipeline_set_color4ub (overlay_blue, 0x00, 0x00, 0x33, 0x33);
    }

  n_rects = cairo_region_num_rectangles (swap_region);
  for (i = 0; i < n_rects; i++)
    {
      cairo_rectangle_int_t rect;
      float x_1, x_2, y_1, y_2;

      cairo_region_get_rectangle (swap_region, i, &rect);
      x_1 = rect.x;
      x_2 = rect.x + rect.width;
      y_1 = rect.y;
      y_2 = rect.y + rect.height;

      cogl_framebuffer_draw_rectangle (framebuffer, overlay_blue, x_1, y_1, x_2, y_2);
    }

  /* Red for the clip */
  if (queued_redraw_clip)
    {
      static CoglPipeline *overlay_red = NULL;

      if (G_UNLIKELY (overlay_red == NULL))
        {
          overlay_red = cogl_pipeline_new (ctx);
          cogl_pipeline_set_color4ub (overlay_red, 0x33, 0x00, 0x00, 0x33);
        }

      n_rects = cairo_region_num_rectangles (queued_redraw_clip);
      for (i = 0; i < n_rects; i++)
        {
          cairo_rectangle_int_t rect;
          float x_1, x_2, y_1, y_2;

          cairo_region_get_rectangle (queued_redraw_clip, i, &rect);
          x_1 = rect.x;
          x_2 = rect.x + rect.width;
          y_1 = rect.y;
          y_2 = rect.y + rect.height;

          cogl_framebuffer_draw_rectangle (framebuffer, overlay_red, x_1, y_1, x_2, y_2);
        }
    }

  cogl_framebuffer_pop_matrix (framebuffer);
}

static gboolean
swap_framebuffer (ClutterStageWindow *stage_window,
                  ClutterStageView   *view,
                  cairo_region_t     *swap_region,
                  gboolean            swap_with_damage)
{
  CoglFramebuffer *framebuffer = clutter_stage_view_get_onscreen (view);
  clutter_stage_view_before_swap_buffer (view, swap_region);

  if (cogl_is_onscreen (framebuffer))
    {
      CoglOnscreen *onscreen = COGL_ONSCREEN (framebuffer);
      int *damage, n_rects, i;

      n_rects = cairo_region_num_rectangles (swap_region);
      damage = g_newa (int, n_rects * 4);
      for (i = 0; i < n_rects; i++)
        {
          cairo_rectangle_int_t rect;

          cairo_region_get_rectangle (swap_region, i, &rect);
          damage[i * 4] = rect.x;
          damage[i * 4 + 1] = rect.y;
          damage[i * 4 + 2] = rect.width;
          damage[i * 4 + 3] = rect.height;
        }

      /* push on the screen */
      if (n_rects > 0 && !swap_with_damage)
        {
          CLUTTER_NOTE (BACKEND,
                        "cogl_onscreen_swap_region (onscreen: %p)",
                        onscreen);

          cogl_onscreen_swap_region (onscreen,
                                     damage, n_rects);

          return FALSE;
        }
      else
        {
          CLUTTER_NOTE (BACKEND, "cogl_onscreen_swap_buffers (onscreen: %p)",
                        onscreen);

          cogl_onscreen_swap_buffers_with_damage (onscreen,
                                                  damage, n_rects);

          return TRUE;
        }
    }
  else
    {
      CLUTTER_NOTE (BACKEND, "cogl_framebuffer_finish (framebuffer: %p)",
                    framebuffer);
      cogl_framebuffer_finish (framebuffer);

      return FALSE;
    }
}

static cairo_region_t *
offset_scale_and_clamp_region (const cairo_region_t *region,
                               int                   offset_x,
                               int                   offset_y,
                               float                 scale)
{
  int n_rects, i;
  cairo_rectangle_int_t *rects;
  g_autofree cairo_rectangle_int_t *freeme = NULL;

  n_rects = cairo_region_num_rectangles (region);

  if (n_rects == 0)
    return cairo_region_create ();

  if (n_rects < MAX_STACK_RECTS)
    rects = g_newa (cairo_rectangle_int_t, n_rects);
  else
    rects = freeme = g_new (cairo_rectangle_int_t, n_rects);

  for (i = 0; i < n_rects; i++)
    {
      cairo_rectangle_int_t *rect = &rects[i];
      graphene_rect_t tmp;

      cairo_region_get_rectangle (region, i, rect);

      _clutter_util_rect_from_rectangle (rect, &tmp);
      graphene_rect_offset (&tmp, offset_x, offset_y);
      graphene_rect_scale (&tmp, scale, scale, &tmp);
      _clutter_util_rectangle_int_extents (&tmp, rect);
    }

  return cairo_region_create_rectangles (rects, n_rects);
}

static cairo_region_t *
scale_offset_and_clamp_region (const cairo_region_t *region,
                               float                 scale,
                               int                   offset_x,
                               int                   offset_y)
{
  int n_rects, i;
  cairo_rectangle_int_t *rects;
  g_autofree cairo_rectangle_int_t *freeme = NULL;

  n_rects = cairo_region_num_rectangles (region);

  if (n_rects == 0)
    return cairo_region_create ();

  if (n_rects < MAX_STACK_RECTS)
    rects = g_newa (cairo_rectangle_int_t, n_rects);
  else
    rects = freeme = g_new (cairo_rectangle_int_t, n_rects);

  for (i = 0; i < n_rects; i++)
    {
      cairo_rectangle_int_t *rect = &rects[i];
      graphene_rect_t tmp;

      cairo_region_get_rectangle (region, i, rect);

      _clutter_util_rect_from_rectangle (rect, &tmp);
      graphene_rect_scale (&tmp, scale, scale, &tmp);
      graphene_rect_offset (&tmp, offset_x, offset_y);
      _clutter_util_rectangle_int_extents (&tmp, rect);
    }

  return cairo_region_create_rectangles (rects, n_rects);
}

static void
paint_stage (ClutterStageCogl *stage_cogl,
             ClutterStageView *view,
             cairo_region_t   *redraw_clip)
{
  ClutterStage *stage = stage_cogl->wrapper;

  _clutter_stage_maybe_setup_viewport (stage, view);
  clutter_stage_paint_view (stage, view, redraw_clip);

  clutter_stage_view_after_paint (view, redraw_clip);
}

static cairo_region_t *
transform_swap_region_to_onscreen (ClutterStageView *view,
                                   cairo_region_t   *swap_region)
{
  CoglFramebuffer *onscreen = clutter_stage_view_get_onscreen (view);
  int n_rects, i;
  cairo_rectangle_int_t *rects;
  cairo_region_t *transformed_region;
  int width, height;

  width = cogl_framebuffer_get_width (onscreen);
  height = cogl_framebuffer_get_height (onscreen);

  n_rects = cairo_region_num_rectangles (swap_region);
  rects = g_newa (cairo_rectangle_int_t, n_rects);
  for (i = 0; i < n_rects; i++)
    {

      cairo_region_get_rectangle (swap_region, i, &rects[i]);

      clutter_stage_view_transform_rect_to_onscreen (view,
                                                     &rects[i],
                                                     width,
                                                     height,
                                                     &rects[i]);
    }
  transformed_region = cairo_region_create_rectangles (rects, n_rects);

  return transformed_region;
}

static gboolean
is_frame_timing_debug (void)
{
  static int debug = -1;

  if (debug < 0)
    debug = g_strcmp0 (g_getenv ("MUFFIN_DEBUG_FRAME_TIMING"), "1") == 0;

  return debug;
}

static void
log_frame_timing (ClutterStageView            *view,
                  ClutterStageViewCoglPrivate *view_priv,
                  int64_t                      now_us)
{
  g_autofree char *name = NULL;
  int64_t estimate;

  if (now_us - view_priv->frame_timing_stats.window_start_us < G_USEC_PER_SEC)
    return;

  estimate = view_get_render_time_estimate (view_priv);

  g_object_get (view, "name", &name, NULL);
  if (view_priv->frame_timing_stats.frames > 0)
    g_message ("FRAMETIME %s frames=%d unmeasured=%d avg=%.2fms max=%.2fms "
               "estimate=%.2fms late=%d late_margin=%.2fms",
               name ? name : "?",
               view_priv->frame_timing_stats.frames,
               view_priv->frame_timing_stats.unmeasured,
               view_priv->frame_timing_stats.sum_us / 1000.0 /
               MAX (1, view_priv->frame_timing_stats.frames -
                       view_priv->frame_timing_stats.unmeasured),
               view_priv->frame_timing_stats.max_us / 1000.0,
               estimate / 1000.0,
               view_priv->frame_timing_stats.late,
               view_priv->late_margin_us / 1000.0);

  memset (&view_priv->frame_timing_stats, 0,
          sizeof (view_priv->frame_timing_stats));
  view_priv->frame_timing_stats.window_start_us = now_us;
}

/*
 * The render time of a view's frames: from the start of their redraw until
 * the GPU finished them, measured with a GPU timestamp placed after the
 * frame's commands (before the swap, which submits it with them) and read
 * back a frame later, when the GPU has long passed it (never waiting for
 * it).
 */

/* A frame started as late as the view's render times allow was ready for
 * the refresh it was drawn for, or not: then the view's frames start
 * earlier, until they're ready in time for a while. Only frames late start
 * made miss tell: one whose damage came later than its budget asks for is
 * drawn at once, for the next refresh at least half a refresh away; one
 * taking longer than even the earliest start leaves would have missed
 * anyway. (A frame ready in time can still be shown late, when the page
 * flip waits for a client's buffer: starting earlier wouldn't change that.) */
static void
view_judge_frame (ClutterStageViewCoglPrivate *view_priv,
                  int64_t                      start_us,
                  int64_t                      ready_us,
                  int64_t                      deadline_us,
                  int64_t                      budget_us,
                  int64_t                      max_budget_us)
{
  int64_t refresh_interval;

  if (deadline_us <= 0 || budget_us < 0 || view_priv->refresh_rate <= 0.0)
    return;

  if (deadline_us - start_us < budget_us - VIEW_DUE_SLACK_US)
    return;

  if (ready_us - start_us > max_budget_us - LATCH_TIME_US)
    return;

  refresh_interval =
    (int64_t) (0.5 + G_USEC_PER_SEC / view_priv->refresh_rate);

  if (ready_us > deadline_us - LATCH_TIME_US)
    {
      view_priv->late_margin_us = MIN (view_priv->late_margin_us +
                                       LATE_MARGIN_STEP_US,
                                       refresh_interval);
      view_priv->on_time_frames = 0;
      view_priv->frame_timing_stats.late++;
      return;
    }

  if (view_priv->late_margin_us > 0 &&
      ++view_priv->on_time_frames >=
      LATE_MARGIN_DECAY_SECONDS * view_priv->refresh_rate)
    {
      view_priv->late_margin_us = MAX (view_priv->late_margin_us -
                                       LATE_MARGIN_DECAY_US, 0);
      view_priv->on_time_frames = 0;
    }
}

static void
measure_frame_start (ClutterStageView *view)
{
  ClutterStageViewCogl *view_cogl = CLUTTER_STAGE_VIEW_COGL (view);
  ClutterStageViewCoglPrivate *view_priv =
    clutter_stage_view_cogl_get_instance_private (view_cogl);
  CoglFramebuffer *onscreen = clutter_stage_view_get_onscreen (view);
  CoglContext *ctx = cogl_framebuffer_get_context (onscreen);
  int64_t now_us = g_get_monotonic_time ();

  if (view_priv->frame_timing.done)
    {
      if (cogl_context_timestamp_query_is_available (ctx,
                                                     view_priv->frame_timing.done))
        {
          int64_t done_us =
            cogl_context_timestamp_query_get_time_ns (ctx,
                                                      view_priv->frame_timing.done) /
            1000 + view_priv->frame_timing.gpu_to_cpu_us;
          /* Ready once the GPU finished it and its page flip was queued
           * (after a copy to another GPU's buffer, for one) */
          int64_t ready_us = MAX (done_us, view_priv->frame_timing.swapped_us);
          int64_t render_time_us = ready_us - view_priv->frame_timing.start_us;

          view_judge_frame (view_priv,
                            view_priv->frame_timing.start_us,
                            ready_us,
                            view_priv->frame_timing.deadline_us,
                            view_priv->frame_timing.budget_us,
                            view_priv->frame_timing.max_budget_us);

          if (render_time_us > 0 && render_time_us < G_USEC_PER_SEC)
            {
              view_priv->render_times_us[view_priv->next_render_time] =
                render_time_us;
              view_priv->next_render_time =
                (view_priv->next_render_time + 1) % RENDER_TIME_SAMPLES;
              view_priv->n_render_times =
                MIN (view_priv->n_render_times + 1, RENDER_TIME_SAMPLES);

              view_priv->frame_timing_stats.sum_us += render_time_us;
              view_priv->frame_timing_stats.max_us =
                MAX (view_priv->frame_timing_stats.max_us, render_time_us);
            }
        }
      else
        {
          view_priv->frame_timing_stats.unmeasured++;
        }

      cogl_context_timestamp_query_free (ctx, view_priv->frame_timing.done);
      view_priv->frame_timing.done = NULL;
    }

  view_priv->frame_timing_stats.frames++;

  if (is_frame_timing_debug ())
    log_frame_timing (view, view_priv, now_us);
}

static void
measure_frame_submitted (ClutterStageView *view)
{
  ClutterStageViewCogl *view_cogl = CLUTTER_STAGE_VIEW_COGL (view);
  ClutterStageViewCoglPrivate *view_priv =
    clutter_stage_view_cogl_get_instance_private (view_cogl);
  CoglFramebuffer *onscreen = clutter_stage_view_get_onscreen (view);
  CoglContext *ctx = cogl_framebuffer_get_context (onscreen);
  int64_t gpu_now_us;

  if (!cogl_has_feature (ctx, COGL_FEATURE_ID_TIMESTAMP_QUERY))
    return;

  view_priv->frame_timing.start_us = view_priv->frame_timing.next_start_us;
  view_priv->frame_timing.deadline_us =
    view_priv->frame_timing.next_deadline_us;
  view_priv->frame_timing.budget_us = view_priv->frame_timing.next_budget_us;
  view_priv->frame_timing.max_budget_us =
    view_priv->frame_timing.next_max_budget_us;
  view_priv->frame_timing.swapped_us = 0;
  view_priv->frame_timing.done =
    cogl_framebuffer_create_timestamp_query (clutter_stage_view_get_framebuffer (view));
  gpu_now_us = cogl_context_get_gpu_time_ns (ctx) / 1000;
  view_priv->frame_timing.gpu_to_cpu_us = g_get_monotonic_time () - gpu_now_us;
}

static int64_t
view_get_render_time_estimate (ClutterStageViewCoglPrivate *view_priv)
{
  int64_t estimate = -1;
  int i;

  if (view_priv->n_render_times < RENDER_TIME_SAMPLES / 2)
    return -1;

  for (i = 0; i < view_priv->n_render_times; i++)
    estimate = MAX (estimate, view_priv->render_times_us[i]);

  return estimate;
}

/**
 * clutter_stage_view_cogl_get_render_time_estimate: (skip)
 *
 * Returns: how long the view's frames took at most lately, from the start
 *   of their redraw until the GPU finished them, in microseconds, or -1 if
 *   not known yet
 */
int64_t
clutter_stage_view_cogl_get_render_time_estimate (ClutterStageViewCogl *view_cogl)
{
  return view_get_render_time_estimate (
    clutter_stage_view_cogl_get_instance_private (view_cogl));
}

static gboolean
clutter_stage_cogl_redraw_view (ClutterStageWindow *stage_window,
                                ClutterStageView   *view)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);
  ClutterStageViewCogl *view_cogl = CLUTTER_STAGE_VIEW_COGL (view);
  ClutterStageViewCoglPrivate *view_priv =
    clutter_stage_view_cogl_get_instance_private (view_cogl);
  CoglFramebuffer *fb = clutter_stage_view_get_framebuffer (view);
  CoglFramebuffer *onscreen = clutter_stage_view_get_onscreen (view);
  cairo_rectangle_int_t view_rect;
  gboolean is_full_redraw;
  gboolean use_clipped_redraw = TRUE;
  gboolean can_blit_sub_buffer;
  gboolean has_buffer_age;
  gboolean swap_with_damage;
  cairo_region_t *redraw_clip;
  cairo_region_t *queued_redraw_clip = NULL;
  cairo_region_t *fb_clip_region;
  cairo_region_t *swap_region;
  float fb_scale;
  int fb_width, fb_height;
  int buffer_age = 0;

  gboolean res;

  measure_frame_start (view);

  clutter_stage_view_get_layout (view, &view_rect);
  fb_scale = clutter_stage_view_get_scale (view);
  fb_width = cogl_framebuffer_get_width (fb);
  fb_height = cogl_framebuffer_get_height (fb);

  can_blit_sub_buffer =
    cogl_is_onscreen (onscreen) &&
    cogl_clutter_winsys_has_feature (COGL_WINSYS_FEATURE_SWAP_REGION);

  has_buffer_age =
      cogl_is_onscreen (onscreen) &&
      cogl_clutter_winsys_has_feature (COGL_WINSYS_FEATURE_BUFFER_AGE);

  redraw_clip = clutter_stage_view_take_redraw_clip (view);

  /* NB: a NULL redraw clip == full stage redraw */
  if (!redraw_clip)
    is_full_redraw = TRUE;
  else
    is_full_redraw = FALSE;

  if (has_buffer_age)
    {
      buffer_age = cogl_onscreen_get_buffer_age (COGL_ONSCREEN (onscreen));
      if (!clutter_damage_history_is_age_valid (view_priv->damage_history,
        buffer_age))
        {
          CLUTTER_NOTE (CLIPPING,
                        "Invalid back buffer(age=%d): forcing full redraw\n",
                        buffer_age);
          use_clipped_redraw = FALSE;
        }
    }

  use_clipped_redraw =
    use_clipped_redraw &&
    !(clutter_paint_debug_flags & CLUTTER_DEBUG_DISABLE_CLIPPED_REDRAWS) &&
    _clutter_stage_window_can_clip_redraws (stage_window) &&
    (can_blit_sub_buffer || has_buffer_age) &&
    !is_full_redraw &&
    /* some drivers struggle to get going and produce some junk
     * frames when starting up... */
    cogl_onscreen_get_frame_counter (COGL_ONSCREEN (onscreen)) > 3;

  if (use_clipped_redraw)
    {
      fb_clip_region = offset_scale_and_clamp_region (redraw_clip,
                                                      -view_rect.x,
                                                      -view_rect.y,
                                                      fb_scale);
      if (G_UNLIKELY (clutter_paint_debug_flags &
                      CLUTTER_DEBUG_PAINT_DAMAGE_REGION))
        {
          queued_redraw_clip =
          scale_offset_and_clamp_region (fb_clip_region,
                                         1.0 / fb_scale,
                                         view_rect.x,
                                         view_rect.y);
        }
    }
  else
    {
      cairo_rectangle_int_t fb_rect;

      fb_rect = (cairo_rectangle_int_t) {
        .width = fb_width,
        .height = fb_height,
      };
      fb_clip_region = cairo_region_create_rectangle (&fb_rect);

      if (G_UNLIKELY (clutter_paint_debug_flags &
                      CLUTTER_DEBUG_PAINT_DAMAGE_REGION))
        queued_redraw_clip = cairo_region_reference (redraw_clip);

      g_clear_pointer (&redraw_clip, cairo_region_destroy);
      redraw_clip = cairo_region_create_rectangle (&view_rect);
    }

  g_return_val_if_fail (!cairo_region_is_empty (fb_clip_region), FALSE);

  swap_with_damage = FALSE;
  if (has_buffer_age)
    {
      clutter_damage_history_record (view_priv->damage_history,
                                     fb_clip_region);

      if (use_clipped_redraw)
        {
          int age;

          for (age = 1; age <= buffer_age; age++)
            {
              const cairo_region_t *old_damage;

              old_damage =
                clutter_damage_history_lookup (view_priv->damage_history, age);
              cairo_region_union (fb_clip_region, old_damage);
            }

          CLUTTER_NOTE (CLIPPING, "Reusing back buffer(age=%d) - repairing region: num rects: %d\n",
                        buffer_age,
                        cairo_region_num_rectangles (fb_clip_region));

          swap_with_damage = TRUE;
        }

      clutter_damage_history_step (view_priv->damage_history);
    }

  if (use_clipped_redraw)
    {
      /* Regenerate redraw_clip because:
       *  1. It's missing the regions added from damage_history above; and
       *  2. If using fractional scaling then it might be a fraction of a
       *     logical pixel (or one physical pixel) smaller than
       *     fb_clip_region, due to the clamping from
       *     offset_scale_and_clamp_region. So we need to ensure redraw_clip
       *     is a superset of fb_clip_region to avoid such gaps.
       */
      cairo_region_destroy (redraw_clip);
      redraw_clip = scale_offset_and_clamp_region (fb_clip_region,
                                                   1.0 / fb_scale,
                                                   view_rect.x,
                                                   view_rect.y);
    }

  if (clutter_paint_debug_flags & CLUTTER_DEBUG_PAINT_DAMAGE_REGION)
    {
      cairo_region_t *debug_redraw_clip;

      debug_redraw_clip = cairo_region_create_rectangle (&view_rect);
      paint_stage (stage_cogl, view, debug_redraw_clip);
      cairo_region_destroy (debug_redraw_clip);
    }
  else if (use_clipped_redraw)
    {
      cogl_framebuffer_push_region_clip (fb, fb_clip_region);

      paint_stage (stage_cogl, view, redraw_clip);

      cogl_framebuffer_pop_clip (fb);
    }
  else
    {
      CLUTTER_NOTE (CLIPPING, "Unclipped stage paint\n");

      paint_stage (stage_cogl, view, redraw_clip);
    }

  /* XXX: It seems there will be a race here in that the stage
   * window may be resized before the cogl_onscreen_swap_region
   * is handled and so we may copy the wrong region. I can't
   * really see how we can handle this with the current state of X
   * but at least in this case a full redraw should be queued by
   * the resize anyway so it should only exhibit temporary
   * artefacts.
   */
  if (use_clipped_redraw)
    swap_region = cairo_region_reference (fb_clip_region);
  else
    swap_region = cairo_region_create ();

  g_clear_pointer (&redraw_clip, cairo_region_destroy);
  g_clear_pointer (&fb_clip_region, cairo_region_destroy);

  COGL_TRACE_BEGIN_SCOPED (ClutterStageCoglRedrawViewSwapFramebuffer,
                           "Paint (swap framebuffer)");

  if (clutter_stage_view_get_onscreen (view) !=
      clutter_stage_view_get_framebuffer (view))
    {
      cairo_region_t *transformed_swap_region;

      transformed_swap_region =
        transform_swap_region_to_onscreen (view, swap_region);

      cairo_region_destroy (swap_region);

      swap_region = transformed_swap_region;
    }
  if (queued_redraw_clip)
    {
      cairo_region_t *swap_region_in_stage_space;

      swap_region_in_stage_space =
      scale_offset_and_clamp_region (swap_region,
                                     1.0f / fb_scale,
                                     view_rect.x,
                                     view_rect.y);

      cairo_region_subtract (swap_region_in_stage_space, queued_redraw_clip);

      paint_damage_region (stage_window, view,
                           swap_region_in_stage_space, queued_redraw_clip);

      cairo_region_destroy (queued_redraw_clip);
      cairo_region_destroy (swap_region_in_stage_space);
    }
  /* Before the swap, which submits it with the frame's commands */
  measure_frame_submitted (view);

  res = swap_framebuffer (stage_window,
                          view,
                          swap_region,
                          swap_with_damage);

  cairo_region_destroy (swap_region);

  return res;
}

static void
clutter_stage_cogl_scanout_view (ClutterStageCogl *stage_cogl,
                                 ClutterStageView *view,
                                 CoglScanout      *scanout)
{
  CoglFramebuffer *framebuffer = clutter_stage_view_get_framebuffer (view);
  CoglOnscreen *onscreen;

  g_return_if_fail (cogl_is_onscreen (framebuffer));

  onscreen = COGL_ONSCREEN (framebuffer);
  cogl_onscreen_direct_scanout (onscreen, scanout);
}

/* Whether to draw @view in this stage update: it has damage, its monitor
 * can take a frame (its last one was shown) and its time has come. A view
 * not due keeps its damage for its own time. */
static gboolean
view_is_due (ClutterStageCogl *stage_cogl,
             ClutterStageView *view,
             int64_t           now)
{
  ClutterStageViewCoglPrivate *view_priv = view_timing (view);

  if (!clutter_stage_view_has_redraw_clip (view))
    return FALSE;

  if (clutter_stage_view_has_pending_frame (view))
    return FALSE;

  if (!view_priv || stage_cogl->update_immediately)
    return TRUE;

  view_schedule_update (stage_cogl, view, now);

  return view_priv->update_time <= now + VIEW_DUE_SLACK_US;
}

static void
clutter_stage_cogl_redraw (ClutterStageWindow *stage_window)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);
  int64_t now = g_get_monotonic_time ();
  gboolean any_due = FALSE;
  GList *l;

  COGL_TRACE_BEGIN (ClutterStageCoglRedraw, "Paint (Cogl Redraw)");

  for (l = _clutter_stage_window_get_views (stage_window); l; l = l->next)
    {
      ClutterStageView *view = l->data;
      gboolean due = view_is_due (stage_cogl, view, now);

      clutter_stage_view_set_painted (view, due);
      any_due |= due;
    }

  if (any_due)
    clutter_stage_emit_before_paint (stage_cogl->wrapper);

  for (l = _clutter_stage_window_get_views (stage_window); l; l = l->next)
    {
      ClutterStageView *view = l->data;
      ClutterStageViewCoglPrivate *view_priv = view_timing (view);
      g_autoptr (CoglScanout) scanout = NULL;

      if (!clutter_stage_view_was_painted (view))
        continue;

      if (view_priv)
        {
          /* The frame is due at its update time, or when that was decided
           * if later (its damage came after it) */
          view_priv->frame_timing.next_start_us =
            view_priv->update_time != -1 ?
            CLAMP (view_priv->update_time, view_priv->update_timed_at, now) :
            now;
          view_priv->frame_timing.next_deadline_us =
            view_priv->update_time != -1 &&
            view_priv->update_render_budget_us >= 0 ?
            view_priv->next_presentation_time : -1;
          view_priv->frame_timing.next_budget_us =
            view_priv->frame_timing.next_deadline_us > 0 ?
            view_priv->next_presentation_time - view_priv->update_time : -1;
          view_priv->frame_timing.next_max_budget_us =
            view_priv->refresh_rate > 0.0 ?
            (int64_t) (0.5 + G_USEC_PER_SEC / view_priv->refresh_rate) -
            1000 * MAX (stage_cogl->last_sync_delay, 0) : 0;

          view_priv->last_update_time =
            view_priv->update_time != -1 && view_priv->update_time <= now ?
            view_priv->update_time : now;
          view_priv->update_time = -1;
          view_priv->pending_presentation_time =
            view_priv->next_presentation_time;
          view_priv->next_presentation_time = -1;
        }

      clutter_stage_before_paint_view (stage_cogl->wrapper, view);

      scanout = clutter_stage_view_take_scanout (view);
      if (scanout)
        clutter_stage_cogl_scanout_view (stage_cogl, view, scanout);
      else
        clutter_stage_cogl_redraw_view (stage_window, view);

      if (view_priv && view_priv->frame_timing.done &&
          view_priv->frame_timing.swapped_us == 0)
        view_priv->frame_timing.swapped_us = g_get_monotonic_time ();
    }

  if (any_due)
    clutter_stage_emit_after_paint (stage_cogl->wrapper);

  _clutter_stage_window_finish_frame (stage_window);

  if (any_due)
    stage_cogl->frame_count++;


  COGL_TRACE_END (ClutterStageCoglRedraw);
}

static void
clutter_stage_window_iface_init (ClutterStageWindowInterface *iface)
{
  iface->realize = clutter_stage_cogl_realize;
  iface->unrealize = clutter_stage_cogl_unrealize;
  iface->get_wrapper = clutter_stage_cogl_get_wrapper;
  iface->resize = clutter_stage_cogl_resize;
  iface->show = clutter_stage_cogl_show;
  iface->hide = clutter_stage_cogl_hide;
  iface->schedule_update = clutter_stage_cogl_schedule_update;
  iface->get_update_time = clutter_stage_cogl_get_update_time;
  iface->clear_update_time = clutter_stage_cogl_clear_update_time;
  iface->get_next_presentation_time = clutter_stage_cogl_get_next_presentation_time;
  iface->redraw = clutter_stage_cogl_redraw;
}

static void
clutter_stage_cogl_set_property (GObject      *gobject,
				 guint         prop_id,
				 const GValue *value,
				 GParamSpec   *pspec)
{
  ClutterStageCogl *self = CLUTTER_STAGE_COGL (gobject);

  switch (prop_id)
    {
    case PROP_WRAPPER:
      self->wrapper = g_value_get_object (value);
      break;

    case PROP_BACKEND:
      self->backend = g_value_get_object (value);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (gobject, prop_id, pspec);
      break;
    }
}

static void
_clutter_stage_cogl_class_init (ClutterStageCoglClass *klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);

  gobject_class->set_property = clutter_stage_cogl_set_property;

  g_object_class_override_property (gobject_class, PROP_WRAPPER, "wrapper");
  g_object_class_override_property (gobject_class, PROP_BACKEND, "backend");
}

static void
_clutter_stage_cogl_init (ClutterStageCogl *stage)
{
  stage->update_time = -1;
  stage->next_presentation_time = -1;
  stage->earliest_presentation_time = -1;
}

static void
clutter_stage_view_cogl_finalize (GObject *object)
{
  ClutterStageViewCogl *view_cogl = CLUTTER_STAGE_VIEW_COGL (object);
  ClutterStageViewCoglPrivate *view_priv =
  clutter_stage_view_cogl_get_instance_private (view_cogl);

  clutter_damage_history_free (view_priv->damage_history);

  /* A view going away (a monitor change) has its last frame's query left */
  if (view_priv->frame_timing.done)
    {
      CoglContext *ctx =
        clutter_backend_get_cogl_context (clutter_get_default_backend ());

      cogl_context_timestamp_query_free (ctx, view_priv->frame_timing.done);
      view_priv->frame_timing.done = NULL;
    }

  G_OBJECT_CLASS (clutter_stage_view_cogl_parent_class)->finalize (object);
}

static void
clutter_stage_view_cogl_init (ClutterStageViewCogl *view_cogl)
{
  ClutterStageViewCoglPrivate *view_priv =
  clutter_stage_view_cogl_get_instance_private (view_cogl);

  view_priv->damage_history = clutter_damage_history_new ();
  view_priv->update_time = -1;
  view_priv->next_presentation_time = -1;
  view_priv->pending_presentation_time = -1;
  view_priv->update_render_budget_us = -1;
  view_priv->frame_timing.next_deadline_us = -1;
  view_priv->frame_timing.next_budget_us = -1;
}

static void
clutter_stage_view_cogl_class_init (ClutterStageViewCoglClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = clutter_stage_view_cogl_finalize;
}
