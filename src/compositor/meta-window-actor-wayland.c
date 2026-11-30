/*
 * Copyright (C) 2018 Endless, Inc.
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
 * Written by:
 *     Georges Basile Stavracas Neto <gbsneto@gnome.org>
 */

#include <float.h>
#include <string.h>

#include "compositor/clutter-utils.h"
#include "compositor/meta-cullable.h"
#include "compositor/meta-surface-actor-wayland.h"
#include "compositor/meta-window-actor-wayland.h"
#include "core/frame.h"
#include "core/window-private.h"
#include "ui/frames.h"
#include "meta/meta-shadow-factory.h"
#include "meta/meta-window-actor.h"
#include "meta/meta-window-shape.h"
#include "wayland/meta-wayland-buffer.h"
#include "wayland/meta-wayland-single-pixel-buffer.h"
#include "wayland/meta-wayland-surface.h"
#include "wayland/meta-window-wayland.h"

/*
 * The surface actors of a window, in the order of its surface tree: one
 * child of the window actor, so they can be placed together inside it
 * (within the frame of a window Muffin decorates).
 */
struct _MetaSurfaceContainerActorWayland
{
  ClutterActor parent;

  MetaWindowActor *window_actor;
};

static void surface_container_cullable_iface_init (MetaCullableInterface *iface);

G_DEFINE_TYPE_WITH_CODE (MetaSurfaceContainerActorWayland,
                         meta_surface_container_actor_wayland,
                         CLUTTER_TYPE_ACTOR,
                         G_IMPLEMENT_INTERFACE (META_TYPE_CULLABLE,
                                                surface_container_cullable_iface_init))

/*
 * The frame of a window Muffin decorates, as the frame UI draws it. It
 * covers the window actor and takes the pointer over the frame only, so
 * the surfaces, which it doesn't overlap visually, keep theirs.
 */
struct _MetaFrameActorWayland
{
  ClutterActor parent;

  /* The client area, in the actor's coordinates */
  ClutterActorBox client_box;
};

G_DEFINE_TYPE (MetaFrameActorWayland, meta_frame_actor_wayland, CLUTTER_TYPE_ACTOR)

static void
pick_box_if_not_empty (ClutterActor       *actor,
                       ClutterPickContext *pick_context,
                       float               x1,
                       float               y1,
                       float               x2,
                       float               y2)
{
  ClutterActorBox box = { x1, y1, x2, y2 };

  if (x2 > x1 && y2 > y1)
    clutter_actor_pick_box (actor, pick_context, &box);
}

static void
meta_frame_actor_wayland_pick (ClutterActor       *actor,
                               ClutterPickContext *pick_context)
{
  MetaFrameActorWayland *self = META_FRAME_ACTOR_WAYLAND (actor);
  ClutterActorBox *client = &self->client_box;
  float width, height;

  if (!clutter_actor_should_pick_paint (actor))
    return;

  clutter_actor_get_size (actor, &width, &height);

  pick_box_if_not_empty (actor, pick_context, 0, 0, width, client->y1);
  pick_box_if_not_empty (actor, pick_context, 0, client->y2, width, height);
  pick_box_if_not_empty (actor, pick_context, 0, client->y1, client->x1, client->y2);
  pick_box_if_not_empty (actor, pick_context, client->x2, client->y1, width, client->y2);
}

static void
meta_frame_actor_wayland_class_init (MetaFrameActorWaylandClass *klass)
{
  ClutterActorClass *actor_class = CLUTTER_ACTOR_CLASS (klass);

  actor_class->pick = meta_frame_actor_wayland_pick;
}

static void
meta_frame_actor_wayland_init (MetaFrameActorWayland *self)
{
  clutter_actor_set_reactive (CLUTTER_ACTOR (self), TRUE);
}

struct _MetaWindowActorWayland
{
  MetaWindowActor parent;

  MetaSurfaceContainerActorWayland *surface_container;

