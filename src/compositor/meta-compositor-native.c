/*
 * Copyright (C) 2019 Red Hat Inc.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA
 * 02111-1307, USA.
 *
 */

#include "config.h"

#include <math.h>

#include "compositor/meta-compositor-native.h"

#include "backends/meta-backend-private.h"
#include "backends/meta-crtc.h"
#include "backends/meta-cursor-renderer.h"
#include "backends/meta-logical-monitor.h"
#include "backends/meta-renderer-view.h"
#include "backends/native/meta-crtc-kms.h"
#include "backends/native/meta-drm-buffer.h"
#include "backends/native/meta-kms-crtc.h"
#include "backends/native/meta-kms-device.h"
#include "backends/native/meta-kms-plane.h"
#include "backends/native/meta-kms-update.h"
#include "backends/native/meta-renderer-native.h"
#include "compositor/meta-surface-actor-wayland.h"
#include "meta/prefs.h"
#include "meta/util.h"
#include "wayland/meta-wayland-color-management.h"
#include "wayland/meta-wayland-surface.h"
#include "wayland/meta-wayland-tearing-control.h"

struct _MetaCompositorNative
{
    MetaCompositorServer parent;

    unsigned int n_scanout_views;
};

G_DEFINE_TYPE (MetaCompositorNative, meta_compositor_native,
               META_TYPE_COMPOSITOR_SERVER)

static GQuark quark_view_scanout_candidate;

typedef struct _ViewScanoutCandidate
{
    MetaWaylandSurface *surface;
    const char *blocked_reason;
} ViewScanoutCandidate;

static void
view_scanout_candidate_free (gpointer data)
{
    ViewScanoutCandidate *view_candidate = data;

    if (view_candidate->surface)
      meta_wayland_surface_set_scanout_candidate (view_candidate->surface,
                                                  NULL);
    g_clear_weak_pointer (&view_candidate->surface);
    g_free (view_candidate);
}

static ViewScanoutCandidate *
ensure_view_scanout_candidate (ClutterStageView *stage_view)
{
    ViewScanoutCandidate *view_candidate;

    view_candidate = g_object_get_qdata (G_OBJECT (stage_view),
                                         quark_view_scanout_candidate);
    if (!view_candidate)
      {
          view_candidate = g_new0 (ViewScanoutCandidate, 1);
          g_object_set_qdata_full (G_OBJECT (stage_view),
                                   quark_view_scanout_candidate,
                                   view_candidate,
                                   view_scanout_candidate_free);
      }

    return view_candidate;
}

/*
 * A cursor the backend can't put on a hardware plane is painted into the stage
 * framebuffer, which scanning out bypasses entirely — the pointer would vanish
 * over the scanned-out window.
 */
/* MUFFIN_DEBUG_NO_TEARING=1 keeps every frame on the vertical blank, for
 * comparisons */
static gboolean
tearing_allowed (void)
{
  static int allowed = -1;

  if (allowed == -1)
    allowed = g_strcmp0 (g_getenv ("MUFFIN_DEBUG_NO_TEARING"), "1") != 0;

  return allowed;
}

static gboolean
software_cursor_overlaps_view (const MetaRectangle *view_layout)
{
    MetaBackend *backend = meta_get_backend ();
    MetaCursorRenderer *cursor_renderer =
      meta_backend_get_cursor_renderer (backend);
    MetaCursorSprite *cursor_sprite;
    graphene_rect_t cursor_rect;
    graphene_rect_t view_rect;

    if (!cursor_renderer ||
        !meta_cursor_renderer_needs_overlay (cursor_renderer))
      return FALSE;

    cursor_sprite = meta_cursor_renderer_get_cursor (cursor_renderer);
    if (!cursor_sprite)
      return FALSE;

    cursor_rect = meta_cursor_renderer_calculate_rect (cursor_renderer,
                                                       cursor_sprite);
    view_rect = GRAPHENE_RECT_INIT (view_layout->x,
                                    view_layout->y,
                                    view_layout->width,
                                    view_layout->height);

    return graphene_rect_intersection (&view_rect, &cursor_rect, NULL);
}

