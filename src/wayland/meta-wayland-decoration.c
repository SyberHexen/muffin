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
 * Server-side decorations for Wayland toplevels: Muffin draws the frame
 * of a window whose client asks for it or leaves it to the compositor,
 * as it does for X11 windows.
 *
 * Two protocols ask for it: xdg-decoration (Qt, SDL, mpv and others) and
 * KDE's server-decoration (GTK 3 and 4, for windows without a header bar).
 * Both come down to one decision per toplevel: a frame or none (see
 * meta_window_wayland_set_server_decorated()).
 *
 * The frame is drawn by the frame UI, which lives on the X11 display. While
 * there is none (no Xwayland yet, or it went away), clients are told to draw
 * their own decorations, and are switched over when frames can be drawn
 * (meta_wayland_decoration_x11_frames_changed ()): a window always has
 * exactly one set of decorations.
 */

#include "config.h"

#include "wayland/meta-wayland-decoration.h"

#include <wayland-server.h>

#include "core/display-private.h"
#include "x11/meta-x11-display-private.h"
#include "wayland/meta-wayland-private.h"
#include "wayland/meta-wayland-surface.h"
#include "wayland/meta-wayland-versions.h"
#include "wayland/meta-wayland-xdg-shell.h"
#include "wayland/meta-window-wayland.h"

#include "server-decoration-server-protocol.h"
#include "xdg-decoration-unstable-v1-server-protocol.h"

/* The decoration object of an xdg_toplevel */
static GQuark quark_xdg_decoration;

/* Every decoration object, so they can be switched over when the frame UI
 * comes or goes */
static GList *xdg_decorations;
static GList *server_decorations;

/* The X11 display is going away, with its frame UI */
static gboolean frames_closing;

/* Whether Muffin can draw frames now (see the comment at the top) */
static gboolean
frames_available (void)
{
  MetaDisplay *display = meta_get_display ();

  return !frames_closing && display && display->x11_display &&
         display->x11_display->ui;
}

typedef struct _MetaWaylandXdgDecoration
{
  struct wl_resource *resource;

  /* The toplevel and its role object, until it goes away */
  struct wl_resource *toplevel_resource;
  GObject *toplevel;
  struct wl_listener toplevel_destroy_listener;

  /* The mode the client prefers, or 0 for none */
  uint32_t requested_mode;

  /* The mode last told the client, or 0 before the first configure */
  uint32_t sent_mode;
} MetaWaylandXdgDecoration;

static MetaWindow *
window_from_surface (MetaWaylandSurface *surface)
{
  return surface ? meta_wayland_surface_get_window (surface) : NULL;
}

static MetaWaylandSurface *
surface_from_toplevel_resource (struct wl_resource *toplevel_resource)
{
  MetaWaylandSurfaceRole *surface_role =
    wl_resource_get_user_data (toplevel_resource);

  if (!surface_role)
    return NULL;

  return meta_wayland_surface_role_get_surface (surface_role);
}

static void
set_server_decorated (MetaWaylandSurface *surface,
                      gboolean            server_decorated)
{
  MetaWindow *window = window_from_surface (surface);

  if (window)
    meta_window_wayland_set_server_decorated (window, server_decorated);
}

/* xdg-decoration */

/* @changed_only: on a frame UI change, rather than in reply to the client
 * (which always gets a configure) */
static void
xdg_decoration_apply (MetaWaylandXdgDecoration *decoration,
                      gboolean                  changed_only)
{
  MetaWaylandSurface *surface;
  MetaWindow *window;
  uint32_t mode;

  if (!decoration->toplevel_resource)
    return;

  /* Server-side unless the client draws its own, or no frame can be drawn */
  if (decoration->requested_mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE ||
      !frames_available ())
    mode = ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
  else
    mode = ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;

  if (changed_only && mode == decoration->sent_mode)
    return;
  decoration->sent_mode = mode;

  surface = surface_from_toplevel_resource (decoration->toplevel_resource);
  set_server_decorated (surface,
                        mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);

  /* The mode takes effect with the toplevel's next configure */
  zxdg_toplevel_decoration_v1_send_configure (decoration->resource, mode);

  window = window_from_surface (surface);
  if (window)
    meta_window_wayland_refresh_configuration (window);
}

