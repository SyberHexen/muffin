/*
 * Copyright (C) 2013-2019 Red Hat
 * Copyright (C) 2018 DisplayLink (UK) Ltd.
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
 */

#include "config.h"

#include "backends/native/meta-kms-plane-private.h"

#include <drm_fourcc.h>
#include <stdio.h>
#include <string.h>

/* The uapi value, for older libdrm headers */
#ifndef DRM_MODE_OBJECT_COLOROP
#define DRM_MODE_OBJECT_COLOROP 0xfafafafa
#endif

#include "backends/meta-color-transform.h"
#include "backends/meta-monitor-transform.h"
#include "backends/native/meta-kms-crtc.h"
#include "backends/native/meta-kms-impl-device.h"
#include "backends/native/meta-kms-update-private.h"

typedef struct _MetaKmsPlaneCursorSizeHint
{
  int width;
  int height;
} MetaKmsPlaneCursorSizeHint;

struct _MetaKmsPlane
{
  GObject parent;

  MetaKmsPlaneType type;
  gboolean is_fake;

  uint32_t id;

  uint32_t possible_crtcs;

  uint32_t rotation_prop_id;
  uint32_t rotation_map[META_MONITOR_N_TRANSFORMS];
  uint32_t all_hw_transforms;

  /*
   * primary plane's supported formats and maybe modifiers
   * key: GUINT_TO_POINTER (format)
   * value: owned GArray* (uint64_t modifier), or NULL
   */
  GHashTable *formats_modifiers;

  /* cursor plane sizes advertised through the SIZE_HINTS property */
  GArray *cursor_size_hints;

  MetaKmsBt2100Pipeline *bt2100_pipeline;

  MetaKmsDevice *device;
};

G_DEFINE_TYPE (MetaKmsPlane, meta_kms_plane, G_TYPE_OBJECT)

MetaKmsDevice *
meta_kms_plane_get_device (MetaKmsPlane *plane)
{
  return plane->device;
}

gboolean
meta_kms_plane_is_fake (MetaKmsPlane *plane)
{
  return plane->is_fake;
}

uint32_t
meta_kms_plane_get_id (MetaKmsPlane *plane)
{
  g_return_val_if_fail (!plane->is_fake, 0);

  return plane->id;
}

MetaKmsPlaneType
meta_kms_plane_get_plane_type (MetaKmsPlane *plane)
{
  return plane->type;
}

void
meta_kms_plane_update_set_rotation (MetaKmsPlane           *plane,
                                    MetaKmsPlaneAssignment *plane_assignment,
                                    MetaMonitorTransform    transform)
{
  g_return_if_fail (meta_kms_plane_is_transform_handled (plane, transform));

  meta_kms_plane_assignment_set_plane_property (plane_assignment,
                                                plane->rotation_prop_id,
                                                plane->rotation_map[transform]);
}

gboolean
meta_kms_plane_is_transform_handled (MetaKmsPlane         *plane,
                                     MetaMonitorTransform  transform)
{
  switch (transform)
    {
    case META_MONITOR_TRANSFORM_NORMAL:
    case META_MONITOR_TRANSFORM_180:
    case META_MONITOR_TRANSFORM_FLIPPED:
    case META_MONITOR_TRANSFORM_FLIPPED_180:
      break;
    case META_MONITOR_TRANSFORM_90:
    case META_MONITOR_TRANSFORM_270:
    case META_MONITOR_TRANSFORM_FLIPPED_90:
    case META_MONITOR_TRANSFORM_FLIPPED_270:
      /*
       * Blacklist these transforms as testing shows that they don't work
       * anyway, e.g. due to the wrong buffer modifiers. They might as well be
       * less optimal due to the complexity dealing with rotation at scan-out,
       * potentially resulting in higher power consumption.
       */
      return FALSE;
    }
  return plane->all_hw_transforms & (1 << transform);
}

GArray *
meta_kms_plane_get_modifiers_for_format (MetaKmsPlane *plane,
                                         uint32_t      format)
{
  return g_hash_table_lookup (plane->formats_modifiers,
                              GUINT_TO_POINTER (format));
}