  /* The frame of a window Muffin decorates, drawn by the frame UI */
  ClutterActor *frame_actor;
  ClutterContent *frame_canvas;
  gboolean frame_redraw_pending;

  /* The shadow of the frame, as an X11 frame's */
  MetaShadowFactory *shadow_factory;
  gulong shadow_factory_changed_id;
  cairo_region_t *shadow_shape_region;
  MetaWindowShape *shadow_shape;
  MetaShadow *focused_shadow;
  MetaShadow *unfocused_shadow;
};

G_DEFINE_TYPE (MetaWindowActorWayland, meta_window_actor_wayland, META_TYPE_WINDOW_ACTOR)

typedef struct _SurfaceTreeTraverseData
{
  ClutterActor *surface_container;
  int index;
} SurfaceTreeTraverseData;

static void
surface_container_cull_out (MetaCullable   *cullable,
                            cairo_region_t *unobscured_region,
                            cairo_region_t *clip_region)
{
  meta_cullable_cull_out_children (cullable, unobscured_region, clip_region);
}

static gboolean
surface_container_is_untransformed (MetaCullable *cullable)
{
  MetaSurfaceContainerActorWayland *surface_container =
    META_SURFACE_CONTAINER_ACTOR_WAYLAND (cullable);
  ClutterActor *actor = CLUTTER_ACTOR (cullable);
  float width, height;
  graphene_point3d_t verts[4];
  int geometry_scale;

  clutter_actor_get_size (actor, &width, &height);
  clutter_actor_get_abs_allocation_vertices (actor, verts);

  geometry_scale =
    meta_window_actor_get_geometry_scale (surface_container->window_actor);

  return meta_actor_vertices_are_untransformed (verts,
                                                width * geometry_scale,
                                                height * geometry_scale,
                                                NULL, NULL);
}

static void
surface_container_reset_culling (MetaCullable *cullable)
{
  meta_cullable_reset_culling_children (cullable);
}

static void
surface_container_cullable_iface_init (MetaCullableInterface *iface)
{
  iface->cull_out = surface_container_cull_out;
  iface->is_untransformed = surface_container_is_untransformed;
  iface->reset_culling = surface_container_reset_culling;
}

static void
surface_container_dispose (GObject *object)
{
  clutter_actor_remove_all_children (CLUTTER_ACTOR (object));

  G_OBJECT_CLASS (meta_surface_container_actor_wayland_parent_class)->dispose (object);
}

static void
meta_surface_container_actor_wayland_class_init (MetaSurfaceContainerActorWaylandClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = surface_container_dispose;
}

static void
meta_surface_container_actor_wayland_init (MetaSurfaceContainerActorWayland *self)
{
}

ClutterActor *
meta_window_actor_wayland_get_surface_container (MetaWindowActorWayland *self)
{
  return CLUTTER_ACTOR (self->surface_container);
}

static gboolean
on_frame_canvas_draw (ClutterCanvas *canvas,
                      cairo_t       *cr,
                      int            width,
                      int            height,
                      gpointer       user_data)
{
  MetaWindowActor *window_actor = META_WINDOW_ACTOR (user_data);
  MetaWindow *window = meta_window_actor_get_meta_window (window_actor);

  cairo_save (cr);
  cairo_set_operator (cr, CAIRO_OPERATOR_CLEAR);
  cairo_paint (cr);
  cairo_restore (cr);

  if (window && window->frame && window->frame->ui_frame)
    meta_ui_frame_draw_wayland (window->frame->ui_frame, cr);

  return TRUE;
}

static gboolean
frame_is_fitted (MetaWindow *window)
{
  MetaFrameBorders borders, fitted;

  meta_frame_calc_borders (window->frame, &borders);
  meta_window_wayland_get_frame_borders (window, &fitted);

  return memcmp (&borders, &fitted, sizeof (borders)) == 0;
}

