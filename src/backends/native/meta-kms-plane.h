/*
 * Copyright (C) 2018 Red Hat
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

#ifndef META_KMS_PLANE_H
#define META_KMS_PLANE_H

#include <glib-object.h>
#include <stdint.h>
#include <xf86drmMode.h>

#include "backends/native/meta-kms-types.h"
#include "backends/meta-monitor-transform.h"

enum _MetaKmsPlaneType
{
  META_KMS_PLANE_TYPE_PRIMARY,
  META_KMS_PLANE_TYPE_CURSOR,
  META_KMS_PLANE_TYPE_OVERLAY,
};

/* What an operation of a plane color pipeline does when the plane shows a
 * BT.2100 view (see MetaKmsBt2100Pipeline) */
typedef enum _MetaKmsColoropRole
{
  META_KMS_COLOROP_ROLE_BYPASS,   /* left out */
  META_KMS_COLOROP_ROLE_YUV,      /* Y'CbCr to R'G'B' (a fixed matrix) for a
                                   * YCbCr client buffer; left out otherwise */
  META_KMS_COLOROP_ROLE_DECODE,   /* SDR encoding to linear */
  META_KMS_COLOROP_ROLE_SCALE,    /* 1.0 = SDR white to 1.0 = 80 nits */
  META_KMS_COLOROP_ROLE_MATRIX,   /* BT.709 to BT.2020 primaries */
  META_KMS_COLOROP_ROLE_ENCODE,   /* linear to PQ */
  META_KMS_COLOROP_ROLE_LUT3D,    /* PQ to PQ, applying the gamma ramp; left
                                   * out while the ramp is neutral */
} MetaKmsColoropRole;

typedef struct _MetaKmsColorop
{
  uint32_t id;
  MetaKmsColoropRole role;

  uint32_t bypass_prop_id;
  uint32_t curve_1d_type_prop_id;
  uint64_t curve_1d_type;         /* the curve of a DECODE or ENCODE */
  uint32_t multiplier_prop_id;
  uint32_t data_prop_id;
  uint32_t lut3d_size;            /* entries per axis of a LUT3D */
  uint32_t fixed_matrix_type_prop_id;
  /* The FIXED_MATRIX_TYPE value of each matrix a YUV operation has, or -1 */
  int64_t yuv_matrix_types[META_KMS_N_YUV_MATRICES];
} MetaKmsColorop;

#define META_KMS_MAX_COLOROPS 16

/*
 * A plane color pipeline (drm_colorop chain) that converts a view composited
 * in its SDR encoding (half floats, 1.0 = SDR white, see
 * meta-color-transform.c) to the PQ signal of a BT.2100 output, so the view
 * needs no offscreen conversion. Without a SCALE operation, the MATRIX
 * scales too.
 */
typedef struct _MetaKmsBt2100Pipeline
{
  uint32_t color_pipeline_prop_id;
  uint64_t color_pipeline;        /* the COLOR_PIPELINE value selecting it */
  int n_ops;
  MetaKmsColorop ops[META_KMS_MAX_COLOROPS];
  int yuv_op;                     /* the YUV operation's index, or -1 */
} MetaKmsBt2100Pipeline;

#define META_TYPE_KMS_PLANE meta_kms_plane_get_type ()
G_DECLARE_FINAL_TYPE (MetaKmsPlane, meta_kms_plane,
                      META, KMS_PLANE, GObject)

MetaKmsDevice * meta_kms_plane_get_device (MetaKmsPlane *plane);

uint32_t meta_kms_plane_get_id (MetaKmsPlane *plane);

gboolean meta_kms_plane_is_fake (MetaKmsPlane *plane);

MetaKmsPlaneType meta_kms_plane_get_plane_type (MetaKmsPlane *plane);

gboolean meta_kms_plane_is_transform_handled (MetaKmsPlane         *plane,
                                              MetaMonitorTransform  transform);

GArray * meta_kms_plane_get_modifiers_for_format (MetaKmsPlane *plane,
                                                  uint32_t      format);

GArray * meta_kms_plane_copy_drm_format_list (MetaKmsPlane *plane);

gboolean meta_kms_plane_is_format_supported (MetaKmsPlane *plane,
                                             uint32_t      format);

gboolean meta_kms_plane_is_usable_with (MetaKmsPlane *plane,
                                        MetaKmsCrtc  *crtc);

gboolean meta_kms_plane_get_optimal_cursor_size (MetaKmsPlane *plane,
                                                 int           required_width,
                                                 int           required_height,
                                                 int          *out_width,
                                                 int          *out_height);

const MetaKmsBt2100Pipeline * meta_kms_plane_get_bt2100_pipeline (MetaKmsPlane *plane);

gboolean meta_kms_plane_supports_yuv_matrix (MetaKmsPlane     *plane,
                                             MetaKmsYuvMatrix  matrix);

gboolean meta_kms_plane_supports_yuv (MetaKmsPlane *plane);

void meta_kms_plane_update_set_rotation (MetaKmsPlane           *plane,
                                         MetaKmsPlaneAssignment *plane_assignment,
                                         MetaMonitorTransform    transform);

#endif /* META_KMS_PLANE_H */