GArray *
meta_kms_plane_copy_drm_format_list (MetaKmsPlane *plane)
{
  GArray *formats;
  GHashTableIter it;
  gpointer key;
  unsigned int n_formats_modifiers;

  n_formats_modifiers = g_hash_table_size (plane->formats_modifiers);
  formats = g_array_sized_new (FALSE, FALSE,
                               sizeof (uint32_t),
                               n_formats_modifiers);
  g_hash_table_iter_init (&it, plane->formats_modifiers);
  while (g_hash_table_iter_next (&it, &key, NULL))
    {
      uint32_t drm_format = GPOINTER_TO_UINT (key);

      g_array_append_val (formats, drm_format);
    }

  return formats;
}

gboolean
meta_kms_plane_is_format_supported (MetaKmsPlane *plane,
                                    uint32_t      drm_format)
{
  return g_hash_table_lookup_extended (plane->formats_modifiers,
                                       GUINT_TO_POINTER (drm_format),
                                       NULL, NULL);
}

gboolean
meta_kms_plane_is_usable_with (MetaKmsPlane *plane,
                               MetaKmsCrtc  *crtc)
{
  return !!(plane->possible_crtcs & (1 << meta_kms_crtc_get_idx (crtc)));
}

gboolean
meta_kms_plane_get_optimal_cursor_size (MetaKmsPlane *plane,
                                        int           required_width,
                                        int           required_height,
                                        int          *out_width,
                                        int          *out_height)
{
  int best_width = 0;
  int best_height = 0;
  guint i;

  for (i = 0; i < plane->cursor_size_hints->len; i++)
    {
      MetaKmsPlaneCursorSizeHint *hint =
        &g_array_index (plane->cursor_size_hints,
                        MetaKmsPlaneCursorSizeHint, i);

      if (hint->width < required_width || hint->height < required_height)
        continue;

      if (best_width == 0 ||
          hint->width * hint->height < best_width * best_height)
        {
          best_width = hint->width;
          best_height = hint->height;
        }
    }

  if (best_width == 0)
    return FALSE;

  *out_width = best_width;
  *out_height = best_height;
  return TRUE;
}

static void
parse_rotations (MetaKmsPlane       *plane,
                 MetaKmsImplDevice  *impl_device,
                 drmModePropertyPtr  prop)
{
  int i;

  for (i = 0; i < prop->count_enums; i++)
    {
      MetaMonitorTransform transform = -1;

      if (strcmp (prop->enums[i].name, "rotate-0") == 0)
        transform = META_MONITOR_TRANSFORM_NORMAL;
      else if (strcmp (prop->enums[i].name, "rotate-90") == 0)
        transform = META_MONITOR_TRANSFORM_90;
      else if (strcmp (prop->enums[i].name, "rotate-180") == 0)
        transform = META_MONITOR_TRANSFORM_180;
      else if (strcmp (prop->enums[i].name, "rotate-270") == 0)
        transform = META_MONITOR_TRANSFORM_270;

      if (transform != -1)
        {
          plane->all_hw_transforms |= 1 << transform;
          plane->rotation_map[transform] = 1 << prop->enums[i].value;
        }
    }
}

static void
init_rotations (MetaKmsPlane            *plane,
                MetaKmsImplDevice       *impl_device,
                drmModeObjectProperties *drm_plane_props)
{
  drmModePropertyPtr prop;
  int idx;

  prop = meta_kms_impl_device_find_property (impl_device, drm_plane_props,
                                             "rotation", &idx);
  if (prop)
    {
      plane->rotation_prop_id = drm_plane_props->props[idx];
      parse_rotations (plane, impl_device, prop);
      drmModeFreeProperty (prop);
    }
}

static inline uint32_t *
drm_formats_ptr (struct drm_format_modifier_blob *blob)
{
  return (uint32_t *) (((char *) blob) + blob->formats_offset);
}

static inline struct drm_format_modifier *
drm_modifiers_ptr (struct drm_format_modifier_blob *blob)
{
  return (struct drm_format_modifier *) (((char *) blob) +
                                         blob->modifiers_offset);
}

static void
free_modifier_array (GArray *array)
{
  if (!array)
    return;

  g_array_free (array, TRUE);
}