static void
on_ui_frame_redraw (MetaUIFrame *ui_frame,
                    gpointer     user_data)
{
  MetaWindowActorWayland *self = META_WINDOW_ACTOR_WAYLAND (user_data);
  MetaWindow *window =
    meta_window_actor_get_meta_window (META_WINDOW_ACTOR (self));

  if (!self->frame_canvas)
    return;

  /* A frame in a new state (maximized) is drawn once it is fitted around
   * the size the client draws for it */
  if (window && window->frame && !frame_is_fitted (window))
    {
      self->frame_redraw_pending = TRUE;
      return;
    }

  clutter_content_invalidate (self->frame_canvas);
}

static void
destroy_frame_actor (MetaWindowActorWayland *self)
{
  MetaWindow *window =
    meta_window_actor_get_meta_window (META_WINDOW_ACTOR (self));

  if (!self->frame_actor)
    return;

  if (window && window->frame && window->frame->ui_frame)
    meta_ui_frame_set_redraw_func (window->frame->ui_frame, NULL, NULL);

  g_signal_handlers_disconnect_by_func (self->frame_canvas,
                                        on_frame_canvas_draw, self);
  g_clear_object (&self->frame_canvas);
  g_clear_pointer (&self->frame_actor, clutter_actor_destroy);
}

/*
 * Shows the frame of a window Muffin decorates over the window actor's
 * area: the frame UI draws it at the theme's scale, like an X11 frame
 * window under Xwayland, and the actor scales it to the stage. The frame
 * and the surfaces don't overlap, as the frame leaves the client area
 * transparent.
 */
static void
sync_frame_actor (MetaWindowActorWayland *self,
                  MetaWindow             *window)
{
  MetaUIFrame *ui_frame;
  MetaFrameActorWayland *frame_actor;
  MetaFrameBorders borders;
  cairo_rectangle_int_t client;

  /* A closing window keeps the frame it had for its effects */
  if (window && window->unmanaging)
    return;

  if (!window || !window->frame || !window->frame->ui_frame)
    {
      destroy_frame_actor (self);
      return;
    }

  ui_frame = window->frame->ui_frame;

  if (!self->frame_actor)
    {
      self->frame_canvas = clutter_canvas_new ();
      g_signal_connect (self->frame_canvas, "draw",
                        G_CALLBACK (on_frame_canvas_draw), self);

      self->frame_actor = g_object_new (META_TYPE_FRAME_ACTOR_WAYLAND, NULL);
      clutter_actor_set_content (self->frame_actor, self->frame_canvas);
      clutter_actor_set_content_scaling_filters (self->frame_actor,
                                                 CLUTTER_SCALING_FILTER_TRILINEAR,
                                                 CLUTTER_SCALING_FILTER_LINEAR);
      clutter_actor_add_child (CLUTTER_ACTOR (self), self->frame_actor);

      meta_ui_frame_set_redraw_func (ui_frame, on_ui_frame_redraw, self);
    }

  meta_window_wayland_get_frame_borders (window, &borders);

  /* A frame without borders (a fullscreen window's) shows nothing: no
   * transparent window-sized image to keep and paint */
  if (borders.total.left == 0 && borders.total.right == 0 &&
      borders.total.top == 0 && borders.total.bottom == 0)
    {
      clutter_canvas_set_size (CLUTTER_CANVAS (self->frame_canvas), 1, 1);
      clutter_actor_hide (self->frame_actor);
    }
  else
    {
      clutter_canvas_set_size (CLUTTER_CANVAS (self->frame_canvas),
                               MAX (ui_frame->wayland_width, 1),
                               MAX (ui_frame->wayland_height, 1));
      clutter_actor_show (self->frame_actor);
    }

  clutter_actor_set_position (self->frame_actor, 0.0f, 0.0f);
  clutter_actor_set_size (self->frame_actor,
                          window->buffer_rect.width,
                          window->buffer_rect.height);

  client.x = borders.total.left;
  client.y = borders.total.top;
  client.width = window->buffer_rect.width -
                 borders.total.left - borders.total.right;
  client.height = window->buffer_rect.height -
                  borders.total.top - borders.total.bottom;
  frame_actor = META_FRAME_ACTOR_WAYLAND (self->frame_actor);
  frame_actor->client_box = (ClutterActorBox) {
    client.x, client.y, client.x + client.width, client.y + client.height
  };

  if (self->frame_redraw_pending && frame_is_fitted (window))
    {
      self->frame_redraw_pending = FALSE;
      clutter_content_invalidate (self->frame_canvas);
    }
}

