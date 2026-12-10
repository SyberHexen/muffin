/*
 * Copyright (C) 2019 Red Hat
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

#ifndef META_KMS_CONNECTOR_H
#define META_KMS_CONNECTOR_H

#include <glib-object.h>
#include <stdint.h>
#include <xf86drmMode.h>

#include "backends/meta-output.h"
#include "backends/native/meta-kms-types.h"

#define META_TYPE_KMS_CONNECTOR (meta_kms_connector_get_type ())
G_DECLARE_FINAL_TYPE (MetaKmsConnector, meta_kms_connector,
                      META, KMS_CONNECTOR, GObject)

typedef struct _MetaKmsConnectorState
{
  uint32_t current_crtc_id;

  uint32_t common_possible_crtcs;
  uint32_t common_possible_clones;
  uint32_t encoder_device_idxs;

  drmModeModeInfo *modes;
  int n_modes;

  uint32_t width_mm;
  uint32_t height_mm;

  MetaTileInfo tile_info;
  GBytes *edid_data;

  gboolean has_scaling;

  CoglSubpixelOrder subpixel_order;

  int suggested_x;
  int suggested_y;
  gboolean hotplug_mode_update;

  /* The sink can take a variable refresh rate (KMS "vrr_capable") */
  gboolean vrr_capable;

  MetaMonitorTransform panel_orientation_transform;
} MetaKmsConnectorState;

MetaKmsDevice * meta_kms_connector_get_device (MetaKmsConnector *connector);

void meta_kms_connector_update_set_dpms_state (MetaKmsConnector *connector,
                                               MetaKmsUpdate    *update,
                                               uint64_t          state);

void meta_kms_connector_set_underscanning (MetaKmsConnector *connector,
                                           MetaKmsUpdate    *update,
                                           uint64_t          hborder,
                                           uint64_t          vborder);

void meta_kms_connector_unset_underscanning (MetaKmsConnector *connector,
                                             MetaKmsUpdate    *update);

unsigned int meta_kms_connector_get_supported_rgb_ranges (MetaKmsConnector *connector);

void meta_kms_connector_set_rgb_range (MetaKmsConnector   *connector,
                                       MetaKmsUpdate      *update,
                                       MetaOutputRGBRange  rgb_range);

unsigned int meta_kms_connector_get_supported_color_modes (MetaKmsConnector *connector);

void meta_kms_connector_set_hdr_primaries (MetaKmsConnector *connector,
                                           const double     *primaries);

void meta_kms_connector_set_hdr_luminance (MetaKmsConnector *connector,
                                           float             max_luminance,
                                           float             max_frame_avg,
                                           float             min_luminance);

void meta_kms_connector_set_color_mode (MetaKmsConnector    *connector,
                                        MetaKmsUpdate       *update,
                                        int                  fd,
                                        MetaOutputColorMode  color_mode);

unsigned int meta_kms_connector_get_supported_color_formats (MetaKmsConnector *connector);

gboolean meta_kms_connector_is_color_property (MetaKmsConnector *connector,
                                               uint32_t          prop_id);

gboolean meta_kms_connector_is_hdr_signal (MetaKmsConnector *connector,
                                           uint32_t          prop_id,
                                           uint64_t          value);

void meta_kms_connector_hdr_signal_refused (MetaKmsConnector      *connector,
                                            const drmModeModeInfo *mode);

gboolean meta_kms_connector_get_good_color_properties (MetaKmsConnector *connector,
                                                       uint32_t         *rgb_range_prop_id,
                                                       uint64_t         *rgb_range_value,
                                                       uint32_t         *color_format_prop_id,
                                                       uint64_t         *color_format_value);

gboolean meta_kms_connector_is_hdr_refused_in_mode (MetaKmsConnector      *connector,
                                                    const drmModeModeInfo *mode);

void meta_kms_forget_hdr_refusals (void);

gboolean meta_kms_connector_get_sdr_signal (MetaKmsConnector *connector,
                                            uint32_t         *colorspace_prop_id,
                                            uint64_t         *colorspace_value,
                                            uint32_t         *hdr_metadata_prop_id);

void meta_kms_connector_queue_reconfigure (MetaKmsConnector *connector);

gboolean meta_kms_connector_prepare_hdr_signal (MetaKmsConnector      *connector,
                                                int                    fd,
                                                const drmModeModeInfo *mode);

void meta_kms_connector_remember_color_properties_in_impl (MetaKmsConnector *connector,
                                                           int               fd);

gboolean meta_kms_connector_restore_color_properties_in_impl (MetaKmsConnector *connector,
                                                              int               fd,
                                                              gboolean          automatic);

void meta_kms_connector_set_color_format (MetaKmsConnector      *connector,
                                          MetaKmsUpdate         *update,
                                          MetaOutputColorFormat  color_format);

MetaConnectorType meta_kms_connector_get_connector_type (MetaKmsConnector *connector);

uint32_t meta_kms_connector_get_id (MetaKmsConnector *connector);

uint32_t meta_kms_connector_get_dpms_prop_id (MetaKmsConnector *connector);

const char * meta_kms_connector_get_name (MetaKmsConnector *connector);

gboolean meta_kms_connector_can_clone (MetaKmsConnector *connector,
                                       MetaKmsConnector *other_connector);

const MetaKmsConnectorState * meta_kms_connector_get_current_state (MetaKmsConnector *connector);

gboolean meta_kms_connector_is_underscanning_supported (MetaKmsConnector *connector);

#endif /* META_KMS_CONNECTOR_H */