static void
parse_formats (MetaKmsPlane      *plane,
               MetaKmsImplDevice *impl_device,
               uint32_t           blob_id)
{
  int fd;
  drmModePropertyBlobPtr blob;
  struct drm_format_modifier_blob *blob_fmt;
  uint32_t *formats;
  struct drm_format_modifier *drm_modifiers;
  unsigned int fmt_i, mod_i;

  g_return_if_fail (g_hash_table_size (plane->formats_modifiers) == 0);

  if (blob_id == 0)
    return;

  fd = meta_kms_impl_device_get_fd (impl_device);
  blob = drmModeGetPropertyBlob (fd, blob_id);
  if (!blob)
    return;

  if (blob->length < sizeof (struct drm_format_modifier_blob))
    {
      drmModeFreePropertyBlob (blob);
      return;
    }

  blob_fmt = blob->data;

  formats = drm_formats_ptr (blob_fmt);
  drm_modifiers = drm_modifiers_ptr (blob_fmt);

  for (fmt_i = 0; fmt_i < blob_fmt->count_formats; fmt_i++)
    {
      GArray *modifiers = g_array_new (FALSE, FALSE, sizeof (uint64_t));

      for (mod_i = 0; mod_i < blob_fmt->count_modifiers; mod_i++)
        {
          struct drm_format_modifier *drm_modifier = &drm_modifiers[mod_i];

          /*
           * The modifier advertisement blob is partitioned into groups of
           * 64 formats.
           */
          if (fmt_i < drm_modifier->offset || fmt_i > drm_modifier->offset + 63)
            continue;

          if (!(drm_modifier->formats & (1 << (fmt_i - drm_modifier->offset))))
            continue;

          g_array_append_val (modifiers, drm_modifier->modifier);
        }

      if (modifiers->len == 0)
        {
          free_modifier_array (modifiers);
          modifiers = NULL;
        }

      g_hash_table_insert (plane->formats_modifiers,
                           GUINT_TO_POINTER (formats[fmt_i]),
                           modifiers);
    }

  drmModeFreePropertyBlob (blob);
}

static void
set_formats_from_array (MetaKmsPlane   *plane,
                        const uint32_t *formats,
                        size_t          n_formats)
{
  size_t i;

  for (i = 0; i < n_formats; i++)
    {
      g_hash_table_insert (plane->formats_modifiers,
                           GUINT_TO_POINTER (formats[i]), NULL);
    }
}

/*
 * In case the DRM driver does not expose a format list for the
 * primary plane (does not support universal planes nor
 * IN_FORMATS property), hardcode something that is probably supported.
 */
static const uint32_t drm_default_formats[] =
  {
    /* The format everything should always support by convention */
    DRM_FORMAT_XRGB8888,
#if G_BYTE_ORDER == G_LITTLE_ENDIAN
    /* OpenGL GL_RGBA, GL_UNSIGNED_BYTE format, hopefully supported */
    DRM_FORMAT_XBGR8888
#endif
  };

static void
init_formats (MetaKmsPlane            *plane,
              MetaKmsImplDevice       *impl_device,
              drmModePlane            *drm_plane,
              drmModeObjectProperties *drm_plane_props)
{
  drmModePropertyPtr prop;
  int idx;

  prop = meta_kms_impl_device_find_property (impl_device, drm_plane_props,
                                             "IN_FORMATS", &idx);
  if (prop)
    {
      uint32_t blob_id;

      blob_id = drm_plane_props->prop_values[idx];
      parse_formats (plane, impl_device, blob_id);
      drmModeFreeProperty (prop);
    }

  if (g_hash_table_size (plane->formats_modifiers) == 0)
    {
      set_formats_from_array (plane,
                              drm_plane->formats,
                              drm_plane->count_formats);
    }

  /* final formats fallback to something hardcoded */
  if (g_hash_table_size (plane->formats_modifiers) == 0)
    {
      set_formats_from_array (plane,
                              drm_default_formats,
                              G_N_ELEMENTS (drm_default_formats));
    }
}

