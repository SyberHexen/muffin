/* -*- mode: C; c-file-style: "gnu"; indent-tabs-mode: nil; -*- */

/*
 * Copyright (C) 2015-2017 Red Hat Inc.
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

#include "backends/meta-screen-cast-stream-src.h"

#include <errno.h>
#include <fcntl.h>
#include <pipewire/pipewire.h>
#include <spa/param/props.h>
#include <spa/param/format-utils.h>
#include <spa/param/video/format-utils.h>
#include <spa/utils/result.h>
#include <stdint.h>
#include <sys/mman.h>

#include "backends/meta-screen-cast-session.h"
#include "backends/meta-screen-cast-stream.h"
#include "clutter/clutter-muffin.h"
#include "core/meta-fraction.h"
#include "meta/boxes.h"

#define PRIVATE_OWNER_FROM_FIELD(TypeName, field_ptr, field_name) \
  (TypeName *)((guint8 *)(field_ptr) - G_PRIVATE_OFFSET (TypeName, field_name))

/* Frames whose GPU work is still running when the next one is recorded */
#define MAX_PENDING_FRAMES 2

#define CURSOR_META_SIZE(width, height) \
  (sizeof (struct spa_meta_cursor) + \
   sizeof (struct spa_meta_bitmap) + width * height * 4)

enum
{
  PROP_0,

  PROP_STREAM,
};

enum
{
  READY,
  CLOSED,

  N_SIGNALS
};

static guint signals[N_SIGNALS];

typedef struct _MetaPipeWireSource
{
  GSource base;

  MetaScreenCastStreamSrc *src;
  struct pw_loop *pipewire_loop;
} MetaPipeWireSource;

/* An offscreen a frame for a memory buffer is recorded into, and the pixel
 * buffer it is read back into */
typedef struct _MetaScreenCastReadback
{
  CoglFramebuffer *framebuffer;
  CoglPixelBuffer *pixel_buffer;
  CoglBitmap *bitmap;
  int width;
  int height;
  int stride;
  gboolean in_use;
} MetaScreenCastReadback;

/* A recorded frame queued to PipeWire once the GPU has drawn it */
typedef struct _MetaScreenCastPendingFrame
{
  MetaScreenCastStreamSrc *src;
  struct pw_buffer *buffer;
  CoglFramebuffer *framebuffer;
  CoglFenceClosure *fence;
  MetaScreenCastReadback *readback;

  /* The readback, mapped while it is copied into the buffer */
  const uint8_t *pixels;
  size_t size;
  /* The copy is running (under copy_mutex) */
  gboolean copying;
  /* Dropped while copying: freed once the copy is done */
  gboolean abandoned;
  /* In its buffer (or dropped), waiting for the frames before it */
  gboolean ready;
  gboolean drawn;
} MetaScreenCastPendingFrame;

typedef struct _MetaScreenCastStreamSrcPrivate
{
  MetaScreenCastStream *stream;

  struct pw_context *pipewire_context;
  struct pw_core *pipewire_core;
  MetaPipeWireSource *pipewire_source;
  struct spa_hook pipewire_core_listener;

  gboolean is_enabled;
  gboolean emit_closed_after_dispatch;

  struct pw_stream *pipewire_stream;

  /* Room for cursor metadata in the buffer being recorded */
  size_t cursor_meta_size;

  struct spa_hook pipewire_stream_listener;
  uint32_t node_id;

  struct spa_video_info_raw video_format;
  int video_stride;

  int64_t last_frame_timestamp_us;
  guint follow_up_frame_source_id;

  GHashTable *dmabuf_handles;

  MetaScreenCastReadback readbacks[MAX_PENDING_FRAMES];
  GList *pending_frames;
  gboolean record_after_pending_frames;
  GMutex copy_mutex;
  GCond copy_cond;

  int stream_width;
  int stream_height;
} MetaScreenCastStreamSrcPrivate;

static void
meta_screen_cast_stream_src_init_initable_iface (GInitableIface *iface);

G_DEFINE_TYPE_WITH_CODE (MetaScreenCastStreamSrc,
                         meta_screen_cast_stream_src,
                         G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (G_TYPE_INITABLE,
                                                meta_screen_cast_stream_src_init_initable_iface)
                         G_ADD_PRIVATE (MetaScreenCastStreamSrc))

static inline uint32_t
us2ms (uint64_t us)
{
  return (uint32_t) (us / 1000);
}

static void
meta_screen_cast_stream_src_get_specs (MetaScreenCastStreamSrc *src,
                                       int                     *width,
                                       int                     *height,
                                       float                   *frame_rate)
{
  MetaScreenCastStreamSrcClass *klass =
    META_SCREEN_CAST_STREAM_SRC_GET_CLASS (src);

  klass->get_specs (src, width, height, frame_rate);
}

static gboolean
meta_screen_cast_stream_src_get_videocrop (MetaScreenCastStreamSrc *src,
                                           MetaRectangle           *crop_rect)
{
  MetaScreenCastStreamSrcClass *klass =
    META_SCREEN_CAST_STREAM_SRC_GET_CLASS (src);

  if (klass->get_videocrop)
    return klass->get_videocrop (src, crop_rect);

  return FALSE;
}

static gboolean
meta_screen_cast_stream_src_record_to_buffer (MetaScreenCastStreamSrc  *src,
                                              uint8_t                  *data,
                                              GError                  **error)
{
  MetaScreenCastStreamSrcClass *klass =
    META_SCREEN_CAST_STREAM_SRC_GET_CLASS (src);

  return klass->record_to_buffer (src, data, error);
}

static gboolean
meta_screen_cast_stream_src_record_to_framebuffer (MetaScreenCastStreamSrc  *src,
                                                   CoglFramebuffer          *framebuffer,
                                                   GError                  **error)
{
  MetaScreenCastStreamSrcClass *klass =
    META_SCREEN_CAST_STREAM_SRC_GET_CLASS (src);

  return klass->record_to_framebuffer (src, framebuffer, error);
}

static void
meta_screen_cast_stream_src_record_follow_up (MetaScreenCastStreamSrc *src)
{
  MetaScreenCastStreamSrcClass *klass =
    META_SCREEN_CAST_STREAM_SRC_GET_CLASS (src);

  klass->record_follow_up (src);
}

static void
meta_screen_cast_stream_src_set_cursor_metadata (MetaScreenCastStreamSrc *src,
                                                 struct spa_meta_cursor  *spa_meta_cursor)
{
  MetaScreenCastStreamSrcClass *klass =
    META_SCREEN_CAST_STREAM_SRC_GET_CLASS (src);

  if (klass->set_cursor_metadata)
    klass->set_cursor_metadata (src, spa_meta_cursor);
}

