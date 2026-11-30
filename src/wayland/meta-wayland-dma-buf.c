/* -*- mode: C; c-file-style: "gnu"; indent-tabs-mode: nil; -*- */

/*
 * Copyright (C) 2016 Red Hat Inc.
 * Copyright (C) 2017 Intel Corporation
 * Copyright (C) 2018,2019 DisplayLink (UK) Ltd.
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
 *     Jonas Ådahl <jadahl@gmail.com>
 *     Daniel Stone <daniels@collabora.com>
 */

/**
 * SECTION:meta-wayland-dma-buf
 * @title: MetaWaylandDmaBuf
 * @short_description: Handles passing DMA-BUFs in Wayland
 *
 * The MetaWaylandDmaBuf namespace contains several objects and functions to
 * handle DMA-BUF buffers that are passed through from clients in Wayland (e.g.
 * using the linux_dmabuf_unstable_v1 protocol).
 */

#include "config.h"

#include "wayland/meta-wayland-dma-buf.h"

#include <drm_fourcc.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include "backends/meta-backend-private.h"
#include "backends/meta-egl-ext.h"
#include "backends/meta-egl.h"
#include "cogl/cogl-egl.h"
#include "cogl/cogl.h"
#include "core/meta-anonymous-file.h"
#include "meta/meta-backend.h"
#include "meta/util.h"
#include "wayland/meta-wayland-buffer.h"
#include "wayland/meta-wayland-private.h"
#include "wayland/meta-wayland-surface.h"
#include "wayland/meta-wayland-versions.h"

#ifdef HAVE_NATIVE_BACKEND
#include <xf86drm.h>
#include "backends/native/meta-crtc-kms.h"
#include "backends/native/meta-kms-crtc.h"
#include "backends/native/meta-kms-device.h"
#include "backends/native/meta-kms-plane.h"
#include "backends/native/meta-drm-buffer-gbm.h"
#include "backends/native/meta-gpu-kms.h"
#include "backends/native/meta-renderer-native.h"
#endif

#include "linux-dmabuf-v1-server-protocol.h"

#ifndef DRM_FORMAT_MOD_INVALID
#define DRM_FORMAT_MOD_INVALID ((1ULL << 56) - 1)
#endif

#define META_WAYLAND_DMA_BUF_MAX_FDS 4

struct _MetaWaylandDmaBufBuffer
{
  GObject parent;

  int width;
  int height;
  uint32_t drm_format;
  uint64_t drm_modifier;
  bool is_y_inverted;
  int fds[META_WAYLAND_DMA_BUF_MAX_FDS];
  uint32_t offsets[META_WAYLAND_DMA_BUF_MAX_FDS];
  uint32_t strides[META_WAYLAND_DMA_BUF_MAX_FDS];

  /* The primary GPU couldn't import it for scanout or make it a
   * framebuffer. That doesn't change for the buffer (for example amdgpu
   * never makes framebuffers of dma-bufs another GPU allocated), so it
   * isn't tried again each frame. */
  gboolean scanout_failed;

  /* YUV buffers (NV12, P010): their planes, converted to an RGB texture
   * (the buffer's texture) each time the buffer is attached */
  CoglTexture *yuv_planes[2];
  CoglFramebuffer *yuv_framebuffer;
  CoglPipeline *yuv_pipeline;
  /* The RGB texture holds what was last attached (see
   * meta_wayland_dma_buf_buffer_ensure_rgb()) */
  gboolean yuv_converted;
  /* The coefficients (luma weights) and range the client gave
   * (wp_color_representation_v1), if any */
  gboolean has_yuv_conversion;
  float yuv_kr;
  float yuv_kb;
  gboolean yuv_full_range;
};

G_DEFINE_TYPE (MetaWaylandDmaBufBuffer, meta_wayland_dma_buf_buffer, G_TYPE_OBJECT);

static gboolean
is_first_plane_fd (MetaWaylandDmaBufBuffer *dma_buf,
                   int                      i)
{
  int j;

  for (j = 0; j < i; j++)
    {
      if (dma_buf->fds[j] == dma_buf->fds[i])
        return FALSE;
    }
  return TRUE;
}

gboolean
meta_wayland_dma_buf_import_sync_file (MetaWaylandDmaBufBuffer *dma_buf,
                                       int                      sync_fd)
{
  gboolean imported = FALSE;
  int i;

  for (i = 0; i < META_WAYLAND_DMA_BUF_MAX_FDS; i++)
    {
      struct dma_buf_import_sync_file import = {
        .flags = DMA_BUF_SYNC_WRITE,
        .fd = sync_fd,
      };

      if (dma_buf->fds[i] < 0 || !is_first_plane_fd (dma_buf, i))
        continue;

      if (ioctl (dma_buf->fds[i], DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &import) != 0)
        return FALSE;
      imported = TRUE;
    }

  return imported;
}

/* The fences of @dma_buf's buffers in a sync_file: those a reader has to
 * wait for (the writes) with DMA_BUF_SYNC_READ, those a writer has to wait
 * for (every use) with DMA_BUF_SYNC_WRITE; -1 if not possible */
int
meta_wayland_dma_buf_export_sync_file (MetaWaylandDmaBufBuffer *dma_buf,
                                       uint32_t                 flags)
{
  int merged_fd = -1;
  int i;

  for (i = 0; i < META_WAYLAND_DMA_BUF_MAX_FDS; i++)
    {
      struct dma_buf_export_sync_file export = {
        .flags = flags,
        .fd = -1,
      };

      if (dma_buf->fds[i] < 0 || !is_first_plane_fd (dma_buf, i))
        continue;

      if (ioctl (dma_buf->fds[i], DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &export) != 0)
        continue;

      if (merged_fd < 0)
        {
          merged_fd = export.fd;
        }
      else
        {
          struct sync_merge_data merge = { .name = "muffin", .fd2 = export.fd };

          if (ioctl (merged_fd, SYNC_IOC_MERGE, &merge) == 0)
            {
              close (merged_fd);
              merged_fd = merge.fence;
            }
          close (export.fd);
        }
    }

  return merged_fd;
}

/* Compatible with zwp_linux_dmabuf_feedback_v1.tranche_flags */
typedef enum _MetaWaylandDmaBufTrancheFlags
{
  META_WAYLAND_DMA_BUF_TRANCHE_FLAG_NONE = 0,
  META_WAYLAND_DMA_BUF_TRANCHE_FLAG_SCANOUT = 1,
} MetaWaylandDmaBufTrancheFlags;

typedef enum _MetaWaylandDmaBufTranchePriority
{
  META_WAYLAND_DMA_BUF_TRANCHE_PRIORITY_HIGH = 0,
  META_WAYLAND_DMA_BUF_TRANCHE_PRIORITY_DEFAULT = 10,
} MetaWaylandDmaBufTranchePriority;

typedef struct _MetaWaylandDmaBufFormat
{
  uint32_t drm_format;
  uint64_t drm_modifier;
  uint16_t table_index;
} MetaWaylandDmaBufFormat;

typedef struct _MetaWaylandDmaBufTranche
{
  MetaWaylandDmaBufTranchePriority priority;
  dev_t target_device_id;
  GArray *formats;
  MetaWaylandDmaBufTrancheFlags flags;
  uint64_t scanout_crtc_id;
} MetaWaylandDmaBufTranche;

typedef struct _MetaWaylandDmaBufFeedback
{
  dev_t main_device_id;
  GList *tranches;
} MetaWaylandDmaBufFeedback;

typedef struct _MetaWaylandDmaBufSurfaceFeedback
{
  MetaWaylandDmaBufManager *dma_buf_manager;
  MetaWaylandSurface *surface;
  MetaWaylandDmaBufFeedback *feedback;
  GList *resources;
  gulong scanout_candidate_changed_id;
} MetaWaylandDmaBufSurfaceFeedback;

struct _MetaWaylandDmaBufManager
{
  GObject parent;

  MetaWaylandCompositor *compositor;
  dev_t main_device_id;

  GArray *formats;
  MetaAnonymousFile *format_table_file;
  MetaWaylandDmaBufFeedback *default_feedback;
};

G_DEFINE_TYPE (MetaWaylandDmaBufManager, meta_wayland_dma_buf_manager,
               G_TYPE_OBJECT)

static GQuark quark_dma_buf_surface_feedback;

static gboolean
drm_format_is_yuv (uint32_t drm_format)
{
  return drm_format == DRM_FORMAT_NV12 || drm_format == DRM_FORMAT_P010;
}

/* The formats a YUV format's luma and chroma planes are sampled as */
static void
yuv_plane_formats (uint32_t  drm_format,
                   uint32_t *luma_format,
                   uint32_t *chroma_format)
{
  if (drm_format == DRM_FORMAT_P010)
    {
      *luma_format = DRM_FORMAT_R16;
      *chroma_format = DRM_FORMAT_GR1616;
    }
  else
    {
      *luma_format = DRM_FORMAT_R8;
      *chroma_format = DRM_FORMAT_GR88;
    }
}

static const char yuv_to_rgb_glsl[] =
  "uniform vec2 yuv_offsets;\n"   /* luma, chroma */
  "uniform vec2 yuv_scales;\n"    /* luma, chroma */
  "uniform mat3 yuv_to_rgb;\n";

static CoglSnippet *yuv_to_rgb_snippet;

static const char yuv_to_rgb_fragment[] =
  "float luma = texture2D (cogl_sampler0, cogl_tex_coord0_in.st).r;\n"
  "vec2 chroma = texture2D (cogl_sampler1, cogl_tex_coord1_in.st).rg;\n"
  "vec3 ycbcr = vec3 ((luma - yuv_offsets.x) * yuv_scales.x,\n"
  "                   (chroma - yuv_offsets.y) * yuv_scales.y);\n"
  "cogl_color_out = vec4 (clamp (yuv_to_rgb * ycbcr, 0.0, 1.0), 1.0);\n";

/* Sets the YCbCr to R'G'B' conversion: the matrix for the luma weights
 * of the coefficients (BT.601, BT.709 or BT.2020), and the range of the
 * encoding (limited or full), as sampled from 8 bit planes (NV12) or from
 * 10 bit values in the high bits of 16 bit planes (P010). */
static void
set_yuv_conversion (CoglPipeline *pipeline,
                    uint32_t      drm_format,
                    gboolean      full_range,
                    float         kr,
                    float         kb)
{
  float kg = 1.0f - kr - kb;
  float matrix[9];
  float unit, luma_offset, luma_scale, chroma_offset, chroma_scale;

  /* Column-major: R' G' B' from Y' Cb Cr (Cb and Cr centred on 0) */
  matrix[0] = 1.0f;
  matrix[1] = 1.0f;
  matrix[2] = 1.0f;
  matrix[3] = 0.0f;
  matrix[4] = -2.0f * kb * (1.0f - kb) / kg;
  matrix[5] = 2.0f * (1.0f - kb);
  matrix[6] = 2.0f * (1.0f - kr);
  matrix[7] = -2.0f * kr * (1.0f - kr) / kg;
  matrix[8] = 0.0f;

  if (drm_format == DRM_FORMAT_P010)
    {
      /* A 10 bit code value v is sampled as v * 64 / 65535 */
      unit = 64.0f / 65535.0f;
      if (full_range)
        {
          luma_offset = 0.0f;
          luma_scale = 1.0f / (1023.0f * unit);
          chroma_offset = 512.0f * unit;
          chroma_scale = 1.0f / (1023.0f * unit);
        }
      else
        {
          luma_offset = 64.0f * unit;
          luma_scale = 1.0f / (876.0f * unit);
          chroma_offset = 512.0f * unit;
          chroma_scale = 1.0f / (896.0f * unit);
        }
    }
  else
    {
      unit = 1.0f / 255.0f;
      if (full_range)
        {
          luma_offset = 0.0f;
          luma_scale = 1.0f;
          chroma_offset = 128.0f * unit;
          chroma_scale = 1.0f;
        }
      else
        {
          luma_offset = 16.0f * unit;
          luma_scale = 1.0f / (219.0f * unit);
          chroma_offset = 128.0f * unit;
          chroma_scale = 1.0f / (224.0f * unit);
        }
    }

  cogl_pipeline_set_uniform_float (pipeline,
                                   cogl_pipeline_get_uniform_location (pipeline, "yuv_offsets"),
                                   2, 1,
                                   (float[]) { luma_offset, chroma_offset });
  cogl_pipeline_set_uniform_float (pipeline,
                                   cogl_pipeline_get_uniform_location (pipeline, "yuv_scales"),
                                   2, 1,
                                   (float[]) { luma_scale, chroma_scale });
  cogl_pipeline_set_uniform_matrix (pipeline,
                                    cogl_pipeline_get_uniform_location (pipeline, "yuv_to_rgb"),
                                    3, 1, FALSE, matrix);
}