/*
 * Whether a view that composites may still show its frames at once: a
 * fullscreen window alone on it that asks for its frames to be shown at
 * once (a game with vsync off) gets that whether its buffer is scanned out
 * or composited, as on a monitor of another GPU, which composites. Only
 * then: other content on the view would tear with it.
 */
static gboolean
view_tears_composited (MetaCompositor   *compositor,
                       ClutterStageView *stage_view)
{
  MetaWindowActor *window_actor;
  MetaSurfaceActor *surface_actor;
  MetaWaylandSurface *surface;
  MetaWindow *window;
  MetaRectangle view_layout;

  clutter_stage_view_get_layout (stage_view, &view_layout);

  if (!tearing_allowed () ||
      meta_compositor_is_unredirect_inhibited_for_rect (compositor, &view_layout))
    return FALSE;

  window_actor = meta_compositor_get_top_window_actor_for_view (compositor,
                                                               stage_view);
  if (!window_actor)
    return FALSE;

  window = meta_window_actor_get_meta_window (window_actor);
  if (!window || !meta_window_is_fullscreen (window))
    return FALSE;

  if (!meta_rectangle_equal (&window->buffer_rect, &view_layout))
    return FALSE;

  /* The window shown as it is: no effect animating it */
  if (meta_window_actor_effect_in_progress (window_actor) ||
      clutter_actor_has_transitions (CLUTTER_ACTOR (window_actor)))
    return FALSE;

  surface_actor = meta_window_actor_get_surface (window_actor);
  if (!surface_actor || !META_IS_SURFACE_ACTOR_WAYLAND (surface_actor) ||
      meta_surface_actor_is_obscured (surface_actor))
    return FALSE;

  surface =
    meta_surface_actor_wayland_get_surface (META_SURFACE_ACTOR_WAYLAND (surface_actor));

  return surface && meta_wayland_surface_wants_tearing (surface);
}

