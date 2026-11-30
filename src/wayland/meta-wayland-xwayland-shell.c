/*
 * Copyright (C) 2026 Andrew Hexen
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
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 */

/*
 * xwayland_shell_v1: Xwayland associates an X11 window with its
 * wl_surface by a serial it sets on both (WL_SURFACE_SERIAL client message
 * on the window, xwayland_surface_v1.set_serial on the surface), instead of
 * the surface's object id (WL_SURFACE_ID), which could name another object
 * by the time the client message is handled. Only Xwayland sees the global
 * (see meta_wayland_global_filter()).
 */

#include "config.h"

#include "wayland/meta-wayland-xwayland-shell.h"

#include "wayland/meta-wayland-private.h"
#include "wayland/meta-wayland-surface.h"
#include "wayland/meta-xwayland-surface.h"
#include "wayland/meta-xwayland.h"

#include "xwayland-shell-v1-server-protocol.h"

static struct wl_global *xwayland_shell_global;

static void
xwayland_surface_destroy (struct wl_client   *client,
                          struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
xwayland_surface_set_serial (struct wl_client   *client,
                             struct wl_resource *resource,
                             uint32_t            serial_lo,
                             uint32_t            serial_hi)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (resource);
  uint64_t serial = ((uint64_t) serial_hi) << 32 | serial_lo;

  if (!surface)
    return;

  if (serial == 0)
    {
      wl_resource_post_error (resource, XWAYLAND_SURFACE_V1_ERROR_INVALID_SERIAL,
                              "The serial must not be 0");
      return;
    }

  if (surface->xwayland_serial)
    {
      wl_resource_post_error (resource,
                              XWAYLAND_SURFACE_V1_ERROR_ALREADY_ASSOCIATED,
                              "wl_surface@%d is already associated with an "
                              "X11 window",
                              wl_resource_get_id (surface->resource));
      return;
    }

  meta_wayland_surface_get_pending_state (surface)->xwayland_serial = serial;
}

static const struct xwayland_surface_v1_interface xwayland_surface_interface = {
  .set_serial = xwayland_surface_set_serial,
  .destroy = xwayland_surface_destroy,
};

static void
on_surface_destroyed (MetaWaylandSurface *surface,
                      struct wl_resource *resource)
{
  wl_resource_set_user_data (resource, NULL);
}

static void
xwayland_surface_resource_destroyed (struct wl_resource *resource)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (resource);

  if (surface)
    g_signal_handlers_disconnect_by_func (surface, on_surface_destroyed,
                                          resource);
}

static void
xwayland_shell_destroy (struct wl_client   *client,
                        struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
xwayland_shell_get_xwayland_surface (struct wl_client   *client,
                                     struct wl_resource *resource,
                                     uint32_t            id,
                                     struct wl_resource *surface_resource)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (surface_resource);
  struct wl_resource *xwayland_surface_resource;

  if (!meta_wayland_surface_assign_role (surface,
                                         META_TYPE_XWAYLAND_SURFACE,
                                         NULL))
    {
      wl_resource_post_error (resource, XWAYLAND_SHELL_V1_ERROR_ROLE,
                              "wl_surface@%d already has a different role",
                              wl_resource_get_id (surface_resource));
      return;
    }

  xwayland_surface_resource =
    wl_resource_create (client, &xwayland_surface_v1_interface,
                        wl_resource_get_version (resource), id);
  wl_resource_set_implementation (xwayland_surface_resource,
                                  &xwayland_surface_interface,
                                  surface,
                                  xwayland_surface_resource_destroyed);
  g_signal_connect (surface, "destroy",
                    G_CALLBACK (on_surface_destroyed),
                    xwayland_surface_resource);
}

static const struct xwayland_shell_v1_interface xwayland_shell_interface = {
  .destroy = xwayland_shell_destroy,
  .get_xwayland_surface = xwayland_shell_get_xwayland_surface,
};

static void
bind_xwayland_shell (struct wl_client *client,
                     void             *data,
                     uint32_t          version,
                     uint32_t          id)
{
  struct wl_resource *resource;

  resource = wl_resource_create (client, &xwayland_shell_v1_interface,
                                 version, id);

  /* The global filter hides the global from other clients */
  if (!meta_xwayland_is_xwayland_client (client))
    {
      wl_resource_post_error (resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
                              "xwayland_shell_v1 is for Xwayland only");
      return;
    }

  wl_resource_set_implementation (resource, &xwayland_shell_interface,
                                  data, NULL);

  g_message ("Xwayland associates its windows by serial (xwayland_shell_v1)");
}

gboolean
meta_wayland_is_xwayland_shell_global (const struct wl_global *global)
{
  return global == xwayland_shell_global;
}

void
meta_wayland_init_xwayland_shell (MetaWaylandCompositor *compositor)
{
  xwayland_shell_global = wl_global_create (compositor->wayland_display,
                                            &xwayland_shell_v1_interface,
                                            1, compositor,
                                            bind_xwayland_shell);
  if (!xwayland_shell_global)
    g_error ("Failed to register a global xwayland-shell object");
}