/* Imports the planes of a YUV buffer, and sets up its conversion to an RGB
 * texture: NV12 to 8 bits per channel, P010 to half floats, keeping its
 * 10 bits. The RGB texture holds the video's own encoding (gamma, PQ or
 * HLG), which the surface's color state then describes as for any RGB
 * buffer. */
/* Whether the half-float conversion target can be the opaque XBGR format,
 * which only Cogl's GL driver allocates */
static gboolean
yuv_target_can_be_opaque_fp16 (CoglContext *cogl_context)
{
  CoglRenderer *renderer = cogl_display_get_renderer (cogl_context_get_display (cogl_context));
  CoglDriver driver = cogl_renderer_get_driver (renderer);

  return driver == COGL_DRIVER_GL || driver == COGL_DRIVER_GL3;
}

static gboolean
realize_yuv_texture (MetaWaylandBuffer  *buffer,
                     GError            **error)
{
  MetaBackend *backend = meta_get_backend ();
  MetaEgl *egl = meta_backend_get_egl (backend);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context = clutter_backend_get_cogl_context (clutter_backend);
  EGLDisplay egl_display = cogl_egl_context_get_egl_display (cogl_context);
  MetaWaylandDmaBufBuffer *dma_buf = buffer->dma_buf.dma_buf;
  uint32_t plane_formats[2];
  CoglTexture2D *rgb_texture;
  CoglOffscreen *offscreen;
  int i;

  if (dma_buf->fds[0] < 0 || dma_buf->fds[1] < 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "A %s buffer needs two planes",
                   dma_buf->drm_format == DRM_FORMAT_P010 ? "P010" : "NV12");
      return FALSE;
    }

  yuv_plane_formats (dma_buf->drm_format, &plane_formats[0], &plane_formats[1]);

  for (i = 0; i < 2; i++)
    {
      /* 4:2:0: the chroma plane has half the luma plane's size */
      int width = i == 0 ? dma_buf->width : (dma_buf->width + 1) / 2;
      int height = i == 0 ? dma_buf->height : (dma_buf->height + 1) / 2;
      uint64_t modifier = dma_buf->drm_modifier;
      EGLImageKHR egl_image;
      CoglTexture2D *plane;

      egl_image = meta_egl_create_dmabuf_image (egl, egl_display,
                                                width, height,
                                                plane_formats[i],
                                                1,
                                                &dma_buf->fds[i],
                                                &dma_buf->strides[i],
                                                &dma_buf->offsets[i],
                                                &modifier,
                                                error);
      if (egl_image == EGL_NO_IMAGE_KHR)
        return FALSE;

      /* The Cogl format only says how many channels are sampled; EGL reads
       * the memory as the plane's DRM format (8 or 16 bits) */
      plane = cogl_egl_texture_2d_new_from_image (cogl_context,
                                                  width, height,
                                                  COGL_PIXEL_FORMAT_RG_88,
                                                  egl_image,
                                                  COGL_EGL_IMAGE_FLAG_NO_GET_DATA,
                                                  error);
      meta_egl_destroy_image (egl, egl_display, egl_image, NULL);
      if (!plane)
        return FALSE;

      dma_buf->yuv_planes[i] = COGL_TEXTURE (plane);
    }

  rgb_texture =
    cogl_texture_2d_new_with_format (cogl_context,
                                     dma_buf->width, dma_buf->height,
                                     dma_buf->drm_format == DRM_FORMAT_P010 ?
                                     (yuv_target_can_be_opaque_fp16 (cogl_context) ?
                                      COGL_PIXEL_FORMAT_XBGR_FP_16161616 :
                                      COGL_PIXEL_FORMAT_RGBA_FP_16161616_PRE) :
                                     COGL_PIXEL_FORMAT_RGBA_8888_PRE);
  /* Video is opaque (an opaque half-float format keeps P010's depth:
   * Cogl makes an opaque texture of one with alpha 8-bit RGB). Only GL has
   * the opaque one: on GLES a P010 target stays RGBA, and composited. */
  if (dma_buf->drm_format != DRM_FORMAT_P010 ||
      yuv_target_can_be_opaque_fp16 (cogl_context))
    cogl_texture_set_components (COGL_TEXTURE (rgb_texture),
                                 COGL_TEXTURE_COMPONENTS_RGB);
  if (!cogl_texture_allocate (COGL_TEXTURE (rgb_texture), error))
    {
      cogl_object_unref (rgb_texture);
      return FALSE;
    }

  offscreen = cogl_offscreen_new_with_texture (COGL_TEXTURE (rgb_texture));
  if (!cogl_framebuffer_allocate (COGL_FRAMEBUFFER (offscreen), error))
    {
      cogl_object_unref (offscreen);
      cogl_object_unref (rgb_texture);
      return FALSE;
    }
  cogl_framebuffer_orthographic (COGL_FRAMEBUFFER (offscreen),
                                 0, 0, dma_buf->width, dma_buf->height,
                                 -1.0, 1.0);

  dma_buf->yuv_pipeline = cogl_pipeline_new (cogl_context);
  for (i = 0; i < 2; i++)
    {
      cogl_pipeline_set_layer_texture (dma_buf->yuv_pipeline, i,
                                       dma_buf->yuv_planes[i]);
      cogl_pipeline_set_layer_filters (dma_buf->yuv_pipeline, i,
                                       COGL_PIPELINE_FILTER_LINEAR,
                                       COGL_PIPELINE_FILTER_LINEAR);
      cogl_pipeline_set_layer_wrap_mode (dma_buf->yuv_pipeline, i,
                                         COGL_PIPELINE_WRAP_MODE_CLAMP_TO_EDGE);
    }
  /* One snippet for all of them: Cogl caches programs by snippet, and a
   * video player's every buffer would compile its own */
  if (!yuv_to_rgb_snippet)
    {
      yuv_to_rgb_snippet = cogl_snippet_new (COGL_SNIPPET_HOOK_FRAGMENT,
                                             yuv_to_rgb_glsl, NULL);
      cogl_snippet_set_replace (yuv_to_rgb_snippet, yuv_to_rgb_fragment);
    }
  cogl_pipeline_add_snippet (dma_buf->yuv_pipeline, yuv_to_rgb_snippet);
  cogl_pipeline_set_blend (dma_buf->yuv_pipeline, "RGBA = ADD (SRC_COLOR, 0)",
                           NULL);

  dma_buf->yuv_framebuffer = COGL_FRAMEBUFFER (offscreen);
  buffer->dma_buf.texture = COGL_TEXTURE (rgb_texture);
  buffer->is_y_inverted = dma_buf->is_y_inverted;

  return TRUE;
}

/* Converts what the client drew into the YUV buffer's planes to its RGB
 * texture (see meta_wayland_dma_buf_buffer_ensure_rgb()) */
static void
convert_yuv_texture (MetaWaylandBuffer *buffer)
{
  MetaWaylandDmaBufBuffer *dma_buf = buffer->dma_buf.dma_buf;
  /* Unless the client says otherwise: BT.709 for 8 bit video, BT.2020 for
   * 10 bit (HDR) video, limited range, as video usually is */
  gboolean is_p010 = dma_buf->drm_format == DRM_FORMAT_P010;
  float kr = is_p010 ? 0.2627f : 0.2126f;
  float kb = is_p010 ? 0.0593f : 0.0722f;
  gboolean full_range = FALSE;
  const float coords[8] = { 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f };

  if (dma_buf->has_yuv_conversion)
    {
      kr = dma_buf->yuv_kr;
      kb = dma_buf->yuv_kb;
      full_range = dma_buf->yuv_full_range;
    }

  set_yuv_conversion (dma_buf->yuv_pipeline, dma_buf->drm_format,
                      full_range, kr, kb);
  cogl_framebuffer_draw_multitextured_rectangle (dma_buf->yuv_framebuffer,
                                                 dma_buf->yuv_pipeline,
                                                 0, 0,
                                                 dma_buf->width,
                                                 dma_buf->height,
                                                 coords, 8);
}

/**
 * meta_wayland_dma_buf_buffer_ensure_rgb:
 *
 * For a YCbCr buffer: converts what was last attached to its RGB texture,
 * the one composited, unless that was done already. Called when the
 * surface is about to be painted.
 */
void
meta_wayland_dma_buf_buffer_ensure_rgb (MetaWaylandBuffer *buffer)
{
  MetaWaylandDmaBufBuffer *dma_buf = meta_wayland_dma_buf_from_buffer (buffer);

  if (!dma_buf || !dma_buf->yuv_pipeline || dma_buf->yuv_converted)
    return;

  convert_yuv_texture (buffer);
  dma_buf->yuv_converted = TRUE;
}

gboolean
meta_wayland_dma_buf_buffer_is_yuv (MetaWaylandBuffer *buffer)
{
  MetaWaylandDmaBufBuffer *dma_buf = meta_wayland_dma_buf_from_buffer (buffer);

  return dma_buf && drm_format_is_yuv (dma_buf->drm_format);
}

/* The coefficients (luma weights kr and kb) and range to convert a YUV
 * buffer with the next time it's attached; with has_conversion FALSE, the
 * defaults for its format */
void
meta_wayland_dma_buf_buffer_set_yuv_conversion (MetaWaylandBuffer *buffer,
                                                gboolean           has_conversion,
                                                float              kr,
                                                float              kb,
                                                gboolean           full_range)
{
  MetaWaylandDmaBufBuffer *dma_buf = meta_wayland_dma_buf_from_buffer (buffer);

  if (!dma_buf)
    return;

  dma_buf->has_yuv_conversion = has_conversion;
  dma_buf->yuv_kr = kr;
  dma_buf->yuv_kb = kb;
  dma_buf->yuv_full_range = full_range;
}