/**
 * meta_window_actor_wayland_sync_surface_container:
 *
 * Places the surfaces in the window actor: at its origin, or within the
 * frame of a window Muffin decorates, whose window actor covers the frame
 * with its invisible borders (see meta_window_wayland_set_server_decorated())
 */
void
meta_window_actor_wayland_sync_surface_container (MetaWindowActorWayland *self)
{
  MetaWindow *window = meta_window_actor_get_meta_window (META_WINDOW_ACTOR (self));
  float x = 0.0f, y = 0.0f;

  if (window && window->frame)
    {
      MetaFrameBorders borders;

      meta_window_wayland_get_frame_borders (window, &borders);
      x = borders.total.left - window->custom_frame_extents.left;
      y = borders.total.top - window->custom_frame_extents.top;
    }

  clutter_actor_set_position (CLUTTER_ACTOR (self->surface_container), x, y);

  sync_frame_actor (self, window);
}

static gboolean
get_surface_actor_list (GNode    *node,
                        gpointer  data)
{
  MetaWaylandSurface *surface = node->data;
  MetaSurfaceActor *surface_actor = meta_wayland_surface_get_actor (surface);

  if (!surface_actor)
    return FALSE;

  GList **surface_actors = data;

  *surface_actors = g_list_prepend (*surface_actors, surface_actor);
  return FALSE;
}

static gboolean
set_surface_actor_index (GNode    *node,
                         gpointer  data)
{
  MetaWaylandSurface *surface = node->data;
  SurfaceTreeTraverseData *traverse_data = data;
  ClutterActor *container = traverse_data->surface_container;
  MetaSurfaceActor *meta_surface_actor = meta_wayland_surface_get_actor (surface);
  ClutterActor *surface_actor;
  ClutterActor *parent;

  if (!meta_surface_actor)
    return FALSE;

  surface_actor = CLUTTER_ACTOR (meta_surface_actor);
  parent = clutter_actor_get_parent (surface_actor);

  /* A layer surface nests its subsurface actors under its own actor. */
  if (parent && parent != container)
    return FALSE;

  if (parent)
    {
      if (clutter_actor_get_child_at_index (container, traverse_data->index) !=
          surface_actor)
        {
          clutter_actor_set_child_at_index (container,
                                            surface_actor,
                                            traverse_data->index);
        }
    }
  else
    {
      clutter_actor_insert_child_at_index (container,
                                           surface_actor,
                                           traverse_data->index);
    }

  traverse_data->index++;

  return FALSE;
}

void
meta_window_actor_wayland_rebuild_surface_tree (MetaWindowActor *actor)
{
  MetaWindowActorWayland *self = META_WINDOW_ACTOR_WAYLAND (actor);
  ClutterActor *container = CLUTTER_ACTOR (self->surface_container);
  MetaSurfaceActor *surface_actor =
    meta_window_actor_get_surface (actor);
  MetaWaylandSurface *surface = meta_surface_actor_wayland_get_surface (
    META_SURFACE_ACTOR_WAYLAND (surface_actor));
  GNode *root_node = surface->subsurface_branch_node;
  g_autoptr (GList) surface_actors = NULL;
  g_autoptr (GList) children = NULL;
  GList *l;
  SurfaceTreeTraverseData traverse_data;

  g_node_traverse (root_node,
                   G_IN_ORDER,
                   G_TRAVERSE_LEAVES,
                   -1,
                   get_surface_actor_list,
                   &surface_actors);

  children = clutter_actor_get_children (container);
  for (l = children; l; l = l->next)
    {
      ClutterActor *child_actor = l->data;

      if (META_IS_SURFACE_ACTOR_WAYLAND (child_actor) &&
          !g_list_find (surface_actors, child_actor))
        clutter_actor_remove_child (container, child_actor);
    }

  traverse_data = (SurfaceTreeTraverseData) {
    .surface_container = container,
    .index = 0,
  };

  g_node_traverse (root_node,
                   G_IN_ORDER,
                   G_TRAVERSE_LEAVES,
                   -1,
                   set_surface_actor_index,
                   &traverse_data);
}