static gboolean
draw_cursor_sprite_via_offscreen (MetaScreenCastStreamSrc  *src,
                                  CoglTexture              *cursor_texture,
                                  int                       bitmap_width,
                                  int                       bitmap_height,
                                  uint8_t                  *bitmap_data,
                                  GError                  **error)
{
  MetaScreenCastStream *stream = meta_screen_cast_stream_src_get_stream (src);
  MetaScreenCastSession *session = meta_screen_cast_stream_get_session (stream);
  MetaScreenCast *screen_cast =
    meta_screen_cast_session_get_screen_cast (session);
  MetaBackend *backend = meta_screen_cast_get_backend (screen_cast);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context =
    clutter_backend_get_cogl_context (clutter_backend);
  CoglTexture2D *bitmap_texture;
  CoglOffscreen *offscreen;
  CoglFramebuffer *fb;
  CoglPipeline *pipeline;
  CoglColor clear_color;

  bitmap_texture = cogl_texture_2d_new_with_size (cogl_context,
                                                  bitmap_width, bitmap_height);
  cogl_primitive_texture_set_auto_mipmap (COGL_PRIMITIVE_TEXTURE (bitmap_texture),
                                          FALSE);
  if (!cogl_texture_allocate (COGL_TEXTURE (bitmap_texture), error))
    {
      cogl_object_unref (bitmap_texture);
      return FALSE;
    }

  offscreen = cogl_offscreen_new_with_texture (COGL_TEXTURE (bitmap_texture));
  fb = COGL_FRAMEBUFFER (offscreen);
  cogl_object_unref (bitmap_texture);
  if (!cogl_framebuffer_allocate (fb, error))
    {
      cogl_object_unref (fb);
      return FALSE;
    }

  pipeline = cogl_pipeline_new (cogl_context);
  cogl_pipeline_set_layer_texture (pipeline, 0, cursor_texture);
  cogl_pipeline_set_layer_filters (pipeline, 0,
                                   COGL_PIPELINE_FILTER_LINEAR,
                                   COGL_PIPELINE_FILTER_LINEAR);
  cogl_color_init_from_4ub (&clear_color, 0, 0, 0, 0);
  cogl_framebuffer_clear (fb, COGL_BUFFER_BIT_COLOR, &clear_color);
  cogl_framebuffer_draw_rectangle (fb, pipeline,
                                   -1, 1, 1, -1);
  cogl_object_unref (pipeline);

  cogl_framebuffer_read_pixels (fb,
                                0, 0,
                                bitmap_width, bitmap_height,
                                COGL_PIXEL_FORMAT_RGBA_8888_PRE,
                                bitmap_data);
  cogl_object_unref (fb);

  return TRUE;
}

gboolean
meta_screen_cast_stream_src_draw_cursor_into (MetaScreenCastStreamSrc  *src,
                                              CoglTexture              *cursor_texture,
                                              float                     scale,
                                              uint8_t                  *data,
                                              GError                  **error)
{
  int texture_width, texture_height;
  int width, height;

  texture_width = cogl_texture_get_width (cursor_texture);
  texture_height = cogl_texture_get_height (cursor_texture);
  width = texture_width * scale;
  height = texture_height * scale;

  if (texture_width == width &&
      texture_height == height)
    {
      cogl_texture_get_data (cursor_texture,
                             COGL_PIXEL_FORMAT_RGBA_8888_PRE,
                             texture_width * 4,
                             data);
    }
  else
    {
      if (!draw_cursor_sprite_via_offscreen (src,
                                             cursor_texture,
                                             width,
                                             height,
                                             data,
                                             error))
        return FALSE;
    }

  return TRUE;
}

void
meta_screen_cast_stream_src_unset_cursor_metadata (MetaScreenCastStreamSrc *src,
                                                   struct spa_meta_cursor  *spa_meta_cursor)
{
  spa_meta_cursor->id = 0;
}

void
meta_screen_cast_stream_src_set_cursor_position_metadata (MetaScreenCastStreamSrc *src,
                                                          struct spa_meta_cursor  *spa_meta_cursor,
                                                          int                      x,
                                                          int                      y)
{
  spa_meta_cursor->id = 1;
  spa_meta_cursor->position.x = x;
  spa_meta_cursor->position.y = y;
  spa_meta_cursor->hotspot.x = 0;
  spa_meta_cursor->hotspot.y = 0;
  spa_meta_cursor->bitmap_offset = 0;
}

void
meta_screen_cast_stream_src_set_empty_cursor_sprite_metadata (MetaScreenCastStreamSrc *src,
                                                              struct spa_meta_cursor  *spa_meta_cursor,
                                                              int                      x,
                                                              int                      y)
{
  struct spa_meta_bitmap *spa_meta_bitmap;

  spa_meta_cursor->id = 1;
  spa_meta_cursor->position.x = x;
  spa_meta_cursor->position.y = y;

  spa_meta_cursor->bitmap_offset = sizeof (struct spa_meta_cursor);

  spa_meta_bitmap = SPA_MEMBER (spa_meta_cursor,
                                spa_meta_cursor->bitmap_offset,
                                struct spa_meta_bitmap);
  spa_meta_bitmap->format = SPA_VIDEO_FORMAT_RGBA;
  spa_meta_bitmap->offset = sizeof (struct spa_meta_bitmap);

  spa_meta_cursor->hotspot.x = 0;
  spa_meta_cursor->hotspot.y = 0;

  *spa_meta_bitmap = (struct spa_meta_bitmap) { 0 };
}