static void
xdg_decoration_detach (MetaWaylandXdgDecoration *decoration)
{
  if (!decoration->toplevel_resource)
    return;

  g_object_set_qdata (decoration->toplevel, quark_xdg_decoration, NULL);
  wl_list_remove (&decoration->toplevel_destroy_listener.link);
  decoration->toplevel_resource = NULL;
  decoration->toplevel = NULL;
}

static void
xdg_decoration_handle_toplevel_destroyed (struct wl_listener *listener,
                                          void               *data)
{
  MetaWaylandXdgDecoration *decoration =
    wl_container_of (listener, decoration, toplevel_destroy_listener);

  xdg_decoration_detach (decoration);
}

static void
xdg_decoration_destructor (struct wl_resource *resource)
{
  MetaWaylandXdgDecoration *decoration = wl_resource_get_user_data (resource);

  /* Without the decoration object, the client draws its decorations */
  if (decoration->toplevel_resource)
    {
      set_server_decorated (surface_from_toplevel_resource (decoration->toplevel_resource),
                            FALSE);
      xdg_decoration_detach (decoration);
    }

  xdg_decorations = g_list_remove (xdg_decorations, decoration);
  g_free (decoration);
}

static void
xdg_decoration_destroy (struct wl_client   *client,
                        struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
xdg_decoration_set_mode (struct wl_client   *client,
                         struct wl_resource *resource,
                         uint32_t            mode)
{
  MetaWaylandXdgDecoration *decoration = wl_resource_get_user_data (resource);

  if (mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE &&
      mode != ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE)
    {
      wl_resource_post_error (resource,
                              ZXDG_TOPLEVEL_DECORATION_V1_ERROR_INVALID_MODE,
                              "invalid decoration mode %u", mode);
      return;
    }

  decoration->requested_mode = mode;
  xdg_decoration_apply (decoration, FALSE);
}

static void
xdg_decoration_unset_mode (struct wl_client   *client,
                           struct wl_resource *resource)
{
  MetaWaylandXdgDecoration *decoration = wl_resource_get_user_data (resource);

  decoration->requested_mode = 0;
  xdg_decoration_apply (decoration, FALSE);
}

static const struct zxdg_toplevel_decoration_v1_interface meta_xdg_decoration_interface = {
  xdg_decoration_destroy,
  xdg_decoration_set_mode,
  xdg_decoration_unset_mode,
};

static void
xdg_decoration_manager_destroy (struct wl_client   *client,
                                struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
xdg_decoration_manager_get_toplevel_decoration (struct wl_client   *client,
                                                struct wl_resource *resource,
                                                uint32_t            id,
                                                struct wl_resource *toplevel_resource)
{
  MetaWaylandXdgDecoration *decoration;
  MetaWaylandSurface *surface;
  struct wl_resource *decoration_resource;
  GObject *toplevel;

  toplevel = wl_resource_get_user_data (toplevel_resource);
  surface = surface_from_toplevel_resource (toplevel_resource);
  if (!toplevel || !surface)
    return;

  if (g_object_get_qdata (toplevel, quark_xdg_decoration))
    {
      wl_resource_post_error (resource,
                              ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED,
                              "xdg_toplevel already has a decoration object");
      return;
    }

  /* Version 1 objects come before the toplevel's first buffer */
  if (wl_resource_get_version (resource) < 2 &&
      meta_wayland_surface_get_buffer (surface))
    {
      wl_resource_post_error (resource,
                              ZXDG_TOPLEVEL_DECORATION_V1_ERROR_UNCONFIGURED_BUFFER,
                              "xdg_toplevel has a buffer attached");
      return;
    }

  decoration_resource =
    wl_resource_create (client,
                        &zxdg_toplevel_decoration_v1_interface,
                        wl_resource_get_version (resource),
                        id);

  decoration = g_new0 (MetaWaylandXdgDecoration, 1);
  decoration->resource = decoration_resource;
  decoration->toplevel_resource = toplevel_resource;
  decoration->toplevel = toplevel;
  decoration->toplevel_destroy_listener.notify =
    xdg_decoration_handle_toplevel_destroyed;
  wl_resource_add_destroy_listener (toplevel_resource,
                                    &decoration->toplevel_destroy_listener);

  g_object_set_qdata (toplevel, quark_xdg_decoration, decoration);
  xdg_decorations = g_list_prepend (xdg_decorations, decoration);

  wl_resource_set_implementation (decoration_resource,
                                  &meta_xdg_decoration_interface,
                                  decoration,
                                  xdg_decoration_destructor);

  xdg_decoration_apply (decoration, FALSE);
}

static const struct zxdg_decoration_manager_v1_interface meta_xdg_decoration_manager_interface = {
  xdg_decoration_manager_destroy,
  xdg_decoration_manager_get_toplevel_decoration,
};

static void
bind_xdg_decoration_manager (struct wl_client *client,
                             void             *data,
                             uint32_t          version,
                             uint32_t          id)
{
  struct wl_resource *resource;

  resource = wl_resource_create (client,
                                 &zxdg_decoration_manager_v1_interface,
                                 version, id);
  wl_resource_set_implementation (resource,
                                  &meta_xdg_decoration_manager_interface,
                                  NULL, NULL);
}

/* KDE server-decoration */

typedef struct _MetaWaylandServerDecoration
{
  struct wl_resource *resource;

  /* The surface, until it goes away */
  MetaWaylandSurface *surface;

  /* The mode the client asked for, and the one last told it (0 before) */
  uint32_t requested_mode;
  uint32_t sent_mode;
} MetaWaylandServerDecoration;

/* As xdg_decoration_apply (): server-side if asked for and frames can be
 * drawn, the client's otherwise */
static void
server_decoration_apply (MetaWaylandServerDecoration *decoration,
                         gboolean                     changed_only)
{
  uint32_t mode = decoration->requested_mode;

  if (!decoration->surface)
    return;

  if (mode == ORG_KDE_KWIN_SERVER_DECORATION_MODE_SERVER && !frames_available ())
    mode = ORG_KDE_KWIN_SERVER_DECORATION_MODE_CLIENT;

  if (changed_only && mode == decoration->sent_mode)
    return;
  decoration->sent_mode = mode;

  set_server_decorated (decoration->surface,
                        mode == ORG_KDE_KWIN_SERVER_DECORATION_MODE_SERVER);
  org_kde_kwin_server_decoration_send_mode (decoration->resource, mode);
}

static void
server_decoration_set_mode (MetaWaylandServerDecoration *decoration,
                            uint32_t                     mode)
{
  decoration->requested_mode = mode;
  server_decoration_apply (decoration, FALSE);
}

static void
server_decoration_handle_surface_destroyed (gpointer  data,
                                            GObject  *where_the_object_was)
{
  MetaWaylandServerDecoration *decoration = data;

  decoration->surface = NULL;
}

static void
server_decoration_destructor (struct wl_resource *resource)
{
  MetaWaylandServerDecoration *decoration = wl_resource_get_user_data (resource);

  if (decoration->surface)
    {
      set_server_decorated (decoration->surface, FALSE);
      g_object_weak_unref (G_OBJECT (decoration->surface),
                           server_decoration_handle_surface_destroyed,
                           decoration);
    }

  server_decorations = g_list_remove (server_decorations, decoration);
  g_free (decoration);
}

static void
server_decoration_release (struct wl_client   *client,
                           struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
server_decoration_request_mode (struct wl_client   *client,
                                struct wl_resource *resource,
                                uint32_t            mode)
{
  MetaWaylandServerDecoration *decoration = wl_resource_get_user_data (resource);

  switch (mode)
    {
    case ORG_KDE_KWIN_SERVER_DECORATION_MODE_NONE:
    case ORG_KDE_KWIN_SERVER_DECORATION_MODE_CLIENT:
    case ORG_KDE_KWIN_SERVER_DECORATION_MODE_SERVER:
      server_decoration_set_mode (decoration, mode);
      break;
    default:
      wl_resource_post_error (resource, WL_DISPLAY_ERROR_INVALID_METHOD,
                              "invalid decoration mode %u", mode);
      break;
    }
}

static const struct org_kde_kwin_server_decoration_interface meta_server_decoration_interface = {
  server_decoration_release,
  server_decoration_request_mode,
};

static void
server_decoration_manager_create (struct wl_client   *client,
                                  struct wl_resource *resource,
                                  uint32_t            id,
                                  struct wl_resource *surface_resource)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (surface_resource);
  MetaWaylandServerDecoration *decoration;
  struct wl_resource *decoration_resource;

  decoration_resource =
    wl_resource_create (client,
                        &org_kde_kwin_server_decoration_interface,
                        wl_resource_get_version (resource),
                        id);

  decoration = g_new0 (MetaWaylandServerDecoration, 1);
  decoration->resource = decoration_resource;
  decoration->surface = surface;
  g_object_weak_ref (G_OBJECT (surface),
                     server_decoration_handle_surface_destroyed,
                     decoration);

  wl_resource_set_implementation (decoration_resource,
                                  &meta_server_decoration_interface,
                                  decoration,
                                  server_decoration_destructor);
  server_decorations = g_list_prepend (server_decorations, decoration);

  /* A new decoration object starts in the default mode */
  server_decoration_set_mode (decoration,
                              ORG_KDE_KWIN_SERVER_DECORATION_MODE_SERVER);
}

static const struct org_kde_kwin_server_decoration_manager_interface meta_server_decoration_manager_interface = {
  server_decoration_manager_create,
};

static void
bind_server_decoration_manager (struct wl_client *client,
                                void             *data,
                                uint32_t          version,
                                uint32_t          id)
{
  struct wl_resource *resource;

  resource = wl_resource_create (client,
                                 &org_kde_kwin_server_decoration_manager_interface,
                                 version, id);
  wl_resource_set_implementation (resource,
                                  &meta_server_decoration_manager_interface,
                                  NULL, NULL);

  org_kde_kwin_server_decoration_manager_send_default_mode (
    resource, ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_SERVER);
}

void
meta_wayland_decoration_init (MetaWaylandCompositor *compositor)
{
  quark_xdg_decoration = g_quark_from_static_string ("-meta-xdg-decoration");

  /* Version 2 needs a wayland-protocols that has it (1.43) */
  if (wl_global_create (compositor->wayland_display,
                        &zxdg_decoration_manager_v1_interface,
                        MIN (META_ZXDG_DECORATION_MANAGER_V1_VERSION,
                             zxdg_decoration_manager_v1_interface.version),
                        NULL,
                        bind_xdg_decoration_manager) == NULL)
    g_error ("Failed to register a global xdg-decoration object");

  if (wl_global_create (compositor->wayland_display,
                        &org_kde_kwin_server_decoration_manager_interface,
                        META_ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_VERSION,
                        NULL,
                        bind_server_decoration_manager) == NULL)
    g_error ("Failed to register a global server-decoration object");
}

/*
 * A window came for @surface: give it the decorations a server-decoration
 * object asked for before it existed. GTK creates that object, and asks for
 * server-side decorations, on the bare surface, before giving it the
 * xdg_toplevel role, so there was no window to decorate yet (xdg-decoration
 * objects only come for a toplevel).
 */
void
meta_wayland_decoration_window_created (MetaWaylandSurface *surface)
{
  GList *l;

  if (!META_IS_WAYLAND_XDG_TOPLEVEL (surface->role))
    return;

  for (l = server_decorations; l; l = l->next)
    {
      MetaWaylandServerDecoration *decoration = l->data;

      if (decoration->surface == surface &&
          decoration->sent_mode == ORG_KDE_KWIN_SERVER_DECORATION_MODE_SERVER)
        set_server_decorated (surface, TRUE);
    }
}

/*
 * The frame UI came (@available) or is about to go with the X11 display:
 * switch the windows that leave their decorations to Muffin over, to frames
 * or to drawing their own. Going away, this runs before the frame UI is
 * freed, so the frames come down with it rather than after.
 */
void
meta_wayland_decoration_x11_frames_changed (gboolean available)
{
  GList *l;

  frames_closing = !available;

  for (l = xdg_decorations; l; l = l->next)
    xdg_decoration_apply (l->data, TRUE);
  for (l = server_decorations; l; l = l->next)
    server_decoration_apply (l->data, TRUE);
}