static void
meta_window_actor_wayland_assign_surface_actor (MetaWindowActor  *actor,
                                                MetaSurfaceActor *surface_actor)
{
  MetaWindowActorClass *parent_class =
    META_WINDOW_ACTOR_CLASS (meta_window_actor_wayland_parent_class);

  g_warn_if_fail (!meta_window_actor_get_surface (actor));

  parent_class->assign_surface_actor (actor, surface_actor);

  meta_window_actor_wayland_rebuild_surface_tree (actor);
}

static void
meta_window_actor_wayland_frame_complete (MetaWindowActor  *actor,
                                          ClutterFrameInfo *frame_info,
                                          int64_t           presentation_time)
{
}

static void
meta_window_actor_wayland_queue_frame_drawn (MetaWindowActor *actor,
                                             gboolean         skip_sync_delay)
{
}

/*
 * Shadows. A window Muffin decorates casts the shadow an X11 window with a
 * frame does (see meta-window-actor-x11.c): its shape is the frame's bounds,
 * its class the frame type's, and none is cast when maximized, fullscreen
 * or tiled. A window without the frame draws its own decorations.
 */
static gboolean
has_shadow (MetaWindow *window)
{
  if (!window || !window->frame)
    return FALSE;

  return !(meta_window_get_maximized (window) == META_MAXIMIZE_BOTH ||
           meta_window_is_fullscreen (window) ||
           META_WINDOW_TILED (window));
}

static const char *
get_shadow_class (MetaWindow *window)
{
  switch (meta_window_get_window_type (window))
    {
    case META_WINDOW_DROPDOWN_MENU:
    case META_WINDOW_COMBO:
      return "dropdown-menu";
    case META_WINDOW_POPUP_MENU:
      return "popup-menu";
    default:
      return meta_frame_type_to_string (meta_window_get_frame_type (window));
    }
}

static void
clear_shadows (MetaWindowActorWayland *self)
{
  g_clear_pointer (&self->focused_shadow, meta_shadow_unref);
  g_clear_pointer (&self->unfocused_shadow, meta_shadow_unref);
}

static void
invalidate_shadow (MetaWindowActorWayland *self)
{
  clear_shadows (self);
  clutter_actor_queue_redraw (CLUTTER_ACTOR (self));
}

static MetaShadow *
get_shadow (MetaWindowActorWayland *self,
            MetaWindow             *window,
            gboolean                appears_focused)
{
  MetaShadow **shadow = appears_focused ? &self->focused_shadow
                                        : &self->unfocused_shadow;
  cairo_region_t *frame_bounds;
  cairo_rectangle_int_t bounds;

  if (!has_shadow (window))
    {
      clear_shadows (self);
      return NULL;
    }

  frame_bounds = meta_window_get_frame_bounds (window);
  if (!frame_bounds || cairo_region_is_empty (frame_bounds))
    return NULL;

  if (!self->shadow_shape_region ||
      !cairo_region_equal (self->shadow_shape_region, frame_bounds))
    {
      g_clear_pointer (&self->shadow_shape_region, cairo_region_destroy);
      g_clear_pointer (&self->shadow_shape, meta_window_shape_unref);
      clear_shadows (self);

      self->shadow_shape_region = cairo_region_copy (frame_bounds);
      self->shadow_shape = meta_window_shape_new (self->shadow_shape_region);
    }

  if (!*shadow)
    {
      cairo_region_get_extents (self->shadow_shape_region, &bounds);
      *shadow = meta_shadow_factory_get_shadow (self->shadow_factory,
                                                self->shadow_shape,
                                                bounds.width, bounds.height,
                                                get_shadow_class (window),
                                                appears_focused);
    }

  return *shadow;
}

