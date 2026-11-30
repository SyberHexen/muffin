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

#ifndef META_WINDOW_ACTOR_WAYLAND_H
#define META_WINDOW_ACTOR_WAYLAND_H

#include "compositor/meta-window-actor-private.h"
#include "wayland/meta-wayland-surface.h"

#define META_TYPE_WINDOW_ACTOR_WAYLAND (meta_window_actor_wayland_get_type())
G_DECLARE_FINAL_TYPE (MetaWindowActorWayland,
                      meta_window_actor_wayland,
                      META, WINDOW_ACTOR_WAYLAND,
                      MetaWindowActor)

#define META_TYPE_SURFACE_CONTAINER_ACTOR_WAYLAND (meta_surface_container_actor_wayland_get_type ())
G_DECLARE_FINAL_TYPE (MetaSurfaceContainerActorWayland,
                      meta_surface_container_actor_wayland,
                      META, SURFACE_CONTAINER_ACTOR_WAYLAND,
                      ClutterActor)

#define META_TYPE_FRAME_ACTOR_WAYLAND (meta_frame_actor_wayland_get_type ())
G_DECLARE_FINAL_TYPE (MetaFrameActorWayland,
                      meta_frame_actor_wayland,
                      META, FRAME_ACTOR_WAYLAND,
                      ClutterActor)

void meta_window_actor_wayland_rebuild_surface_tree (MetaWindowActor *actor);

ClutterActor * meta_window_actor_wayland_get_surface_container (MetaWindowActorWayland *self);

void meta_window_actor_wayland_sync_surface_container (MetaWindowActorWayland *self);

#endif /*META_WINDOW_ACTOR_WAYLAND_H */