static void
parse_size_hints (MetaKmsPlane      *plane,
                  MetaKmsImplDevice *impl_device,
                  uint32_t           blob_id)
{
  int fd;
  drmModePropertyBlobPtr blob;
  const uint16_t *hints;
  size_t n_hints, i;

  g_return_if_fail (plane->cursor_size_hints->len == 0);

  if (blob_id == 0)
    return;

  fd = meta_kms_impl_device_get_fd (impl_device);
  blob = drmModeGetPropertyBlob (fd, blob_id);
  if (!blob)
    return;

  /* The SIZE_HINTS blob is an array of { uint16 width, uint16 height }. */
  hints = blob->data;
  n_hints = blob->length / (2 * sizeof (uint16_t));

  for (i = 0; i < n_hints; i++)
    {
      MetaKmsPlaneCursorSizeHint hint;

      hint.width = hints[i * 2];
      hint.height = hints[i * 2 + 1];
      g_array_append_val (plane->cursor_size_hints, hint);
    }

  drmModeFreePropertyBlob (blob);
}

static void
init_size_hints (MetaKmsPlane            *plane,
                 MetaKmsImplDevice       *impl_device,
                 drmModeObjectProperties *drm_plane_props)
{
  drmModePropertyPtr prop;
  int idx;

  prop = meta_kms_impl_device_find_property (impl_device, drm_plane_props,
                                             "SIZE_HINTS", &idx);
  if (prop)
    {
      uint32_t blob_id;

      blob_id = drm_plane_props->prop_values[idx];
      parse_size_hints (plane, impl_device, blob_id);
      drmModeFreeProperty (prop);
    }
}

/* The value of the enum property @prop named @name, or -1 */
static int64_t
find_enum_value (drmModePropertyPtr  prop,
                 const char         *name)
{
  int i;

  for (i = 0; i < prop->count_enums; i++)
    {
      if (strcmp (prop->enums[i].name, name) == 0)
        return (int64_t) prop->enums[i].value;
    }

  return -1;
}

static const char *
colorop_role_name (MetaKmsColoropRole role)
{
  switch (role)
    {
    case META_KMS_COLOROP_ROLE_BYPASS:
      return "bypass";
    case META_KMS_COLOROP_ROLE_YUV:
      return "YCbCr";
    case META_KMS_COLOROP_ROLE_DECODE:
      return "decode";
    case META_KMS_COLOROP_ROLE_SCALE:
      return "scale";
    case META_KMS_COLOROP_ROLE_MATRIX:
      return "matrix";
    case META_KMS_COLOROP_ROLE_ENCODE:
      return "encode";
    case META_KMS_COLOROP_ROLE_LUT3D:
      return "3D LUT";
    }

  g_assert_not_reached ();
}

/*
 * Reads the colorop @colorop_id into @op and gives it the next role of a
 * BT.2100 pipeline it can take (@next_role, advanced when taken); any other
 * operation is bypassed, so needs a BYPASS property. Returns the next
 * colorop's id, 0 at the end of the chain, or -1 if the pipeline can't be
 * used.
 */
/* The FIXED_MATRIX_TYPE names (drm_colorop.c) of the YCbCr conversions */
static const char * const yuv_matrix_type_names[META_KMS_N_YUV_MATRICES] = {
  [META_KMS_YUV_MATRIX_BT601_FULL] = "YCbCr 601 Full to RGB",
  [META_KMS_YUV_MATRIX_BT601_LIMITED] = "YCbCr 601 Limited to RGB",
  [META_KMS_YUV_MATRIX_BT709_FULL] = "YCbCr 709 Full to RGB",
  [META_KMS_YUV_MATRIX_BT709_LIMITED] = "YCbCr 709 Limited to RGB",
  [META_KMS_YUV_MATRIX_BT2020_FULL] = "YCbCr 2020 NC Full to RGB",
  [META_KMS_YUV_MATRIX_BT2020_LIMITED] = "YCbCr 2020 NC Limited to RGB",
};