static void
get_shadow_bounds (MetaWindowActorWayland *self,
                   MetaWindow             *window,
                   MetaShadow             *shadow,
                   gboolean                appears_focused,
                   cairo_rectangle_int_t  *bounds)
{
  MetaShadowParams params;
  cairo_rectangle_int_t shape_bounds;

  cairo_region_get_extents (self->shadow_shape_region, &shape_bounds);
  meta_shadow_factory_get_params (self->shadow_factory,
                                  get_shadow_class (window), appears_focused,
                                  &params);
  meta_shadow_get_bounds (shadow,
                          params.x_offset + shape_bounds.x,
                          params.y_offset + shape_bounds.y,
                          shape_bounds.width, shape_bounds.height,
                          bounds);
}

static void
meta_window_actor_wayland_paint (ClutterActor        *actor,
                                 ClutterPaintContext *paint_context)
{
  MetaWindowActorWayland *self = META_WINDOW_ACTOR_WAYLAND (actor);
  MetaWindow *window = meta_window_actor_get_meta_window (META_WINDOW_ACTOR (self));
  gboolean appears_focused = window && meta_window_appears_focused (window);
  MetaShadow *shadow = get_shadow (self, window, appears_focused);

  if (shadow)
    {
      MetaShadowParams params;
      cairo_rectangle_int_t shape_bounds, bounds;
      cairo_region_t *clip;

      cairo_region_get_extents (self->shadow_shape_region, &shape_bounds);
      meta_shadow_factory_get_params (self->shadow_factory,
                                      get_shadow_class (window),
                                      appears_focused, &params);

      /* Not under the frame, as for an X11 frame */
      get_shadow_bounds (self, window, shadow, appears_focused, &bounds);
      clip = cairo_region_create_rectangle (&bounds);
      cairo_region_subtract (clip, self->shadow_shape_region);

      meta_shadow_paint (shadow,
                         clutter_paint_context_get_framebuffer (paint_context),
                         params.x_offset + shape_bounds.x,
                         params.y_offset + shape_bounds.y,
                         shape_bounds.width, shape_bounds.height,
                         (clutter_actor_get_paint_opacity (actor) *
                          params.opacity * window->opacity) / (255 * 255),
                         clip, TRUE);

      cairo_region_destroy (clip);
    }

  CLUTTER_ACTOR_CLASS (meta_window_actor_wayland_parent_class)->paint (actor,
                                                                       paint_context);
}

static gboolean
meta_window_actor_wayland_get_paint_volume (ClutterActor       *actor,
                                            ClutterPaintVolume *volume)
{
  MetaWindowActorWayland *self = META_WINDOW_ACTOR_WAYLAND (actor);
  MetaWindow *window = meta_window_actor_get_meta_window (META_WINDOW_ACTOR (self));
  const ClutterPaintVolume *children_volume;
  gboolean appears_focused;
  MetaShadow *shadow;

  /* What the surfaces and the frame paint; Clutter's own get_paint_volume()
   * gives up on an actor that paints itself */
  children_volume = clutter_actor_get_default_paint_volume (actor);
  if (!children_volume)
    return FALSE;

  clutter_paint_volume_union (volume, children_volume);

  appears_focused = window && meta_window_appears_focused (window);
  shadow = get_shadow (self, window, appears_focused);
  if (shadow)
    {
      cairo_rectangle_int_t bounds;
      ClutterActorBox box;

      get_shadow_bounds (self, window, shadow, appears_focused, &bounds);
      box.x1 = bounds.x;
      box.y1 = bounds.y;
      box.x2 = bounds.x + bounds.width;
      box.y2 = bounds.y + bounds.height;
      clutter_paint_volume_union_box (volume, &box);
    }

  return TRUE;
}