void
meta_screen_cast_stream_src_set_cursor_sprite_metadata (MetaScreenCastStreamSrc *src,
                                                        struct spa_meta_cursor  *spa_meta_cursor,
                                                        MetaCursorSprite        *cursor_sprite,
                                                        int                      x,
                                                        int                      y,
                                                        float                    scale)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  CoglTexture *cursor_texture;
  struct spa_meta_bitmap *spa_meta_bitmap;
  int hotspot_x, hotspot_y;
  int texture_width, texture_height;
  int bitmap_width, bitmap_height;
  size_t max_pixels;
  float pixels;
  uint8_t *bitmap_data;
  GError *error = NULL;

  cursor_texture = meta_cursor_sprite_get_cogl_texture (cursor_sprite);
  if (!cursor_texture)
    {
      meta_screen_cast_stream_src_set_empty_cursor_sprite_metadata (src,
                                                                    spa_meta_cursor,
                                                                    x, y);
      return;
    }

  spa_meta_cursor->id = 1;
  spa_meta_cursor->position.x = x;
  spa_meta_cursor->position.y = y;

  spa_meta_cursor->bitmap_offset = sizeof (struct spa_meta_cursor);

  spa_meta_bitmap = SPA_MEMBER (spa_meta_cursor,
                                spa_meta_cursor->bitmap_offset,
                                struct spa_meta_bitmap);
  spa_meta_bitmap->format = SPA_VIDEO_FORMAT_RGBA;
  spa_meta_bitmap->offset = sizeof (struct spa_meta_bitmap);

  texture_width = cogl_texture_get_width (cursor_texture);
  texture_height = cogl_texture_get_height (cursor_texture);

  /* The bitmap has to fit in the room the buffer has for the metadata
   * (see CURSOR_META_SIZE ()): a larger cursor (a game's own, or a big one
   * at a high scale) would be written past the end of it. Shrink it. */
  max_pixels = (priv->cursor_meta_size - CURSOR_META_SIZE (0, 0)) / 4;
  pixels = (float) texture_width * scale * texture_height * scale;
  if (pixels > max_pixels)
    scale *= sqrtf (max_pixels / pixels) * 0.999f;

  bitmap_width = texture_width * scale;
  bitmap_height = texture_height * scale;
  if (bitmap_width <= 0 || bitmap_height <= 0)
    {
      meta_screen_cast_stream_src_set_empty_cursor_sprite_metadata (src,
                                                                    spa_meta_cursor,
                                                                    x, y);
      return;
    }

  meta_cursor_sprite_get_hotspot (cursor_sprite, &hotspot_x, &hotspot_y);
  spa_meta_cursor->hotspot.x = (int32_t) roundf (hotspot_x * scale);
  spa_meta_cursor->hotspot.y = (int32_t) roundf (hotspot_y * scale);

  spa_meta_bitmap->size.width = bitmap_width;
  spa_meta_bitmap->size.height = bitmap_height;
  spa_meta_bitmap->stride = bitmap_width * 4;

  bitmap_data = SPA_MEMBER (spa_meta_bitmap,
                            spa_meta_bitmap->offset,
                            uint8_t);

  if (!meta_screen_cast_stream_src_draw_cursor_into (src,
                                                     cursor_texture,
                                                     scale,
                                                     bitmap_data,
                                                     &error))
    {
      g_warning ("Failed to draw cursor: %s", error->message);
      g_error_free (error);
      spa_meta_cursor->id = 0;
    }
}

static void
add_cursor_metadata (MetaScreenCastStreamSrc *src,
                     struct spa_buffer       *spa_buffer)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  struct spa_meta *spa_meta;

  /* Every cursor metadata written has at least the cursor and bitmap
   * headers, the empty one included. */
  spa_meta = spa_buffer_find_meta (spa_buffer, SPA_META_Cursor);
  if (!spa_meta || spa_meta->size < CURSOR_META_SIZE (0, 0))
    return;

  priv->cursor_meta_size = spa_meta->size;
  meta_screen_cast_stream_src_set_cursor_metadata (src, spa_meta->data);
}

static void
maybe_record_cursor (MetaScreenCastStreamSrc *src,
                     struct spa_buffer       *spa_buffer)
{
  MetaScreenCastStream *stream = meta_screen_cast_stream_src_get_stream (src);

  switch (meta_screen_cast_stream_get_cursor_mode (stream))
    {
    case META_SCREEN_CAST_CURSOR_MODE_HIDDEN:
    case META_SCREEN_CAST_CURSOR_MODE_EMBEDDED:
      return;
    case META_SCREEN_CAST_CURSOR_MODE_METADATA:
      add_cursor_metadata (src, spa_buffer);
      return;
    }

  g_assert_not_reached ();
}

static void
clear_readback (MetaScreenCastReadback *readback)
{
  g_clear_pointer (&readback->bitmap, cogl_object_unref);
  g_clear_pointer (&readback->pixel_buffer, cogl_object_unref);
  g_clear_pointer (&readback->framebuffer, cogl_object_unref);
}

/* An offscreen of the stream's size and a pixel buffer to read it back into,
 * not in use by a pending frame */
static MetaScreenCastReadback *
acquire_readback (MetaScreenCastStreamSrc  *src,
                  GError                  **error)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  CoglContext *cogl_context =
    clutter_backend_get_cogl_context (clutter_get_default_backend ());
  MetaScreenCastReadback *readback = NULL;
  int width = priv->video_format.size.width;
  int height = priv->video_format.size.height;
  int stride = priv->video_stride;
  CoglTexture2D *texture;
  CoglOffscreen *offscreen;
  unsigned int i;

  for (i = 0; i < G_N_ELEMENTS (priv->readbacks); i++)
    {
      if (!priv->readbacks[i].in_use)
        {
          readback = &priv->readbacks[i];
          break;
        }
    }

  if (!readback)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_BUSY,
                   "No free readback buffer");
      return NULL;
    }

  if (readback->framebuffer &&
      readback->width == width &&
      readback->height == height &&
      readback->stride == stride)
    return readback;

  clear_readback (readback);

  texture = cogl_texture_2d_new_with_size (cogl_context, width, height);
  cogl_primitive_texture_set_auto_mipmap (COGL_PRIMITIVE_TEXTURE (texture),
                                          FALSE);
  if (!cogl_texture_allocate (COGL_TEXTURE (texture), error))
    {
      cogl_object_unref (texture);
      return NULL;
    }

  offscreen = cogl_offscreen_new_with_texture (COGL_TEXTURE (texture));
  cogl_object_unref (texture);
  if (!cogl_framebuffer_allocate (COGL_FRAMEBUFFER (offscreen), error))
    {
      cogl_object_unref (offscreen);
      return NULL;
    }

  readback->framebuffer = COGL_FRAMEBUFFER (offscreen);
  readback->pixel_buffer = cogl_pixel_buffer_new (cogl_context,
                                                  stride * height,
                                                  NULL);
  /* The stream's BGRx, in memory order */
  readback->bitmap =
    cogl_bitmap_new_from_buffer (COGL_BUFFER (readback->pixel_buffer),
                                 COGL_PIXEL_FORMAT_BGRA_8888_PRE,
                                 width, height,
                                 stride,
                                 0);
  readback->width = width;
  readback->height = height;
  readback->stride = stride;

  return readback;
}

/*
 * do_record_frame:
 * @framebuffer: (out) (transfer none): where the frame is drawn, if it is
 *   only drawn when the GPU is done with it
 * @readback: (out) (transfer none): where a frame for a memory buffer is
 *   read back into, to copy into the buffer once the GPU is done with it
 *
 * Frames are recorded on the GPU, without waiting for it: a frame's GPU
 * work is done some time after the compositor submitted it, and waiting
 * for that (and for the work queued before it, like the monitors' frames)
 * would hold up the compositor.  A frame for a memory buffer is drawn
 * into an offscreen and read back into a pixel buffer, both on the GPU.
 */