static int64_t
parse_bt2100_colorop (MetaKmsImplDevice  *impl_device,
                      uint32_t            colorop_id,
                      MetaKmsColorop     *op,
                      MetaKmsColoropRole *next_role)
{
  int fd = meta_kms_impl_device_get_fd (impl_device);
  drmModeObjectProperties *props;
  const char *type = NULL;
  int64_t decode_curve = -1;
  int64_t encode_curve = -1;
  int64_t next = -1;
  uint32_t i;

  props = drmModeObjectGetProperties (fd, colorop_id, DRM_MODE_OBJECT_COLOROP);
  if (!props)
    return -1;

  *op = (MetaKmsColorop) { .id = colorop_id };
  for (i = 0; i < META_KMS_N_YUV_MATRICES; i++)
    op->yuv_matrix_types[i] = -1;

  for (i = 0; i < props->count_props; i++)
    {
      drmModePropertyPtr prop;

      prop = drmModeGetProperty (fd, props->props[i]);
      if (!prop)
        continue;

      if (strcmp (prop->name, "TYPE") == 0)
        {
          int j;

          for (j = 0; j < prop->count_enums; j++)
            {
              if (prop->enums[j].value == props->prop_values[i])
                type = g_intern_string (prop->enums[j].name);
            }
        }
      else if (strcmp (prop->name, "NEXT") == 0)
        next = (int64_t) props->prop_values[i];
      else if (strcmp (prop->name, "BYPASS") == 0)
        op->bypass_prop_id = prop->prop_id;
      else if (strcmp (prop->name, "CURVE_1D_TYPE") == 0)
        {
          op->curve_1d_type_prop_id = prop->prop_id;
          /* The views' SDR encoding (see meta-color-transform.c) */
          decode_curve = find_enum_value (prop,
                                          meta_color_transform_sdr_transfer_is_srgb () ?
                                          "sRGB EOTF" : "Gamma 2.2");
          /* 1.0 = 80 nits, so SDR white is a multiple of it */
          encode_curve = find_enum_value (prop, "PQ 125 Inverse EOTF");
        }
      else if (strcmp (prop->name, "MULTIPLIER") == 0)
        op->multiplier_prop_id = prop->prop_id;
      else if (strcmp (prop->name, "DATA") == 0)
        op->data_prop_id = prop->prop_id;
      else if (strcmp (prop->name, "SIZE") == 0)
        op->lut3d_size = (uint32_t) props->prop_values[i];
      else if (strcmp (prop->name, "FIXED_MATRIX_TYPE") == 0)
        {
          int j;

          op->fixed_matrix_type_prop_id = prop->prop_id;
          for (j = META_KMS_YUV_MATRIX_NONE + 1; j < META_KMS_N_YUV_MATRICES; j++)
            op->yuv_matrix_types[j] = find_enum_value (prop,
                                                       yuv_matrix_type_names[j]);
        }

      drmModeFreeProperty (prop);
    }
  drmModeFreeObjectProperties (props);

  if (!type)
    return -1;

  switch (*next_role)
    {
    case META_KMS_COLOROP_ROLE_DECODE:
      /* Ahead of the decode (Y'CbCr is converted before it), for YCbCr
       * buffers scanned out */
      if (g_str_equal (type, "Fixed Matrix") && op->fixed_matrix_type_prop_id)
        {
          op->role = META_KMS_COLOROP_ROLE_YUV;
        }
      else if (g_str_equal (type, "1D Curve") && decode_curve >= 0)
        {
          op->role = META_KMS_COLOROP_ROLE_DECODE;
          op->curve_1d_type = decode_curve;
          *next_role = META_KMS_COLOROP_ROLE_SCALE;
        }
      break;
    case META_KMS_COLOROP_ROLE_SCALE:
    case META_KMS_COLOROP_ROLE_MATRIX:
      if (*next_role == META_KMS_COLOROP_ROLE_SCALE &&
          g_str_equal (type, "Multiplier") && op->multiplier_prop_id)
        {
          op->role = META_KMS_COLOROP_ROLE_SCALE;
          *next_role = META_KMS_COLOROP_ROLE_MATRIX;
        }
      else if (g_str_equal (type, "3x4 Matrix") && op->data_prop_id)
        {
          op->role = META_KMS_COLOROP_ROLE_MATRIX;
          *next_role = META_KMS_COLOROP_ROLE_ENCODE;
        }
      break;
    case META_KMS_COLOROP_ROLE_ENCODE:
      if (g_str_equal (type, "1D Curve") && encode_curve >= 0)
        {
          op->role = META_KMS_COLOROP_ROLE_ENCODE;
          op->curve_1d_type = encode_curve;
          *next_role = META_KMS_COLOROP_ROLE_LUT3D;
        }
      break;
    case META_KMS_COLOROP_ROLE_LUT3D:
      /* In PQ, after the encode (as a shaper) */
      if (g_str_equal (type, "3D LUT") && op->data_prop_id &&
          op->lut3d_size >= 2)
        {
          op->role = META_KMS_COLOROP_ROLE_LUT3D;
          *next_role = META_KMS_COLOROP_ROLE_BYPASS;
        }
      break;
    case META_KMS_COLOROP_ROLE_BYPASS:
    case META_KMS_COLOROP_ROLE_YUV:     /* taken ahead of the decode, never next */
      break;
    }

  if (op->role != META_KMS_COLOROP_ROLE_LUT3D)
    op->lut3d_size = 0;

  /* Converting YCbCr is a choice per buffer: left out for the others */
  if (op->role == META_KMS_COLOROP_ROLE_YUV && !op->bypass_prop_id)
    op->role = META_KMS_COLOROP_ROLE_BYPASS;

  if (op->role == META_KMS_COLOROP_ROLE_BYPASS && !op->bypass_prop_id)
    return -1;

  return next;
}