static void
meta_window_actor_wayland_pre_paint (MetaWindowActor *actor)
{
}

static void
meta_window_actor_wayland_post_paint (MetaWindowActor *actor)
{
}

static void
meta_window_actor_wayland_queue_destroy (MetaWindowActor *actor)
{
}

static void
meta_window_actor_wayland_set_frozen (MetaWindowActor *actor,
                                      gboolean         frozen)
{
}

static void
meta_window_actor_wayland_update_regions (MetaWindowActor *actor)
{
}

static void
meta_window_actor_wayland_dispose (GObject *object)
{
  MetaWindowActorWayland *self = META_WINDOW_ACTOR_WAYLAND (object);
  MetaWindowActor *window_actor = META_WINDOW_ACTOR (object);
  MetaSurfaceActor *surface_actor =
  meta_window_actor_get_surface (window_actor);
  GList *children;
  GList *l;

  destroy_frame_actor (self);

  g_clear_signal_handler (&self->shadow_factory_changed_id,
                          self->shadow_factory);
  clear_shadows (self);
  g_clear_pointer (&self->shadow_shape, meta_window_shape_unref);
  g_clear_pointer (&self->shadow_shape_region, cairo_region_destroy);

  if (self->surface_container)
    {
      ClutterActor *container = CLUTTER_ACTOR (self->surface_container);

      /* The subsurfaces' actors; the main surface's is the window actor's
       * own (see meta_window_actor_dispose()) */
      children = clutter_actor_get_children (container);
      for (l = children; l; l = l->next)
        {
          ClutterActor *child_actor = l->data;

          if (META_IS_SURFACE_ACTOR_WAYLAND (child_actor) &&
              child_actor != CLUTTER_ACTOR (surface_actor))
            clutter_actor_remove_child (container, child_actor);
        }
      g_list_free (children);

      /* Before the window actor's dispose, which destroys its children:
       * the container's only unparents the surface actors, which their
       * surfaces own */
      g_clear_pointer ((ClutterActor **) &self->surface_container,
                       clutter_actor_destroy);
    }

  G_OBJECT_CLASS (meta_window_actor_wayland_parent_class)->dispose (object);
}

