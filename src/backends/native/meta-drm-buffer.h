/*
 * Copyright (C) 2018 Canonical Ltd.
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
 * Author: Daniel van Vugt <daniel.van.vugt@canonical.com>
 */

#ifndef META_DRM_BUFFER_H
#define META_DRM_BUFFER_H

#include <glib-object.h>
#include <stdint.h>

#include "backends/native/meta-kms-types.h"

#define META_TYPE_DRM_BUFFER (meta_drm_buffer_get_type ())
G_DECLARE_DERIVABLE_TYPE (MetaDrmBuffer,
                          meta_drm_buffer,
                          META, DRM_BUFFER,
                          GObject)

struct _MetaDrmBufferClass
{
  GObjectClass parent_class;

  uint32_t (* get_fb_id) (MetaDrmBuffer *buffer);
};

MetaDrmBuffer *
meta_drm_buffer_new_from_dumb (uint32_t dumb_fb_id);

uint32_t meta_drm_buffer_get_fb_id (MetaDrmBuffer *buffer);

void meta_drm_buffer_set_pq (MetaDrmBuffer *buffer,
                             gboolean       pq);

gboolean meta_drm_buffer_is_pq (MetaDrmBuffer *buffer);

void meta_drm_buffer_set_yuv_matrix (MetaDrmBuffer    *buffer,
                                     MetaKmsYuvMatrix  matrix);

MetaKmsYuvMatrix meta_drm_buffer_get_yuv_matrix (MetaDrmBuffer *buffer);

void meta_drm_buffer_set_bt1886 (MetaDrmBuffer *buffer,
                                 gboolean       bt1886);

gboolean meta_drm_buffer_is_bt1886 (MetaDrmBuffer *buffer);

void meta_drm_buffer_set_pq_peaks (MetaDrmBuffer *buffer,
                                   float          content_peak,
                                   float          display_peak);

void meta_drm_buffer_get_pq_peaks (MetaDrmBuffer *buffer,
                                   float         *content_peak,
                                   float         *display_peak);

void meta_drm_buffer_set_scanout_src (MetaDrmBuffer              *buffer,
                                      const MetaFixed16Rectangle *src_rect);

gboolean meta_drm_buffer_get_scanout_src (MetaDrmBuffer        *buffer,
                                          MetaFixed16Rectangle *src_rect);

void meta_drm_buffer_set_scanout_dst (MetaDrmBuffer              *buffer,
                                      const MetaFixed16Rectangle *dst_rect);

gboolean meta_drm_buffer_get_scanout_dst (MetaDrmBuffer        *buffer,
                                          MetaFixed16Rectangle *dst_rect);

#endif /* META_DRM_BUFFER_H */