static gboolean
do_record_frame (MetaScreenCastStreamSrc  *src,
                 struct spa_buffer        *spa_buffer,
                 uint8_t                  *data,
                 CoglFramebuffer         **framebuffer,
                 MetaScreenCastReadback  **readback,
                 GError                  **error)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  *framebuffer = NULL;
  *readback = NULL;

  if (spa_buffer->datas[0].data ||
      spa_buffer->datas[0].type == SPA_DATA_MemFd)
    {
      g_autoptr (GError) readback_error = NULL;
      MetaScreenCastReadback *memory_readback;

      memory_readback = acquire_readback (src, &readback_error);
      if (!memory_readback)
        {
          g_debug ("Recording screen cast frame on the CPU: %s",
                   readback_error->message);
          return meta_screen_cast_stream_src_record_to_buffer (src, data,
                                                               error);
        }

      cogl_framebuffer_clear4f (memory_readback->framebuffer,
                                COGL_BUFFER_BIT_COLOR,
                                0.0, 0.0, 0.0, 0.0);
      if (!meta_screen_cast_stream_src_record_to_framebuffer (src,
                                                              memory_readback->framebuffer,
                                                              error))
        return FALSE;

      if (!cogl_framebuffer_read_pixels_into_bitmap (memory_readback->framebuffer,
                                                     0, 0,
                                                     COGL_READ_PIXELS_COLOR_BUFFER,
                                                     memory_readback->bitmap))
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                       "Failed to read back the frame");
          return FALSE;
        }

      memory_readback->in_use = TRUE;
      *framebuffer = memory_readback->framebuffer;
      *readback = memory_readback;
      return TRUE;
    }
  else if (spa_buffer->datas[0].type == SPA_DATA_DmaBuf)
    {
      CoglDmaBufHandle *dmabuf_handle =
        g_hash_table_lookup (priv->dmabuf_handles,
                             GINT_TO_POINTER (spa_buffer->datas[0].fd));
      CoglFramebuffer *dmabuf_fbo =
        cogl_dma_buf_handle_get_framebuffer (dmabuf_handle);

      if (!meta_screen_cast_stream_src_record_to_framebuffer (src,
                                                              dmabuf_fbo,
                                                              error))
        return FALSE;

      *framebuffer = dmabuf_fbo;
      return TRUE;
    }

  g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
               "Unknown SPA buffer type %u", spa_buffer->datas[0].type);
  return FALSE;
}

static void maybe_schedule_follow_up_frame (MetaScreenCastStreamSrc *src,
                                            int64_t                  timeout_us);

/*
 * queue_ready_frames:
 *
 * Hands the buffers of the frames that are done back to PipeWire, in the
 * order they were recorded: a frame that finishes before an older one
 * (its copy was quicker, or it only moved the cursor) waits for it, so the
 * consumer never ends on an older frame or cursor position.
 */
static void
queue_ready_frames (MetaScreenCastStreamSrc *src)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  gboolean drawn = FALSE;

  while (priv->pending_frames)
    {
      MetaScreenCastPendingFrame *frame = priv->pending_frames->data;

      if (!frame->ready)
        break;

      priv->pending_frames = g_list_remove (priv->pending_frames, frame);

      if (priv->pipewire_stream)
        pw_stream_queue_buffer (priv->pipewire_stream, frame->buffer);

      drawn |= frame->drawn;
      g_free (frame);
    }

  /* A frame was skipped while this one was pending */
  if (drawn && priv->record_after_pending_frames)
    {
      priv->record_after_pending_frames = FALSE;
      maybe_schedule_follow_up_frame (src, 0);
    }
}

/*
 * finish_pending_frame:
 * @drawn: whether the frame is in its buffer, or it is dropped
 *
 * Hands the frame's buffer back to PipeWire, once the frames before it are
 * done too.
 */
static void
finish_pending_frame (MetaScreenCastPendingFrame *frame,
                      gboolean                    drawn)
{
  struct spa_buffer *spa_buffer = frame->buffer->buffer;

  if (frame->readback)
    {
      if (frame->pixels)
        cogl_buffer_unmap (COGL_BUFFER (frame->readback->pixel_buffer));
      frame->pixels = NULL;
      frame->readback->in_use = FALSE;
      frame->readback = NULL;
    }

  if (!drawn)
    spa_buffer->datas[0].chunk->size = 0;

  frame->ready = TRUE;
  frame->drawn = drawn;

  queue_ready_frames (frame->src);
}

static void
copy_in_thread (GTask        *task,
                gpointer      source_object,
                gpointer      task_data,
                GCancellable *cancellable)
{
  MetaScreenCastPendingFrame *frame = task_data;
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (frame->src);
  struct spa_buffer *spa_buffer = frame->buffer->buffer;

  memcpy (spa_buffer->datas[0].data, frame->pixels, frame->size);

  g_mutex_lock (&priv->copy_mutex);
  frame->copying = FALSE;
  g_cond_broadcast (&priv->copy_cond);
  g_mutex_unlock (&priv->copy_mutex);

  g_task_return_boolean (task, TRUE);
}

static void
on_copy_done (GObject      *source_object,
              GAsyncResult *result,
              gpointer      user_data)
{
  MetaScreenCastPendingFrame *frame = user_data;

  if (frame->abandoned)
    {
      g_free (frame);
      return;
    }

  finish_pending_frame (frame, TRUE);
}

/* Copies the frame read back into its buffer, in a thread: a frame is
 * megabytes, which would hold up the compositor for a millisecond or more */
static gboolean
start_copy (MetaScreenCastPendingFrame  *frame,
            GError                     **error)
{
  CoglBuffer *buffer = COGL_BUFFER (frame->readback->pixel_buffer);
  struct spa_buffer *spa_buffer = frame->buffer->buffer;
  GTask *task;

  frame->size = MIN (spa_buffer->datas[0].maxsize,
                     cogl_buffer_get_size (buffer));
  frame->pixels = cogl_buffer_map_range (buffer, 0, frame->size,
                                         COGL_BUFFER_ACCESS_READ, 0,
                                         error);
  if (!frame->pixels)
    return FALSE;

  frame->copying = TRUE;

  task = g_task_new (NULL, NULL, on_copy_done, frame);
  g_task_set_task_data (task, frame, NULL);
  g_task_run_in_thread (task, copy_in_thread);
  g_object_unref (task);

  return TRUE;
}

static void
on_frame_drawn (CoglFence *fence,
                gpointer   user_data)
{
  MetaScreenCastPendingFrame *frame = user_data;
  g_autoptr (GError) error = NULL;

  /* Cogl frees the closure after this */
  frame->fence = NULL;

  if (!frame->readback)
    {
      finish_pending_frame (frame, TRUE);
      return;
    }

  if (!start_copy (frame, &error))
    {
      g_warning ("Failed to read back screen cast frame: %s",
                 error->message);
      finish_pending_frame (frame, FALSE);
    }
}