static gboolean
meta_wayland_dma_buf_realize_texture (MetaWaylandBuffer  *buffer,
                                      GError            **error)
{
  MetaBackend *backend = meta_get_backend ();
  MetaEgl *egl = meta_backend_get_egl (backend);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context = clutter_backend_get_cogl_context (clutter_backend);
  EGLDisplay egl_display = cogl_egl_context_get_egl_display (cogl_context);
  MetaWaylandDmaBufBuffer *dma_buf = buffer->dma_buf.dma_buf;
  uint32_t n_planes;
  uint64_t modifiers[META_WAYLAND_DMA_BUF_MAX_FDS];
  CoglPixelFormat cogl_format;
  EGLImageKHR egl_image;
  CoglEglImageFlags flags;
  CoglTexture2D *texture;

  if (buffer->dma_buf.texture)
    return TRUE;

  if (drm_format_is_yuv (dma_buf->drm_format))
    return realize_yuv_texture (buffer, error);

  switch (dma_buf->drm_format)
    {
    /*
     * NOTE: The cogl_format here is only used for texture color channel
     * swizzling as compared to COGL_PIXEL_FORMAT_ARGB. It is *not* used
     * for accessing the buffer memory. EGL will access the buffer
     * memory according to the DRM fourcc code. Cogl will not mmap
     * and access the buffer memory at all.
     */
    case DRM_FORMAT_XRGB8888:
      cogl_format = COGL_PIXEL_FORMAT_RGB_888;
      break;
    case DRM_FORMAT_XBGR8888:
      cogl_format = COGL_PIXEL_FORMAT_BGR_888;
      break;
    case DRM_FORMAT_ARGB8888:
      cogl_format = COGL_PIXEL_FORMAT_ARGB_8888_PRE;
      break;
    case DRM_FORMAT_XRGB2101010:
      cogl_format = COGL_PIXEL_FORMAT_XRGB_2101010;
      break;
    case DRM_FORMAT_ABGR8888:
      cogl_format = COGL_PIXEL_FORMAT_ABGR_8888_PRE;
      break;
    case DRM_FORMAT_ARGB2101010:
      cogl_format = COGL_PIXEL_FORMAT_ARGB_2101010_PRE;
      break;
    case DRM_FORMAT_XBGR2101010:
      cogl_format = COGL_PIXEL_FORMAT_XBGR_2101010;
      break;
    case DRM_FORMAT_ABGR2101010:
      cogl_format = COGL_PIXEL_FORMAT_ABGR_2101010_PRE;
      break;
    case DRM_FORMAT_RGB565:
      cogl_format = COGL_PIXEL_FORMAT_RGB_565;
      break;
    case DRM_FORMAT_XBGR16161616F:
      cogl_format = COGL_PIXEL_FORMAT_XBGR_FP_16161616;
      break;
    case DRM_FORMAT_ABGR16161616F:
      cogl_format = COGL_PIXEL_FORMAT_ABGR_FP_16161616_PRE;
      break;
    case DRM_FORMAT_XRGB16161616F:
      cogl_format = COGL_PIXEL_FORMAT_XRGB_FP_16161616;
      break;
    case DRM_FORMAT_ARGB16161616F:
      cogl_format = COGL_PIXEL_FORMAT_ARGB_FP_16161616_PRE;
      break;
    default:
      g_set_error (error, G_IO_ERROR,
                   G_IO_ERROR_FAILED,
                   "Unsupported buffer format %d", dma_buf->drm_format);
      return FALSE;
    }

  for (n_planes = 0; n_planes < META_WAYLAND_DMA_BUF_MAX_FDS; n_planes++)
    {
      if (dma_buf->fds[n_planes] < 0)
        break;

      modifiers[n_planes] = dma_buf->drm_modifier;
    }

  egl_image = meta_egl_create_dmabuf_image (egl,
                                            egl_display,
                                            dma_buf->width,
                                            dma_buf->height,
                                            dma_buf->drm_format,
                                            n_planes,
                                            dma_buf->fds,
                                            dma_buf->strides,
                                            dma_buf->offsets,
                                            modifiers,
                                            error);
  if (egl_image == EGL_NO_IMAGE_KHR)
    return FALSE;

  flags = COGL_EGL_IMAGE_FLAG_NO_GET_DATA;
  texture = cogl_egl_texture_2d_new_from_image (cogl_context,
                                                dma_buf->width,
                                                dma_buf->height,
                                                cogl_format,
                                                egl_image,
                                                flags,
                                                error);

  meta_egl_destroy_image (egl, egl_display, egl_image, NULL);

  if (!texture)
    return FALSE;

  buffer->dma_buf.texture = COGL_TEXTURE (texture);
  buffer->is_y_inverted = dma_buf->is_y_inverted;

  return TRUE;
}

gboolean
meta_wayland_dma_buf_buffer_attach (MetaWaylandBuffer  *buffer,
                                    CoglTexture       **texture,
                                    GError            **error)
{
  if (!meta_wayland_dma_buf_realize_texture (buffer, error))
    return FALSE;

  /* The client may have drawn into it again since it was last attached:
   * converted again once shown composited, not before (a buffer scanned
   * out is converted by the plane) */
  buffer->dma_buf.dma_buf->yuv_converted = FALSE;

  cogl_clear_object (texture);
  *texture = cogl_object_ref (buffer->dma_buf.texture);
  return TRUE;
}

#ifdef HAVE_NATIVE_BACKEND
/*
 * Alpha formats can be scanned out on the primary plane as their opaque
 * twins (identical memory layout, and there is nothing to blend against
 * below the bottom-most plane). Since our onscreen framebuffers are always
 * opaque and legacy page flips refuse to change the framebuffer format,
 * client buffers with alpha are handed to KMS under the substitute fourcc.
 */
static uint32_t
drm_format_to_opaque_substitute (uint32_t drm_format)
{
  switch (drm_format)
    {
    case DRM_FORMAT_ARGB8888:
      return DRM_FORMAT_XRGB8888;
    case DRM_FORMAT_ABGR8888:
      return DRM_FORMAT_XBGR8888;
    case DRM_FORMAT_ARGB2101010:
      return DRM_FORMAT_XRGB2101010;
    case DRM_FORMAT_ABGR2101010:
      return DRM_FORMAT_XBGR2101010;
    case DRM_FORMAT_ARGB16161616F:
      return DRM_FORMAT_XRGB16161616F;
    case DRM_FORMAT_ABGR16161616F:
      return DRM_FORMAT_XBGR16161616F;
    default:
      return DRM_FORMAT_INVALID;
    }
}

/* The fourcc KMS will see for a client buffer of this format. */
static uint32_t
drm_format_to_scanout_format (uint32_t drm_format)
{
  uint32_t opaque_format = drm_format_to_opaque_substitute (drm_format);

  return opaque_format != DRM_FORMAT_INVALID ? opaque_format : drm_format;
}

/*
 * Whether @drm_format is a YCbCr one. Scanned out, the plane converts it to
 * R'G'B', with the conversion composited buffers get (the coefficients and
 * range the client gave with wp_color_representation_v1) only where its
 * color pipeline lets us choose it (see get_scanout_yuv_matrix()); the
 * others are composited.
 */
static gboolean
is_yuv_format (uint32_t drm_format)
{
  switch (drm_format)
    {
    case DRM_FORMAT_NV12:
    case DRM_FORMAT_NV21:
    case DRM_FORMAT_NV16:
    case DRM_FORMAT_NV61:
    case DRM_FORMAT_NV24:
    case DRM_FORMAT_NV42:
    case DRM_FORMAT_P010:
    case DRM_FORMAT_P012:
    case DRM_FORMAT_P016:
    case DRM_FORMAT_P210:
    case DRM_FORMAT_YUV420:
    case DRM_FORMAT_YVU420:
    case DRM_FORMAT_YUV422:
    case DRM_FORMAT_YVU422:
    case DRM_FORMAT_YUV444:
    case DRM_FORMAT_YVU444:
    case DRM_FORMAT_YUYV:
    case DRM_FORMAT_YVYU:
    case DRM_FORMAT_UYVY:
    case DRM_FORMAT_VYUY:
    case DRM_FORMAT_AYUV:
    case DRM_FORMAT_XYUV8888:
    case DRM_FORMAT_Y210:
    case DRM_FORMAT_Y212:
    case DRM_FORMAT_Y216:
    case DRM_FORMAT_Y410:
    case DRM_FORMAT_Y412:
    case DRM_FORMAT_Y416:
    case DRM_FORMAT_XVYU2101010:
    case DRM_FORMAT_XVYU12_16161616:
    case DRM_FORMAT_XVYU16161616:
      return TRUE;
    default:
      return FALSE;
    }
}

/*
 * The conversion a YCbCr buffer gets composited (see convert_yuv_texture()),
 * as the plane's: NV12 and P010, the YCbCr formats we import, with
 * coefficients KMS has a matrix for. META_KMS_YUV_MATRIX_NONE otherwise.
 */
static MetaKmsYuvMatrix
get_scanout_yuv_matrix (MetaWaylandDmaBufBuffer *dma_buf)
{
  gboolean is_p010 = dma_buf->drm_format == DRM_FORMAT_P010;
  float kr = is_p010 ? 0.2627f : 0.2126f;
  gboolean full_range = FALSE;

  if (dma_buf->drm_format != DRM_FORMAT_NV12 && !is_p010)
    return META_KMS_YUV_MATRIX_NONE;

  if (dma_buf->has_yuv_conversion)
    {
      kr = dma_buf->yuv_kr;
      full_range = dma_buf->yuv_full_range;
    }

  if (fabsf (kr - 0.299f) < 0.001f)
    return full_range ? META_KMS_YUV_MATRIX_BT601_FULL :
                        META_KMS_YUV_MATRIX_BT601_LIMITED;
  else if (fabsf (kr - 0.2126f) < 0.001f)
    return full_range ? META_KMS_YUV_MATRIX_BT709_FULL :
                        META_KMS_YUV_MATRIX_BT709_LIMITED;
  else if (fabsf (kr - 0.2627f) < 0.001f)
    return full_range ? META_KMS_YUV_MATRIX_BT2020_FULL :
                        META_KMS_YUV_MATRIX_BT2020_LIMITED;

  return META_KMS_YUV_MATRIX_NONE;
}

/* The plane a scanout flip on @crtc uses, if atomic commits can set its
 * color pipeline for each buffer */
static MetaKmsPlane *
get_atomic_primary_plane (MetaCrtc *crtc)
{
  MetaKmsCrtc *kms_crtc = meta_crtc_kms_get_kms_crtc (crtc);
  MetaKmsDevice *device = meta_kms_crtc_get_device (kms_crtc);

  if (!meta_kms_device_uses_atomic_mode_setting (device) ||
      !meta_kms_crtc_can_take_plane_pipeline (kms_crtc))
    return NULL;

  return meta_kms_device_get_primary_plane_for (device, kms_crtc);
}

static struct gbm_bo *
import_scanout_gbm_bo (MetaWaylandDmaBufBuffer *dma_buf,
                       MetaGpuKms              *gpu_kms,
                       int                      n_planes,
                       uint32_t                 drm_format,
                       gboolean                *use_modifier)
{
  struct gbm_device *gbm_device;

  gbm_device = meta_gbm_device_from_gpu (gpu_kms);
  if (!gbm_device)
    return NULL;

  if (dma_buf->drm_modifier != DRM_FORMAT_MOD_INVALID ||
      n_planes > 1 ||
      dma_buf->offsets[0] > 0)
    {
      struct gbm_import_fd_modifier_data import_with_modifier;

      import_with_modifier = (struct gbm_import_fd_modifier_data) {
        .width = dma_buf->width,
        .height = dma_buf->height,
        .format = drm_format,
        .num_fds = n_planes,
        .modifier = dma_buf->drm_modifier,
      };
      memcpy (import_with_modifier.fds,
              dma_buf->fds,
              sizeof (dma_buf->fds));
      memcpy (import_with_modifier.strides,
              dma_buf->strides,
              sizeof (import_with_modifier.strides));
      memcpy (import_with_modifier.offsets,
              dma_buf->offsets,
              sizeof (import_with_modifier.offsets));

      *use_modifier = TRUE;
      return gbm_bo_import (gbm_device, GBM_BO_IMPORT_FD_MODIFIER,
                            &import_with_modifier,
                            GBM_BO_USE_SCANOUT);
    }
  else
    {
      struct gbm_import_fd_data import_legacy;

      import_legacy = (struct gbm_import_fd_data) {
        .width = dma_buf->width,
        .height = dma_buf->height,
        .format = drm_format,
        .stride = dma_buf->strides[0],
        .fd = dma_buf->fds[0],
      };

      *use_modifier = FALSE;
      return gbm_bo_import (gbm_device, GBM_BO_IMPORT_FD,
                            &import_legacy,
                            GBM_BO_USE_SCANOUT);
    }
}
#endif

