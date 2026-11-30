/* -*- mode: C; c-file-style: "gnu"; indent-tabs-mode: nil; -*- */

/* Mutter interface used by GTK+ UI to talk to core */

/*
 * Copyright (C) 2001 Havoc Pennington
 * Copyright (C) 2003 Rob Adams
 * Copyright (C) 2004-2006 Elijah Newren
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

#include "config.h"

#include "x11/meta-x11-window-control.h"

#include "core/frame.h"
#include "core/meta-workspace-manager-private.h"
#include "core/util-private.h"
#include "core/workspace-private.h"
#include "meta/meta-x11-errors.h"
#include "meta/prefs.h"
#include "x11/meta-x11-display-private.h"
#include "x11/window-x11-private.h"
#include "x11/window-x11.h"

void
meta_x11_wm_queue_frame_resize (MetaWindow *window)
{
  meta_window_queue (window, META_QUEUE_MOVE_RESIZE);
  meta_window_frame_size_changed (window);
}

void
meta_x11_wm_user_lower_and_unfocus (MetaWindow     *window,
                                    uint32_t        timestamp)
{
  meta_window_lower_with_transients (window, timestamp);
}

void
meta_x11_wm_toggle_maximize_vertically (MetaWindow *window)
{
  if (meta_prefs_get_raise_on_click ())
    meta_window_raise (window);

  if (META_WINDOW_MAXIMIZED_VERTICALLY (window))
    meta_window_unmaximize (window, META_MAXIMIZE_VERTICAL);
  else
    meta_window_maximize (window, META_MAXIMIZE_VERTICAL);
}

void
meta_x11_wm_toggle_maximize_horizontally (MetaWindow *window)
{
  if (meta_prefs_get_raise_on_click ())
    meta_window_raise (window);

  if (META_WINDOW_MAXIMIZED_HORIZONTALLY (window))
    meta_window_unmaximize (window, META_MAXIMIZE_HORIZONTAL);
  else
    meta_window_maximize (window, META_MAXIMIZE_HORIZONTAL);
}

void
meta_x11_wm_toggle_maximize (MetaWindow *window)
{
  if (meta_prefs_get_raise_on_click ())
    meta_window_raise (window);

  if (META_WINDOW_MAXIMIZED (window))
    meta_window_unmaximize (window, META_MAXIMIZE_BOTH);
  else
    meta_window_maximize (window, META_MAXIMIZE_BOTH);
}

void
meta_x11_wm_show_window_menu (MetaWindow         *window,
                              MetaWindowMenuType  menu,
                              int                 root_x,
                              int                 root_y,
                              uint32_t            timestamp)
{
  if (meta_prefs_get_raise_on_click ())
    meta_window_raise (window);
  meta_window_focus (window, timestamp);

  meta_window_show_menu (window, menu, root_x, root_y);
}

void
meta_x11_wm_show_window_menu_for_rect (MetaWindow         *window,
                                       MetaWindowMenuType  menu,
                                       MetaRectangle      *rect,
                                       uint32_t            timestamp)
{
  if (meta_prefs_get_raise_on_click ())
    meta_window_raise (window);
  meta_window_focus (window, timestamp);

  meta_window_show_menu_for_rect (window, menu, rect);
}

gboolean
meta_x11_wm_begin_grab_op (MetaWindow     *window,
                           MetaGrabOp      op,
                           gboolean        pointer_already_grabbed,
                           gboolean        frame_action,
                           int             button,
                           gulong          modmask,
                           uint32_t        timestamp,
                           int             root_x,
                           int             root_y)
{
  return meta_display_begin_grab_op (window->display, window,
                                     op, pointer_already_grabbed,
                                     frame_action,
                                     button, modmask,
                                     timestamp, root_x, root_y);
}

void
meta_x11_wm_end_grab_op (MetaX11Display *x11_display,
                         uint32_t        timestamp)
{
  MetaDisplay *display;

  display = meta_x11_display_get_display (x11_display);

  meta_display_end_grab_op (display, timestamp);
}

MetaGrabOp
meta_x11_wm_get_grab_op (MetaX11Display *x11_display)
{
  MetaDisplay *display;

  display = meta_x11_display_get_display (x11_display);

  return display->grab_op;
}

void
meta_x11_wm_grab_buttons  (MetaX11Display *x11_display,
                           Window          frame_xwindow)
{
  MetaDisplay *display;

  display = meta_x11_display_get_display (x11_display);

  meta_verbose ("Grabbing buttons on frame 0x%lx\n", frame_xwindow);
  meta_display_grab_window_buttons (display, frame_xwindow);
}

void
meta_x11_wm_set_screen_cursor (MetaWindow     *window,
                               MetaCursor      cursor)
{
  meta_frame_set_screen_cursor (window->frame, cursor);
}