static void
add_pending_frame (MetaScreenCastStreamSrc *src,
                   struct pw_buffer        *buffer,
                   CoglFramebuffer         *framebuffer,
                   MetaScreenCastReadback  *readback)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  MetaScreenCastPendingFrame *frame;

  frame = g_new0 (MetaScreenCastPendingFrame, 1);
  frame->src = src;
  frame->buffer = buffer;
  frame->framebuffer = framebuffer;
  frame->readback = readback;
  priv->pending_frames = g_list_append (priv->pending_frames, frame);

  frame->fence = cogl_framebuffer_add_fence_callback (framebuffer,
                                                      on_frame_drawn,
                                                      frame);
  if (!frame->fence)
    {
      /* Without fences, wait for the GPU */
      cogl_framebuffer_finish (framebuffer);
      on_frame_drawn (NULL, frame);
    }
}

/* A buffer with nothing to wait for (only the cursor moved, or the frame
 * failed), queued behind the pending frames to keep the order */
static void
add_ready_frame (MetaScreenCastStreamSrc *src,
                 struct pw_buffer        *buffer)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  MetaScreenCastPendingFrame *frame;

  frame = g_new0 (MetaScreenCastPendingFrame, 1);
  frame->src = src;
  frame->buffer = buffer;
  frame->ready = TRUE;
  priv->pending_frames = g_list_append (priv->pending_frames, frame);
}

/* The frames the GPU still draws or that are still copied */
static unsigned int
count_frames_in_flight (MetaScreenCastStreamSrc *src)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  unsigned int n = 0;
  GList *l;

  for (l = priv->pending_frames; l; l = l->next)
    {
      MetaScreenCastPendingFrame *frame = l->data;

      if (!frame->ready)
        n++;
    }

  return n;
}

/*
 * drop_pending_frames:
 * @buffer: (nullable): the buffer PipeWire is taking away, or %NULL for
 *   all frames (their buffers are handed back empty)
 */
static void
drop_pending_frames (MetaScreenCastStreamSrc *src,
                     struct pw_buffer        *buffer)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  GList *l;

  l = priv->pending_frames;
  while (l)
    {
      MetaScreenCastPendingFrame *frame = l->data;

      l = l->next;

      if (buffer && frame->buffer != buffer)
        continue;

      if (frame->ready)
        {
          /* Nothing runs for it any more */
          priv->pending_frames = g_list_remove (priv->pending_frames, frame);
          if (!buffer)
            {
              frame->buffer->buffer->datas[0].chunk->size = 0;
              if (priv->pipewire_stream)
                pw_stream_queue_buffer (priv->pipewire_stream,
                                        frame->buffer);
            }
          g_free (frame);
          continue;
        }

      if (frame->fence)
        cogl_framebuffer_cancel_fence_callback (frame->framebuffer,
                                                frame->fence);
      frame->fence = NULL;

      if (frame->pixels)
        {
          /* The buffer's memory can't go while the copy writes to it */
          g_mutex_lock (&priv->copy_mutex);
          while (frame->copying)
            g_cond_wait (&priv->copy_cond, &priv->copy_mutex);
          g_mutex_unlock (&priv->copy_mutex);

          cogl_buffer_unmap (COGL_BUFFER (frame->readback->pixel_buffer));
          frame->pixels = NULL;
        }

      if (buffer)
        {
          /* PipeWire is taking the buffer away: don't hand it back */
          if (frame->readback)
            frame->readback->in_use = FALSE;
          priv->pending_frames = g_list_remove (priv->pending_frames, frame);
          if (frame->copying || frame->size)
            frame->abandoned = TRUE;
          else
            g_free (frame);
        }
      else
        {
          gboolean copy_started = frame->size != 0;
          struct spa_buffer *spa_buffer = frame->buffer->buffer;

          if (frame->readback)
            frame->readback->in_use = FALSE;
          spa_buffer->datas[0].chunk->size = 0;
          priv->pending_frames = g_list_remove (priv->pending_frames, frame);
          if (priv->pipewire_stream)
            pw_stream_queue_buffer (priv->pipewire_stream, frame->buffer);
          if (copy_started)
            frame->abandoned = TRUE;
          else
            g_free (frame);
        }
    }

  /* Frames that waited for a dropped one can go now */
  if (buffer)
    queue_ready_frames (src);

  priv->record_after_pending_frames = FALSE;
}

gboolean
meta_screen_cast_stream_src_pending_follow_up_frame (MetaScreenCastStreamSrc *src)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  return priv->follow_up_frame_source_id != 0;
}

static gboolean
follow_up_frame_cb (gpointer user_data)
{
  MetaScreenCastStreamSrc *src = user_data;
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  priv->follow_up_frame_source_id = 0;
  meta_screen_cast_stream_src_record_follow_up (src);

  return G_SOURCE_REMOVE;
}

static void
maybe_schedule_follow_up_frame (MetaScreenCastStreamSrc *src,
                                int64_t                  timeout_us)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  if (priv->follow_up_frame_source_id)
    return;

  priv->follow_up_frame_source_id = g_timeout_add (us2ms (timeout_us),
                                                   follow_up_frame_cb,
                                                   src);
}