CoglScanout *
meta_wayland_dma_buf_try_acquire_scanout (MetaWaylandDmaBufBuffer *dma_buf,
                                          CoglOnscreen            *onscreen)
{
  #ifdef HAVE_NATIVE_BACKEND
  MetaBackend *backend = meta_get_backend ();
  MetaRenderer *renderer = meta_backend_get_renderer (backend);
  MetaRendererNative *renderer_native = META_RENDERER_NATIVE (renderer);
  MetaGpuKms *gpu_kms;
  int n_planes;
  uint32_t drm_format;
  uint64_t drm_modifier;
  uint32_t stride;
  struct gbm_bo *gbm_bo;
  gboolean use_modifier;
  g_autoptr (GError) error = NULL;
  MetaDrmBufferGbm *fb;
  MetaKmsYuvMatrix yuv_matrix = META_KMS_YUV_MATRIX_NONE;

  for (n_planes = 0; n_planes < META_WAYLAND_DMA_BUF_MAX_FDS; n_planes++)
    {
      if (dma_buf->fds[n_planes] < 0)
        break;
    }

  if (dma_buf->scanout_failed)
    return NULL;

  /* Converted by the plane as it would be composited, or composited */
  if (is_yuv_format (dma_buf->drm_format))
    {
      MetaCrtc *crtc = meta_onscreen_native_get_crtc (onscreen);
      MetaKmsPlane *plane = crtc ? get_atomic_primary_plane (crtc) : NULL;

      yuv_matrix = get_scanout_yuv_matrix (dma_buf);
      if (!plane || !meta_kms_plane_supports_yuv_matrix (plane, yuv_matrix))
        return NULL;
    }

  drm_format = drm_format_to_scanout_format (dma_buf->drm_format);
  drm_modifier = dma_buf->drm_modifier;
  stride = dma_buf->strides[0];
  if (!meta_onscreen_native_is_buffer_scanout_compatible (onscreen,
    dma_buf->width,
    dma_buf->height,
    drm_format,
    drm_modifier,
    stride))
    return NULL;

  gpu_kms = meta_renderer_native_get_primary_gpu (renderer_native);
  gbm_bo = import_scanout_gbm_bo (dma_buf, gpu_kms, n_planes, drm_format,
                                  &use_modifier);
  if (!gbm_bo)
    {
      g_debug ("Failed to import scanout gbm_bo: %s", g_strerror (errno));
      dma_buf->scanout_failed = TRUE;
      return NULL;
    }

  fb = meta_drm_buffer_gbm_new_take (gpu_kms, gbm_bo,
                                     use_modifier,
                                     &error);
  if (!fb)
    {
      g_debug ("Failed to create scanout buffer: %s", error->message);
      dma_buf->scanout_failed = TRUE;
      gbm_bo_destroy (gbm_bo);
      return NULL;
  }

  meta_drm_buffer_set_yuv_matrix (META_DRM_BUFFER (fb), yuv_matrix);

  return COGL_SCANOUT (fb);
#else
  return NULL;
#endif
}

static void
buffer_params_add (struct wl_client   *client,
                   struct wl_resource *resource,
                   int32_t             fd,
                   uint32_t            plane_idx,
                   uint32_t            offset,
                   uint32_t            stride,
                   uint32_t            drm_modifier_hi,
                   uint32_t            drm_modifier_lo)
{
  MetaWaylandDmaBufBuffer *dma_buf;
  uint64_t drm_modifier;

  drm_modifier = ((uint64_t) drm_modifier_hi) << 32;
  drm_modifier |= ((uint64_t) drm_modifier_lo) & 0xffffffff;

  dma_buf = wl_resource_get_user_data (resource);
  if (!dma_buf)
    {
      wl_resource_post_error (resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                              "params already used");
      return;
    }

  if (plane_idx >= META_WAYLAND_DMA_BUF_MAX_FDS)
    {
      wl_resource_post_error (resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                              "out-of-bounds plane index %d",
                              plane_idx);
      return;
    }

  if (dma_buf->fds[plane_idx] != -1)
    {
      wl_resource_post_error (resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                              "plane index %d already set",
                              plane_idx);
      return;
    }

  if (dma_buf->drm_modifier != DRM_FORMAT_MOD_INVALID &&
      dma_buf->drm_modifier != drm_modifier)
    {
      wl_resource_post_error (resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                              "mismatching modifier between planes");
      return;
    }

  dma_buf->drm_modifier = drm_modifier;
  dma_buf->fds[plane_idx] = fd;
  dma_buf->offsets[plane_idx] = offset;
  dma_buf->strides[plane_idx] = stride;
}