static MetaSurfaceActor *
meta_window_actor_wayland_get_scanout_candidate (MetaWindowActor  *actor,
                                                 const char      **reason)
{
  ClutterActor *self =
    CLUTTER_ACTOR (META_WINDOW_ACTOR_WAYLAND (actor)->surface_container);
  ClutterActorIter iter;
  ClutterActor *child;
  MetaSurfaceActor *topmost = NULL;
  MetaSurfaceActor *bottommost = NULL;
  int n_visible = 0;
  MetaWindow *window;
  ClutterActorBox surface_box;
  float window_width, window_height;

  if (clutter_actor_get_n_children (self) == 1)
    return meta_window_actor_get_surface (actor);

  clutter_actor_iter_init (&iter, self);
  while (clutter_actor_iter_next (&iter, &child))
    {
      MetaSurfaceActor *surface_actor = META_SURFACE_ACTOR (child);

      if (!clutter_actor_is_mapped (child))
        continue;

      if (meta_surface_actor_is_obscured (surface_actor))
        continue;

      if (!bottommost)
        bottommost = surface_actor;

      topmost = surface_actor;
      n_visible++;
    }

  if (!topmost)
    {
      *reason = "no visible surface";
      return NULL;
    }

  window = meta_window_actor_get_meta_window (actor);

  if (meta_window_is_fullscreen (window) && n_visible == 1)
    return topmost;

  if (meta_window_is_fullscreen (window) && n_visible == 2)
    {
      MetaWaylandSurface *bg_surface;
      MetaWaylandBuffer *buffer;
      MetaWaylandSinglePixelBuffer *sp_buffer;

      bg_surface =
        meta_surface_actor_wayland_get_surface (META_SURFACE_ACTOR_WAYLAND (bottommost));
      buffer = bg_surface ? meta_wayland_surface_get_buffer (bg_surface) : NULL;
      sp_buffer = buffer ? buffer->single_pixel.single_pixel_buffer : NULL;

      if (sp_buffer &&
          meta_wayland_single_pixel_buffer_is_opaque_black (sp_buffer))
        return topmost;
    }

  if (!meta_surface_actor_is_opaque (topmost))
    {
      if (!meta_surface_actor_get_texture (topmost))
        *reason = "top surface has no texture";
      else if (!meta_surface_actor_get_opaque_region (topmost))
        *reason = "top surface has alpha, no opaque region declared";
      else
        *reason = "top surface opaque region does not cover it";

      return NULL;
    }

  /* Allocation boxes are parent-relative, so the surface's box is already in
   * window-actor coordinates and compares against the window actor's size with
   * the origin at zero. */
  clutter_actor_get_size (self, &window_width, &window_height);
  clutter_actor_get_allocation_box (CLUTTER_ACTOR (topmost), &surface_box);

  if (!G_APPROX_VALUE (surface_box.x1, 0.0f, FLT_EPSILON) ||
      !G_APPROX_VALUE (surface_box.y1, 0.0f, FLT_EPSILON) ||
      !G_APPROX_VALUE (surface_box.x2 - surface_box.x1, window_width, FLT_EPSILON) ||
      !G_APPROX_VALUE (surface_box.y2 - surface_box.y1, window_height, FLT_EPSILON))
    {
      *reason = "top surface does not cover window";
      return NULL;
    }

  return topmost;
}

static void
meta_window_actor_wayland_class_init (MetaWindowActorWaylandClass *klass)
{
  MetaWindowActorClass *window_actor_class = META_WINDOW_ACTOR_CLASS (klass);
  ClutterActorClass *actor_class = CLUTTER_ACTOR_CLASS (klass);
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  actor_class->paint = meta_window_actor_wayland_paint;
  actor_class->get_paint_volume = meta_window_actor_wayland_get_paint_volume;

  window_actor_class->assign_surface_actor = meta_window_actor_wayland_assign_surface_actor;
  window_actor_class->frame_complete = meta_window_actor_wayland_frame_complete;
  window_actor_class->queue_frame_drawn = meta_window_actor_wayland_queue_frame_drawn;
  window_actor_class->pre_paint = meta_window_actor_wayland_pre_paint;
  window_actor_class->post_paint = meta_window_actor_wayland_post_paint;
  window_actor_class->queue_destroy = meta_window_actor_wayland_queue_destroy;
  window_actor_class->set_frozen = meta_window_actor_wayland_set_frozen;
  window_actor_class->update_regions = meta_window_actor_wayland_update_regions;
  window_actor_class->get_scanout_candidate = meta_window_actor_wayland_get_scanout_candidate;

  object_class->dispose = meta_window_actor_wayland_dispose;
}

static void
meta_window_actor_wayland_init (MetaWindowActorWayland *self)
{
  self->shadow_factory = meta_shadow_factory_get_default ();
  self->shadow_factory_changed_id =
    g_signal_connect_swapped (self->shadow_factory, "changed",
                              G_CALLBACK (invalidate_shadow), self);

  self->surface_container =
    g_object_new (META_TYPE_SURFACE_CONTAINER_ACTOR_WAYLAND, NULL);
  self->surface_container->window_actor = META_WINDOW_ACTOR (self);
  clutter_actor_add_child (CLUTTER_ACTOR (self),
                           CLUTTER_ACTOR (self->surface_container));
}