static MetaKmsBt2100Pipeline *
parse_bt2100_pipeline (MetaKmsImplDevice *impl_device,
                       uint32_t           first_colorop_id)
{
  g_autofree MetaKmsBt2100Pipeline *pipeline = NULL;
  MetaKmsColoropRole next_role = META_KMS_COLOROP_ROLE_DECODE;
  int64_t colorop_id = first_colorop_id;

  pipeline = g_new0 (MetaKmsBt2100Pipeline, 1);
  pipeline->yuv_op = -1;

  while (colorop_id > 0)
    {
      MetaKmsColorop *op = &pipeline->ops[pipeline->n_ops];

      if (pipeline->n_ops == META_KMS_MAX_COLOROPS)
        return NULL;

      colorop_id = parse_bt2100_colorop (impl_device, (uint32_t) colorop_id,
                                         op, &next_role);
      if (colorop_id < 0)
        return NULL;

      /* One conversion: a second is left out */
      if (op->role == META_KMS_COLOROP_ROLE_YUV)
        {
          if (pipeline->yuv_op < 0)
            pipeline->yuv_op = pipeline->n_ops;
          else
            op->role = META_KMS_COLOROP_ROLE_BYPASS;
        }

      pipeline->n_ops++;
    }

  /* Every role taken: the 3D LUT too, as the gamma ramp (Night Light)
   * can't be applied otherwise */
  if (next_role != META_KMS_COLOROP_ROLE_BYPASS)
    return NULL;

  return g_steal_pointer (&pipeline);
}

static void
init_color_pipelines (MetaKmsPlane            *plane,
                      MetaKmsImplDevice       *impl_device,
                      drmModeObjectProperties *drm_plane_props)
{
  drmModePropertyPtr prop;
  int idx;
  int i;

  if (plane->type != META_KMS_PLANE_TYPE_PRIMARY)
    return;

  prop = meta_kms_impl_device_find_property (impl_device, drm_plane_props,
                                             "COLOR_PIPELINE", &idx);
  if (!prop)
    return;

  /* The first that fits; value 0 is "Bypass", the others the first
   * colorop of each pipeline */
  for (i = 0; i < prop->count_enums && !plane->bt2100_pipeline; i++)
    {
      if (prop->enums[i].value == 0)
        continue;

      plane->bt2100_pipeline =
        parse_bt2100_pipeline (impl_device, (uint32_t) prop->enums[i].value);
    }

  if (plane->bt2100_pipeline)
    {
      MetaKmsBt2100Pipeline *pipeline = plane->bt2100_pipeline;
      g_autoptr (GString) ops = g_string_new (NULL);

      pipeline->color_pipeline_prop_id = drm_plane_props->props[idx];
      pipeline->color_pipeline = pipeline->ops[0].id;

      for (i = 0; i < pipeline->n_ops; i++)
        g_string_append_printf (ops, "%s%u %s", i ? ", " : "",
                                pipeline->ops[i].id,
                                colorop_role_name (pipeline->ops[i].role));
      g_message ("Plane %u converts BT.2100 views with color pipeline %u (%s)",
                 plane->id, (uint32_t) pipeline->color_pipeline, ops->str);
    }

  drmModeFreeProperty (prop);
}

const MetaKmsBt2100Pipeline *
meta_kms_plane_get_bt2100_pipeline (MetaKmsPlane *plane)
{
  return plane->bt2100_pipeline;
}