static void
buffer_params_destroy (struct wl_client   *client,
                       struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
buffer_params_destructor (struct wl_resource *resource)
{
  MetaWaylandDmaBufBuffer *dma_buf;

  /* The user-data for our MetaWaylandBuffer is only valid in between adding
   * FDs and creating the buffer; once it is created, we free it out into
   * the wild, where the ref is considered transferred to the wl_buffer. */
  dma_buf = wl_resource_get_user_data (resource);
  if (dma_buf)
    g_object_unref (dma_buf);
}

static void
buffer_destroy (struct wl_client   *client,
                struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static const struct wl_buffer_interface dma_buf_buffer_impl =
{
  buffer_destroy,
};

/**
 * meta_wayland_dma_buf_from_buffer:
 * @buffer: A #MetaWaylandBuffer object
 *
 * Fetches the associated #MetaWaylandDmaBufBuffer from the wayland buffer.
 * This does not *create* a new object, as this happens in the create_params
 * request of linux_dmabuf_unstable_v1.
 *
 * Returns: (transfer none): The corresponding #MetaWaylandDmaBufBuffer (or
 * %NULL if it wasn't a dma_buf-based wayland buffer)
 */
MetaWaylandDmaBufBuffer *
meta_wayland_dma_buf_from_buffer (MetaWaylandBuffer *buffer)
{
  if (!buffer->resource)
    return NULL;

  if (wl_resource_instance_of (buffer->resource, &wl_buffer_interface,
                               &dma_buf_buffer_impl))
    return wl_resource_get_user_data (buffer->resource);

  return NULL;
}

static void
buffer_params_create_common (struct wl_client   *client,
                             struct wl_resource *params_resource,
                             uint32_t            buffer_id,
                             int32_t             width,
                             int32_t             height,
                             uint32_t            drm_format,
                             uint32_t            flags)
{
  MetaWaylandDmaBufBuffer *dma_buf;
  MetaWaylandBuffer *buffer;
  struct wl_resource *buffer_resource;
  GError *error = NULL;

  dma_buf = wl_resource_get_user_data (params_resource);
  if (!dma_buf)
    {
      wl_resource_post_error (params_resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                              "params already used");
      return;
    }

  /* Calling the 'create' method is the point of no return: after that point,
   * the params object cannot be used. This method must either transfer the
   * ownership of the MetaWaylandDmaBufBuffer to a MetaWaylandBuffer, or
   * destroy it. */
  wl_resource_set_user_data (params_resource, NULL);

  if (dma_buf->fds[0] == -1)
    {
      wl_resource_post_error (params_resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                              "no planes added to params");
      g_object_unref (dma_buf);
      return;
    }

  if ((dma_buf->fds[3] >= 0 || dma_buf->fds[2] >= 0) &&
      (dma_buf->fds[2] == -1 || dma_buf->fds[1] == -1))
    {
      wl_resource_post_error (params_resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                              "gap in planes added to params");
      g_object_unref (dma_buf);
      return;
    }

  dma_buf->width = width;
  dma_buf->height = height;
  dma_buf->drm_format = drm_format;
  dma_buf->is_y_inverted = !(flags & ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT);

  if (flags & ~ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT)
    {
      wl_resource_post_error (params_resource,
                              ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                              "unknown flags 0x%x supplied", flags);
      g_object_unref (dma_buf);
      return;
    }

  /* Create a new MetaWaylandBuffer wrapping our dmabuf, and immediately try
   * to realize it, so we can give the client success/fail feedback for the
   * import. */
  buffer_resource =
    wl_resource_create (client, &wl_buffer_interface, 1, buffer_id);
  wl_resource_set_implementation (buffer_resource, &dma_buf_buffer_impl,
                                  dma_buf, NULL);
  buffer = meta_wayland_buffer_from_resource (buffer_resource);

  meta_wayland_buffer_realize (buffer);
  if (!meta_wayland_dma_buf_realize_texture (buffer, &error))
    {
      if (buffer_id == 0)
        {
          zwp_linux_buffer_params_v1_send_failed (params_resource);
        }
      else
        {
          wl_resource_post_error (params_resource,
                                  ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                                  "failed to import supplied dmabufs: %s",
                                  error ? error->message : "unknown error");
        }

        /* will unref the MetaWaylandBuffer */
        wl_resource_destroy (buffer->resource);
        return;
    }

    /* If buffer_id is 0, we are using the non-immediate interface, so
     * need to send a success event with our buffer. */
    if (buffer_id == 0)
      zwp_linux_buffer_params_v1_send_created (params_resource,
                                               buffer->resource);
}

static void
buffer_params_create (struct wl_client   *client,
                      struct wl_resource *params_resource,
                      int32_t             width,
                      int32_t             height,
                      uint32_t            format,
                      uint32_t            flags)
{
  buffer_params_create_common (client, params_resource, 0, width, height,
                               format, flags);
}

static void
buffer_params_create_immed (struct wl_client   *client,
                            struct wl_resource *params_resource,
                            uint32_t            buffer_id,
                            int32_t             width,
                            int32_t             height,
                            uint32_t            format,
                            uint32_t            flags)
{
  buffer_params_create_common (client, params_resource, buffer_id, width,
                               height, format, flags);
}

static const struct zwp_linux_buffer_params_v1_interface buffer_params_implementation =
{
  buffer_params_destroy,
  buffer_params_add,
  buffer_params_create,
  buffer_params_create_immed,
};

static void
dma_buf_handle_destroy (struct wl_client   *client,
                        struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
dma_buf_handle_create_buffer_params (struct wl_client   *client,
                                     struct wl_resource *dma_buf_resource,
                                     uint32_t            params_id)
{
  struct wl_resource *params_resource;
  MetaWaylandDmaBufBuffer *dma_buf;

  dma_buf = g_object_new (META_TYPE_WAYLAND_DMA_BUF_BUFFER, NULL);

  params_resource =
    wl_resource_create (client,
                        &zwp_linux_buffer_params_v1_interface,
                        wl_resource_get_version (dma_buf_resource),
                        params_id);
  wl_resource_set_implementation (params_resource,
                                  &buffer_params_implementation,
                                  dma_buf,
                                  buffer_params_destructor);
}

static gint
compare_tranches (gconstpointer a,
                  gconstpointer b)
{
  const MetaWaylandDmaBufTranche *tranche_a = a;
  const MetaWaylandDmaBufTranche *tranche_b = b;

  if (tranche_a->priority > tranche_b->priority)
    return 1;
  if (tranche_a->priority < tranche_b->priority)
    return -1;
  else
    return 0;
}

static MetaWaylandDmaBufTranche *
meta_wayland_dma_buf_tranche_new (dev_t                             device_id,
                                  GArray                           *formats,
                                  MetaWaylandDmaBufTranchePriority  priority,
                                  uint64_t                          scanout_crtc_id)
{
  MetaWaylandDmaBufTranche *tranche;

  tranche = g_new0 (MetaWaylandDmaBufTranche, 1);
  tranche->target_device_id = device_id;
  tranche->formats = g_array_copy (formats);
  tranche->priority = priority;
  tranche->scanout_crtc_id = scanout_crtc_id;

  /* The CRTC id and the protocol flag state the same fact, one internally and
   * one on the wire. Deriving the flag here is what stops a copy from keeping
   * one and losing the other. */
  tranche->flags = scanout_crtc_id ? META_WAYLAND_DMA_BUF_TRANCHE_FLAG_SCANOUT
                                   : META_WAYLAND_DMA_BUF_TRANCHE_FLAG_NONE;

  return tranche;
}

static void
meta_wayland_dma_buf_tranche_free (MetaWaylandDmaBufTranche *tranche)
{
  g_clear_pointer (&tranche->formats, g_array_unref);
  g_free (tranche);
}

static MetaWaylandDmaBufTranche *
meta_wayland_dma_buf_tranche_copy (MetaWaylandDmaBufTranche *tranche)
{
  return meta_wayland_dma_buf_tranche_new (tranche->target_device_id,
                                           tranche->formats,
                                           tranche->priority,
                                           tranche->scanout_crtc_id);
}

static void
meta_wayland_dma_buf_tranche_send (MetaWaylandDmaBufTranche *tranche,
                                   struct wl_resource       *resource)
{
  struct wl_array target_device_buf;
  dev_t *device_id_ptr;
  struct wl_array formats_array;
  unsigned int i;

  wl_array_init (&target_device_buf);
  device_id_ptr = wl_array_add (&target_device_buf, sizeof (*device_id_ptr));
  *device_id_ptr = tranche->target_device_id;
  zwp_linux_dmabuf_feedback_v1_send_tranche_target_device (resource,
                                                           &target_device_buf);
  wl_array_release (&target_device_buf);
  zwp_linux_dmabuf_feedback_v1_send_tranche_flags (resource, tranche->flags);

  wl_array_init (&formats_array);
  for (i = 0; i < tranche->formats->len; i++)
    {
      MetaWaylandDmaBufFormat *format =
        &g_array_index (tranche->formats, MetaWaylandDmaBufFormat, i);
      uint16_t *format_index_ptr;

      format_index_ptr = wl_array_add (&formats_array,
                                       sizeof (*format_index_ptr));
      *format_index_ptr = format->table_index;
    }
  zwp_linux_dmabuf_feedback_v1_send_tranche_formats (resource, &formats_array);
  wl_array_release (&formats_array);

  zwp_linux_dmabuf_feedback_v1_send_tranche_done (resource);
}

static void
meta_wayland_dma_buf_feedback_send_format_table (MetaWaylandDmaBufFeedback *feedback,
                                                 MetaWaylandDmaBufManager  *dma_buf_manager,
                                                 struct wl_resource        *resource)
{
  size_t size;
  int fd;

  fd = meta_anonymous_file_open_fd (dma_buf_manager->format_table_file,
                                    META_ANONYMOUS_FILE_MAPMODE_PRIVATE);
  if (fd < 0)
    return;

  size = meta_anonymous_file_size (dma_buf_manager->format_table_file);
  zwp_linux_dmabuf_feedback_v1_send_format_table (resource, fd, size);
  meta_anonymous_file_close_fd (fd);
}

static void
meta_wayland_dma_buf_feedback_send (MetaWaylandDmaBufFeedback *feedback,
                                    MetaWaylandDmaBufManager  *dma_buf_manager,
                                    struct wl_resource        *resource)
{
  struct wl_array main_device_buf;
  dev_t *device_id_ptr;

  wl_array_init (&main_device_buf);
  device_id_ptr = wl_array_add (&main_device_buf, sizeof (*device_id_ptr));
  *device_id_ptr = feedback->main_device_id;
  zwp_linux_dmabuf_feedback_v1_send_main_device (resource, &main_device_buf);
  wl_array_release (&main_device_buf);

  g_list_foreach (feedback->tranches,
                  (GFunc) meta_wayland_dma_buf_tranche_send,
                  resource);

  zwp_linux_dmabuf_feedback_v1_send_done (resource);
}

static void
meta_wayland_dma_buf_feedback_add_tranche (MetaWaylandDmaBufFeedback *feedback,
                                           MetaWaylandDmaBufTranche  *tranche)
{
  feedback->tranches = g_list_insert_sorted (feedback->tranches, tranche,
                                             compare_tranches);
}

static MetaWaylandDmaBufFeedback *
meta_wayland_dma_buf_feedback_new (dev_t device_id)
{
  MetaWaylandDmaBufFeedback *feedback;

  feedback = g_new0 (MetaWaylandDmaBufFeedback, 1);
  feedback->main_device_id = device_id;

  return feedback;
}

static void
meta_wayland_dma_buf_feedback_free (MetaWaylandDmaBufFeedback *feedback)
{
  g_clear_list (&feedback->tranches,
                (GDestroyNotify) meta_wayland_dma_buf_tranche_free);
  g_free (feedback);
}

static MetaWaylandDmaBufFeedback *
meta_wayland_dma_buf_feedback_copy (MetaWaylandDmaBufFeedback *feedback)
{
  MetaWaylandDmaBufFeedback *new_feedback;

  new_feedback = meta_wayland_dma_buf_feedback_new (feedback->main_device_id);
  new_feedback->tranches =
    g_list_copy_deep (feedback->tranches,
                      (GCopyFunc) meta_wayland_dma_buf_tranche_copy,
                      NULL);

  return new_feedback;
}

static void
feedback_destroy (struct wl_client   *client,
                  struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_implementation =
{
  feedback_destroy,
};

static void
send_default_feedback (MetaWaylandDmaBufManager *dma_buf_manager,
                       struct wl_client         *client,
                       struct wl_resource       *dma_buf_resource,
                       uint32_t                  feedback_id)
{
  struct wl_resource *feedback_resource;

  feedback_resource =
    wl_resource_create (client,
                        &zwp_linux_dmabuf_feedback_v1_interface,
                        wl_resource_get_version (dma_buf_resource),
                        feedback_id);
  wl_resource_set_implementation (feedback_resource,
                                  &feedback_implementation,
                                  NULL, NULL);

  meta_wayland_dma_buf_feedback_send_format_table (dma_buf_manager->default_feedback,
                                                   dma_buf_manager,
                                                   feedback_resource);
  meta_wayland_dma_buf_feedback_send (dma_buf_manager->default_feedback,
                                      dma_buf_manager,
                                      feedback_resource);
}

static void
dma_buf_handle_get_default_feedback (struct wl_client   *client,
                                     struct wl_resource *dma_buf_resource,
                                     uint32_t            feedback_id)
{
  MetaWaylandDmaBufManager *dma_buf_manager =
    wl_resource_get_user_data (dma_buf_resource);

  send_default_feedback (dma_buf_manager, client, dma_buf_resource, feedback_id);
}

#ifdef HAVE_NATIVE_BACKEND
static int
find_scanout_tranche_func (gconstpointer a,
                           gconstpointer b)
{
  const MetaWaylandDmaBufTranche *tranche = a;

  if (tranche->scanout_crtc_id)
    return 0;
  else
    return -1;
}

/*
 * A scanned-out client buffer replaces the composited framebuffer on the
 * primary plane, so it can only be offered here if the flip would take it
 * (see meta_onscreen_native_is_buffer_scanout_compatible()) — anything
 * else is rejected at flip time, and advertising it would only push clients
 * into scanout allocations (giving up compression on some drivers) for a
 * scanout they can never get.
 *
 * - An implicit-modifier buffer has to be in the format of the framebuffer
 *   composited for the CRTC, which the plane takes.
 * - An explicit one has to be a pairing the plane lists (IN_FORMATS), and
 *   in the composited framebuffer's format unless the device commits
 *   atomically: an atomic commit changes the plane's format with the
 *   buffer (to the 10-bit or half float formats of HDR content, say).
 */
static gboolean
scanout_tranche_accepts_format (MetaCrtc                *crtc,
                                uint32_t                 onscreen_format,
                                gboolean                 atomic,
                                MetaWaylandDmaBufFormat *format)
{
  uint32_t scanout_format = drm_format_to_scanout_format (format->drm_format);

  /* YCbCr formats we import, where the plane converts them with the
   * client's matrix (see meta_wayland_dma_buf_try_acquire_scanout()) */
  if (is_yuv_format (format->drm_format))
    {
      MetaKmsPlane *plane = get_atomic_primary_plane (crtc);

      if ((format->drm_format != DRM_FORMAT_NV12 &&
           format->drm_format != DRM_FORMAT_P010) ||
          !plane || !meta_kms_plane_supports_yuv (plane))
        return FALSE;
    }

  if (format->drm_modifier == DRM_FORMAT_MOD_INVALID)
    return scanout_format == onscreen_format &&
           meta_crtc_kms_supports_format (crtc, scanout_format);

  if (!atomic && scanout_format != onscreen_format)
    return FALSE;

  return meta_crtc_kms_supports_modifier (crtc, scanout_format,
                                          format->drm_modifier);
}

static void
get_crtc_scanout_constraints (MetaCrtc *crtc,
                              uint32_t *onscreen_format,
                              gboolean *atomic)
{
  MetaBackend *backend = meta_get_backend ();
  MetaRenderer *renderer = meta_backend_get_renderer (backend);
  MetaKmsCrtc *kms_crtc = meta_crtc_kms_get_kms_crtc (crtc);

  *onscreen_format = META_IS_RENDERER_NATIVE (renderer) ?
    meta_renderer_native_get_crtc_onscreen_drm_format (
      META_RENDERER_NATIVE (renderer), crtc) :
    meta_renderer_native_get_onscreen_drm_format ();
  *atomic = meta_kms_device_uses_atomic_mode_setting (
    meta_kms_crtc_get_device (kms_crtc));
}

static void
ensure_scanout_tranche (MetaWaylandDmaBufSurfaceFeedback *surface_feedback,
                        MetaCrtc                         *crtc)
{
  MetaWaylandDmaBufManager *dma_buf_manager = surface_feedback->dma_buf_manager;
  MetaWaylandDmaBufFeedback *feedback = surface_feedback->feedback;
  MetaWaylandDmaBufTranche *tranche;
  GList *el;
  unsigned int i;
  g_autoptr (GArray) formats = NULL;
  uint32_t onscreen_format;
  gboolean atomic;

  g_return_if_fail (META_IS_GPU_KMS (crtc->gpu));

  get_crtc_scanout_constraints (crtc, &onscreen_format, &atomic);

  el = g_list_find_custom (feedback->tranches, NULL, find_scanout_tranche_func);
  if (el)
    {
      tranche = el->data;

      if (tranche->scanout_crtc_id == (uint64_t) crtc->crtc_id)
        return;

      meta_wayland_dma_buf_tranche_free (tranche);
      feedback->tranches = g_list_delete_link (feedback->tranches, el);
    }

  formats = g_array_new (FALSE, FALSE, sizeof (MetaWaylandDmaBufFormat));
  for (i = 0; i < dma_buf_manager->formats->len; i++)
    {
      MetaWaylandDmaBufFormat format =
        g_array_index (dma_buf_manager->formats,
                       MetaWaylandDmaBufFormat,
                       i);

      if (!scanout_tranche_accepts_format (crtc, onscreen_format, atomic,
                                           &format))
        continue;

      g_array_append_val (formats, format);
    }

  if (formats->len == 0)
    return;

  tranche = meta_wayland_dma_buf_tranche_new (feedback->main_device_id,
                                              formats,
                                              META_WAYLAND_DMA_BUF_TRANCHE_PRIORITY_HIGH,
                                              crtc->crtc_id);
  meta_wayland_dma_buf_feedback_add_tranche (feedback, tranche);
}

static void
clear_scanout_tranche (MetaWaylandDmaBufSurfaceFeedback *surface_feedback)
{
  MetaWaylandDmaBufFeedback *feedback = surface_feedback->feedback;
  MetaWaylandDmaBufTranche *tranche;
  GList *el;

  el = g_list_find_custom (feedback->tranches, NULL, find_scanout_tranche_func);
  if (!el)
    return;

  tranche = el->data;
  meta_wayland_dma_buf_tranche_free (tranche);
  feedback->tranches = g_list_delete_link (feedback->tranches, el);
}

static void
log_scanout_capabilities (MetaWaylandDmaBufManager *dma_buf_manager)
{
  MetaBackend *backend = meta_get_backend ();
  GList *gpus, *l;
  unsigned int n_explicit_total = 0;
  unsigned int n_implicit_total = 0;
  unsigned int i;

  if (!META_IS_BACKEND_NATIVE (backend))
    return;

  for (i = 0; i < dma_buf_manager->formats->len; i++)
    {
      MetaWaylandDmaBufFormat *format =
        &g_array_index (dma_buf_manager->formats, MetaWaylandDmaBufFormat, i);

      if (format->drm_modifier == DRM_FORMAT_MOD_INVALID)
        n_implicit_total++;
      else
        n_explicit_total++;
    }

  gpus = meta_backend_get_gpus (backend);
  for (l = gpus; l; l = l->next)
    {
      MetaGpu *gpu = l->data;
      GList *crtcs, *k;

      if (!META_IS_GPU_KMS (gpu))
        continue;

      crtcs = meta_gpu_get_crtcs (gpu);
      for (k = crtcs; k; k = k->next)
        {
          MetaCrtc *crtc = k->data;
          unsigned int n_explicit = 0;
          unsigned int n_implicit = 0;
          uint32_t onscreen_format;
          gboolean atomic;

          get_crtc_scanout_constraints (crtc, &onscreen_format, &atomic);

          for (i = 0; i < dma_buf_manager->formats->len; i++)
            {
              MetaWaylandDmaBufFormat *format =
                &g_array_index (dma_buf_manager->formats,
                                MetaWaylandDmaBufFormat,
                                i);

              if (!scanout_tranche_accepts_format (crtc, onscreen_format,
                                                   atomic, format))
                continue;

              if (format->drm_modifier == DRM_FORMAT_MOD_INVALID)
                n_implicit++;
              else
                n_explicit++;
            }

          meta_topic (META_DEBUG_SCANOUT,
                      "CRTC %ld (%s%s): scanout tranche would offer "
                      "%u/%u modifier pairs, %u/%u implicit formats\n",
                      crtc->crtc_id,
                      meta_gpu_kms_get_file_path (META_GPU_KMS (gpu)),
                      crtc->config ? "" : ", inactive",
                      n_explicit, n_explicit_total,
                      n_implicit, n_implicit_total);
        }
    }

  {
    MetaMonitorManager *monitor_manager =
      meta_backend_get_monitor_manager (backend);
    GList *logical_monitors =
      meta_monitor_manager_get_logical_monitors (monitor_manager);
    for (l = logical_monitors; l; l = l->next)
      {
        MetaLogicalMonitor *logical_monitor = l->data;
        float scale = meta_logical_monitor_get_scale (logical_monitor);
        GList *monitors;
        MetaMonitor *monitor;

        if (scale == floorf (scale))
          continue;

        /* A wp_fractional_scale_v1 client renders a mode-sized buffer here and
         * can scan out; one that only knows wl_output.scale renders for the
         * ceiled scale and gets downscaled instead. Integer scales need
         * neither, including mixed ones, since clients are told the scale of
         * the monitor they are on. */
        monitors = meta_logical_monitor_get_monitors (logical_monitor);
        monitor = monitors ? monitors->data : NULL;

        meta_topic (META_DEBUG_SCANOUT,
                    "monitor %s has fractional scale %.2f — direct scanout "
                    "there needs a wp_fractional_scale_v1 client (others "
                    "render for scale %d and get downscaled)\n",
                    monitor ? meta_monitor_get_connector (monitor) : "(unknown)",
                    scale,
                    (int) ceilf (scale));
      }
  }
}
#endif /* HAVE_NATIVE_BACKEND */

static void
update_surface_feedback_tranches (MetaWaylandDmaBufSurfaceFeedback *surface_feedback)
{
#ifdef HAVE_NATIVE_BACKEND
  MetaCrtc *crtc;

  crtc = meta_wayland_surface_get_scanout_candidate (surface_feedback->surface);
  if (crtc)
    ensure_scanout_tranche (surface_feedback, crtc);
  else
    clear_scanout_tranche (surface_feedback);
#endif /* HAVE_NATIVE_BACKEND */
}

static void
on_scanout_candidate_changed (MetaWaylandSurface               *surface,
                              GParamSpec                       *pspec,
                              MetaWaylandDmaBufSurfaceFeedback *surface_feedback)
{
  GList *l;

  update_surface_feedback_tranches (surface_feedback);

  for (l = surface_feedback->resources; l; l = l->next)
    {
      struct wl_resource *resource = l->data;

      meta_wayland_dma_buf_feedback_send (surface_feedback->feedback,
                                          surface_feedback->dma_buf_manager,
                                          resource);
    }
}

static void
detach_feedback_resource (gpointer data,
                          gpointer user_data)
{
  wl_resource_set_user_data (data, NULL);
}

/*
 * The qdata destroy notify, which is reached two ways: the surface being
 * finalized, and surface_feedback_destructor () clearing the qdata once the
 * last feedback resource is gone. In the first case the resources are still
 * live and get detached here; in the second the list is already empty.
 */
static void
surface_feedback_free (gpointer user_data)
{
  MetaWaylandDmaBufSurfaceFeedback *surface_feedback = user_data;

  g_list_foreach (surface_feedback->resources, detach_feedback_resource, NULL);
  g_list_free (surface_feedback->resources);

  meta_wayland_dma_buf_feedback_free (surface_feedback->feedback);

  g_free (surface_feedback);
}

static MetaWaylandDmaBufSurfaceFeedback *
ensure_surface_feedback (MetaWaylandDmaBufManager *dma_buf_manager,
                         MetaWaylandSurface       *surface)
{
  MetaWaylandDmaBufSurfaceFeedback *surface_feedback;

  surface_feedback = g_object_get_qdata (G_OBJECT (surface),
                                         quark_dma_buf_surface_feedback);
  if (surface_feedback)
    return surface_feedback;

  surface_feedback = g_new0 (MetaWaylandDmaBufSurfaceFeedback, 1);
  surface_feedback->dma_buf_manager = dma_buf_manager;
  surface_feedback->surface = surface;
  surface_feedback->feedback =
    meta_wayland_dma_buf_feedback_copy (dma_buf_manager->default_feedback);

  surface_feedback->scanout_candidate_changed_id =
    g_signal_connect (surface, "notify::scanout-candidate",
                      G_CALLBACK (on_scanout_candidate_changed),
                      surface_feedback);

  g_object_set_qdata_full (G_OBJECT (surface),
                           quark_dma_buf_surface_feedback,
                           surface_feedback,
                           surface_feedback_free);

  /* The surface may already be a scanout candidate. Nothing would correct that
   * later: notify::scanout-candidate only fires on a change, and the candidate
   * of a settled fullscreen window may never change again. */
  update_surface_feedback_tranches (surface_feedback);

  return surface_feedback;
}

static void
surface_feedback_destructor (struct wl_resource *resource)
{
  MetaWaylandDmaBufSurfaceFeedback *surface_feedback;

  surface_feedback = wl_resource_get_user_data (resource);
  if (!surface_feedback)
    return;

  surface_feedback->resources = g_list_remove (surface_feedback->resources,
                                               resource);
  if (!surface_feedback->resources)
    {
      /* Clearing the qdata runs surface_feedback_free (), so the handler has
       * to go first — afterwards surface_feedback is gone. */
      g_clear_signal_handler (&surface_feedback->scanout_candidate_changed_id,
                              surface_feedback->surface);
      g_object_set_qdata (G_OBJECT (surface_feedback->surface),
                          quark_dma_buf_surface_feedback, NULL);
    }
}

static void
dma_buf_handle_get_surface_feedback (struct wl_client   *client,
                                     struct wl_resource *dma_buf_resource,
                                     uint32_t            feedback_id,
                                     struct wl_resource *surface_resource)
{
  MetaWaylandDmaBufManager *dma_buf_manager =
    wl_resource_get_user_data (dma_buf_resource);
  MetaWaylandSurface *surface =
    wl_resource_get_user_data (surface_resource);
  MetaWaylandDmaBufSurfaceFeedback *surface_feedback;
  struct wl_resource *feedback_resource;

  surface_feedback = ensure_surface_feedback (dma_buf_manager, surface);

  feedback_resource =
    wl_resource_create (client,
                        &zwp_linux_dmabuf_feedback_v1_interface,
                        wl_resource_get_version (dma_buf_resource),
                        feedback_id);
  wl_resource_set_implementation (feedback_resource,
                                  &feedback_implementation,
                                  surface_feedback,
                                  surface_feedback_destructor);
  surface_feedback->resources = g_list_prepend (surface_feedback->resources,
                                                feedback_resource);

  meta_wayland_dma_buf_feedback_send_format_table (surface_feedback->feedback,
                                                   dma_buf_manager,
                                                   feedback_resource);
  meta_wayland_dma_buf_feedback_send (surface_feedback->feedback,
                                      dma_buf_manager,
                                      feedback_resource);
}

static const struct zwp_linux_dmabuf_v1_interface dma_buf_implementation =
{
  dma_buf_handle_destroy,
  dma_buf_handle_create_buffer_params,
  dma_buf_handle_get_default_feedback,
  dma_buf_handle_get_surface_feedback,
};

static gboolean
should_send_modifiers (MetaBackend *backend)
{
  MetaSettings *settings = meta_backend_get_settings (backend);

  #ifdef HAVE_NATIVE_BACKEND
  if (META_IS_BACKEND_NATIVE (backend))
    {
      /* Advertising format modifiers to clients (so they can allocate
       * buffers we are able to import via EGL) is independent from whether
       * KMS scanout uses modifiers. The dma-buf global is only created when
       * EGL_EXT_image_dma_buf_import_modifiers is present, so it is always
       * safe to query and advertise the importable modifiers here. Some
       * drivers (notably NVIDIA) refuse imports done with the implicit
       * DRM_FORMAT_MOD_INVALID modifier, so we must hand out real ones. */
      return TRUE;
    }
  #endif

  return meta_settings_is_experimental_feature_enabled (
    settings, META_EXPERIMENTAL_FEATURE_KMS_MODIFIERS);
}

static gboolean yuv_planes_take_modifier (MetaEgl    *egl,
                                          EGLDisplay  egl_display,
                                          uint32_t    drm_format,
                                          uint64_t    modifier);

static void
send_modifiers (struct wl_resource *resource,
                uint32_t            format)
{
  MetaBackend *backend = meta_get_backend ();
  MetaEgl *egl = meta_backend_get_egl (backend);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context = clutter_backend_get_cogl_context (clutter_backend);
  EGLDisplay egl_display = cogl_egl_context_get_egl_display (cogl_context);
  EGLint num_modifiers;
  EGLuint64KHR *modifiers;
  GError *error = NULL;
  gboolean ret;
  int i, sent = 0;

  zwp_linux_dmabuf_v1_send_format (resource, format);

  /* The modifier event was only added in v3; v1 and v2 only have the format
   * event. */
  if (wl_resource_get_version (resource) < ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION)
    return;

  if (!should_send_modifiers (backend))
    {
      zwp_linux_dmabuf_v1_send_modifier (resource, format,
                                         DRM_FORMAT_MOD_INVALID >> 32,
                                         DRM_FORMAT_MOD_INVALID & 0xffffffff);
      return;
    }

  /* First query the number of available modifiers, then allocate an array,
   * then fill the array. */
  ret = meta_egl_query_dma_buf_modifiers (egl, egl_display, format, 0, NULL,
                                          NULL, &num_modifiers, NULL);
  if (!ret)
    return;

  if (num_modifiers == 0)
    {
      zwp_linux_dmabuf_v1_send_modifier (resource, format,
                                         DRM_FORMAT_MOD_INVALID >> 32,
                                         DRM_FORMAT_MOD_INVALID & 0xffffffff);
      return;
    }

  modifiers = g_new0 (uint64_t, num_modifiers);
  ret = meta_egl_query_dma_buf_modifiers (egl, egl_display, format,
                                          num_modifiers, modifiers, NULL,
                                          &num_modifiers, &error);
  if (!ret)
    {
      g_warning ("Failed to query modifiers for format 0x%" PRIu32 ": %s",
                 format, error ? error->message : "unknown error");
      g_free (modifiers);
      return;
    }

  for (i = 0; i < num_modifiers; i++)
    {
      /* As in the feedback (add_format ()) */
      if (drm_format_is_yuv (format) &&
          !yuv_planes_take_modifier (egl, egl_display, format, modifiers[i]))
        continue;

      zwp_linux_dmabuf_v1_send_modifier (resource, format,
                                         modifiers[i] >> 32,
                                         modifiers[i] & 0xffffffff);
      sent++;
    }

  /* Every one filtered out: the implicit layout still is, as in the
   * feedback's fallback */
  if (sent == 0)
    zwp_linux_dmabuf_v1_send_modifier (resource, format,
                                       DRM_FORMAT_MOD_INVALID >> 32,
                                       DRM_FORMAT_MOD_INVALID & 0xffffffff);

  g_free (modifiers);
}

static gboolean
manager_has_format (MetaWaylandDmaBufManager *dma_buf_manager,
                    uint32_t                  drm_format)
{
  guint i;

  for (i = 0; i < dma_buf_manager->formats->len; i++)
    {
      MetaWaylandDmaBufFormat *format =
        &g_array_index (dma_buf_manager->formats, MetaWaylandDmaBufFormat, i);

      if (format->drm_format == drm_format)
        return TRUE;
    }

  return FALSE;
}

static void
dma_buf_bind (struct wl_client *client,
              void             *data,
              uint32_t          version,
              uint32_t          id)
{
  MetaWaylandDmaBufManager *dma_buf_manager = data;
  struct wl_resource *resource;

  resource = wl_resource_create (client, &zwp_linux_dmabuf_v1_interface,
                                 version, id);
  wl_resource_set_implementation (resource, &dma_buf_implementation,
                                  dma_buf_manager, NULL);

  /* Clients binding at version 4 or later request format/modifier information
   * through the feedback interface instead; only the legacy format/modifier
   * events are sent at bind time for older clients. */
  if (version >= ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION)
    return;

  send_modifiers (resource, DRM_FORMAT_ARGB8888);
  send_modifiers (resource, DRM_FORMAT_ABGR8888);
  send_modifiers (resource, DRM_FORMAT_XRGB8888);
  send_modifiers (resource, DRM_FORMAT_XBGR8888);
  send_modifiers (resource, DRM_FORMAT_ARGB2101010);
  send_modifiers (resource, DRM_FORMAT_ABGR2101010);
  send_modifiers (resource, DRM_FORMAT_XRGB2101010);
  send_modifiers (resource, DRM_FORMAT_XBGR2101010);
  send_modifiers (resource, DRM_FORMAT_RGB565);
  send_modifiers (resource, DRM_FORMAT_ABGR16161616F);
  send_modifiers (resource, DRM_FORMAT_XBGR16161616F);
  send_modifiers (resource, DRM_FORMAT_XRGB16161616F);
  send_modifiers (resource, DRM_FORMAT_ARGB16161616F);

  /* YUV only where its planes can be imported too */
  if (manager_has_format (dma_buf_manager, DRM_FORMAT_NV12))
    send_modifiers (resource, DRM_FORMAT_NV12);
  if (manager_has_format (dma_buf_manager, DRM_FORMAT_P010))
    send_modifiers (resource, DRM_FORMAT_P010);
}

/* Whether @modifier's layout has planes of metadata besides the data (an
 * Intel CCS or AMD DCC compression): such a buffer isn't imported a plane
 * at a time. Xe2 (Lunar Lake, Battlemage) CCS keeps it hidden in memory. */
static gboolean
modifier_has_aux_planes (uint64_t modifier)
{
  switch (modifier)
    {
    case I915_FORMAT_MOD_Y_TILED_CCS:
    case I915_FORMAT_MOD_Yf_TILED_CCS:
    case I915_FORMAT_MOD_Y_TILED_GEN12_RC_CCS:
    case I915_FORMAT_MOD_Y_TILED_GEN12_RC_CCS_CC:
    case I915_FORMAT_MOD_Y_TILED_GEN12_MC_CCS:
#ifdef I915_FORMAT_MOD_4_TILED_DG2_RC_CCS
    case I915_FORMAT_MOD_4_TILED_DG2_RC_CCS:
    case I915_FORMAT_MOD_4_TILED_DG2_RC_CCS_CC:
    case I915_FORMAT_MOD_4_TILED_DG2_MC_CCS:
#endif
#ifdef I915_FORMAT_MOD_4_TILED_MTL_RC_CCS
    case I915_FORMAT_MOD_4_TILED_MTL_RC_CCS:
    case I915_FORMAT_MOD_4_TILED_MTL_RC_CCS_CC:
    case I915_FORMAT_MOD_4_TILED_MTL_MC_CCS:
#endif
      return TRUE;
    default:
      break;
    }

  return IS_AMD_FMT_MOD (modifier) && AMD_FMT_MOD_GET (DCC, modifier);
}

/* Whether both planes of a YCbCr @drm_format, imported as formats of their
 * own, can have @modifier */
static gboolean
yuv_planes_take_modifier (MetaEgl    *egl,
                          EGLDisplay  egl_display,
                          uint32_t    drm_format,
                          uint64_t    modifier)
{
  uint32_t plane_formats[2];
  int i;

  /* Each plane is imported as one plane: not with a layout that has
   * metadata planes of its own */
  if (modifier_has_aux_planes (modifier))
    return FALSE;

  yuv_plane_formats (drm_format, &plane_formats[0], &plane_formats[1]);
  for (i = 0; i < 2; i++)
    {
      g_autofree EGLuint64KHR *modifiers = NULL;
      g_autofree EGLBoolean *external_only = NULL;
      EGLint n_modifiers = 0, j;
      gboolean found = FALSE;

      if (!meta_egl_query_dma_buf_modifiers (egl, egl_display, plane_formats[i],
                                             0, NULL, NULL, &n_modifiers, NULL) ||
          n_modifiers == 0)
        return FALSE;

      modifiers = g_new0 (EGLuint64KHR, n_modifiers);
      external_only = g_new0 (EGLBoolean, n_modifiers);
      if (!meta_egl_query_dma_buf_modifiers (egl, egl_display, plane_formats[i],
                                             n_modifiers, modifiers, external_only,
                                             &n_modifiers, NULL))
        return FALSE;

      /* Sampled as a 2D texture, not an external one */
      for (j = 0; j < n_modifiers; j++)
        found = found || (modifiers[j] == modifier && !external_only[j]);
      if (!found)
        return FALSE;
    }

  return TRUE;
}

static void
add_format (MetaWaylandDmaBufManager *dma_buf_manager,
            EGLDisplay                egl_display,
            uint32_t                  drm_format)
{
  MetaBackend *backend = meta_get_backend ();
  MetaEgl *egl = meta_backend_get_egl (backend);
  EGLint num_modifiers;
  g_autofree EGLuint64KHR *modifiers = NULL;
  g_autoptr (GError) error = NULL;
  int i;
  MetaWaylandDmaBufFormat format;

  if (!should_send_modifiers (backend))
    goto add_fallback;

  /* First query the number of available modifiers, then allocate an array,
   * then fill the array. */
  if (!meta_egl_query_dma_buf_modifiers (egl, egl_display, drm_format, 0, NULL,
                                         NULL, &num_modifiers, NULL))
    goto add_fallback;

  if (num_modifiers == 0)
    goto add_fallback;

  modifiers = g_new0 (uint64_t, num_modifiers);
  if (!meta_egl_query_dma_buf_modifiers (egl, egl_display, drm_format,
                                         num_modifiers, modifiers, NULL,
                                         &num_modifiers, &error))
    {
      g_warning ("Failed to query modifiers for format 0x%" PRIu32 ": %s",
                 drm_format, error->message);
      goto add_fallback;
    }

  for (i = 0; i < num_modifiers; i++)
    {
      /* A YCbCr buffer is imported a plane at a time (see
       * realize_yuv_texture ()): only with a layout each plane's format can
       * be imported in, which a compressed one may not be */
      if (drm_format_is_yuv (drm_format) &&
          !yuv_planes_take_modifier (egl, egl_display, drm_format, modifiers[i]))
        continue;

      format = (MetaWaylandDmaBufFormat) {
        .drm_format = drm_format,
        .drm_modifier = modifiers[i],
        .table_index = dma_buf_manager->formats->len,
      };
      g_array_append_val (dma_buf_manager->formats, format);
    }

add_fallback:
  format = (MetaWaylandDmaBufFormat) {
    .drm_format = drm_format,
    .drm_modifier = DRM_FORMAT_MOD_INVALID,
    .table_index = dma_buf_manager->formats->len,
  };
  g_array_append_val (dma_buf_manager->formats, format);
}

/*
 * This is the structure the data is expected to have in the shared memory file
 * shared with clients, according to the Wayland Linux DMA buffer protocol.
 * It's structured as 16 bytes (128 bits) per entry, where each entry consists
 * of the following:
 *
 * [ 32 bit format  ][ 32 bit padding ][          64 bit modifier         ]
 */
typedef struct _MetaWaylandDmaBufFormatEntry
{
  uint32_t drm_format;
  uint32_t unused_padding;
  uint64_t drm_modifier;
} MetaWaylandDmaBufFormatEntry;

G_STATIC_ASSERT (sizeof (MetaWaylandDmaBufFormatEntry) == 16);
G_STATIC_ASSERT (offsetof (MetaWaylandDmaBufFormatEntry, drm_format) == 0);
G_STATIC_ASSERT (offsetof (MetaWaylandDmaBufFormatEntry, drm_modifier) == 8);

static void
init_format_table (MetaWaylandDmaBufManager *dma_buf_manager)
{
  g_autofree MetaWaylandDmaBufFormatEntry *format_table = NULL;
  size_t size;
  int i;

  size = sizeof (MetaWaylandDmaBufFormatEntry) * dma_buf_manager->formats->len;
  format_table = g_malloc0 (size);

  for (i = 0; i < dma_buf_manager->formats->len; i++)
    {
      MetaWaylandDmaBufFormat *format =
        &g_array_index (dma_buf_manager->formats, MetaWaylandDmaBufFormat, i);

      format_table[i].drm_format = format->drm_format;
      format_table[i].drm_modifier = format->drm_modifier;
    }

  dma_buf_manager->format_table_file =
    meta_anonymous_file_new (size, (uint8_t *) format_table);
}

/*
 * The set of formats the compositor is able to sample from as textures, kept in
 * sync with meta_wayland_dma_buf_realize_texture(). For each, the importable
 * modifiers are queried from EGL.
 */
static const uint32_t supported_formats[] = {
  DRM_FORMAT_ARGB8888,
  DRM_FORMAT_ABGR8888,
  DRM_FORMAT_XRGB8888,
  DRM_FORMAT_XBGR8888,
  DRM_FORMAT_ARGB2101010,
  DRM_FORMAT_ABGR2101010,
  DRM_FORMAT_XRGB2101010,
  DRM_FORMAT_XBGR2101010,
  DRM_FORMAT_RGB565,
  DRM_FORMAT_ABGR16161616F,
  DRM_FORMAT_XBGR16161616F,
  DRM_FORMAT_XRGB16161616F,
  DRM_FORMAT_ARGB16161616F,
  DRM_FORMAT_NV12,
  DRM_FORMAT_P010,
};

static gboolean
driver_has_format (const EGLint *driver_formats,
                   EGLint        num_formats,
                   uint32_t      drm_format)
{
  EGLint i;

  for (i = 0; i < num_formats; i++)
    {
      if ((uint32_t) driver_formats[i] == drm_format)
        return TRUE;
    }

  return FALSE;
}

static gboolean
init_formats (MetaWaylandDmaBufManager  *dma_buf_manager,
              EGLDisplay                 egl_display,
              GError                   **error)
{
  MetaBackend *backend = meta_get_backend ();
  MetaEgl *egl = meta_backend_get_egl (backend);
  EGLint num_formats;
  g_autofree EGLint *driver_formats = NULL;
  size_t i;
  int j;

  dma_buf_manager->formats = g_array_new (FALSE, FALSE,
                                          sizeof (MetaWaylandDmaBufFormat));

  /* Only advertise formats the driver can actually import, not just the ones
   * the compositor knows how to sample from. */
  if (!meta_egl_query_dma_buf_formats (egl, egl_display, 0, NULL, &num_formats,
                                       error))
    return FALSE;

  if (num_formats == 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "EGL doesn't support any DRM formats");
      return FALSE;
    }

  driver_formats = g_new0 (EGLint, num_formats);
  if (!meta_egl_query_dma_buf_formats (egl, egl_display, num_formats,
                                       driver_formats, &num_formats, error))
    return FALSE;

  for (i = 0; i < G_N_ELEMENTS (supported_formats); i++)
    {
      for (j = 0; j < num_formats; j++)
        {
          if ((EGLint) supported_formats[i] == driver_formats[j])
            {
              uint32_t luma_format, chroma_format;

              /* YUV buffers are imported plane by plane */
              if (drm_format_is_yuv (supported_formats[i]))
                {
                  yuv_plane_formats (supported_formats[i],
                                     &luma_format, &chroma_format);
                  if (!driver_has_format (driver_formats, num_formats,
                                          luma_format) ||
                      !driver_has_format (driver_formats, num_formats,
                                          chroma_format))
                    break;
                }

              add_format (dma_buf_manager, egl_display, supported_formats[i]);
              break;
            }
        }
    }

  if (dma_buf_manager->formats->len == 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "EGL doesn't support any DRM formats supported by the "
                   "compositor");
      return FALSE;
    }

  g_message ("DMABUF: format table built: %u formats -> %u total pairs "
             "(modifiers=%s)",
             (unsigned) G_N_ELEMENTS (supported_formats),
             dma_buf_manager->formats->len,
             should_send_modifiers (meta_get_backend ()) ? "yes" : "no");

  init_format_table (dma_buf_manager);
  return TRUE;
}

static void
init_default_feedback (MetaWaylandDmaBufManager *dma_buf_manager)
{
  MetaWaylandDmaBufTranche *tranche;

  dma_buf_manager->default_feedback =
    meta_wayland_dma_buf_feedback_new (dma_buf_manager->main_device_id);

  tranche =
    meta_wayland_dma_buf_tranche_new (dma_buf_manager->main_device_id,
                                      dma_buf_manager->formats,
                                      META_WAYLAND_DMA_BUF_TRANCHE_PRIORITY_DEFAULT,
                                      0);
  meta_wayland_dma_buf_feedback_add_tranche (dma_buf_manager->default_feedback,
                                             tranche);
}

static dev_t
get_main_device_id (void)
{
  dev_t device_id = 0;

#ifdef HAVE_NATIVE_BACKEND
  MetaBackend *backend = meta_get_backend ();

  if (META_IS_BACKEND_NATIVE (backend))
    {
      MetaRenderer *renderer = meta_backend_get_renderer (backend);
      MetaRendererNative *renderer_native = META_RENDERER_NATIVE (renderer);
      MetaGpuKms *gpu_kms;
      GList *gpus, *l;

      gpu_kms = meta_renderer_native_get_primary_gpu (renderer_native);

      /* Report GPU topology so the primary selection is visible on
       * multi-GPU (PRIME) systems. */
      gpus = meta_backend_get_gpus (backend);
      g_message ("DMABUF: native backend, %u GPU(s):", g_list_length (gpus));
      for (l = gpus; l; l = l->next)
        {
          MetaGpuKms *gpu = META_GPU_KMS (l->data);

          g_message ("DMABUF:   GPU %s%s",
                     meta_gpu_kms_get_file_path (gpu),
                     gpu == gpu_kms ? "  [PRIMARY]" : "");
        }

      if (gpu_kms)
        {
          char *render_node;
          const char *device_path;
          struct stat device_stat;

          render_node = drmGetRenderDeviceNameFromFd (meta_gpu_kms_get_fd (gpu_kms));
          device_path = render_node ? render_node
                                    : meta_gpu_kms_get_file_path (gpu_kms);
          g_message ("DMABUF: primary device path = %s (render node %s)",
                     device_path,
                     render_node ? "available" : "unavailable, using card node");

          if (device_path && stat (device_path, &device_stat) == 0)
            {
              device_id = device_stat.st_rdev;
              g_message ("DMABUF: resolved main_device = %u:%u",
                         major (device_id), minor (device_id));
            }
          else if (device_path)
            {
              g_warning ("DMABUF: failed to stat main device '%s': %s",
                         device_path, g_strerror (errno));
            }

          free (render_node);
        }
      else
        {
          g_warning ("DMABUF: no primary GPU; main_device unset (v3 fallback)");
        }
    }
  else
    {
      g_message ("DMABUF: non-native backend; main_device unset (v3 fallback)");
    }
#else
  g_message ("DMABUF: built without native backend; main_device unset (v3 fallback)");
#endif

  return device_id;
}

/**
 * meta_wayland_dma_buf_manager_new:
 * @compositor: The #MetaWaylandCompositor
 *
 * Creates the global Wayland object that exposes the linux-dmabuf protocol.
 *
 * Returns: (transfer full): The #MetaWaylandDmaBufManager instance, or %NULL on
 * error (in which case clients won't be able to use the linux-dmabuf protocol).
 */
MetaWaylandDmaBufManager *
meta_wayland_dma_buf_manager_new (MetaWaylandCompositor  *compositor,
                                  GError                **error)
{
  MetaBackend *backend = meta_get_backend ();
  MetaEgl *egl = meta_backend_get_egl (backend);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context = clutter_backend_get_cogl_context (clutter_backend);
  EGLDisplay egl_display = cogl_egl_context_get_egl_display (cogl_context);
  int protocol_version;
  g_autoptr (GError) local_error = NULL;
  g_autoptr (MetaWaylandDmaBufManager) dma_buf_manager = NULL;

  g_assert (backend && egl && clutter_backend && cogl_context && egl_display);

  if (!meta_egl_has_extensions (egl, egl_display, NULL,
                                "EGL_EXT_image_dma_buf_import_modifiers",
                                NULL))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                   "Missing 'EGL_EXT_image_dma_buf_import_modifiers'");
      return NULL;
    }

  dma_buf_manager = g_object_new (META_TYPE_WAYLAND_DMA_BUF_MANAGER, NULL);
  dma_buf_manager->compositor = compositor;
  dma_buf_manager->main_device_id = get_main_device_id ();

  /* Feedback (and thus the main device id) is only meaningful from version 4
   * onwards; fall back to advertising v3 when we couldn't determine a device. */
  protocol_version =
    dma_buf_manager->main_device_id != 0 ? META_ZWP_LINUX_DMABUF_V1_VERSION : 3;

  if (!init_formats (dma_buf_manager, egl_display, &local_error))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "No supported formats detected: %s", local_error->message);
      return NULL;
    }

  if (!wl_global_create (compositor->wayland_display,
                         &zwp_linux_dmabuf_v1_interface,
                         protocol_version,
                         dma_buf_manager,
                         dma_buf_bind))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Failed to create zwp_linux_dmabuf_v1 global");
      return NULL;
    }

  init_default_feedback (dma_buf_manager);

  g_message ("DMABUF: advertising zwp_linux_dmabuf_v1 version %d "
             "(main_device %s)",
             protocol_version,
             dma_buf_manager->main_device_id != 0 ? "set" : "unset");