void
meta_screen_cast_stream_src_maybe_record_frame (MetaScreenCastStreamSrc  *src,
                                                MetaScreenCastRecordFlag  flags)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  MetaRectangle crop_rect;
  struct pw_buffer *buffer;
  struct spa_buffer *spa_buffer;
  uint8_t *data = NULL;
  CoglFramebuffer *framebuffer = NULL;
  MetaScreenCastReadback *readback = NULL;
  uint64_t now_us;
  g_autoptr (GError) error = NULL;

  now_us = g_get_monotonic_time ();
  if (priv->video_format.max_framerate.num > 0 &&
      priv->last_frame_timestamp_us != 0)
    {
      int64_t min_interval_us;
      int64_t time_since_last_frame_us;

      min_interval_us =
        ((G_USEC_PER_SEC * priv->video_format.max_framerate.denom) /
         priv->video_format.max_framerate.num);

      time_since_last_frame_us = now_us - priv->last_frame_timestamp_us;
      if (time_since_last_frame_us < min_interval_us)
        {
          int64_t timeout_us;

          timeout_us = min_interval_us - time_since_last_frame_us;
          maybe_schedule_follow_up_frame (src, timeout_us);
          return;
        }
    }

  if (!priv->pipewire_stream)
    return;

  /* Don't queue up more GPU work than the consumer takes frames */
  if (!(flags & META_SCREEN_CAST_RECORD_FLAG_CURSOR_ONLY) &&
      count_frames_in_flight (src) >= MAX_PENDING_FRAMES)
    {
      priv->record_after_pending_frames = TRUE;
      return;
    }

  buffer = pw_stream_dequeue_buffer (priv->pipewire_stream);
  if (!buffer)
    return;

  spa_buffer = buffer->buffer;
  data = spa_buffer->datas[0].data;

  if (spa_buffer->datas[0].type != SPA_DATA_DmaBuf && !data)
    {
      g_critical ("Invalid buffer data");
      return;
    }

  if (!(flags & META_SCREEN_CAST_RECORD_FLAG_CURSOR_ONLY))
    {
      g_clear_handle_id (&priv->follow_up_frame_source_id, g_source_remove);
      if (do_record_frame (src, spa_buffer, data,
                           &framebuffer, &readback, &error))
        {
          struct spa_meta_region *spa_meta_video_crop;

          spa_buffer->datas[0].chunk->size = spa_buffer->datas[0].maxsize;
          spa_buffer->datas[0].chunk->stride = priv->video_stride;

          /* Update VideoCrop if needed */
          spa_meta_video_crop =
            spa_buffer_find_meta_data (spa_buffer, SPA_META_VideoCrop,
                                       sizeof (*spa_meta_video_crop));
          if (spa_meta_video_crop)
            {
              if (meta_screen_cast_stream_src_get_videocrop (src, &crop_rect))
                {
                  spa_meta_video_crop->region.position.x = crop_rect.x;
                  spa_meta_video_crop->region.position.y = crop_rect.y;
                  spa_meta_video_crop->region.size.width = crop_rect.width;
                  spa_meta_video_crop->region.size.height = crop_rect.height;
                }
              else
                {
                  spa_meta_video_crop->region.position.x = 0;
                  spa_meta_video_crop->region.position.y = 0;
                  spa_meta_video_crop->region.size.width = priv->stream_width;
                  spa_meta_video_crop->region.size.height = priv->stream_height;
                }
            }
        }
      else
        {
          g_warning ("Failed to record screen cast frame: %s", error->message);
          spa_buffer->datas[0].chunk->size = 0;
        }
    }
  else
    {
      spa_buffer->datas[0].chunk->size = 0;
    }

  maybe_record_cursor (src, spa_buffer);

  priv->last_frame_timestamp_us = now_us;

  if (framebuffer)
    add_pending_frame (src, buffer, framebuffer, readback);
  else if (priv->pending_frames)
    add_ready_frame (src, buffer);
  else
    pw_stream_queue_buffer (priv->pipewire_stream, buffer);
}

static gboolean
meta_screen_cast_stream_src_is_enabled (MetaScreenCastStreamSrc *src)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  return priv->is_enabled;
}

static void
meta_screen_cast_stream_src_enable (MetaScreenCastStreamSrc *src)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  META_SCREEN_CAST_STREAM_SRC_GET_CLASS (src)->enable (src);

  priv->is_enabled = TRUE;
}

static void
meta_screen_cast_stream_src_disable (MetaScreenCastStreamSrc *src)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  META_SCREEN_CAST_STREAM_SRC_GET_CLASS (src)->disable (src);

  g_clear_handle_id (&priv->follow_up_frame_source_id, g_source_remove);
  drop_pending_frames (src, NULL);

  priv->is_enabled = FALSE;
}

static void
on_stream_state_changed (void                 *data,
                         enum pw_stream_state  old,
                         enum pw_stream_state  state,
                         const char           *error_message)
{
  MetaScreenCastStreamSrc *src = data;
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  switch (state)
    {
    case PW_STREAM_STATE_ERROR:
      g_warning ("pipewire stream error: %s", error_message);
      if (meta_screen_cast_stream_src_is_enabled (src))
        meta_screen_cast_stream_src_disable (src);
      priv->emit_closed_after_dispatch = TRUE;
      break;
    case PW_STREAM_STATE_PAUSED:
      if (priv->node_id == SPA_ID_INVALID && priv->pipewire_stream)
        {
          priv->node_id = pw_stream_get_node_id (priv->pipewire_stream);
          g_signal_emit (src, signals[READY], 0, (unsigned int) priv->node_id);
        }
      if (meta_screen_cast_stream_src_is_enabled (src))
        meta_screen_cast_stream_src_disable (src);
      break;
    case PW_STREAM_STATE_STREAMING:
      if (!meta_screen_cast_stream_src_is_enabled (src))
        meta_screen_cast_stream_src_enable (src);
      break;
    case PW_STREAM_STATE_UNCONNECTED:
    case PW_STREAM_STATE_CONNECTING:
      break;
    }
}

static void
on_stream_param_changed (void                 *data,
                         uint32_t              id,
                         const struct spa_pod *format)
{
  MetaScreenCastStreamSrc *src = data;
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  uint8_t params_buffer[1024];
  int32_t width, height, stride, size;
  struct spa_pod_builder pod_builder;
  const struct spa_pod *params[3];
  const int bpp = 4;

  if (!format || id != SPA_PARAM_Format)
    return;

  spa_format_video_raw_parse (format,
                              &priv->video_format);

  width = priv->video_format.size.width;
  height = priv->video_format.size.height;
  stride = SPA_ROUND_UP_N (width * bpp, 4);
  size = height * stride;

  priv->video_stride = stride;

  pod_builder = SPA_POD_BUILDER_INIT (params_buffer, sizeof (params_buffer));

  params[0] = spa_pod_builder_add_object (
    &pod_builder,
    SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
    SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int (16, 2, 16),
    SPA_PARAM_BUFFERS_blocks, SPA_POD_Int (1),
    SPA_PARAM_BUFFERS_size, SPA_POD_Int (size),
    SPA_PARAM_BUFFERS_stride, SPA_POD_Int (stride),
    SPA_PARAM_BUFFERS_align, SPA_POD_Int (16));

  params[1] = spa_pod_builder_add_object (
    &pod_builder,
    SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
    SPA_PARAM_META_type, SPA_POD_Id (SPA_META_VideoCrop),
    SPA_PARAM_META_size, SPA_POD_Int (sizeof (struct spa_meta_region)));

  params[2] = spa_pod_builder_add_object (
    &pod_builder,
    SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
    SPA_PARAM_META_type, SPA_POD_Id (SPA_META_Cursor),
    SPA_PARAM_META_size, SPA_POD_Int (CURSOR_META_SIZE (384, 384)));

  pw_stream_update_params (priv->pipewire_stream, params, G_N_ELEMENTS (params));
}

static void
on_stream_add_buffer (void             *data,
                      struct pw_buffer *buffer)
{
  MetaScreenCastStreamSrc *src = data;
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  CoglContext *context =
    clutter_backend_get_cogl_context (clutter_get_default_backend ());
  CoglRenderer *renderer = cogl_context_get_renderer (context);
  g_autoptr (GError) error = NULL;
  CoglDmaBufHandle *dmabuf_handle;
  struct spa_buffer *spa_buffer = buffer->buffer;
  struct spa_data *spa_data = spa_buffer->datas;
  const int bpp = 4;
  int stride;

  stride = SPA_ROUND_UP_N (priv->video_format.size.width * bpp, 4);

