/* -*- mode: C; c-file-style: "gnu"; indent-tabs-mode: nil; -*- */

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

#ifndef META_COLOR_TRANSFORM_H
#define META_COLOR_TRANSFORM_H

#include "cogl/cogl.h"

/* The SDR white levels allowed, in cd/m² */
#define META_MIN_SDR_WHITE_LEVEL 80
#define META_MAX_SDR_WHITE_LEVEL 1000

/* The peak luminances that can be set for a display, in cd/m² */
#define META_MIN_HDR_PEAK_LUMINANCE 80
#define META_MAX_HDR_PEAK_LUMINANCE 10000

/* The luminance SDR white is shown at on outputs in the BT.2100 color mode,
 * in cd/m²: 203 unless MUFFIN_HDR_SDR_WHITE_NITS says otherwise */
float meta_color_transform_get_sdr_white_nits (void);

CoglSnippet * meta_color_transform_get_composite_to_pq_snippet (void);

/* Entries of the gamma ramp the composite to PQ LUT snippet applies */
#define META_COLOR_TRANSFORM_LUT_SIZE 256

CoglSnippet * meta_color_transform_get_composite_to_pq_lut_snippet (void);

void meta_color_transform_get_pq_lut3d (int             size,
                                        float           sdr_white,
                                        int             ramp_size,
                                        const uint16_t *red,
                                        const uint16_t *green,
                                        const uint16_t *blue,
                                        float          *lut);

void meta_color_transform_get_sdr_pq_lut3d (int             size,
                                            float           sdr_white,
                                            gboolean        bt1886,
                                            int             ramp_size,
                                            const uint16_t *red,
                                            const uint16_t *green,
                                            const uint16_t *blue,
                                            float          *lut);

void meta_color_transform_get_bt1886_lut3d (int    size,
                                            float *lut);

void meta_color_transform_get_hdr10_lut3d (int             size,
                                           float           sdr_white,
                                           float           src_peak,
                                           float           dst_peak,
                                           int             ramp_size,
                                           const uint16_t *red,
                                           const uint16_t *green,
                                           const uint16_t *blue,
                                           float          *lut);

gboolean meta_color_transform_is_ramp_neutral (int             size,
                                               const uint16_t *red,
                                               const uint16_t *green,
                                               const uint16_t *blue);

/* Whether the SDR encoding is sRGB's piecewise curve rather than a 2.2
 * power (MUFFIN_HDR_SDR_TRANSFER) */
gboolean meta_color_transform_sdr_transfer_is_srgb (void);

/* How the content of a surface is encoded */
typedef enum
{
  META_COLOR_TRANSFORM_DECODE_SDR,     /* the SDR transfer function views
                                        * composite with, SDR white at 1.0 */
  META_COLOR_TRANSFORM_DECODE_BT1886,  /* a 2.4 power, SDR white at 1.0 */
  META_COLOR_TRANSFORM_DECODE_LINEAR,  /* linear, extended */
  META_COLOR_TRANSFORM_DECODE_PQ,      /* SMPTE ST 2084 */
  META_COLOR_TRANSFORM_DECODE_HLG,     /* ITU-R BT.2100 HLG */
  META_COLOR_TRANSFORM_N_DECODES
} MetaColorTransformDecode;

CoglSnippet * meta_color_transform_get_to_composite_snippet (MetaColorTransformDecode decode);

void meta_color_transform_get_to_bt709 (const int32_t primaries[8],
                                        float         to_bt709[9]);

void meta_color_transform_get_bt709_to_display (const double display[8],
                                                float        to_display[9]);

CoglSnippet * meta_color_transform_get_composite_to_display_snippet (void);

void meta_color_transform_set_to_display (CoglPipeline *pipeline,
                                          const float   to_display[9]);

void meta_color_transform_set_content (CoglPipeline *pipeline,
                                       const float   to_bt709[9],
                                       float         unit_nits);

void meta_color_transform_set_sdr_white (CoglPipeline *pipeline,
                                         float         nits);

void meta_color_transform_set_peaks (CoglPipeline *pipeline,
                                     float         src_peak,
                                     float         dst_peak);

void meta_color_transform_set_gamut_clip (CoglPipeline *pipeline,
                                          gboolean      clip);

void meta_color_transform_set_lut (CoglPipeline         *pipeline,
                                   size_t                size,
                                   const unsigned short *red,
                                   const unsigned short *green,
                                   const unsigned short *blue);

void meta_color_transform_encode_sdr_pixels_pq (uint8_t        *pixels,
                                                int             width,
                                                int             height,
                                                int             rowstride,
                                                float           sdr_white,
                                                int             ramp_size,
                                                const uint16_t *red,
                                                const uint16_t *green,
                                                const uint16_t *blue);

#endif /* META_COLOR_TRANSFORM_H */