/**
 * meta_kms_plane_supports_yuv_matrix:
 *
 * Whether the plane's color pipeline can convert a YCbCr buffer to R'G'B'
 * with @matrix, so that the buffer can be scanned out (kernels with the
 * "Fixed Matrix" colorop; before them, a plane with a color pipeline
 * converts YCbCr with no matrix of the client's choosing).
 */
gboolean
meta_kms_plane_supports_yuv_matrix (MetaKmsPlane     *plane,
                                    MetaKmsYuvMatrix  matrix)
{
  const MetaKmsBt2100Pipeline *pipeline = plane->bt2100_pipeline;

  if (matrix <= META_KMS_YUV_MATRIX_NONE || matrix >= META_KMS_N_YUV_MATRICES)
    return FALSE;

  return pipeline && pipeline->yuv_op >= 0 &&
         pipeline->ops[pipeline->yuv_op].yuv_matrix_types[matrix] >= 0;
}

/* Whether the plane converts YCbCr buffers with any matrix */
gboolean
meta_kms_plane_supports_yuv (MetaKmsPlane *plane)
{
  int i;

  for (i = META_KMS_YUV_MATRIX_NONE + 1; i < META_KMS_N_YUV_MATRICES; i++)
    {
      if (meta_kms_plane_supports_yuv_matrix (plane, i))
        return TRUE;
    }

  return FALSE;
}

MetaKmsPlane *
meta_kms_plane_new (MetaKmsPlaneType         type,
                    MetaKmsImplDevice       *impl_device,
                    drmModePlane            *drm_plane,
                    drmModeObjectProperties *drm_plane_props)
{
  MetaKmsPlane *plane;

  plane = g_object_new (META_TYPE_KMS_PLANE, NULL);
  plane->type = type;
  plane->id = drm_plane->plane_id;
  plane->possible_crtcs = drm_plane->possible_crtcs;
  plane->device = meta_kms_impl_device_get_device (impl_device);

  init_rotations (plane, impl_device, drm_plane_props);
  init_formats (plane, impl_device, drm_plane, drm_plane_props);
  init_size_hints (plane, impl_device, drm_plane_props);
  init_color_pipelines (plane, impl_device, drm_plane_props);

  return plane;
}

MetaKmsPlane *
meta_kms_plane_new_fake (MetaKmsPlaneType  type,
                         MetaKmsCrtc      *crtc)
{
  MetaKmsPlane *plane;

  static const uint32_t fake_plane_drm_formats[] =
    {
      DRM_FORMAT_XRGB8888,
      DRM_FORMAT_ARGB8888,
#if G_BYTE_ORDER == G_LITTLE_ENDIAN
      /* OpenGL GL_RGBA, GL_UNSIGNED_BYTE format, hopefully supported */
      DRM_FORMAT_XBGR8888,
      DRM_FORMAT_ABGR8888
#endif
    };

  plane = g_object_new (META_TYPE_KMS_PLANE, NULL);
  plane->type = type;
  plane->is_fake = TRUE;
  plane->possible_crtcs = 1 << meta_kms_crtc_get_idx (crtc);
  plane->device = meta_kms_crtc_get_device (crtc);

  set_formats_from_array (plane,
                          fake_plane_drm_formats,
                          G_N_ELEMENTS (fake_plane_drm_formats));

  return plane;
}

static void
meta_kms_plane_finalize (GObject *object)
{
  MetaKmsPlane *plane = META_KMS_PLANE (object);

  g_hash_table_destroy (plane->formats_modifiers);
  g_array_free (plane->cursor_size_hints, TRUE);
  g_free (plane->bt2100_pipeline);

  G_OBJECT_CLASS (meta_kms_plane_parent_class)->finalize (object);
}

static void
meta_kms_plane_init (MetaKmsPlane *plane)
{
  plane->formats_modifiers =
    g_hash_table_new_full (g_direct_hash,
                           g_direct_equal,
                           NULL,
                           (GDestroyNotify) free_modifier_array);
  plane->cursor_size_hints =
    g_array_new (FALSE, FALSE, sizeof (MetaKmsPlaneCursorSizeHint));
}

static void
meta_kms_plane_class_init (MetaKmsPlaneClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = meta_kms_plane_finalize;
}
