/*
 * Copyright (C) 2011 Intel Corporation.
 * Copyright (C) 2016 Red Hat
 * Copyright (C) 2018 DisplayLink (UK) Ltd.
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

#include "config.h"

#include "backends/native/meta-drm-buffer.h"

typedef struct _MetaDrmBufferPrivate
{
  gboolean pq;
  MetaKmsYuvMatrix yuv_matrix;
  float content_peak;
  float display_peak;
  gboolean bt1886;
  gboolean has_scanout_src;
  MetaFixed16Rectangle scanout_src;
  gboolean has_scanout_dst;
  MetaFixed16Rectangle scanout_dst;
} MetaDrmBufferPrivate;

G_DEFINE_ABSTRACT_TYPE_WITH_PRIVATE (MetaDrmBuffer, meta_drm_buffer,
                                     G_TYPE_OBJECT)

/**
 * meta_drm_buffer_set_pq:
 *
 * Says the buffer holds an output's PQ signal (HDR10: PQ, BT.2020) rather
 * than the encoding views are composited in: scanned out on an output whose
 * plane converts views to PQ, it goes past that conversion.
 */
void
meta_drm_buffer_set_pq (MetaDrmBuffer *buffer,
                        gboolean       pq)
{
  MetaDrmBufferPrivate *priv = meta_drm_buffer_get_instance_private (buffer);

  priv->pq = pq;
}

gboolean
meta_drm_buffer_is_pq (MetaDrmBuffer *buffer)
{
  MetaDrmBufferPrivate *priv = meta_drm_buffer_get_instance_private (buffer);

  return priv->pq;
}

/**
 * meta_drm_buffer_set_yuv_matrix:
 *
 * Says the buffer is YCbCr, to be converted to R'G'B' with @matrix (the
 * client's coefficients and range) when scanned out.
 */
void
meta_drm_buffer_set_yuv_matrix (MetaDrmBuffer    *buffer,
                                MetaKmsYuvMatrix  matrix)
{
  MetaDrmBufferPrivate *priv = meta_drm_buffer_get_instance_private (buffer);

  priv->yuv_matrix = matrix;
}

MetaKmsYuvMatrix
meta_drm_buffer_get_yuv_matrix (MetaDrmBuffer *buffer)
{
  MetaDrmBufferPrivate *priv = meta_drm_buffer_get_instance_private (buffer);

  return priv->yuv_matrix;
}

/**
 * meta_drm_buffer_set_bt1886:
 *
 * Says the buffer is BT.1886 content (video, BT.709 primaries): scanned
 * out, its signal is decoded as compositing decodes it, a 2.4 power, rather
 * than as the encoding views are composited in.
 */
void
meta_drm_buffer_set_bt1886 (MetaDrmBuffer *buffer,
                            gboolean       bt1886)
{
  MetaDrmBufferPrivate *priv = meta_drm_buffer_get_instance_private (buffer);

  priv->bt1886 = bt1886;
}

gboolean
meta_drm_buffer_is_bt1886 (MetaDrmBuffer *buffer)
{
  MetaDrmBufferPrivate *priv = meta_drm_buffer_get_instance_private (buffer);

  return priv->bt1886;
}

/**
 * meta_drm_buffer_set_pq_peaks:
 * @content_peak: the content's peak luminance, in cd/m²
 * @display_peak: the display's, 0 if unknown
 *
 * For a buffer in the PQ signal (see meta_drm_buffer_set_pq()): the
 * luminances it is tone mapped between, as it would be composited.
 */
void
meta_drm_buffer_set_pq_peaks (MetaDrmBuffer *buffer,
                              float          content_peak,
                              float          display_peak)
{
  MetaDrmBufferPrivate *priv = meta_drm_buffer_get_instance_private (buffer);

  priv->content_peak = content_peak;
  priv->display_peak = display_peak;
}

void
meta_drm_buffer_get_pq_peaks (MetaDrmBuffer *buffer,
                              float         *content_peak,
                              float         *display_peak)
{
  MetaDrmBufferPrivate *priv = meta_drm_buffer_get_instance_private (buffer);

  *content_peak = priv->content_peak;
  *display_peak = priv->display_peak;
}

/**
 * meta_drm_buffer_set_scanout_src:
 * @src_rect: the part of the buffer to show, in buffer pixels
 *
 * For a client buffer scanned out: the part of it the plane shows, scaled
 * to the whole CRTC (a viewport's crop, a buffer of another size than the
 * mode). Without one, the plane shows the mode's size from the top left.
 */
void
meta_drm_buffer_set_scanout_src (MetaDrmBuffer              *buffer,
                                 const MetaFixed16Rectangle *src_rect)
{
  MetaDrmBufferPrivate *priv = meta_drm_buffer_get_instance_private (buffer);

  priv->has_scanout_src = src_rect != NULL;
  if (src_rect)
    priv->scanout_src = *src_rect;
}

gboolean
meta_drm_buffer_get_scanout_src (MetaDrmBuffer        *buffer,
                                 MetaFixed16Rectangle *src_rect)
{
  MetaDrmBufferPrivate *priv = meta_drm_buffer_get_instance_private (buffer);

  if (priv->has_scanout_src)
    *src_rect = priv->scanout_src;

  return priv->has_scanout_src;
}

/**
 * meta_drm_buffer_set_scanout_dst:
 * @dst_rect: where on the CRTC the plane shows it, in CRTC pixels
 *
 * For a client buffer scanned out covering part of the CRTC (a video over a
 * black background): the rest shows the CRTC's black background. Without
 * one, the plane covers the whole CRTC.
 */
void
meta_drm_buffer_set_scanout_dst (MetaDrmBuffer              *buffer,
                                 const MetaFixed16Rectangle *dst_rect)
{
  MetaDrmBufferPrivate *priv = meta_drm_buffer_get_instance_private (buffer);

  priv->has_scanout_dst = dst_rect != NULL;
  if (dst_rect)
    priv->scanout_dst = *dst_rect;
}

gboolean
meta_drm_buffer_get_scanout_dst (MetaDrmBuffer        *buffer,
                                 MetaFixed16Rectangle *dst_rect)
{
  MetaDrmBufferPrivate *priv = meta_drm_buffer_get_instance_private (buffer);

  if (priv->has_scanout_dst)
    *dst_rect = priv->scanout_dst;

  return priv->has_scanout_dst;
}

uint32_t
meta_drm_buffer_get_fb_id (MetaDrmBuffer *buffer)
{
  return META_DRM_BUFFER_GET_CLASS (buffer)->get_fb_id (buffer);
}

static void
meta_drm_buffer_init (MetaDrmBuffer *buffer)
{
}

static void
meta_drm_buffer_class_init (MetaDrmBufferClass *klass)
{
}