static void
maybe_assign_primary_plane (MetaCompositor *compositor)
{
    MetaCompositorNative *compositor_native = META_COMPOSITOR_NATIVE (compositor);
    MetaBackend *backend = meta_get_backend ();
    MetaRenderer *renderer = meta_backend_get_renderer (backend);
    const char *gated_reason;
    unsigned int n_engaged = 0;
    const char *engaged_title = NULL;
    const char *blocked_reason = NULL;
    GList *l;
    MetaWaylandSurface *claimed_surfaces[16];
    unsigned int n_claimed_surfaces = 0;

    /* Opt-in, like X11 unredirection: handing a client's buffer straight to the
     * plane constrains it to scanout-capable memory, which on a small-VRAM GPU
     * can turn a working fullscreen game into an out-of-memory crash. A latency
     * win is not worth that by default.
     */
    if (!meta_prefs_get_scanout_fullscreen_windows ())
      gated_reason = "scanout-fullscreen-windows is off";
    else
      gated_reason = NULL;

    for (l = meta_renderer_get_views (renderer); l; l = l->next)
      {
          ClutterStageView *stage_view = l->data;
          ViewScanoutCandidate *view_candidate =
            ensure_view_scanout_candidate (stage_view);
          MetaWaylandSurface *old_candidate = view_candidate->surface;
          MetaWaylandSurface *new_candidate = NULL;
          MetaCrtc *crtc = NULL;
          gboolean pq_in_hardware = FALSE;
          gboolean scanout_pq = FALSE;
          gboolean scanout_bt1886 = FALSE;
          graphene_rect_t src_rect;
          graphene_rect_t dst_rect;
          gboolean covers_view = TRUE;
          MetaRectangle view_layout;
          MetaWindowActor *window_actor = NULL;
          MetaWindow *window;
          CoglFramebuffer *framebuffer;
          CoglOnscreen *onscreen;
          MetaSurfaceActor *surface_actor;
          MetaSurfaceActorWayland *surface_actor_wayland;
          MetaWaylandSurface *surface;
          const char *reason = NULL;
          char detail[64] = "";
          g_autoptr (CoglScanout) scanout = NULL;

          if (gated_reason)
            {
              reason = gated_reason;
              goto reconcile;
            }

          clutter_stage_view_get_layout (stage_view, &view_layout);

          /* Inhibited for every monitor, or for one this view shows (an
           * animation on it) */
          reason = "unredirect inhibited";
          if (meta_compositor_is_unredirect_inhibited_for_rect (compositor,
                                                                &view_layout))
            goto reconcile;

          reason = "no window on view";
          window_actor =
            meta_compositor_get_top_window_actor_for_view (compositor,
                                                           stage_view);
          if (!window_actor)
            goto reconcile;

          reason = "no scanout candidate";
          surface_actor = meta_window_actor_get_scanout_candidate (window_actor,
                                                                   &reason);
          if (!surface_actor)
            goto reconcile;

          reason = "no window";
          window = meta_window_actor_get_meta_window (window_actor);
          if (!window)
            goto reconcile;

          /* Fullscreen windows only, as on X11 (and as the setting says): a
           * maximized window covers its monitor too once the panels hide
           * themselves, but Cinnamon draws its panels, menus and tooltips
           * over it. Scanned out, those would take input without being
           * shown. Cinnamon keeps its chrome off fullscreen windows. */
          reason = "window not fullscreen";
          if (!meta_window_is_fullscreen (window))
            goto reconcile;

          reason = "window does not cover view";
          if (!meta_rectangle_equal (&window->buffer_rect, &view_layout))
            {
                /* Only interesting where a candidate is being lost; ordinary
                 * non-fullscreen windows fail this every frame. */
                if (old_candidate)
                  meta_topic (META_DEBUG_SCANOUT,
                              "candidate lost: window %d,%d %dx%d != "
                              "view %d,%d %dx%d\n",
                              window->buffer_rect.x, window->buffer_rect.y,
                              window->buffer_rect.width,
                              window->buffer_rect.height,
                              view_layout.x, view_layout.y,
                              view_layout.width, view_layout.height);
                goto reconcile;
            }

          reason = "view has no onscreen framebuffer";
          framebuffer = clutter_stage_view_get_framebuffer (stage_view);
          if (!cogl_is_onscreen (framebuffer))
            goto reconcile;
          onscreen = COGL_ONSCREEN (framebuffer);

          reason = "not a KMS CRTC";
          crtc = meta_onscreen_native_get_crtc (onscreen);
          if (!crtc || !META_IS_GPU_KMS (crtc->gpu))
            goto reconcile;

          /* Before the surface becomes a candidate: a candidate gets a scanout
           * tranche, and one for a secondary GPU's plane can hold only
           * modifiers the primary GPU can't import (linear, external-only on
           * NVIDIA). A client allocating from it gets killed for buffers it
           * was told to use. */
          reason = "view driven by a secondary GPU";
          if (!meta_onscreen_native_supports_direct_scanout (onscreen))
            goto reconcile;

          reason = "not a wayland surface";
          if (!META_IS_SURFACE_ACTOR_WAYLAND (surface_actor))
            goto reconcile;

          reason = "surface obscured";
          if (meta_surface_actor_is_obscured (surface_actor))
            goto reconcile;

          /* Scanout substitutes opaque formats, so translucent content must
           * keep compositing or it would render opaque on the plane. */
          reason = "surface not opaque";
          if (!meta_surface_actor_is_opaque (surface_actor))
            goto reconcile;

          reason = "no wayland surface";
          surface_actor_wayland = META_SURFACE_ACTOR_WAYLAND (surface_actor);
          surface = meta_surface_actor_wayland_get_surface (surface_actor_wayland);
          if (!surface)
            goto reconcile;

          /* Checked before candidacy so that surfaces which can never scan out
           * are not steered into scanout-capable buffer allocations for
           * nothing. */
          reason = "surface not scanout-capable";
          if (!crtc->config || !crtc->config->mode)
            goto reconcile;

          /* An output whose plane converts its view to PQ shows a client
           * buffer through that conversion if it is in the encoding views
           * are composited in (SDR), or past it if it already is the PQ
           * signal (HDR10): atomic flips set the pipeline for each buffer,
           * and change the plane's format. */
          pq_in_hardware =
            META_IS_RENDERER_VIEW (stage_view) &&
            meta_renderer_view_is_pq_in_hardware (META_RENDERER_VIEW (stage_view));
          scanout_pq = FALSE;
          if (pq_in_hardware)
            {
              reason = "plane converts the view to PQ, with legacy KMS";
              if (!meta_kms_device_uses_atomic_mode_setting (
                    meta_kms_crtc_get_device (meta_crtc_kms_get_kms_crtc (crtc))))
                goto reconcile;

              scanout_pq = meta_wayland_color_description_is_hdr10 (
                surface->color_management.description);
              /* BT.1886 video is decoded as compositing would by the
               * plane's 3D LUT */
              scanout_bt1886 = !scanout_pq &&
                meta_wayland_color_description_is_bt1886 (
                  surface->color_management.description);
              reason = "content needs a color conversion";
              if (!scanout_pq && !scanout_bt1886 &&
                  meta_wayland_color_description_needs_conversion (
                    surface->color_management.description))
                goto reconcile;
            }

          /* Only HDR10 content can go straight to an output in the BT.2100
           * color mode, and only content needing no conversion (BT.709 SDR)
           * to the others: the rest has to be composited to be converted. */
          /* Its colors are converted to the display's primaries on the way
           * out, which needs compositing */
          reason = "output color conversion";
          if (META_IS_RENDERER_VIEW (stage_view) &&
              meta_renderer_view_has_to_display (META_RENDERER_VIEW (stage_view)))
            goto reconcile;

          /* On an output in the SDR encoding, BT.1886 video too, decoded as
           * compositing would by the plane's color pipeline (atomic
           * commits set it for each buffer) */
          if (!pq_in_hardware &&
              META_IS_RENDERER_VIEW (stage_view) &&
              meta_renderer_view_get_color_mode (META_RENDERER_VIEW (stage_view)) !=
              META_OUTPUT_COLOR_MODE_BT2100 &&
              meta_wayland_color_description_is_bt1886 (surface->color_management.description))
            {
              MetaKmsCrtc *kms_crtc = meta_crtc_kms_get_kms_crtc (crtc);
              MetaKmsDevice *kms_device = meta_kms_crtc_get_device (kms_crtc);
              MetaKmsPlane *primary =
                meta_kms_device_get_primary_plane_for (kms_device, kms_crtc);

              scanout_bt1886 =
                meta_kms_device_uses_atomic_mode_setting (kms_device) &&
                meta_kms_crtc_can_take_plane_pipeline (kms_crtc) &&
                primary && meta_kms_plane_get_bt2100_pipeline (primary);
            }

          reason = "content not in the output's color mode";
          if (!pq_in_hardware &&
              META_IS_RENDERER_VIEW (stage_view) &&
              (meta_renderer_view_get_color_mode (META_RENDERER_VIEW (stage_view)) ==
               META_OUTPUT_COLOR_MODE_BT2100 ?
               !meta_wayland_color_description_is_hdr10 (surface->color_management.description) :
               (meta_wayland_color_description_needs_conversion (surface->color_management.description) &&
                !scanout_bt1886)))
            goto reconcile;

          /* The plane shows the part of the buffer the surface shows (its
           * viewport's crop, or all of it), scaled to where the surface is
           * on the CRTC. That is all of the view, but for a video player's
           * subsurface over a black background (the only smaller surface
           * the window actor's scanout candidate can be): one letterboxed
           * covers part of it, and the CRTC's black background the rest. */
          reason = "buffer transformed or cropped outside it";
          if (!meta_wayland_surface_get_scanout_src_rect (surface, &src_rect))
            goto reconcile;

          reason = "surface not within view";
          {
            float x, y, width, height;
            float view_scale = clutter_stage_view_get_scale (stage_view);

            clutter_actor_get_transformed_position (CLUTTER_ACTOR (surface_actor),
                                                    &x, &y);
            clutter_actor_get_transformed_size (CLUTTER_ACTOR (surface_actor),
                                                &width, &height);
            x -= view_layout.x;
            y -= view_layout.y;
            if (x < -0.5f || y < -0.5f || width < 1.0f || height < 1.0f ||
                x + width > view_layout.width + 0.5f ||
                y + height > view_layout.height + 0.5f)
              {
                g_snprintf (detail, sizeof (detail),
                            " (surface %.0f,%.0f %.0fx%.0f)",
                            x, y, width, height);
                goto reconcile;
              }

            dst_rect = GRAPHENE_RECT_INIT (roundf (x * view_scale),
                                           roundf (y * view_scale),
                                           roundf (width * view_scale),
                                           roundf (height * view_scale));
            covers_view = dst_rect.origin.x == 0.0f && dst_rect.origin.y == 0.0f &&
                          dst_rect.size.width == crtc->config->mode->width &&
                          dst_rect.size.height == crtc->config->mode->height;
          }

          /* A legacy page flip keeps the plane's rectangles */
          reason = "buffer not shown 1:1, with legacy KMS";
          if ((src_rect.origin.x != 0.0f || src_rect.origin.y != 0.0f ||
               src_rect.size.width != crtc->config->mode->width ||
               src_rect.size.height != crtc->config->mode->height ||
               !covers_view) &&
              !meta_kms_device_uses_atomic_mode_setting (
                meta_kms_crtc_get_device (meta_crtc_kms_get_kms_crtc (crtc))))
            {
              g_snprintf (detail, sizeof (detail),
                          " (buffer part %.0fx%.0f vs mode %dx%d)",
                          src_rect.size.width, src_rect.size.height,
                          crtc->config->mode->width,
                          crtc->config->mode->height);
              goto reconcile;
            }

          /* Mirrored monitors hand several views the same layout and the same
           * surface, but a surface tracks a single candidate CRTC. Letting
           * every view claim it would rewrite it — and re-send the client's
           * feedback — twice a frame, forever. The first view owns candidacy;
           * the others can still scan out. */
          {
            gboolean already_claimed = FALSE;
            unsigned int i;

            for (i = 0; i < n_claimed_surfaces; i++)
              {
                if (claimed_surfaces[i] == surface)
                  {
                    already_claimed = TRUE;
                    break;
                  }
              }

            if (!already_claimed)
              {
                /* Past the array's capacity a surface can be claimed by more
                 * than one view, as it was before this dedupe existed. */
                if (n_claimed_surfaces < G_N_ELEMENTS (claimed_surfaces))
                  claimed_surfaces[n_claimed_surfaces++] = surface;

                new_candidate = surface;
              }
          }

          /* Transient, unlike the checks above, so they are tested only after
           * candidacy is claimed: the surface stays a scanout candidate
           * through an animation, it just cannot be flipped during one.
           * Dropping candidacy would clear the client's scanout tranche and
           * cost it a full buffer renegotiation once the effect ends. */
          reason = "effect in progress";
          if (meta_window_actor_effect_in_progress (window_actor))
            goto reconcile;

          reason = "actor has transitions";
          if (clutter_actor_has_transitions (CLUTTER_ACTOR (window_actor)))
            goto reconcile;

          reason = "software cursor over view";
          if (software_cursor_overlaps_view (&view_layout))
            goto reconcile;

          reason = "buffer not scanout-compatible";
          scanout = meta_surface_actor_wayland_try_acquire_scanout (surface_actor_wayland,
                                                                    onscreen);
          if (!scanout)
            goto reconcile;

          reason = NULL;
          if (META_IS_DRM_BUFFER (scanout))
            {
              MetaFixed16Rectangle scanout_src = {
                .x = meta_fixed_16_from_double (src_rect.origin.x),
                .y = meta_fixed_16_from_double (src_rect.origin.y),
                .width = meta_fixed_16_from_double (src_rect.size.width),
                .height = meta_fixed_16_from_double (src_rect.size.height),
              };

              meta_drm_buffer_set_pq (META_DRM_BUFFER (scanout), scanout_pq);
              meta_drm_buffer_set_bt1886 (META_DRM_BUFFER (scanout),
                                          scanout_bt1886);
              /* Tone mapped by the plane as compositing would */
              if (scanout_pq)
                meta_drm_buffer_set_pq_peaks (
                  META_DRM_BUFFER (scanout),
                  meta_wayland_color_description_get_content_peak (
                    surface->color_management.description, surface),
                  meta_renderer_view_get_hdr_peak_luminance (
                    META_RENDERER_VIEW (stage_view)));
              meta_drm_buffer_set_scanout_src (META_DRM_BUFFER (scanout),
                                               &scanout_src);
              if (covers_view)
                {
                  meta_drm_buffer_set_scanout_dst (META_DRM_BUFFER (scanout),
                                                   NULL);
                }
              else
                {
                  MetaFixed16Rectangle scanout_dst = {
                    .x = meta_fixed_16_from_double (dst_rect.origin.x),
                    .y = meta_fixed_16_from_double (dst_rect.origin.y),
                    .width = meta_fixed_16_from_double (dst_rect.size.width),
                    .height = meta_fixed_16_from_double (dst_rect.size.height),
                  };

                  meta_drm_buffer_set_scanout_dst (META_DRM_BUFFER (scanout),
                                                   &scanout_dst);
                }
            }
          clutter_stage_view_assign_next_scanout (stage_view, scanout);

          /* A fullscreen surface scanned out directly may have its frames
           * shown at once, if it asks to (games with vsync off) */
          clutter_stage_view_set_tearing (stage_view,
                                          tearing_allowed () &&
                                          meta_wayland_surface_wants_tearing (surface));

          n_engaged++;
          if (!engaged_title)
            engaged_title = meta_window_get_title (window);

reconcile:
          if (reason)
            blocked_reason = reason;

          /* Every reason above is a static literal, so a pointer compare is
           * enough to tell a new block from the same one repeating. Without
           * this a view that can never scan out logs once per frame. */
          if (reason != view_candidate->blocked_reason)
            {
                if (reason)
                  {
                    g_autofree char *view_name = NULL;
                    MetaWindow *top_window = window_actor ?
                      meta_window_actor_get_meta_window (window_actor) : NULL;

                    g_object_get (stage_view, "name", &view_name, NULL);
                    meta_topic (META_DEBUG_SCANOUT,
                                "scanout blocked on %s (top window \"%s\"): %s%s\n",
                                view_name ? view_name : "?",
                                top_window && meta_window_get_title (top_window) ?
                                meta_window_get_title (top_window) : "",
                                reason, detail);
                  }
                view_candidate->blocked_reason = reason;
            }

          /* A view only consumes its assignment if it goes on to redraw, so an
           * assignment left from an earlier frame would be flipped once this
           * view finally repaints — showing a stale buffer instead of the
           * content that made it stop qualifying. */
          if (!scanout)
            {
              clutter_stage_view_assign_next_scanout (stage_view, NULL);
              clutter_stage_view_set_tearing (stage_view,
                                              view_tears_composited (compositor,
                                                                     stage_view));
            }

          if (old_candidate && old_candidate != new_candidate)
            {
                meta_wayland_surface_set_scanout_candidate (old_candidate, NULL);
                g_clear_weak_pointer (&view_candidate->surface);
            }

          if (new_candidate)
            {
                if (new_candidate != old_candidate)
                  meta_topic (META_DEBUG_SCANOUT,
                              "scanout candidate set (crtc %ld)\n",
                              crtc->crtc_id);

                meta_wayland_surface_set_scanout_candidate (new_candidate, crtc);
                g_set_weak_pointer (&view_candidate->surface, new_candidate);
            }
      }

    if (n_engaged != compositor_native->n_scanout_views)
      {
          if (n_engaged > 0)
            meta_topic (META_DEBUG_SCANOUT,
                        "direct scanout engaged on %u view(s) ('%s')\n",
                        n_engaged,
                        engaged_title ? engaged_title : "(untitled)");
          else
            meta_topic (META_DEBUG_SCANOUT, "direct scanout disengaged: %s\n",
                        blocked_reason ? blocked_reason : "no reason recorded");

          compositor_native->n_scanout_views = n_engaged;
      }
}

static void
meta_compositor_native_pre_paint (MetaCompositor *compositor)
{
    MetaCompositorClass *parent_class;

    maybe_assign_primary_plane (compositor);

    parent_class = META_COMPOSITOR_CLASS (meta_compositor_native_parent_class);
    parent_class->pre_paint (compositor);
}

MetaCompositorNative *
meta_compositor_native_new (MetaDisplay *display)
{
    return g_object_new (META_TYPE_COMPOSITOR_NATIVE,
                         "display", display,
                         NULL);
}

static void
meta_compositor_native_init (MetaCompositorNative *compositor_native)
{
}

static void
meta_compositor_native_class_init (MetaCompositorNativeClass *klass)
{
    MetaCompositorClass *compositor_class = META_COMPOSITOR_CLASS (klass);

    compositor_class->pre_paint = meta_compositor_native_pre_paint;

    quark_view_scanout_candidate =
      g_quark_from_static_string ("-meta-compositor-native-view-scanout-candidate");
}