#ifdef HAVE_NATIVE_BACKEND
  log_scanout_capabilities (dma_buf_manager);
#endif

  return g_steal_pointer (&dma_buf_manager);
}

static void
meta_wayland_dma_buf_manager_finalize (GObject *object)
{
  MetaWaylandDmaBufManager *dma_buf_manager =
    META_WAYLAND_DMA_BUF_MANAGER (object);

  g_clear_pointer (&dma_buf_manager->format_table_file,
                   meta_anonymous_file_free);
  g_clear_pointer (&dma_buf_manager->formats, g_array_unref);
  g_clear_pointer (&dma_buf_manager->default_feedback,
                   meta_wayland_dma_buf_feedback_free);

  G_OBJECT_CLASS (meta_wayland_dma_buf_manager_parent_class)->finalize (object);
}

static void
meta_wayland_dma_buf_manager_class_init (MetaWaylandDmaBufManagerClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = meta_wayland_dma_buf_manager_finalize;

  quark_dma_buf_surface_feedback =
    g_quark_from_static_string ("-meta-wayland-dma-buf-surface-feedback");
}

static void
meta_wayland_dma_buf_manager_init (MetaWaylandDmaBufManager *dma_buf_manager)
{
}

static void
meta_wayland_dma_buf_buffer_finalize (GObject *object)
{
  MetaWaylandDmaBufBuffer *dma_buf = META_WAYLAND_DMA_BUF_BUFFER (object);
  int i;

  g_clear_pointer (&dma_buf->yuv_pipeline, cogl_object_unref);
  g_clear_pointer (&dma_buf->yuv_framebuffer, cogl_object_unref);
  for (i = 0; i < 2; i++)
    g_clear_pointer (&dma_buf->yuv_planes[i], cogl_object_unref);

  for (i = 0; i < META_WAYLAND_DMA_BUF_MAX_FDS; i++)
    {
      if (dma_buf->fds[i] != -1)
        close (dma_buf->fds[i]);
    }

  G_OBJECT_CLASS (meta_wayland_dma_buf_buffer_parent_class)->finalize (object);
}

static void
meta_wayland_dma_buf_buffer_init (MetaWaylandDmaBufBuffer *dma_buf)
{
  int i;

  dma_buf->drm_modifier = DRM_FORMAT_MOD_INVALID;

  for (i = 0; i < META_WAYLAND_DMA_BUF_MAX_FDS; i++)
    dma_buf->fds[i] = -1;
}

static void
meta_wayland_dma_buf_buffer_class_init (MetaWaylandDmaBufBufferClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = meta_wayland_dma_buf_buffer_finalize;
}