  spa_data[0].mapoffset = 0;
  spa_data[0].maxsize = stride * priv->video_format.size.height;

  dmabuf_handle = cogl_renderer_create_dma_buf (renderer,
                                                priv->stream_width,
                                                priv->stream_height,
                                                &error);

  if (error)
    g_debug ("Error exporting DMA buffer handle: %s", error->message);

  if (dmabuf_handle)
    {
      spa_data[0].type = SPA_DATA_DmaBuf;
      spa_data[0].flags = SPA_DATA_FLAG_READWRITE;
      spa_data[0].fd = cogl_dma_buf_handle_get_fd (dmabuf_handle);
      spa_data[0].data = NULL;

      g_hash_table_insert (priv->dmabuf_handles,
                           GINT_TO_POINTER (spa_data[0].fd),
                           dmabuf_handle);
    }
  else
    {
      unsigned int seals;

      /* Fallback to a memfd buffer */
      spa_data[0].type = SPA_DATA_MemFd;
      spa_data[0].flags = SPA_DATA_FLAG_READWRITE;
      spa_data[0].fd = memfd_create ("muffin-screen-cast-memfd",
                                     MFD_CLOEXEC | MFD_ALLOW_SEALING);
      if (spa_data[0].fd == -1)
        {
          g_critical ("Can't create memfd: %m");
          return;
        }
      spa_data[0].mapoffset = 0;
      spa_data[0].maxsize = stride * priv->video_format.size.height;

      if (ftruncate (spa_data[0].fd, spa_data[0].maxsize) < 0)
        {
          g_critical ("Can't truncate to %d: %m", spa_data[0].maxsize);
          return;
        }

      seals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
      if (fcntl (spa_data[0].fd, F_ADD_SEALS, seals) == -1)
        g_warning ("Failed to add seals: %m");

      spa_data[0].data = mmap (NULL,
                               spa_data[0].maxsize,
                               PROT_READ | PROT_WRITE,
                               MAP_SHARED,
                               spa_data[0].fd,
                               spa_data[0].mapoffset);
      if (spa_data[0].data == MAP_FAILED)
        {
          g_critical ("Failed to mmap memory: %m");
          return;
        }
    }
}

static void
on_stream_remove_buffer (void             *data,
                         struct pw_buffer *buffer)
{
  MetaScreenCastStreamSrc *src = data;
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  struct spa_buffer *spa_buffer = buffer->buffer;
  struct spa_data *spa_data = spa_buffer->datas;

  drop_pending_frames (src, buffer);

  if (spa_data[0].type == SPA_DATA_DmaBuf)
    {
      if (!g_hash_table_remove (priv->dmabuf_handles, GINT_TO_POINTER (spa_data[0].fd)))
        g_critical ("Failed to remove non-exported DMA buffer");
    }
  else if (spa_data[0].type == SPA_DATA_MemFd)
    {
      munmap (spa_data[0].data, spa_data[0].maxsize);
      close (spa_data[0].fd);
    }
}

static const struct pw_stream_events stream_events = {
  PW_VERSION_STREAM_EVENTS,
  .state_changed = on_stream_state_changed,
  .param_changed = on_stream_param_changed,
  .add_buffer = on_stream_add_buffer,
  .remove_buffer = on_stream_remove_buffer,
};

static struct pw_stream *
create_pipewire_stream (MetaScreenCastStreamSrc  *src,
                        GError                  **error)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  struct pw_stream *pipewire_stream;
  uint8_t buffer[1024];
  struct spa_pod_builder pod_builder =
    SPA_POD_BUILDER_INIT (buffer, sizeof (buffer));
  float frame_rate;
  MetaFraction frame_rate_fraction;
  struct spa_fraction max_framerate;
  struct spa_fraction min_framerate;
  const struct spa_pod *params[1];
  int result;

  priv->node_id = SPA_ID_INVALID;

  pipewire_stream = pw_stream_new (priv->pipewire_core,
                                   "meta-screen-cast-src",
                                   NULL);
  if (!pipewire_stream)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Failed to create PipeWire stream: %s",
                   strerror (errno));
      return NULL;
    }

  meta_screen_cast_stream_src_get_specs (src,
                                         &priv->stream_width,
                                         &priv->stream_height,
                                         &frame_rate);
  frame_rate_fraction = meta_fraction_from_double (frame_rate);

  min_framerate = SPA_FRACTION (1, 1);
  max_framerate = SPA_FRACTION (frame_rate_fraction.num,
                                frame_rate_fraction.denom);

  params[0] = spa_pod_builder_add_object (
    &pod_builder,
    SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
    SPA_FORMAT_mediaType, SPA_POD_Id (SPA_MEDIA_TYPE_video),
    SPA_FORMAT_mediaSubtype, SPA_POD_Id (SPA_MEDIA_SUBTYPE_raw),
    SPA_FORMAT_VIDEO_format, SPA_POD_Id (SPA_VIDEO_FORMAT_BGRx),
    SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle (&SPA_RECTANGLE (priv->stream_width,
                                                              priv->stream_height)),
    SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction (&SPA_FRACTION (0, 1)),
    SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction (&max_framerate,
                                                                  &min_framerate,
                                                                  &max_framerate));

  pw_stream_add_listener (pipewire_stream,
                          &priv->pipewire_stream_listener,
                          &stream_events,
                          src);

  result = pw_stream_connect (pipewire_stream,
                              PW_DIRECTION_OUTPUT,
                              SPA_ID_INVALID,
                              (PW_STREAM_FLAG_DRIVER |
                               PW_STREAM_FLAG_ALLOC_BUFFERS),
                              params, G_N_ELEMENTS (params));
  if (result != 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Could not connect: %s", spa_strerror (result));
      return NULL;
    }

  return pipewire_stream;
}

static void
on_core_error (void       *data,
               uint32_t    id,
	       int         seq,
	       int         res,
	       const char *message)
{
  MetaScreenCastStreamSrc *src = data;
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  g_warning ("pipewire remote error: id:%u %s", id, message);

  if (id == PW_ID_CORE && res == -EPIPE)
    {
      if (meta_screen_cast_stream_src_is_enabled (src))
        meta_screen_cast_stream_src_disable (src);
      priv->emit_closed_after_dispatch = TRUE;
    }
}

static gboolean
pipewire_loop_source_prepare (GSource *base,
                              int     *timeout)
{
  *timeout = -1;
  return FALSE;
}

static gboolean
pipewire_loop_source_dispatch (GSource     *source,
                               GSourceFunc  callback,
                               gpointer     user_data)
{
  MetaPipeWireSource *pipewire_source = (MetaPipeWireSource *) source;
  MetaScreenCastStreamSrc *src = pipewire_source->src;
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);
  int result;

  result = pw_loop_iterate (pipewire_source->pipewire_loop, 0);
  if (result < 0)
    g_warning ("pipewire_loop_iterate failed: %s", spa_strerror (result));

  if (priv->emit_closed_after_dispatch)
    g_signal_emit (src, signals[CLOSED], 0);

  return TRUE;
}

static void
pipewire_loop_source_finalize (GSource *source)
{
  MetaPipeWireSource *pipewire_source = (MetaPipeWireSource *) source;

  pw_loop_leave (pipewire_source->pipewire_loop);
  pw_loop_destroy (pipewire_source->pipewire_loop);
}

static GSourceFuncs pipewire_source_funcs =
{
  pipewire_loop_source_prepare,
  NULL,
  pipewire_loop_source_dispatch,
  pipewire_loop_source_finalize
};

static MetaPipeWireSource *
create_pipewire_source (MetaScreenCastStreamSrc *src)
{
  MetaPipeWireSource *pipewire_source;

  pipewire_source =
    (MetaPipeWireSource *) g_source_new (&pipewire_source_funcs,
                                         sizeof (MetaPipeWireSource));
  pipewire_source->src = src;
  pipewire_source->pipewire_loop = pw_loop_new (NULL);
  if (!pipewire_source->pipewire_loop)
    {
      g_source_unref ((GSource *) pipewire_source);
      return NULL;
    }

  g_source_add_unix_fd (&pipewire_source->base,
                        pw_loop_get_fd (pipewire_source->pipewire_loop),
                        G_IO_IN | G_IO_ERR);

  pw_loop_enter (pipewire_source->pipewire_loop);
  g_source_attach (&pipewire_source->base, NULL);

  return pipewire_source;
}

static const struct pw_core_events core_events = {
  PW_VERSION_CORE_EVENTS,
  .error = on_core_error,
};

static gboolean
meta_screen_cast_stream_src_initable_init (GInitable     *initable,
                                           GCancellable  *cancellable,
                                           GError       **error)
{
  MetaScreenCastStreamSrc *src = META_SCREEN_CAST_STREAM_SRC (initable);
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  priv->pipewire_source = create_pipewire_source (src);
  if (!priv->pipewire_source)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Failed to create PipeWire source");
      return FALSE;
    }

  priv->pipewire_context = pw_context_new (priv->pipewire_source->pipewire_loop,
                                           NULL, 0);
  if (!priv->pipewire_context)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Failed to create pipewire context");
      return FALSE;
    }

  priv->pipewire_core = pw_context_connect (priv->pipewire_context, NULL, 0);
  if (!priv->pipewire_core)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Couldn't connect pipewire context");
      return FALSE;
    }

  pw_core_add_listener (priv->pipewire_core,
                        &priv->pipewire_core_listener,
                        &core_events,
                        src);

  priv->pipewire_stream = create_pipewire_stream (src, error);
  if (!priv->pipewire_stream)
    return FALSE;

  return TRUE;
}

static void
meta_screen_cast_stream_src_init_initable_iface (GInitableIface *iface)
{
  iface->init = meta_screen_cast_stream_src_initable_init;
}

MetaScreenCastStream *
meta_screen_cast_stream_src_get_stream (MetaScreenCastStreamSrc *src)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  return priv->stream;
}

static void
meta_screen_cast_stream_src_finalize (GObject *object)
{
  MetaScreenCastStreamSrc *src = META_SCREEN_CAST_STREAM_SRC (object);
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  unsigned int i;

  if (meta_screen_cast_stream_src_is_enabled (src))
    meta_screen_cast_stream_src_disable (src);

  drop_pending_frames (src, NULL);
  g_clear_pointer (&priv->pipewire_stream, pw_stream_destroy);
  g_mutex_clear (&priv->copy_mutex);
  g_cond_clear (&priv->copy_cond);
  for (i = 0; i < G_N_ELEMENTS (priv->readbacks); i++)
    clear_readback (&priv->readbacks[i]);
  g_clear_pointer (&priv->dmabuf_handles, g_hash_table_destroy);
  g_clear_pointer (&priv->pipewire_core, pw_core_disconnect);
  g_clear_pointer (&priv->pipewire_context, pw_context_destroy);
  g_source_destroy (&priv->pipewire_source->base);
  g_source_unref (&priv->pipewire_source->base);

  G_OBJECT_CLASS (meta_screen_cast_stream_src_parent_class)->finalize (object);
}

static void
meta_screen_cast_stream_src_set_property (GObject      *object,
                                          guint         prop_id,
                                          const GValue *value,
                                          GParamSpec   *pspec)
{
  MetaScreenCastStreamSrc *src = META_SCREEN_CAST_STREAM_SRC (object);
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  switch (prop_id)
    {
    case PROP_STREAM:
      priv->stream = g_value_get_object (value);
      break;;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
meta_screen_cast_stream_src_get_property (GObject    *object,
                                          guint       prop_id,
                                          GValue     *value,
                                          GParamSpec *pspec)
{
  MetaScreenCastStreamSrc *src = META_SCREEN_CAST_STREAM_SRC (object);
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  switch (prop_id)
    {
    case PROP_STREAM:
      g_value_set_object (value, priv->stream);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
meta_screen_cast_stream_src_init (MetaScreenCastStreamSrc *src)
{
  MetaScreenCastStreamSrcPrivate *priv =
    meta_screen_cast_stream_src_get_instance_private (src);

  priv->dmabuf_handles =
    g_hash_table_new_full (NULL, NULL, NULL,
                           (GDestroyNotify) cogl_dma_buf_handle_free);
  g_mutex_init (&priv->copy_mutex);
  g_cond_init (&priv->copy_cond);
}

static void
meta_screen_cast_stream_src_class_init (MetaScreenCastStreamSrcClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = meta_screen_cast_stream_src_finalize;
  object_class->set_property = meta_screen_cast_stream_src_set_property;
  object_class->get_property = meta_screen_cast_stream_src_get_property;

  g_object_class_install_property (object_class,
                                   PROP_STREAM,
                                   g_param_spec_object ("stream",
                                                        "stream",
                                                        "MetaScreenCastStream",
                                                        META_TYPE_SCREEN_CAST_STREAM,
                                                        G_PARAM_READWRITE |
                                                        G_PARAM_CONSTRUCT_ONLY |
                                                        G_PARAM_STATIC_STRINGS));

  signals[READY] = g_signal_new ("ready",
                                 G_TYPE_FROM_CLASS (klass),
                                 G_SIGNAL_RUN_LAST,
                                 0,
                                 NULL, NULL, NULL,
                                 G_TYPE_NONE, 1,
                                 G_TYPE_UINT);
  signals[CLOSED] = g_signal_new ("closed",
                                  G_TYPE_FROM_CLASS (klass),
                                  G_SIGNAL_RUN_LAST,
                                  0,
                                  NULL, NULL, NULL,
                                  G_TYPE_NONE, 0);
}
