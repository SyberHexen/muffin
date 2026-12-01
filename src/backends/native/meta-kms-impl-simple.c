/*
 * Copyright (C) 2018-2019 Red Hat
 * Copyright (C) 2019-2020 DisplayLink (UK) Ltd.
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

#include "backends/native/meta-kms-impl-simple.h"

#include <errno.h>
#include <gbm.h>
#include <glib-unix.h>
#include <string.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "backends/native/meta-gpu-kms.h"
#include "backends/native/meta-kms-connector.h"
#include "backends/native/meta-kms-crtc.h"
#include "backends/native/meta-kms-device-private.h"
#include "backends/native/meta-kms-page-flip-private.h"
#include "backends/native/meta-kms-plane.h"
#include "backends/native/meta-kms-private.h"
#include "backends/native/meta-kms-update-private.h"
#include "backends/native/meta-kms-utils.h"

typedef struct _CachedModeSet
{
  GList *connectors;
  drmModeModeInfo *drm_mode;
} CachedModeSet;

struct _MetaKmsImplSimple
{
  MetaKmsImpl parent;

  GSource *mode_set_fallback_feedback_source;
  GList *mode_set_fallback_page_flip_datas;

  GList *pending_page_flip_retries;
  GSource *retry_page_flips_source;

  GList *postponed_page_flip_datas;
  GList *postponed_mode_set_fallback_datas;

  GHashTable *cached_mode_sets;

  /* MetaKmsDevice -> AtomicDevice, for every device seen with a cursor */
  GHashTable *atomic_devices;
};

G_DEFINE_TYPE (MetaKmsImplSimple, meta_kms_impl_simple,
               META_TYPE_KMS_IMPL)

static void
flush_postponed_page_flip_datas (MetaKmsImplSimple *impl_simple);

static int
atomic_page_flip (MetaKmsImplSimple   *impl_simple,
                  MetaKmsDevice       *device,
                  MetaKmsCrtc         *crtc,
                  uint32_t             fb_id,
                  MetaKmsPageFlipData *page_flip_data);

MetaKmsImplSimple *
meta_kms_impl_simple_new (MetaKms  *kms,
                          GError  **error)
{
  return g_object_new (META_TYPE_KMS_IMPL_SIMPLE,
                       "kms", kms,
                       NULL);
}

/* Whether a connector property already has @value, comparing blobs by their
 * contents. Setting a property re-sends what goes with it (an HDR infoframe
 * for the HDR metadata) even when nothing changes, which some displays
 * (TVs) show as a flash; and a display server taking over from another (a
 * login screen) sets the same values again. */
static gboolean
connector_property_is_current (int      fd,
                               uint32_t connector_id,
                               uint32_t prop_id,
                               uint64_t value)
{
  drmModeObjectProperties *props;
  gboolean is_current = FALSE;
  uint32_t i;

  props = drmModeObjectGetProperties (fd, connector_id,
                                      DRM_MODE_OBJECT_CONNECTOR);
  if (!props)
    return FALSE;

  for (i = 0; i < props->count_props; i++)
    {
      drmModePropertyRes *prop;
      uint64_t current = props->prop_values[i];

      if (props->props[i] != prop_id)
        continue;

      if (current == value)
        {
          is_current = TRUE;
          break;
        }

      prop = drmModeGetProperty (fd, prop_id);
      if (prop && (prop->flags & DRM_MODE_PROP_BLOB) && current && value)
        {
          drmModePropertyBlobRes *current_blob =
            drmModeGetPropertyBlob (fd, current);
          drmModePropertyBlobRes *new_blob =
            drmModeGetPropertyBlob (fd, value);

          is_current = current_blob && new_blob &&
                       current_blob->length == new_blob->length &&
                       memcmp (current_blob->data, new_blob->data,
                               new_blob->length) == 0;

          drmModeFreePropertyBlob (current_blob);
          drmModeFreePropertyBlob (new_blob);
        }
      drmModeFreeProperty (prop);
      break;
    }

  drmModeFreeObjectProperties (props);
  return is_current;
}

static gboolean
process_connector_property (MetaKmsImpl    *impl,
                            MetaKmsUpdate  *update,
                            gpointer        update_entry,
                            GError        **error)
{
  MetaKmsConnectorProperty *connector_property = update_entry;
  MetaKmsConnector *connector = connector_property->connector;
  MetaKmsDevice *device = meta_kms_connector_get_device (connector);
  MetaKmsImplDevice *impl_device = meta_kms_device_get_impl_device (device);
  int fd;
  int ret;

  fd = meta_kms_impl_device_get_fd (impl_device);

  if (connector_property_is_current (fd,
                                     meta_kms_connector_get_id (connector),
                                     connector_property->prop_id,
                                     connector_property->value))
    return TRUE;


  ret = drmModeObjectSetProperty (fd,
                                  meta_kms_connector_get_id (connector),
                                  DRM_MODE_OBJECT_CONNECTOR,
                                  connector_property->prop_id,
                                  connector_property->value);
  if (ret != 0 &&
      meta_kms_connector_is_color_property (connector,
                                            connector_property->prop_id))
    {
      /*
       * amdgpu checks the whole display configuration when one of these
       * changes, and refuses a color format the mode cannot be sent in
       * (such as YCbCr 4:2:0 for a mode without 4:2:0 support).  Failing
       * the update for it leaves the outputs without a mode; keep the last
       * working settings instead.
       */
      g_warning ("Connector %s refused color setting %u (%s); keeping the "
                 "last working color format and RGB range",
                 meta_kms_connector_get_name (connector),
                 (unsigned int) connector_property->value,
                 g_strerror (-ret));
      meta_kms_connector_restore_color_properties_in_impl (connector, fd,
                                                           FALSE);
      return TRUE;
    }
  else if (ret != 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-ret),
                   "Failed to set connector %u property %u: %s",
                   meta_kms_connector_get_id (connector),
                   connector_property->prop_id,
                   g_strerror (-ret));
      return FALSE;
    }

  return TRUE;
}

static gboolean
process_crtc_property (MetaKmsImpl    *impl,
                       MetaKmsUpdate  *update,
                       gpointer        update_entry,
                       GError        **error)
{
  MetaKmsCrtcProperty *crtc_property = update_entry;
  MetaKmsCrtc *crtc = crtc_property->crtc;
  MetaKmsDevice *device = meta_kms_crtc_get_device (crtc);
  MetaKmsImplDevice *impl_device = meta_kms_device_get_impl_device (device);
  uint32_t crtc_id = meta_kms_crtc_get_id (crtc);
  drmModeObjectProperties *props;
  gboolean is_current = FALSE;
  uint32_t i;
  int fd;
  int ret;

  fd = meta_kms_impl_device_get_fd (impl_device);

  props = drmModeObjectGetProperties (fd, crtc_id, DRM_MODE_OBJECT_CRTC);
  for (i = 0; props && i < props->count_props; i++)
    {
      if (props->props[i] == crtc_property->prop_id)
        {
          is_current = props->prop_values[i] == crtc_property->value;
          break;
        }
    }
  drmModeFreeObjectProperties (props);
  if (is_current)
    return TRUE;

  ret = drmModeObjectSetProperty (fd, crtc_id, DRM_MODE_OBJECT_CRTC,
                                  crtc_property->prop_id,
                                  crtc_property->value);
  if (ret != 0)
    {
      /* A driver that refuses it (variable refresh with a mode it can't
       * vary) leaves the CRTC as it was: not worth failing the frame */
      g_warning ("CRTC %u refused property %u = %u: %s",
                 crtc_id, crtc_property->prop_id,
                 (unsigned int) crtc_property->value, g_strerror (-ret));
    }

  return TRUE;
}

static gboolean
process_plane_property (MetaKmsImpl      *impl,
                        MetaKmsPlane     *plane,
                        MetaKmsProperty  *prop,
                        GError          **error)
{
  MetaKmsDevice *device = meta_kms_plane_get_device (plane);
  MetaKmsImplDevice *impl_device = meta_kms_device_get_impl_device (device);
  int fd;
  int ret;

  fd = meta_kms_impl_device_get_fd (impl_device);

  ret = drmModeObjectSetProperty (fd,
                                  meta_kms_plane_get_id (plane),
                                  DRM_MODE_OBJECT_PLANE,
                                  prop->prop_id,
                                  prop->value);
  if (ret != 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-ret),
                   "Failed to set plane %u property %u: %s",
                   meta_kms_plane_get_id (plane),
                   prop->prop_id,
                   g_strerror (-ret));
      return FALSE;
    }

  return TRUE;
}

static CachedModeSet *
cached_mode_set_new (GList                 *connectors,
                     const drmModeModeInfo *drm_mode)
{
  CachedModeSet *cached_mode_set;

  cached_mode_set = g_new0 (CachedModeSet, 1);
  *cached_mode_set = (CachedModeSet) {
    .connectors = g_list_copy (connectors),
    .drm_mode = g_memdup2 (drm_mode, sizeof *drm_mode),
  };

  return cached_mode_set;
}

static void
cached_mode_set_free (CachedModeSet *cached_mode_set)
{
  g_list_free (cached_mode_set->connectors);
  g_free (cached_mode_set->drm_mode);
  g_free (cached_mode_set);
}

static void
fill_connector_ids_array (GList     *connectors,
                          uint32_t **out_connectors,
                          int       *out_n_connectors)
{
  GList *l;
  int i;

  *out_n_connectors = g_list_length (connectors);
  *out_connectors = g_new0 (uint32_t, *out_n_connectors);
  i = 0;
  for (l = connectors; l; l = l->next)
    {
      MetaKmsConnector *connector = l->data;

      (*out_connectors)[i++] = meta_kms_connector_get_id (connector);
    }
}

static gboolean
process_mode_set (MetaKmsImpl     *impl,
                  MetaKmsUpdate   *update,
                  gpointer         update_entry,
                  GError         **error)
{
  MetaKmsModeSet *mode_set = update_entry;
  MetaKmsImplSimple *impl_simple = META_KMS_IMPL_SIMPLE (impl);
  MetaKmsCrtc *crtc = mode_set->crtc;
  MetaKmsDevice *device = meta_kms_crtc_get_device (crtc);
  MetaKmsImplDevice *impl_device = meta_kms_device_get_impl_device (device);
  g_autofree uint32_t *connectors = NULL;
  int n_connectors;
  MetaKmsPlaneAssignment *plane_assignment;
  uint32_t x, y;
  uint32_t fb_id;
  int fd;
  int ret;

  crtc = mode_set->crtc;

  if (mode_set->drm_mode)
    {
      GList *l;

      fill_connector_ids_array (mode_set->connectors,
                                &connectors,
                                &n_connectors);

      plane_assignment = meta_kms_update_get_primary_plane_assignment (update,
                                                                       crtc);
      if (!plane_assignment)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                       "Missing primary plane assignment for legacy mode set on CRTC %u",
                       meta_kms_crtc_get_id (crtc));
          return FALSE;
        }

      x = meta_fixed_16_to_int (plane_assignment->src_rect.x);
      y = meta_fixed_16_to_int (plane_assignment->src_rect.y);

      for (l = plane_assignment->plane_properties; l; l = l->next)
        {
          MetaKmsProperty *prop = l->data;

          if (!process_plane_property (impl, plane_assignment->plane,
                                       prop, error))
            return FALSE;
        }

      fb_id = plane_assignment->fb_id;
    }
  else
    {
      x = y = 0;
      n_connectors = 0;
      connectors = NULL;
      fb_id = 0;
    }

  fd = meta_kms_impl_device_get_fd (impl_device);
  ret = drmModeSetCrtc (fd,
                        meta_kms_crtc_get_id (crtc),
                        fb_id,
                        x, y,
                        connectors, n_connectors,
                        mode_set->drm_mode);
  if (ret != 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-ret),
                   "Failed to set mode %s on CRTC %u: %s",
                   mode_set->drm_mode ? mode_set->drm_mode->name : "off",
                   meta_kms_crtc_get_id (crtc),
                   g_strerror (-ret));
      return FALSE;
    }

  if (mode_set->drm_mode)
    {
      g_hash_table_replace (impl_simple->cached_mode_sets,
                            crtc,
                            cached_mode_set_new (mode_set->connectors,
                                                 mode_set->drm_mode));
    }
  else
    {
      g_hash_table_remove (impl_simple->cached_mode_sets, crtc);
    }

  return TRUE;
}

/* Whether the CRTC's gamma already is this ramp, as its GAMMA_LUT property
 * has it: setting the same ramp again makes amdgpu re-program the output's
 * color pipeline, which shows a frame without the HDR transfer function (a
 * white flash) when a display server takes over from another one. (The
 * legacy gamma getter can't be used: it returns the last legacy ramp, not a
 * GAMMA_LUT another display server set atomically.) */
static gboolean
crtc_gamma_is_current (int             fd,
                       uint32_t        crtc_id,
                       int             size,
                       const uint16_t *red,
                       const uint16_t *green,
                       const uint16_t *blue)
{
  drmModeObjectProperties *props;
  uint64_t blob_id = 0;
  gboolean found = FALSE;
  gboolean is_current = FALSE;
  uint32_t i;

  props = drmModeObjectGetProperties (fd, crtc_id, DRM_MODE_OBJECT_CRTC);
  if (!props)
    return FALSE;

  for (i = 0; i < props->count_props && !found; i++)
    {
      drmModePropertyRes *prop = drmModeGetProperty (fd, props->props[i]);

      if (prop && g_strcmp0 (prop->name, "GAMMA_LUT") == 0)
        {
          blob_id = props->prop_values[i];
          found = TRUE;
        }
      drmModeFreeProperty (prop);
    }
  drmModeFreeObjectProperties (props);

  if (found && blob_id != 0 && size > 0)
    {
      drmModePropertyBlobRes *blob = drmModeGetPropertyBlob (fd, blob_id);

      if (blob && blob->length == size * sizeof (struct drm_color_lut))
        {
          const struct drm_color_lut *lut = blob->data;
          int j;

          is_current = TRUE;
          for (j = 0; j < size && is_current; j++)
            {
              is_current = lut[j].red == red[j] &&
                           lut[j].green == green[j] &&
                           lut[j].blue == blue[j];
            }
        }
      drmModeFreePropertyBlob (blob);
    }

  return is_current;
}

static gboolean
process_crtc_gamma (MetaKmsImpl    *impl,
                    MetaKmsUpdate  *update,
                    gpointer        update_entry,
                    GError        **error)
{
  MetaKmsCrtcGamma *gamma = update_entry;
  MetaKmsCrtc *crtc = gamma->crtc;
  MetaKmsDevice *device = meta_kms_crtc_get_device (crtc);
  MetaKmsImplDevice *impl_device = meta_kms_device_get_impl_device (device);
  int fd;
  int ret;

  fd = meta_kms_impl_device_get_fd (impl_device);

  if (gamma->done_before_mode_set)
    return TRUE;

  /* A BT.2100 view converted by its plane's color pipeline: the gamma
   * update sets it (and takes the CRTC's own pipeline out) */
  if (meta_kms_crtc_wants_bt2100_in_plane (crtc))
    return meta_kms_crtc_program_bt2100_in_plane (crtc, fd, gamma->size,
                                                  gamma->red, gamma->green,
                                                  gamma->blue, error);

  /* Before the output configuration decided, a plane pipeline another
   * Muffin (the login window) left is left alone, with the ramp */
  if (meta_kms_crtc_keeps_leftover_bt2100_in_plane (crtc, fd))
    return TRUE;

  meta_kms_crtc_clear_bt2100_in_plane (crtc, fd);

  /* SDR colors mapped to the display's primaries: the ramp goes in the
   * color pipeline, after the conversion */
  if (meta_kms_crtc_has_sdr_to_display (crtc))
    return meta_kms_crtc_program_color_pipeline (crtc, fd, gamma->size,
                                                 gamma->red, gamma->green,
                                                 gamma->blue, error);

  if (meta_kms_crtc_set_gamma_without_mapping (crtc, fd, gamma->size,
                                               gamma->red, gamma->green,
                                               gamma->blue))
    return TRUE;

  if (crtc_gamma_is_current (fd, meta_kms_crtc_get_id (crtc), gamma->size,
                             gamma->red, gamma->green, gamma->blue))
    return TRUE;

  ret = drmModeCrtcSetGamma (fd, meta_kms_crtc_get_id (crtc),
                             gamma->size,
                             gamma->red,
                             gamma->green,
                             gamma->blue);
  if (ret != 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-ret),
                   "drmModeCrtcSetGamma on CRTC %u failed: %s",
                   meta_kms_crtc_get_id (crtc),
                   g_strerror (-ret));
      return FALSE;
    }

  return TRUE;
}

/* A CRTC mapping SDR colors in its color pipeline gets it set before its
 * mode set: the first frame shown is then already mapped (the pipeline's
 * properties stay through a mode set), instead of a few frames in the
 * display's own oversaturated colors. A plane color pipeline converting a
 * BT.2100 view that is no longer wanted is taken out before the mode set
 * too; one that is wanted is set after it, see
 * process_bt2100_after_mode_sets(). */
static gboolean
process_crtc_color_pipeline_before_mode_set (MetaKmsImpl    *impl,
                                             MetaKmsUpdate  *update,
                                             gpointer        update_entry,
                                             GError        **error)
{
  MetaKmsCrtcGamma *gamma = update_entry;

  if (meta_kms_crtc_wants_bt2100_in_plane (gamma->crtc))
    return TRUE;

  if (!meta_kms_crtc_has_sdr_to_display (gamma->crtc) &&
      !meta_kms_crtc_is_bt2100_in_plane_programmed (gamma->crtc))
    return TRUE;

  if (!process_crtc_gamma (impl, update, update_entry, error))
    return FALSE;

  gamma->done_before_mode_set = TRUE;
  return TRUE;
}

static gboolean
is_timestamp_earlier_than (uint64_t ts1,
                           uint64_t ts2)
{
  if (ts1 == ts2)
    return FALSE;
  else
    return ts2 - ts1 < UINT64_MAX / 2;
}

typedef struct _RetryPageFlipData
{
  MetaKmsCrtc *crtc;
  uint32_t fb_id;
  MetaKmsPageFlipData *page_flip_data;
  float refresh_rate;
  uint64_t retry_time_us;
  MetaKmsCustomPageFlipFunc custom_page_flip_func;
  gpointer custom_page_flip_user_data;
} RetryPageFlipData;

static void
retry_page_flip_data_free (RetryPageFlipData *retry_page_flip_data)
{
  g_assert (!retry_page_flip_data->page_flip_data);
  g_free (retry_page_flip_data);
}

static CachedModeSet *
get_cached_mode_set (MetaKmsImplSimple *impl_simple,
                     MetaKmsCrtc       *crtc)
{
  return g_hash_table_lookup (impl_simple->cached_mode_sets, crtc);
}

static float
get_cached_crtc_refresh_rate (MetaKmsImplSimple *impl_simple,
                              MetaKmsCrtc       *crtc)
{
  CachedModeSet *cached_mode_set;

  cached_mode_set = g_hash_table_lookup (impl_simple->cached_mode_sets,
                                         crtc);
  g_assert (cached_mode_set);

  return meta_calculate_drm_mode_refresh_rate (cached_mode_set->drm_mode);
}

static gboolean
retry_page_flips (gpointer user_data)
{
  MetaKmsImplSimple *impl_simple = META_KMS_IMPL_SIMPLE (user_data);
  uint64_t now_us;
  GList *l;

  meta_assert_in_kms_impl (meta_kms_impl_get_kms (META_KMS_IMPL (impl_simple)));

  now_us = g_source_get_time (impl_simple->retry_page_flips_source);

  l = impl_simple->pending_page_flip_retries;
  while (l)
    {
      RetryPageFlipData *retry_page_flip_data = l->data;
      MetaKmsCrtc *crtc = retry_page_flip_data->crtc;
      MetaKmsDevice *device = meta_kms_crtc_get_device (crtc);
      MetaKmsImplDevice *impl_device = meta_kms_device_get_impl_device (device);
      GList *l_next = l->next;
      int fd;
      int ret;
      MetaKmsPageFlipData *page_flip_data;
      MetaKmsCustomPageFlipFunc custom_page_flip_func;

      if (is_timestamp_earlier_than (now_us,
                                     retry_page_flip_data->retry_time_us))
        {
          l = l_next;
          continue;
        }

      custom_page_flip_func = retry_page_flip_data->custom_page_flip_func;
      if (custom_page_flip_func)
        {
          ret = custom_page_flip_func (retry_page_flip_data->custom_page_flip_user_data,
                                       retry_page_flip_data->page_flip_data);
        }
      else
        {
          fd = meta_kms_impl_device_get_fd (impl_device);
          ret = drmModePageFlip (fd,
                                 meta_kms_crtc_get_id (crtc),
                                 retry_page_flip_data->fb_id,
                                 DRM_MODE_PAGE_FLIP_EVENT,
                                 retry_page_flip_data->page_flip_data);
        }

      if (ret == -EBUSY)
        {
          float refresh_rate;

          refresh_rate = get_cached_crtc_refresh_rate (impl_simple, crtc);
          retry_page_flip_data->retry_time_us +=
            (uint64_t) (G_USEC_PER_SEC / refresh_rate);
          l = l_next;
          continue;
        }

      impl_simple->pending_page_flip_retries =
        g_list_remove_link (impl_simple->pending_page_flip_retries, l);

      page_flip_data = g_steal_pointer (&retry_page_flip_data->page_flip_data);
      if (ret != 0)
        {
          g_autoptr (GError) error = NULL;

          g_set_error (&error, G_IO_ERROR, g_io_error_from_errno (-ret),
                       "drmModePageFlip on CRTC %u failed: %s",
                       meta_kms_crtc_get_id (crtc),
                       g_strerror (-ret));
          if (!g_error_matches (error,
                                G_IO_ERROR,
                                G_IO_ERROR_PERMISSION_DENIED))
            g_critical ("Failed to page flip: %s", error->message);

          meta_kms_page_flip_data_discard_in_impl (page_flip_data, error);
        }

      retry_page_flip_data_free (retry_page_flip_data);

      l = l_next;
    }

  if (impl_simple->pending_page_flip_retries)
    {
      GList *l;
      uint64_t earliest_retry_time_us = 0;

      for (l = impl_simple->pending_page_flip_retries; l; l = l->next)
        {
          RetryPageFlipData *retry_page_flip_data = l->data;

          if (l == impl_simple->pending_page_flip_retries ||
              is_timestamp_earlier_than (retry_page_flip_data->retry_time_us,
                                         earliest_retry_time_us))
            earliest_retry_time_us = retry_page_flip_data->retry_time_us;
        }

      g_source_set_ready_time (impl_simple->retry_page_flips_source,
                               earliest_retry_time_us);
      return G_SOURCE_CONTINUE;
    }
  else
    {
      g_clear_pointer (&impl_simple->retry_page_flips_source,
                       g_source_unref);

      flush_postponed_page_flip_datas (impl_simple);

      return G_SOURCE_REMOVE;
    }
}

static void
schedule_retry_page_flip (MetaKmsImplSimple         *impl_simple,
                          MetaKmsCrtc               *crtc,
                          uint32_t                   fb_id,
                          float                      refresh_rate,
                          MetaKmsPageFlipData       *page_flip_data,
                          MetaKmsCustomPageFlipFunc  custom_page_flip_func,
                          gpointer                   custom_page_flip_user_data)
{
  RetryPageFlipData *retry_page_flip_data;
  uint64_t now_us;
  uint64_t retry_time_us;

  now_us = g_get_monotonic_time ();
  retry_time_us = now_us + (uint64_t) (G_USEC_PER_SEC / refresh_rate);

  retry_page_flip_data = g_new0 (RetryPageFlipData, 1);
  *retry_page_flip_data = (RetryPageFlipData) {
    .crtc = crtc,
    .fb_id = fb_id,
    .page_flip_data = meta_kms_page_flip_data_ref (page_flip_data),
    .refresh_rate = refresh_rate,
    .retry_time_us = retry_time_us,
    .custom_page_flip_func = custom_page_flip_func,
    .custom_page_flip_user_data = custom_page_flip_user_data,
  };

  if (!impl_simple->retry_page_flips_source)
    {
      MetaKms *kms = meta_kms_impl_get_kms (META_KMS_IMPL (impl_simple));
      GSource *source;

      source = meta_kms_add_source_in_impl (kms, retry_page_flips,
                                            impl_simple, NULL);
      g_source_set_ready_time (source, retry_time_us);

      impl_simple->retry_page_flips_source = source;
    }
  else
    {
      GList *l;

      for (l = impl_simple->pending_page_flip_retries; l; l = l->next)
        {
          RetryPageFlipData *pending_retry_page_flip_data = l->data;
          uint64_t pending_retry_time_us =
            pending_retry_page_flip_data->retry_time_us;

          if (is_timestamp_earlier_than (retry_time_us, pending_retry_time_us))
            {
              g_source_set_ready_time (impl_simple->retry_page_flips_source,
                                       retry_time_us);
              break;
            }
        }
    }

  impl_simple->pending_page_flip_retries =
    g_list_append (impl_simple->pending_page_flip_retries,
                   retry_page_flip_data);
}

static void
invoke_page_flip_datas (GList                        *page_flip_datas,
                        MetaPageFlipDataFeedbackFunc  func)
{
  g_list_foreach (page_flip_datas, (GFunc) func, NULL);
}

static void
clear_page_flip_datas (GList **page_flip_datas)
{
  g_list_free_full (*page_flip_datas,
                    (GDestroyNotify) meta_kms_page_flip_data_unref);
  *page_flip_datas = NULL;
}

static gboolean
mode_set_fallback_feedback_idle (gpointer user_data)
{
  MetaKmsImplSimple *impl_simple = user_data;

  g_clear_pointer (&impl_simple->mode_set_fallback_feedback_source,
                   g_source_unref);

  if (impl_simple->pending_page_flip_retries)
    {
      impl_simple->postponed_mode_set_fallback_datas =
        g_steal_pointer (&impl_simple->mode_set_fallback_page_flip_datas);
    }
  else
    {
      invoke_page_flip_datas (impl_simple->mode_set_fallback_page_flip_datas,
                              meta_kms_page_flip_data_mode_set_fallback_in_impl);
      clear_page_flip_datas (&impl_simple->mode_set_fallback_page_flip_datas);
    }

  return G_SOURCE_REMOVE;
}

/* Tells the page flip's listener the frame is shown, from an idle callback:
 * for a flip that went out as a mode set, which sends no flip event */
static void
queue_mode_set_fallback_feedback (MetaKmsImplSimple   *impl_simple,
                                  MetaKmsPageFlipData *page_flip_data)
{
  MetaKms *kms = meta_kms_impl_get_kms (META_KMS_IMPL (impl_simple));

  if (!impl_simple->mode_set_fallback_feedback_source)
    {
      GSource *source;

      source = meta_kms_add_source_in_impl (kms,
                                            mode_set_fallback_feedback_idle,
                                            impl_simple,
                                            NULL);
      impl_simple->mode_set_fallback_feedback_source = source;
    }

  impl_simple->mode_set_fallback_page_flip_datas =
    g_list_prepend (impl_simple->mode_set_fallback_page_flip_datas,
                    meta_kms_page_flip_data_ref (page_flip_data));
}

static gboolean
mode_set_fallback (MetaKmsImplSimple       *impl_simple,
                   MetaKmsUpdate           *update,
                   MetaKmsPageFlip         *page_flip,
                   MetaKmsPlaneAssignment  *plane_assignment,
                   MetaKmsPageFlipData     *page_flip_data,
                   GError                 **error)
{
  MetaKmsCrtc *crtc = page_flip->crtc;
  MetaKmsDevice *device = meta_kms_crtc_get_device (crtc);
  MetaKmsImplDevice *impl_device = meta_kms_device_get_impl_device (device);
  CachedModeSet *cached_mode_set;
  g_autofree uint32_t *connectors = NULL;
  int n_connectors;
  uint32_t x, y;
  int fd;
  int ret;

  cached_mode_set = g_hash_table_lookup (impl_simple->cached_mode_sets,
                                         crtc);
  if (!cached_mode_set)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Missing mode set for page flip fallback");
      return FALSE;
    }

  fill_connector_ids_array (cached_mode_set->connectors,
                            &connectors,
                            &n_connectors);

  x = meta_fixed_16_to_int (plane_assignment->src_rect.x);
  y = meta_fixed_16_to_int (plane_assignment->src_rect.y);

  fd = meta_kms_impl_device_get_fd (impl_device);
  ret = drmModeSetCrtc (fd,
                        meta_kms_crtc_get_id (crtc),
                        plane_assignment->fb_id,
                        x, y,
                        connectors, n_connectors,
                        cached_mode_set->drm_mode);
  if (ret != 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-ret),
                   "drmModeSetCrtc mode '%s' on CRTC %u failed: %s",
                   cached_mode_set->drm_mode->name,
                   meta_kms_crtc_get_id (crtc),
                   g_strerror (-ret));
      return FALSE;
    }

  queue_mode_set_fallback_feedback (impl_simple, page_flip_data);

  return TRUE;
}

static gboolean
update_sets_mode_of_crtc (MetaKmsUpdate *update,
                          MetaKmsCrtc   *crtc)
{
  GList *l;

  for (l = meta_kms_update_get_mode_sets (update); l; l = l->next)
    {
      MetaKmsModeSet *mode_set = l->data;

      if (mode_set->crtc == crtc)
        return TRUE;
    }

  return FALSE;
}

static void atomic_crtc_flip_issued (MetaKmsImplSimple *impl_simple,
                                     MetaKmsCrtc       *crtc);

static gboolean
process_page_flip (MetaKmsImpl    *impl,
                   MetaKmsUpdate  *update,
                   gpointer        update_entry,
                   GError        **error)
{
  MetaKmsPageFlip *page_flip = update_entry;
  MetaKmsImplSimple *impl_simple = META_KMS_IMPL_SIMPLE (impl);
  MetaKmsCrtc *crtc;
  MetaKmsDevice *device;
  MetaKmsImplDevice *impl_device;
  MetaKmsPlaneAssignment *plane_assignment;
  MetaKmsPageFlipData *page_flip_data;
  MetaKmsCustomPageFlipFunc custom_page_flip_func;
  int fd;
  int ret;

  crtc = page_flip->crtc;
  plane_assignment = meta_kms_update_get_primary_plane_assignment (update,
                                                                   crtc);

  page_flip_data = meta_kms_page_flip_data_new (impl,
                                                crtc,
                                                page_flip->feedback,
                                                page_flip->user_data);

  device = meta_kms_crtc_get_device (crtc);
  impl_device = meta_kms_device_get_impl_device (device);
  fd = meta_kms_impl_device_get_fd (impl_device);
  custom_page_flip_func = page_flip->custom_page_flip_func;
  if (custom_page_flip_func)
    {
      ret = custom_page_flip_func (page_flip->custom_page_flip_user_data,
                                   meta_kms_page_flip_data_ref (page_flip_data));
    }
  else
    {
      ret = atomic_page_flip (impl_simple, device, crtc,
                              plane_assignment ? plane_assignment->fb_id : 0,
                              page_flip_data);
      if (ret == -ENOTSUP)
        {
          /* Atomic state waiting for the CRTC (cursor, HDR) or a mode set
           * goes with a flip at the vertical blank */
          gboolean async = page_flip->async &&
                           !update_sets_mode_of_crtc (update, crtc);
          uint32_t flags = DRM_MODE_PAGE_FLIP_EVENT;

          if (async)
            flags |= DRM_MODE_PAGE_FLIP_ASYNC;

          ret = drmModePageFlip (fd,
                                 meta_kms_crtc_get_id (crtc),
                                 plane_assignment->fb_id,
                                 flags,
                                 meta_kms_page_flip_data_ref (page_flip_data));

          /* The driver may not flip this buffer at once: flip it at the
           * next vertical blank instead */
          if (ret == -EINVAL && async)
            {
              meta_topic (META_DEBUG_KMS,
                          "CRTC %u: driver refused a flip at once, "
                          "flipping at the vertical blank\n",
                          meta_kms_crtc_get_id (crtc));
              meta_kms_page_flip_data_unref (page_flip_data);
              ret = drmModePageFlip (fd,
                                     meta_kms_crtc_get_id (crtc),
                                     plane_assignment->fb_id,
                                     DRM_MODE_PAGE_FLIP_EVENT,
                                     meta_kms_page_flip_data_ref (page_flip_data));
            }
        }
    }

  if (ret != 0)
    meta_kms_page_flip_data_unref (page_flip_data);

  if (ret == 0 || ret == -EBUSY)
    atomic_crtc_flip_issued (impl_simple, crtc);

  if (ret == -EBUSY)
    {
      CachedModeSet *cached_mode_set;

      cached_mode_set = get_cached_mode_set (impl_simple, crtc);
      if (cached_mode_set)
        {
          drmModeModeInfo *drm_mode;
          float refresh_rate;

          drm_mode = cached_mode_set->drm_mode;
          refresh_rate = meta_calculate_drm_mode_refresh_rate (drm_mode);
          schedule_retry_page_flip (impl_simple,
                                    crtc,
                                    plane_assignment ?
                                        plane_assignment->fb_id : 0,
                                    refresh_rate,
                                    page_flip_data,
                                    custom_page_flip_func,
                                    page_flip->custom_page_flip_user_data);
        }
      else
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                       "Page flip of %u failed, and no mode set available",
                       meta_kms_crtc_get_id (crtc));
          meta_kms_page_flip_data_unref (page_flip_data);
          return FALSE;
        }
    }
  else if (ret == -EINVAL)
    {
      if (!mode_set_fallback (impl_simple,
                              update,
                              page_flip,
                              plane_assignment,
                              page_flip_data,
                              error))
        {
          meta_kms_page_flip_data_unref (page_flip_data);
          return FALSE;
        }
    }
  else if (ret != 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-ret),
                   "drmModePageFlip on CRTC %u failed: %s",
                   meta_kms_crtc_get_id (crtc),
                   g_strerror (-ret));
      meta_kms_page_flip_data_unref (page_flip_data);
      return FALSE;
    }

  meta_kms_page_flip_data_unref (page_flip_data);
  return TRUE;
}

static void
discard_page_flip (MetaKmsImpl     *impl,
                   MetaKmsUpdate   *update,
                   MetaKmsPageFlip *page_flip)
{
  MetaKmsCrtc *crtc;
  MetaKmsPageFlipData *page_flip_data;

  crtc = page_flip->crtc;
  page_flip_data = meta_kms_page_flip_data_new (impl,
                                                crtc,
                                                page_flip->feedback,
                                                page_flip->user_data);
  meta_kms_page_flip_data_discard_in_impl (page_flip_data, NULL);
  meta_kms_page_flip_data_unref (page_flip_data);
}

static gboolean
update_has_crtc_gamma (MetaKmsUpdate *update,
                       MetaKmsCrtc   *crtc)
{
  GList *l;

  for (l = meta_kms_update_get_crtc_gammas (update); l; l = l->next)
    {
      MetaKmsCrtcGamma *gamma = l->data;

      if (gamma->crtc == crtc)
        return TRUE;
    }

  return FALSE;
}

/* A legacy mode set rebuilds the plane without its color pipeline on
 * amdgpu (see meta_kms_crtc_reprogram_bt2100_in_plane()): a CRTC whose
 * plane converts its BT.2100 view gets the pipeline again, from the gamma
 * update if the update has one (process_crtc_gamma()), else with its last
 * ramp */
static gboolean
process_bt2100_after_mode_set (MetaKmsImpl    *impl,
                               MetaKmsUpdate  *update,
                               gpointer        update_entry,
                               GError        **error)
{
  MetaKmsModeSet *mode_set = update_entry;
  MetaKmsCrtc *crtc = mode_set->crtc;
  MetaKmsImplDevice *impl_device =
    meta_kms_device_get_impl_device (meta_kms_crtc_get_device (crtc));

  if (!mode_set->drm_mode ||
      !meta_kms_crtc_wants_bt2100_in_plane (crtc) ||
      update_has_crtc_gamma (update, crtc))
    return TRUE;

  return meta_kms_crtc_reprogram_bt2100_in_plane (crtc,
                                                  meta_kms_impl_device_get_fd (impl_device),
                                                  error);
}

static gboolean
process_entries (MetaKmsImpl     *impl,
                 MetaKmsUpdate   *update,
                 GList           *entries,
                 gboolean      (* func) (MetaKmsImpl    *impl,
                                         MetaKmsUpdate  *update,
                                         gpointer        entry_data,
                                         GError        **error),
                 GError         **error)
{
  GList *l;

  for (l = entries; l; l = l->next)
    {
      if (!func (impl, update, l->data, error))
        return FALSE;
    }

  return TRUE;
}

/*
 * Atomic cursor updates.
 *
 * NVIDIA turns a commit that changes only the cursor image into a commit of
 * every plane of the CRTC (a workaround in nvidia-drm-modeset.c), so each
 * new cursor image costs a full flip.  Sent next to the page flips, as the
 * legacy cursor ioctls are, every image change takes a frame from the
 * monitor.
 *
 * On devices with slow cursor updates, keep the wanted cursor state per
 * CRTC instead, and send it as part of the next page flip, which then
 * becomes an atomic commit of the primary and cursor planes.  When the
 * monitor is not flipping (an idle desktop with a moving pointer), send it
 * in a non-blocking atomic commit of its own.  Page flips without a cursor
 * change stay legacy.
 *
 * Unexpected errors turn this off for the device: the legacy cursor ioctls
 * are used again, and the cursor renderer falls back to a software cursor.
 * MUFFIN_DEBUG_ATOMIC_CURSOR=0 disables it.
 */
typedef struct _AtomicDevice AtomicDevice;
typedef struct _AtomicCommit AtomicCommit;

static void atomic_commit_free (AtomicCommit *commit);

typedef struct _AtomicCrtc
{
  AtomicDevice *adev;
  MetaKmsCrtc *crtc;
  uint32_t crtc_id;
  gboolean usable;

  uint32_t primary_plane_id;
  uint32_t prop_primary_fb_id;

  uint32_t plane_id;
  uint32_t prop_fb_id;
  uint32_t prop_crtc_id;
  uint32_t prop_src_x;
  uint32_t prop_src_y;
  uint32_t prop_src_w;
  uint32_t prop_src_h;
  uint32_t prop_crtc_x;
  uint32_t prop_crtc_y;
  uint32_t prop_crtc_w;
  uint32_t prop_crtc_h;

  /* the wanted state */
  gboolean dirty;
  gboolean visible;
  uint32_t fb_id;
  int width;
  int height;
  int x;
  int y;

  uint32_t committed_fb_id;
  int64_t last_flip_us;
  /* A page flip of the CRTC is in flight or waiting to be retried, since
   * then; 0 if none */
  int64_t flip_issued_us;
  GSource *source; /* in the impl context */

  /* A gamma update waiting to go with the next page flip, or a commit of
   * its own (see store_atomic_crtc_color()) */
  gboolean color_dirty;
  int color_size;
  uint16_t *color_ramp;         /* red, green, blue */
  /* Counts the gamma updates: a commit carrying an older one (a held page
   * flip retried at a later deadline) leaves the newer one waiting, rather
   * than marking it sent */
  guint color_generation;

  /* Commits at the CRTC's deadline, shortly before its next vertical blank
   * (see "Deadline commits"): a timerfd, and the page flip waiting for it */
  int deadline_fd;
  GSource *deadline_source;
  gboolean vrr_enabled;
  AtomicCommit *held_commit;
  MetaKmsPageFlipData *held_page_flip_data;
  int held_retries;

  /* MUFFIN_DEBUG_KMS_ATOMIC=1 */
  struct {
    int64_t window_start_us;
    int held;
    int late;
    int retried;
    int cursor;
  } deadline_stats;
} AtomicCrtc;

static void discard_held_atomic_commit (AtomicCrtc   *ac,
                                        const GError *error);

struct _AtomicDevice
{
  MetaKmsDevice *device;
  int fd;
  gboolean disabled;
  /* Page flips refused in a row: past a few, the device falls back to
   * legacy mode setting rather than leaving its CRTCs frozen */
  int refused_flips;
  /* The error to disable the device with once the update being sent is
   * done with (its commits are still in use), 0 for none */
  int disable_ret;
  GHashTable *crtcs;            /* MetaKmsCrtc -> AtomicCrtc */
  GHashTable *prop_ids;         /* "object id:name" -> property id */
};

static void
atomic_crtc_free (gpointer data)
{
  AtomicCrtc *ac = data;

  discard_held_atomic_commit (ac, NULL);
  if (ac->deadline_source)
    {
      g_source_destroy (ac->deadline_source);
      g_clear_pointer (&ac->deadline_source, g_source_unref);
    }
  if (ac->deadline_fd > 0)
    close (ac->deadline_fd);

  if (ac->source)
    {
      g_source_destroy (ac->source);
      g_clear_pointer (&ac->source, g_source_unref);
    }
  if (ac->fb_id && ac->fb_id != ac->committed_fb_id)
    drmModeRmFB (ac->adev->fd, ac->fb_id);
  g_free (ac->color_ramp);
  g_free (ac);
}

static void
atomic_device_free (gpointer data)
{
  AtomicDevice *adev = data;

  if (adev->crtcs)
    g_hash_table_destroy (adev->crtcs);
  if (adev->prop_ids)
    g_hash_table_destroy (adev->prop_ids);
  g_free (adev);
}

#define MAX_REFUSED_FLIPS 3

static void
atomic_device_disable (AtomicDevice *adev,
                       const char   *what,
                       int           ret)
{
  if (adev->disabled)
    return;

  g_warning ("Atomic mode setting disabled: %s failed: %s",
             what, g_strerror (-ret));
  adev->disabled = TRUE;

  {
    GHashTableIter iter;
    gpointer value;

    g_hash_table_iter_init (&iter, adev->crtcs);
    while (g_hash_table_iter_next (&iter, NULL, &value))
      discard_held_atomic_commit (value, NULL);
  }
  meta_kms_device_set_uses_atomic_mode_setting_in_impl (adev->device, FALSE);
  /* The cursor renderer then falls back to a software cursor */
  meta_kms_device_set_has_atomic_cursor_in_impl (adev->device, FALSE);
}

static gboolean
is_kms_legacy (void)
{
  static int legacy = -1;

  if (legacy < 0)
    legacy = g_strcmp0 (g_getenv ("MUFFIN_DEBUG_KMS_LEGACY"), "1") == 0;

  return legacy;
}

static AtomicDevice *
get_atomic_device (MetaKmsImplSimple *impl_simple,
                   MetaKmsDevice     *device,
                   int                fd)
{
  AtomicDevice *adev;

  adev = g_hash_table_lookup (impl_simple->atomic_devices, device);
  if (adev)
    return adev;

  adev = g_new0 (AtomicDevice, 1);
  adev->device = device;
  adev->fd = fd;
  /* Every device with atomic support goes atomic (see "Atomic KMS" below),
   * the cursor too. With MUFFIN_DEBUG_KMS_LEGACY=1, only devices with slow
   * cursor updates or plane color pipelines get atomic cursor updates: a
   * legacy cursor ioctl is a commit allowed to change modes, and amdgpu
   * (display engines before DCN 3.2) rebuilds the planes of such a commit
   * without the color pipeline it doesn't carry. */
  adev->disabled =
    g_strcmp0 (g_getenv ("MUFFIN_DEBUG_ATOMIC_CURSOR"), "0") == 0 ||
    (is_kms_legacy () &&
     !meta_kms_device_has_slow_cursor_updates (device) &&
     !meta_kms_impl_device_has_plane_color_pipelines (
        meta_kms_device_get_impl_device (device))) ||
    drmSetClientCap (fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0;
  if (!adev->disabled)
    {
      adev->crtcs = g_hash_table_new_full (NULL, NULL, NULL, atomic_crtc_free);
      g_message (is_kms_legacy () ? "Using atomic cursor updates on %s" :
                                    "Using atomic mode setting on %s",
                 meta_kms_device_get_path (device));
      meta_kms_device_set_has_atomic_cursor_in_impl (device, TRUE);
      meta_kms_device_set_uses_atomic_mode_setting_in_impl (device,
                                                            !is_kms_legacy ());
    }
  g_hash_table_insert (impl_simple->atomic_devices, device, adev);

  return adev;
}

static uint32_t
find_property (int         fd,
               uint32_t    object_id,
               uint32_t    object_type,
               const char *name)
{
  drmModeObjectProperties *props;
  uint32_t prop_id = 0;
  uint32_t i;

  props = drmModeObjectGetProperties (fd, object_id, object_type);
  if (!props)
    return 0;

  for (i = 0; i < props->count_props && !prop_id; i++)
    {
      drmModePropertyRes *prop = drmModeGetProperty (fd, props->props[i]);

      if (!prop)
        continue;
      if (strcmp (prop->name, name) == 0)
        prop_id = prop->prop_id;
      drmModeFreeProperty (prop);
    }
  drmModeFreeObjectProperties (props);

  return prop_id;
}

static AtomicCrtc *
get_atomic_crtc (AtomicDevice  *adev,
                 MetaKmsDevice *device,
                 MetaKmsCrtc   *crtc)
{
  AtomicCrtc *ac;
  MetaKmsPlane *cursor_plane;
  MetaKmsPlane *primary_plane;
  int fd = adev->fd;

  ac = g_hash_table_lookup (adev->crtcs, crtc);
  if (ac)
    return ac->usable ? ac : NULL;

  ac = g_new0 (AtomicCrtc, 1);
  ac->adev = adev;
  ac->crtc = crtc;
  ac->crtc_id = meta_kms_crtc_get_id (crtc);
  g_hash_table_insert (adev->crtcs, crtc, ac);

  cursor_plane = meta_kms_device_get_cursor_plane_for (device, crtc);
  primary_plane = meta_kms_device_get_primary_plane_for (device, crtc);
  if (!cursor_plane || meta_kms_plane_is_fake (cursor_plane) ||
      !primary_plane || meta_kms_plane_is_fake (primary_plane))
    return NULL;

  ac->plane_id = meta_kms_plane_get_id (cursor_plane);
  ac->primary_plane_id = meta_kms_plane_get_id (primary_plane);

#define PLANE_PROP(field, id, name) \
  ((ac->field = find_property (fd, id, DRM_MODE_OBJECT_PLANE, name)) != 0)

  ac->usable =
    PLANE_PROP (prop_primary_fb_id, ac->primary_plane_id, "FB_ID") &&
    PLANE_PROP (prop_fb_id, ac->plane_id, "FB_ID") &&
    PLANE_PROP (prop_crtc_id, ac->plane_id, "CRTC_ID") &&
    PLANE_PROP (prop_src_x, ac->plane_id, "SRC_X") &&
    PLANE_PROP (prop_src_y, ac->plane_id, "SRC_Y") &&
    PLANE_PROP (prop_src_w, ac->plane_id, "SRC_W") &&
    PLANE_PROP (prop_src_h, ac->plane_id, "SRC_H") &&
    PLANE_PROP (prop_crtc_x, ac->plane_id, "CRTC_X") &&
    PLANE_PROP (prop_crtc_y, ac->plane_id, "CRTC_Y") &&
    PLANE_PROP (prop_crtc_w, ac->plane_id, "CRTC_W") &&
    PLANE_PROP (prop_crtc_h, ac->plane_id, "CRTC_H");

#undef PLANE_PROP

  {
    drmModeObjectProperties *props =
      drmModeObjectGetProperties (fd, ac->crtc_id, DRM_MODE_OBJECT_CRTC);
    uint32_t vrr_prop_id = meta_kms_crtc_get_vrr_enabled_prop_id (crtc);
    uint32_t i;

    for (i = 0; props && vrr_prop_id && i < props->count_props; i++)
      {
        if (props->props[i] == vrr_prop_id)
          ac->vrr_enabled = props->prop_values[i] != 0;
      }
    if (props)
      drmModeFreeObjectProperties (props);
  }

  return ac->usable ? ac : NULL;
}

/* Take the cursor state of 'plane_assignment' as the wanted one */
static gboolean
atomic_crtc_set (AtomicCrtc             *ac,
                 MetaKmsPlaneAssignment *plane_assignment)
{
  int fd = ac->adev->fd;

  if (!(plane_assignment->flags & META_KMS_ASSIGN_PLANE_FLAG_FB_UNCHANGED))
    {
      uint32_t new_fb_id = 0;

      if (plane_assignment->fb_id)
        {
          int width = meta_fixed_16_to_int (plane_assignment->dst_rect.width);
          int height = meta_fixed_16_to_int (plane_assignment->dst_rect.height);
          uint32_t handles[4] = { plane_assignment->fb_id };
          uint32_t pitches[4] = { plane_assignment->cursor_buffer.stride };
          uint32_t offsets[4] = { 0 };
          uint32_t format = plane_assignment->cursor_buffer.format;
          int ret;

          if (!format)
            format = DRM_FORMAT_ARGB8888;
          if (!pitches[0])
            pitches[0] = width * 4;

          ret = drmModeAddFB2 (fd, width, height, format, handles, pitches,
                               offsets, &new_fb_id, 0);
          if (ret != 0)
            {
              atomic_device_disable (ac->adev, "drmModeAddFB2", ret);
              return FALSE;
            }
          ac->width = width;
          ac->height = height;
        }

      /* A wanted image that was never committed is not shown anywhere */
      if (ac->fb_id && ac->fb_id != ac->committed_fb_id)
        drmModeRmFB (fd, ac->fb_id);
      ac->fb_id = new_fb_id;
      ac->visible = new_fb_id != 0;
    }

  ac->x = meta_fixed_16_to_int (plane_assignment->dst_rect.x);
  ac->y = meta_fixed_16_to_int (plane_assignment->dst_rect.y);
  ac->dirty = TRUE;

  return TRUE;
}

static gboolean
add_atomic_cursor_properties (AtomicCrtc       *ac,
                              drmModeAtomicReq *req)
{
  uint32_t plane = ac->plane_id;
  gboolean ok = TRUE;

#define ADD(prop, value) \
  ok = ok && drmModeAtomicAddProperty (req, plane, ac->prop, value) >= 0

  if (ac->visible)
    {
      ADD (prop_fb_id, ac->fb_id);
      ADD (prop_crtc_id, ac->crtc_id);
      ADD (prop_src_x, 0);
      ADD (prop_src_y, 0);
      ADD (prop_src_w, (uint64_t) ac->width << 16);
      ADD (prop_src_h, (uint64_t) ac->height << 16);
      ADD (prop_crtc_x, (uint64_t) (int64_t) ac->x);
      ADD (prop_crtc_y, (uint64_t) (int64_t) ac->y);
      ADD (prop_crtc_w, ac->width);
      ADD (prop_crtc_h, ac->height);
    }
  else
    {
      ADD (prop_fb_id, 0);
      ADD (prop_crtc_id, 0);
    }

#undef ADD

  return ok;
}

/* The wanted state is now the committed one */
static void
atomic_crtc_committed (AtomicCrtc *ac)
{
  uint32_t fb_id = ac->visible ? ac->fb_id : 0;

  /* The old framebuffer stays alive until the commit is done with it */
  if (ac->committed_fb_id && ac->committed_fb_id != fb_id)
    drmModeRmFB (ac->adev->fd, ac->committed_fb_id);
  ac->committed_fb_id = fb_id;
  ac->dirty = FALSE;
}

static int64_t
atomic_crtc_frame_us (MetaKmsImplSimple *impl_simple,
                      AtomicCrtc        *ac)
{
  CachedModeSet *cached_mode_set = get_cached_mode_set (impl_simple, ac->crtc);
  float refresh_rate = 0;

  if (cached_mode_set)
    refresh_rate = meta_calculate_drm_mode_refresh_rate (cached_mode_set->drm_mode);

  return refresh_rate > 1 ? (int64_t) (G_USEC_PER_SEC / refresh_rate) : 16667;
}

static void schedule_atomic_cursor_commit (MetaKmsImplSimple *impl_simple,
                                           AtomicCrtc        *ac);

static void schedule_atomic_cursor_commit_after (MetaKmsImplSimple *impl_simple,
                                                 AtomicCrtc        *ac,
                                                 guint              min_delay_ms);

typedef struct
{
  MetaKmsImplSimple *impl_simple;
  AtomicCrtc *ac;
} AtomicCommitData;

/* Adds the waiting gamma update of @ac (see store_atomic_crtc_color()) */
static gboolean
add_atomic_crtc_color (AtomicCrtc       *ac,
                       drmModeAtomicReq *req,
                       GArray           *blobs)
{
  g_autoptr (GError) error = NULL;
  int size = ac->color_size;
  const uint16_t *ramp = ac->color_ramp;

  if (!meta_kms_crtc_add_color_state (ac->crtc, ac->adev->fd, req, blobs,
                                      size,
                                      ramp,
                                      ramp ? ramp + size : NULL,
                                      ramp ? ramp + 2 * size : NULL,
                                      &error))
    {
      g_warning ("%s", error->message);
      return FALSE;
    }

  return TRUE;
}

/* A request carrying @ac's gamma of @generation went through: it is sent,
 * unless a newer one came after it was added */
static void
atomic_crtc_color_committed (AtomicCrtc *ac,
                             guint       generation)
{
  if (generation == ac->color_generation)
    ac->color_dirty = FALSE;
}

static gboolean arm_atomic_crtc_deadline (MetaKmsImplSimple *impl_simple,
                                          AtomicCrtc        *ac);

static void
send_atomic_cursor_commit (MetaKmsImplSimple *impl_simple,
                           AtomicCrtc        *ac,
                           gboolean           at_deadline);

static gboolean
atomic_cursor_commit_timeout (gpointer user_data)
{
  AtomicCommitData *data = user_data;
  AtomicCrtc *ac = data->ac;

  g_clear_pointer (&ac->source, g_source_unref);
  send_atomic_cursor_commit (data->impl_simple, ac, FALSE);

  return G_SOURCE_REMOVE;
}

/* Sends the waiting cursor state and gamma update of @ac on their own: at
 * its deadline, or else after a delay (see schedule_atomic_cursor_commit()) */
static void
send_atomic_cursor_commit (MetaKmsImplSimple *impl_simple,
                           AtomicCrtc        *ac,
                           gboolean           at_deadline)
{
  drmModeAtomicReq *req;
  GArray *color_blobs;
  gboolean color_added;
  guint color_generation;
  int64_t frame_us;
  int ret;

  /* The deadline takes over from a timer left waiting: it sends now, or
   * waits anew below, rather than leaving the timer to commit outside the
   * deadline later, in the way of the next page flip */
  if (at_deadline && ac->source)
    {
      g_source_destroy (ac->source);
      g_clear_pointer (&ac->source, g_source_unref);
    }

  if ((!ac->dirty && !ac->color_dirty) || ac->adev->disabled)
    return;

  /* Nothing for a CRTC that is turned off (as after a suspend, when the
   * driver resets the device's state): the commit that turns it on carries
   * the waiting cursor and color state, with its page flip. Not every
   * driver refuses a commit for a CRTC that is off (see -EINVAL below):
   * NVIDIA takes it and drops the output LUT, so the CRTC, turned on with
   * the LUT already set, never got its gamma again. */
  if (!meta_kms_crtc_get_current_state (ac->crtc)->is_drm_mode_valid)
    return;

  /* A page flip in flight, or waiting to be retried, would be refused
   * (EBUSY) behind this commit, and this one behind it: leave the cursor
   * state to the flip (atomic_page_flip()), or to the commit sent once it
   * is done (atomic_crtc_flipped()). Not for longer than a few frames, in
   * case the flip is dropped. */
  frame_us = atomic_crtc_frame_us (impl_simple, ac);
  if (ac->flip_issued_us &&
      g_get_monotonic_time () - ac->flip_issued_us < 4 * frame_us)
    {
      /* Sent at the deadline after the flip's (atomic_crtc_flipped()), or,
       * if the flip never completes, once it is given up on: checked again
       * a frame later, at a deadline too, or nothing would send it */
      schedule_atomic_cursor_commit_after (impl_simple, ac,
                                           (guint) (frame_us / 1000) + 1);
      return;
    }

  req = drmModeAtomicAlloc ();
  if (ac->dirty && !add_atomic_cursor_properties (ac, req))
    {
      drmModeAtomicFree (req);
      atomic_device_disable (ac->adev, "drmModeAtomicAddProperty", -ENOMEM);
      return;
    }

  color_blobs = g_array_new (FALSE, FALSE, sizeof (uint32_t));
  color_generation = ac->color_generation;
  if (ac->color_dirty && !add_atomic_crtc_color (ac, req, color_blobs))
    {
      g_warning ("Dropping CRTC %u's color update", ac->crtc_id);
      ac->color_dirty = FALSE;
    }
  color_added = ac->color_dirty;

  ret = drmModeAtomicCommit (ac->adev->fd, req, DRM_MODE_ATOMIC_NONBLOCK,
                             NULL);
  drmModeAtomicFree (req);
  meta_kms_crtc_destroy_blobs (ac->adev->fd, color_blobs);
  g_array_free (color_blobs, TRUE);

  if (color_added)
    {
      if (ret == 0)
        {
          meta_kms_crtc_color_state_committed (ac->crtc);
          atomic_crtc_color_committed (ac, color_generation);
        }
      else
        {
          meta_kms_crtc_color_state_discarded (ac->crtc);
        }
    }

  if (ret == 0)
    {
      if (ac->dirty)
        atomic_crtc_committed (ac);
      if (at_deadline)
        ac->deadline_stats.cursor++;
    }
  else if (ret == -EBUSY)
    {
      /* The previous commit isn't done: try again a frame later, rather
       * than at once over and over, which kept page flips of the CRTC
       * refused for hundreds of milliseconds */
      if (!at_deadline || !arm_atomic_crtc_deadline (impl_simple, ac))
        schedule_atomic_cursor_commit_after (impl_simple, ac,
                                             (guint) (frame_us / 1000) + 1);
    }
  else if (ret == -EINVAL)
    {
      /* For example a CRTC that is turned off: drop this state, the next
       * cursor update or mode set brings a new one */
      g_warning_once ("Atomic cursor commit on CRTC %u refused: %s",
                      ac->crtc_id, g_strerror (-ret));
      ac->dirty = FALSE;
      ac->color_dirty = FALSE;
    }
  else if (ret != -EACCES && ret != -EPERM)
    {
      atomic_device_disable (ac->adev, "cursor drmModeAtomicCommit", ret);
    }
}

/*
 * Send the wanted cursor state on its own, unless a page flip takes it
 * first: right away when the CRTC is idle, after two frames when it is
 * flipping (or busy), giving the flips a chance to carry it.
 */
static void
schedule_atomic_cursor_commit_after (MetaKmsImplSimple *impl_simple,
                                     AtomicCrtc        *ac,
                                     guint              min_delay_ms)
{
  int64_t frame_us = atomic_crtc_frame_us (impl_simple, ac);
  int64_t now_us = g_get_monotonic_time ();
  guint delay_ms = min_delay_ms;
  AtomicCommitData *data;

  if (ac->source)
    return;

  if (ac->last_flip_us && now_us - ac->last_flip_us < 3 * frame_us)
    delay_ms = MAX (delay_ms, (guint) (2 * frame_us / 1000));

  data = g_new0 (AtomicCommitData, 1);
  data->impl_simple = impl_simple;
  data->ac = ac;
  ac->source = g_timeout_source_new (delay_ms);
  g_source_set_callback (ac->source, atomic_cursor_commit_timeout,
                         data, g_free);
  g_source_attach (ac->source, g_main_context_get_thread_default ());
}

/* At the CRTC's deadline, if it has one; otherwise at once, or after two
 * frames while it is flipping */
static void
schedule_atomic_cursor_commit (MetaKmsImplSimple *impl_simple,
                               AtomicCrtc        *ac)
{
  if (arm_atomic_crtc_deadline (impl_simple, ac))
    return;

  schedule_atomic_cursor_commit_after (impl_simple, ac, 0);
}

/* The CRTC of 'device' with cursor state waiting to be sent, or NULL */
static AtomicCrtc *
get_dirty_atomic_crtc (MetaKmsImplSimple *impl_simple,
                       MetaKmsDevice     *device,
                       MetaKmsCrtc       *crtc)
{
  AtomicDevice *adev = g_hash_table_lookup (impl_simple->atomic_devices,
                                            device);
  AtomicCrtc *ac;

  if (!adev || adev->disabled)
    return NULL;
  ac = g_hash_table_lookup (adev->crtcs, crtc);
  return ac && ac->usable && ac->dirty ? ac : NULL;
}

/*
 * Page flip 'crtc' to 'fb_id' together with its waiting cursor state, as
 * drmModePageFlip() would.  Returns -ENOTSUP when there is nothing to send
 * atomically, and turns atomic cursor updates off (also returning -ENOTSUP)
 * when the commit is refused, so the caller can do a legacy page flip.
 */
static int
atomic_page_flip (MetaKmsImplSimple   *impl_simple,
                  MetaKmsDevice       *device,
                  MetaKmsCrtc         *crtc,
                  uint32_t             fb_id,
                  MetaKmsPageFlipData *page_flip_data)
{
  AtomicCrtc *ac = get_dirty_atomic_crtc (impl_simple, device, crtc);
  drmModeAtomicReq *req;
  int ret;

  if (!ac || !fb_id)
    return -ENOTSUP;

  req = drmModeAtomicAlloc ();
  if (drmModeAtomicAddProperty (req, ac->primary_plane_id,
                                ac->prop_primary_fb_id, fb_id) < 0 ||
      !add_atomic_cursor_properties (ac, req))
    {
      drmModeAtomicFree (req);
      return -ENOTSUP;
    }

  ret = drmModeAtomicCommit (ac->adev->fd, req,
                             DRM_MODE_ATOMIC_NONBLOCK |
                             DRM_MODE_PAGE_FLIP_EVENT,
                             meta_kms_page_flip_data_ref (page_flip_data));
  drmModeAtomicFree (req);

  if (ret == 0)
    {
      atomic_crtc_committed (ac);
      return 0;
    }

  /* Like drmModePageFlip(): on failure the caller drops the reference that
   * went with the commit; on -ENOTSUP it does a legacy flip instead */
  if (ret == -EBUSY || ret == -EACCES || ret == -EPERM)
    return ret;

  meta_kms_page_flip_data_unref (page_flip_data);
  atomic_device_disable (ac->adev, "page flip drmModeAtomicCommit", ret);
  return -ENOTSUP;
}

/* A page flip of 'crtc' went out or waits to be retried: hold back
 * cursor-only commits until it is done */
static void
atomic_crtc_flip_issued (MetaKmsImplSimple *impl_simple,
                         MetaKmsCrtc       *crtc)
{
  AtomicDevice *adev = g_hash_table_lookup (impl_simple->atomic_devices,
                                            meta_kms_crtc_get_device (crtc));
  AtomicCrtc *ac;

  if (!adev || adev->disabled)
    return;
  ac = g_hash_table_lookup (adev->crtcs, crtc);
  if (ac)
    ac->flip_issued_us = g_get_monotonic_time ();
}

static void
atomic_crtc_flipped (MetaKmsImplSimple *impl_simple,
                     MetaKmsCrtc       *crtc)
{
  MetaKmsDevice *device = meta_kms_crtc_get_device (crtc);
  AtomicDevice *adev = g_hash_table_lookup (impl_simple->atomic_devices,
                                            device);
  AtomicCrtc *ac;

  if (!adev || adev->disabled)
    return;
  ac = g_hash_table_lookup (adev->crtcs, crtc);
  if (!ac)
    return;

  ac->last_flip_us = g_get_monotonic_time ();
  ac->flip_issued_us = 0;
  if (ac->dirty || ac->color_dirty)
    schedule_atomic_cursor_commit (impl_simple, ac);
}

static gboolean
process_cursor_plane_assignment (MetaKmsImpl             *impl,
                                 MetaKmsUpdate           *update,
                                 MetaKmsPlaneAssignment  *plane_assignment,
                                 GError                 **error)
{
  MetaKmsPlane *plane;
  MetaKmsDevice *device;
  MetaKmsImplDevice *impl_device;
  int fd;

  plane = plane_assignment->plane;
  device = meta_kms_plane_get_device (plane);
  impl_device = meta_kms_device_get_impl_device (device);
  fd = meta_kms_impl_device_get_fd (impl_device);

  {
    AtomicDevice *adev = get_atomic_device (META_KMS_IMPL_SIMPLE (impl),
                                            device, fd);
    AtomicCrtc *ac = NULL;

    if (!adev->disabled)
      ac = get_atomic_crtc (adev, device, plane_assignment->crtc);
    if (ac && atomic_crtc_set (ac, plane_assignment))
      {
        schedule_atomic_cursor_commit (META_KMS_IMPL_SIMPLE (impl), ac);
        return TRUE;
      }
  }


  if (!(plane_assignment->flags & META_KMS_ASSIGN_PLANE_FLAG_FB_UNCHANGED))
    {
      int width, height;
      int ret = -1;

      width = meta_fixed_16_to_int (plane_assignment->dst_rect.width);
      height = meta_fixed_16_to_int (plane_assignment->dst_rect.height);

      if (plane_assignment->cursor_hotspot.is_valid)
        {
          ret = drmModeSetCursor2 (fd, meta_kms_crtc_get_id (plane_assignment->crtc),
                                   plane_assignment->fb_id,
                                   width, height,
                                   plane_assignment->cursor_hotspot.x,
                                   plane_assignment->cursor_hotspot.y);
        }

      if (ret != 0)
        {
          ret = drmModeSetCursor (fd, meta_kms_crtc_get_id (plane_assignment->crtc),
                                  plane_assignment->fb_id,
                                  width, height);
        }

      if (ret != 0)
        {
          g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-ret),
                       "drmModeSetCursor failed: %s", g_strerror (-ret));
          return FALSE;
        }
    }

  drmModeMoveCursor (fd,
                     meta_kms_crtc_get_id (plane_assignment->crtc),
                     meta_fixed_16_to_int (plane_assignment->dst_rect.x),
                     meta_fixed_16_to_int (plane_assignment->dst_rect.y));

  return TRUE;
}

static gboolean
process_plane_assignment (MetaKmsImpl             *impl,
                          MetaKmsUpdate           *update,
                          MetaKmsPlaneAssignment  *plane_assignment,
                          MetaKmsPlaneFeedback   **plane_feedback)
{
  MetaKmsPlane *plane;
  MetaKmsPlaneType plane_type;
  GError *error = NULL;

  plane = plane_assignment->plane;
  plane_type = meta_kms_plane_get_plane_type (plane);
  switch (plane_type)
    {
    case META_KMS_PLANE_TYPE_PRIMARY:
      /* Handled as part of the mode-set and page flip. */
      return TRUE;
    case META_KMS_PLANE_TYPE_CURSOR:
      if (!process_cursor_plane_assignment (impl, update,
                                            plane_assignment,
                                            &error))
        {
          *plane_feedback =
            meta_kms_plane_feedback_new_take_error (plane,
                                                    plane_assignment->crtc,
                                                    g_steal_pointer (&error));
          return FALSE;
        }
      else
        {
          return TRUE;
        }
    case META_KMS_PLANE_TYPE_OVERLAY:
      error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED,
                                   "Overlay planes cannot be assigned");
      *plane_feedback =
        meta_kms_plane_feedback_new_take_error (plane,
                                                plane_assignment->crtc,
                                                g_steal_pointer (&error));
      return TRUE;
    }

  g_assert_not_reached ();
}

static GList *
process_plane_assignments (MetaKmsImpl   *impl,
                           MetaKmsUpdate *update)
{
  GList *failed_planes = NULL;
  GList *l;

  for (l = meta_kms_update_get_plane_assignments (update); l; l = l->next)
    {
      MetaKmsPlaneAssignment *plane_assignment = l->data;
      MetaKmsPlaneFeedback *plane_feedback;

      if (!process_plane_assignment (impl, update, plane_assignment,
                                     &plane_feedback))
        failed_planes = g_list_prepend (failed_planes, plane_feedback);
    }

  return failed_planes;
}

static GList *
generate_all_failed_feedbacks (MetaKmsUpdate *update)
{
  GList *failed_planes = NULL;
  GList *l;

  for (l = meta_kms_update_get_plane_assignments (update); l; l = l->next)
    {
      MetaKmsPlaneAssignment *plane_assignment = l->data;
      MetaKmsPlane *plane;
      MetaKmsPlaneType plane_type;
      MetaKmsPlaneFeedback *plane_feedback;

      plane = plane_assignment->plane;
      plane_type = meta_kms_plane_get_plane_type (plane);
      switch (plane_type)
        {
        case META_KMS_PLANE_TYPE_PRIMARY:
          continue;
        case META_KMS_PLANE_TYPE_CURSOR:
        case META_KMS_PLANE_TYPE_OVERLAY:
          break;
        }

      plane_feedback =
        meta_kms_plane_feedback_new_take_error (plane_assignment->plane,
                                                plane_assignment->crtc,
                                                g_error_new (G_IO_ERROR,
                                                             G_IO_ERROR_FAILED,
                                                             "Discarded"));
      failed_planes = g_list_prepend (failed_planes, plane_feedback);
    }

  return failed_planes;
}

typedef enum
{
  COLOR_PROPERTIES_REMEMBER,
  COLOR_PROPERTIES_RESTORE_GOOD,
  COLOR_PROPERTIES_RESTORE_AUTOMATIC,
} ColorPropertiesOp;

/* Apply 'op' to the connectors of the mode sets of 'update'.  For the
 * restores, returns TRUE if any connector has the properties. */
static gboolean
mode_set_color_properties (MetaKmsUpdate     *update,
                           ColorPropertiesOp  op)
{
  gboolean found = FALSE;
  GList *l, *k;

  for (l = meta_kms_update_get_mode_sets (update); l; l = l->next)
    {
      MetaKmsModeSet *mode_set = l->data;

      for (k = mode_set->connectors; k; k = k->next)
        {
          MetaKmsConnector *connector = k->data;
          MetaKmsDevice *device = meta_kms_connector_get_device (connector);
          MetaKmsImplDevice *impl_device =
            meta_kms_device_get_impl_device (device);
          int fd = meta_kms_impl_device_get_fd (impl_device);

          if (op == COLOR_PROPERTIES_REMEMBER)
            meta_kms_connector_remember_color_properties_in_impl (connector,
                                                                  fd);
          else if (meta_kms_connector_restore_color_properties_in_impl (
                     connector, fd,
                     op == COLOR_PROPERTIES_RESTORE_AUTOMATIC))
            found = TRUE;
        }
    }

  return found;
}

/*
 * Atomic KMS.
 *
 * On devices with atomic support, an update goes out as atomic commits,
 * as other compositors do it, instead of the legacy calls above: the mode,
 * the connectors, the planes, the cursor, the color state (gamma, the CRTC
 * and plane color pipelines) and the properties of each CRTC change
 * together, in one commit. Legacy calls are commits allowed to change
 * modes, which amdgpu (before DCN 3.2) answers by rebuilding the planes,
 * and mixing them with atomic state (a plane color pipeline) loses that
 * state. MUFFIN_DEBUG_KMS_LEGACY=1 uses the legacy calls.
 *
 * - An update with mode sets or connector properties is one commit per
 *   device, allowed to change modes and blocking; its page flips are
 *   reported from an idle callback, as after a legacy mode set.
 * - Otherwise each CRTC is a commit of its own, as a page flip event goes
 *   to every CRTC of a commit with the same data: with the CRTC's page flip
 *   (and its cursor state, if waiting) and anything else for it. A commit
 *   with only a new framebuffer is non-blocking; one with color state or
 *   properties blocks, so it doesn't fail on a flip in flight.
 * - An update with only the cursor goes out as before (see
 *   schedule_atomic_cursor_commit()).
 * - Non-blocking page flips, the cursor and waiting gamma updates go out
 *   at the CRTC's deadline (see "Deadline commits").
 */

G_DEFINE_AUTOPTR_CLEANUP_FUNC (MetaKmsPageFlipData,
                               meta_kms_page_flip_data_unref)

struct _AtomicCommit
{
  AtomicDevice *adev;
  MetaKmsCrtc *crtc;            /* NULL: the whole device */
  drmModeAtomicReq *req;
  GArray *blobs;
  GList *color_crtcs;           /* CRTCs with color state added */
  GList *cursor_crtcs;          /* AtomicCrtc with cursor state added */
  GList *color_acs;             /* AtomicCrtc with a waiting gamma added */
  GHashTable *color_generations; /* AtomicCrtc -> the gamma generation added */
  MetaKmsPageFlip *page_flip;   /* of a commit for one CRTC */
  GList *page_flips;            /* all in the commit */
  GList *hdr_refusals;          /* HdrRefusal: sent SDR, once it goes out */
  gboolean allow_modeset;
  gboolean blocking;
  gboolean held;                /* waits for its CRTC's deadline */
  GString *log;                 /* MUFFIN_DEBUG_KMS_ATOMIC=1 */
};

static gboolean
is_kms_atomic_debug (void)
{
  static int debug = -1;

  if (debug < 0)
    debug = g_strcmp0 (g_getenv ("MUFFIN_DEBUG_KMS_ATOMIC"), "1") == 0;

  return debug;
}

#define ATOMIC_LOG(commit, ...) \
  G_STMT_START { \
    if ((commit)->log) \
      g_string_append_printf ((commit)->log, __VA_ARGS__); \
  } G_STMT_END

static AtomicCommit *
atomic_commit_new (AtomicDevice *adev,
                   MetaKmsCrtc  *crtc)
{
  AtomicCommit *commit = g_new0 (AtomicCommit, 1);

  commit->adev = adev;
  commit->crtc = crtc;
  commit->req = drmModeAtomicAlloc ();
  commit->blobs = g_array_new (FALSE, FALSE, sizeof (uint32_t));
  if (is_kms_atomic_debug ())
    commit->log = g_string_new (NULL);

  return commit;
}

typedef struct _HdrRefusal
{
  MetaKmsConnector *connector;
  drmModeModeInfo mode;
} HdrRefusal;

static void
atomic_commit_free_unless_held (gpointer data)
{
  AtomicCommit *commit = data;

  if (!commit->held)
    atomic_commit_free (commit);
}

/* @ac's waiting gamma, of its current generation, goes with @commit */
static void
atomic_commit_add_color_ac (AtomicCommit *commit,
                            AtomicCrtc   *ac)
{
  commit->color_acs = g_list_prepend (commit->color_acs, ac);
  if (!commit->color_generations)
    commit->color_generations = g_hash_table_new (NULL, NULL);
  g_hash_table_insert (commit->color_generations, ac,
                       GUINT_TO_POINTER (ac->color_generation));
}

static guint
atomic_commit_get_color_generation (AtomicCommit *commit,
                                    AtomicCrtc   *ac)
{
  return GPOINTER_TO_UINT (g_hash_table_lookup (commit->color_generations, ac));
}

static void
atomic_commit_free (AtomicCommit *commit)
{
  drmModeAtomicFree (commit->req);
  meta_kms_crtc_destroy_blobs (commit->adev->fd, commit->blobs);
  g_array_free (commit->blobs, TRUE);
  g_list_free (commit->color_crtcs);
  g_list_free (commit->cursor_crtcs);
  g_list_free (commit->color_acs);
  g_clear_pointer (&commit->color_generations, g_hash_table_unref);
  g_list_free (commit->page_flips);
  g_list_free_full (commit->hdr_refusals, g_free);
  if (commit->log)
    g_string_free (commit->log, TRUE);
  g_free (commit);
}

/* The property @name of a KMS object, cached */
static uint32_t
atomic_prop (AtomicDevice *adev,
             uint32_t      object_id,
             uint32_t      object_type,
             const char   *name)
{
  g_autofree char *key = g_strdup_printf ("%u:%s", object_id, name);
  gpointer value;
  uint32_t prop_id;

  if (!adev->prop_ids)
    adev->prop_ids = g_hash_table_new_full (g_str_hash, g_str_equal,
                                            g_free, NULL);

  if (g_hash_table_lookup_extended (adev->prop_ids, key, NULL, &value))
    return GPOINTER_TO_UINT (value);

  prop_id = find_property (adev->fd, object_id, object_type, name);
  g_hash_table_insert (adev->prop_ids, g_steal_pointer (&key),
                       GUINT_TO_POINTER (prop_id));

  return prop_id;
}

static gboolean
atomic_add (AtomicCommit *commit,
            uint32_t      object_id,
            uint32_t      object_type,
            const char   *name,
            uint64_t      value,
            GError      **error)
{
  uint32_t prop_id = atomic_prop (commit->adev, object_id, object_type, name);

  if (!prop_id ||
      drmModeAtomicAddProperty (commit->req, object_id, prop_id, value) < 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                   "Can't set %s of KMS object %u atomically", name,
                   object_id);
      return FALSE;
    }

  return TRUE;
}

static MetaKmsDevice *
get_update_entry_device (MetaKmsUpdate *update,
                         GList         *(* get_list) (MetaKmsUpdate *update),
                         gpointer       entry)
{
  if (get_list == meta_kms_update_get_mode_sets)
    return meta_kms_crtc_get_device (((MetaKmsModeSet *) entry)->crtc);
  if (get_list == meta_kms_update_get_crtc_gammas)
    return meta_kms_crtc_get_device (((MetaKmsCrtcGamma *) entry)->crtc);
  if (get_list == meta_kms_update_get_crtc_properties)
    return meta_kms_crtc_get_device (((MetaKmsCrtcProperty *) entry)->crtc);
  if (get_list == meta_kms_update_get_connector_properties)
    return meta_kms_connector_get_device (
      ((MetaKmsConnectorProperty *) entry)->connector);
  if (get_list == meta_kms_update_get_plane_assignments)
    return meta_kms_plane_get_device (((MetaKmsPlaneAssignment *) entry)->plane);
  if (get_list == meta_kms_update_get_page_flips)
    return meta_kms_crtc_get_device (((MetaKmsPageFlip *) entry)->crtc);

  g_assert_not_reached ();
}

static GList *(* const update_lists[]) (MetaKmsUpdate *update) = {
  meta_kms_update_get_mode_sets,
  meta_kms_update_get_crtc_gammas,
  meta_kms_update_get_crtc_properties,
  meta_kms_update_get_connector_properties,
  meta_kms_update_get_plane_assignments,
  meta_kms_update_get_page_flips,
};

/* The devices @update touches, if all of them go atomic, else NULL */
static GList *
get_atomic_update_devices (MetaKmsImplSimple *impl_simple,
                           MetaKmsUpdate     *update)
{
  GList *devices = NULL;
  unsigned int i;
  GList *l;

  if (is_kms_legacy ())
    return NULL;

  for (i = 0; i < G_N_ELEMENTS (update_lists); i++)
    {
      for (l = update_lists[i] (update); l; l = l->next)
        {
          MetaKmsDevice *device;
          AtomicDevice *adev;

          if (update_lists[i] == meta_kms_update_get_page_flips &&
              ((MetaKmsPageFlip *) l->data)->custom_page_flip_func)
            goto legacy;

          device = get_update_entry_device (update, update_lists[i], l->data);
          adev = g_hash_table_lookup (impl_simple->atomic_devices, device);
          if (!adev || adev->disabled)
            goto legacy;

          if (!g_list_find (devices, device))
            devices = g_list_append (devices, device);
        }
    }

  return devices;

legacy:
  g_list_free (devices);
  return NULL;
}

/* Whether @update has only cursor plane assignments */
static gboolean
is_cursor_only_update (MetaKmsUpdate *update)
{
  GList *l;

  if (meta_kms_update_get_mode_sets (update) ||
      meta_kms_update_get_crtc_gammas (update) ||
      meta_kms_update_get_crtc_properties (update) ||
      meta_kms_update_get_connector_properties (update) ||
      meta_kms_update_get_page_flips (update) ||
      !meta_kms_update_get_plane_assignments (update))
    return FALSE;

  for (l = meta_kms_update_get_plane_assignments (update); l; l = l->next)
    {
      MetaKmsPlaneAssignment *plane_assignment = l->data;

      if (meta_kms_plane_get_plane_type (plane_assignment->plane) !=
          META_KMS_PLANE_TYPE_CURSOR)
        return FALSE;
    }

  return TRUE;
}

static gboolean
add_mode_set (AtomicCommit    *commit,
              MetaKmsModeSet  *mode_set,
              GError         **error)
{
  AtomicDevice *adev = commit->adev;
  MetaKmsCrtc *crtc = mode_set->crtc;
  uint32_t crtc_id = meta_kms_crtc_get_id (crtc);
  uint32_t mode_blob_id = 0;
  GList *l;

  if (mode_set->drm_mode)
    {
      if (drmModeCreatePropertyBlob (adev->fd, mode_set->drm_mode,
                                     sizeof (*mode_set->drm_mode),
                                     &mode_blob_id) != 0)
        {
          g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
                       "Creating a mode blob failed: %s", g_strerror (errno));
          return FALSE;
        }
      g_array_append_val (commit->blobs, mode_blob_id);
    }

  ATOMIC_LOG (commit, " mode[crtc %u %s]", crtc_id,
              mode_set->drm_mode ? mode_set->drm_mode->name : "off");

  if (!atomic_add (commit, crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID",
                   mode_blob_id, error) ||
      !atomic_add (commit, crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE",
                   mode_set->drm_mode ? 1 : 0, error))
    return FALSE;

  /* The connectors it drives now, and those it doesn't anymore */
  for (l = meta_kms_device_get_connectors (adev->device); l; l = l->next)
    {
      MetaKmsConnector *connector = l->data;
      uint32_t connector_id = meta_kms_connector_get_id (connector);
      const MetaKmsConnectorState *state =
        meta_kms_connector_get_current_state (connector);

      if (mode_set->drm_mode && g_list_find (mode_set->connectors, connector))
        {
          if (!atomic_add (commit, connector_id, DRM_MODE_OBJECT_CONNECTOR,
                           "CRTC_ID", crtc_id, error))
            return FALSE;
        }
      else if (state && state->current_crtc_id == crtc_id)
        {
          if (!atomic_add (commit, connector_id, DRM_MODE_OBJECT_CONNECTOR,
                           "CRTC_ID", 0, error))
            return FALSE;
        }
    }

  /* A CRTC turned off has no planes */
  if (!mode_set->drm_mode)
    {
      MetaKmsPlane *planes[] = {
        meta_kms_device_get_primary_plane_for (adev->device, crtc),
        meta_kms_device_get_cursor_plane_for (adev->device, crtc),
      };
      unsigned int i;

      for (i = 0; i < G_N_ELEMENTS (planes); i++)
        {
          uint32_t plane_id;

          if (!planes[i] || meta_kms_plane_is_fake (planes[i]))
            continue;

          plane_id = meta_kms_plane_get_id (planes[i]);
          if (!atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE,
                           "FB_ID", 0, error) ||
              !atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE,
                           "CRTC_ID", 0, error))
            return FALSE;
        }
    }

  commit->allow_modeset = TRUE;
  commit->blocking = TRUE;

  return TRUE;
}

static gboolean
add_connector_property (AtomicCommit              *commit,
                        MetaKmsConnectorProperty  *connector_property,
                        GError                   **error)
{
  MetaKmsConnector *connector = connector_property->connector;
  uint32_t connector_id = meta_kms_connector_get_id (connector);

  /* DPMS is legacy only: the connector's CRTC goes off and on instead */
  if (connector_property->prop_id ==
      meta_kms_connector_get_dpms_prop_id (connector))
    {
      const MetaKmsConnectorState *state =
        meta_kms_connector_get_current_state (connector);

      if (!state || !state->current_crtc_id)
        return TRUE;

      ATOMIC_LOG (commit, " dpms[crtc %u %s]", state->current_crtc_id,
                  connector_property->value == DRM_MODE_DPMS_ON ? "on" : "off");
      commit->allow_modeset = TRUE;
      commit->blocking = TRUE;
      return atomic_add (commit, state->current_crtc_id, DRM_MODE_OBJECT_CRTC,
                         "ACTIVE",
                         connector_property->value == DRM_MODE_DPMS_ON,
                         error);
    }

  ATOMIC_LOG (commit, " conn[%u prop %u=%" G_GUINT64_FORMAT "]",
              connector_id, connector_property->prop_id,
              connector_property->value);

  /* Connector properties (color format, RGB range, HDR metadata, color
   * space) may need a mode set to change, which the legacy call allowed */
  commit->allow_modeset = TRUE;
  commit->blocking = TRUE;

  if (drmModeAtomicAddProperty (commit->req, connector_id,
                                connector_property->prop_id,
                                connector_property->value) < 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Can't set property %u of connector %u atomically",
                   connector_property->prop_id, connector_id);
      return FALSE;
    }

  return TRUE;
}

static gboolean
add_primary_plane_assignment (AtomicCommit            *commit,
                              MetaKmsPlaneAssignment  *plane_assignment,
                              GError                 **error)
{
  uint32_t plane_id = meta_kms_plane_get_id (plane_assignment->plane);
  uint32_t crtc_id = meta_kms_crtc_get_id (plane_assignment->crtc);
  const MetaFixed16Rectangle *src = &plane_assignment->src_rect;
  const MetaFixed16Rectangle *dst = &plane_assignment->dst_rect;
  GList *l;

  ATOMIC_LOG (commit, " plane[%u fb %u]", plane_id, plane_assignment->fb_id);

  if (!plane_assignment->fb_id)
    return atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE,
                       "FB_ID", 0, error) &&
           atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE,
                       "CRTC_ID", 0, error);

  if (!atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE,
                   "FB_ID", plane_assignment->fb_id, error) ||
      !atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE,
                   "CRTC_ID", crtc_id, error) ||
      !atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE,
                   "SRC_X", (uint64_t) src->x, error) ||
      !atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE,
                   "SRC_Y", (uint64_t) src->y, error) ||
      !atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE,
                   "SRC_W", (uint64_t) src->width, error) ||
      !atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE,
                   "SRC_H", (uint64_t) src->height, error) ||
      !atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_X",
                   (uint64_t) (int64_t) meta_fixed_16_to_int (dst->x), error) ||
      !atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y",
                   (uint64_t) (int64_t) meta_fixed_16_to_int (dst->y), error) ||
      !atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_W",
                   (uint64_t) meta_fixed_16_to_int (dst->width), error) ||
      !atomic_add (commit, plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_H",
                   (uint64_t) meta_fixed_16_to_int (dst->height), error))
    return FALSE;

  for (l = plane_assignment->plane_properties; l; l = l->next)
    {
      MetaKmsProperty *prop = l->data;

      if (drmModeAtomicAddProperty (commit->req, plane_id,
                                    prop->prop_id, prop->value) < 0)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                       "Can't set property %u of plane %u atomically",
                       prop->prop_id, plane_id);
          return FALSE;
        }
    }

  return TRUE;
}

static gboolean
add_cursor_state (AtomicCommit  *commit,
                  AtomicCrtc    *ac,
                  GError       **error)
{
  if (g_list_find (commit->cursor_crtcs, ac))
    return TRUE;

  if (!add_atomic_cursor_properties (ac, commit->req))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Can't set the cursor of CRTC %u atomically", ac->crtc_id);
      return FALSE;
    }

  commit->cursor_crtcs = g_list_prepend (commit->cursor_crtcs, ac);
  return TRUE;
}

static gboolean
add_plane_assignment (AtomicCommit            *commit,
                      MetaKmsPlaneAssignment  *plane_assignment,
                      GError                 **error)
{
  AtomicCrtc *ac;

  if (meta_kms_plane_get_plane_type (plane_assignment->plane) !=
      META_KMS_PLANE_TYPE_CURSOR)
    {
      gboolean color_added = FALSE;

      if (!commit->page_flip || commit->allow_modeset)
        commit->blocking = TRUE;
      if (!add_primary_plane_assignment (commit, plane_assignment, error))
        return FALSE;

      /* The plane's color pipeline for what it shows: the view, or a
       * client buffer scanned out through it or past it */
      if (plane_assignment->fb_id &&
          !meta_kms_crtc_add_plane_color (plane_assignment->crtc,
                                          commit->adev->fd, commit->req,
                                          commit->blobs,
                                          plane_assignment->color,
                                          plane_assignment->yuv_matrix,
                                          plane_assignment->content_peak,
                                          plane_assignment->display_peak,
                                          plane_assignment->bt1886,
                                          &color_added, error))
        return FALSE;

      if (color_added)
        {
          ATOMIC_LOG (commit, " plane-color[crtc %u %s]",
                      meta_kms_crtc_get_id (plane_assignment->crtc),
                      plane_assignment->color == META_KMS_PLANE_COLOR_SCANOUT_PQ ?
                      "scanout-pq" :
                      plane_assignment->color == META_KMS_PLANE_COLOR_SCANOUT ?
                      "scanout" : "composited");
          commit->blocking = commit->blocking || !commit->page_flip;
          if (!g_list_find (commit->color_crtcs, plane_assignment->crtc))
            commit->color_crtcs = g_list_prepend (commit->color_crtcs,
                                                  plane_assignment->crtc);
        }

      return TRUE;
    }

  if (meta_kms_plane_is_fake (plane_assignment->plane))
    return TRUE;

  ac = get_atomic_crtc (commit->adev, commit->adev->device,
                        plane_assignment->crtc);
  if (!ac)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                   "No atomic cursor for CRTC %u",
                   meta_kms_crtc_get_id (plane_assignment->crtc));
      return FALSE;
    }

  if (!atomic_crtc_set (ac, plane_assignment))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Can't make a framebuffer of the cursor");
      return FALSE;
    }

  return add_cursor_state (commit, ac, error);
}

static gboolean
add_crtc_gamma (AtomicCommit       *commit,
                MetaKmsCrtcGamma   *gamma,
                GError            **error)
{
  if (!meta_kms_crtc_add_color_state (gamma->crtc, commit->adev->fd,
                                      commit->req, commit->blobs,
                                      gamma->size, gamma->red, gamma->green,
                                      gamma->blue, error))
    return FALSE;

  {
    AtomicCrtc *ac = commit->adev->crtcs ?
      g_hash_table_lookup (commit->adev->crtcs, gamma->crtc) : NULL;

    if (ac)
      atomic_commit_add_color_ac (commit, ac);
  }

  ATOMIC_LOG (commit, " color[crtc %u %s]", meta_kms_crtc_get_id (gamma->crtc),
              meta_kms_crtc_wants_bt2100_in_plane (gamma->crtc) ?
              "bt2100-plane" :
              meta_kms_crtc_has_sdr_to_display (gamma->crtc) ?
              "sdr-mapping" : "ramp");
  commit->color_crtcs = g_list_prepend (commit->color_crtcs, gamma->crtc);
  commit->blocking = TRUE;
  return TRUE;
}

/* Whether @entry of @update goes in @commit (all of its device, or its CRTC) */
static gboolean
entry_is_for_commit (AtomicCommit  *commit,
                     MetaKmsUpdate *update,
                     GList         *(* get_list) (MetaKmsUpdate *update),
                     gpointer       entry)
{
  MetaKmsCrtc *crtc = NULL;

  if (get_update_entry_device (update, get_list, entry) != commit->adev->device)
    return FALSE;

  if (!commit->crtc)
    return TRUE;

  if (get_list == meta_kms_update_get_crtc_gammas)
    crtc = ((MetaKmsCrtcGamma *) entry)->crtc;
  else if (get_list == meta_kms_update_get_crtc_properties)
    crtc = ((MetaKmsCrtcProperty *) entry)->crtc;
  else if (get_list == meta_kms_update_get_plane_assignments)
    crtc = ((MetaKmsPlaneAssignment *) entry)->crtc;
  else if (get_list == meta_kms_update_get_page_flips)
    crtc = ((MetaKmsPageFlip *) entry)->crtc;

  return crtc == commit->crtc;
}

static gboolean
build_atomic_commit (AtomicCommit   *commit,
                     MetaKmsUpdate  *update,
                     GError        **error)
{
  int fd = commit->adev->fd;
  GList *l;

  for (l = meta_kms_update_get_page_flips (update); l; l = l->next)
    {
      if (entry_is_for_commit (commit, update,
                               meta_kms_update_get_page_flips, l->data))
        commit->page_flips = g_list_append (commit->page_flips, l->data);
    }
  if (commit->crtc && commit->page_flips)
    commit->page_flip = commit->page_flips->data;

  for (l = meta_kms_update_get_connector_properties (update); l; l = l->next)
    {
      if (entry_is_for_commit (commit, update,
                               meta_kms_update_get_connector_properties,
                               l->data) &&
          !add_connector_property (commit, l->data, error))
        return FALSE;
    }

  for (l = meta_kms_update_get_mode_sets (update); l; l = l->next)
    {
      if (entry_is_for_commit (commit, update,
                               meta_kms_update_get_mode_sets, l->data) &&
          !add_mode_set (commit, l->data, error))
        return FALSE;
    }

  for (l = meta_kms_update_get_crtc_gammas (update); l; l = l->next)
    {
      if (entry_is_for_commit (commit, update,
                               meta_kms_update_get_crtc_gammas, l->data) &&
          !add_crtc_gamma (commit, l->data, error))
        return FALSE;
    }

  for (l = meta_kms_update_get_crtc_properties (update); l; l = l->next)
    {
      MetaKmsCrtcProperty *crtc_property = l->data;

      if (!entry_is_for_commit (commit, update,
                                meta_kms_update_get_crtc_properties, l->data))
        continue;

      commit->blocking = TRUE;
      if (crtc_property->prop_id ==
          meta_kms_crtc_get_vrr_enabled_prop_id (crtc_property->crtc))
        {
          AtomicCrtc *ac = g_hash_table_lookup (commit->adev->crtcs,
                                                crtc_property->crtc);

          if (ac)
            ac->vrr_enabled = crtc_property->value != 0;
        }

      if (drmModeAtomicAddProperty (commit->req,
                                    meta_kms_crtc_get_id (crtc_property->crtc),
                                    crtc_property->prop_id,
                                    crtc_property->value) < 0)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                       "Can't set a property of CRTC %u atomically",
                       meta_kms_crtc_get_id (crtc_property->crtc));
          return FALSE;
        }
    }

  for (l = meta_kms_update_get_plane_assignments (update); l; l = l->next)
    {
      if (entry_is_for_commit (commit, update,
                               meta_kms_update_get_plane_assignments,
                               l->data) &&
          !add_plane_assignment (commit, l->data, error))
        return FALSE;
    }

  /* Cursor state waiting for the CRTC goes with its page flip */
  if (commit->page_flip)
    {
      AtomicCrtc *ac = g_hash_table_lookup (commit->adev->crtcs,
                                            commit->page_flip->crtc);

      if (ac && ac->usable && ac->dirty && !add_cursor_state (commit, ac, error))
        return FALSE;

      /* A waiting gamma update too, unless this update brings one */
      if (ac && ac->usable && ac->color_dirty &&
          !g_list_find (commit->color_crtcs, commit->page_flip->crtc))
        {
          if (!add_atomic_crtc_color (ac, commit->req, commit->blobs))
            {
              g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "Can't add CRTC %u's color update", ac->crtc_id);
              return FALSE;
            }
          commit->color_crtcs = g_list_prepend (commit->color_crtcs, ac->crtc);
          atomic_commit_add_color_ac (commit, ac);
        }
    }

  /* A commit that may change modes rebuilds the planes of its CRTCs on
   * amdgpu: those whose view the plane converts to PQ get their color
   * pipeline in it again (see meta_kms_crtc_add_bt2100_in_plane_again()) */
  if (commit->allow_modeset)
    {
      for (l = meta_kms_device_get_crtcs (commit->adev->device); l; l = l->next)
        {
          MetaKmsCrtc *crtc = l->data;

          if (g_list_find (commit->color_crtcs, crtc))
            continue;

          if (meta_kms_crtc_wants_bt2100_in_plane (crtc) &&
              meta_kms_crtc_is_bt2100_in_plane_programmed (crtc))
            ATOMIC_LOG (commit, " color-again[crtc %u]",
                        meta_kms_crtc_get_id (crtc));
          if (!meta_kms_crtc_add_bt2100_in_plane_again (crtc, fd, commit->req,
                                                        commit->blobs, error))
            return FALSE;
        }
    }

  return TRUE;
}

/*
 * Deadline commits.
 *
 * Each CRTC's commits go out at its deadline, a little before its next
 * vertical blank starts (when the hardware takes the new state), as in
 * Mutter and KWin: a page flip waits for it (once a test commit says it's
 * accepted, so that a refused buffer is still reported at once), and the
 * cursor state and gamma update waiting then go with it, or in a commit of
 * their own; so the cursor is where the pointer is at the last moment, and
 * there's one commit per refresh. A page flip that comes after the
 * deadline, an asynchronous one, one with VRR (no fixed refresh) and one
 * of a CRTC whose vertical blanks can't be told go out at once.
 */

/* Time before the vertical blank the commit is sent at, for it to be
 * committed in time */
#define DEADLINE_EVASION_US 1000

/* How often a page flip refused at its deadline (the CRTC still busy) is
 * tried again, at the next ones */
#define HELD_COMMIT_MAX_RETRIES 4

/*
 * The deadline of @ac's next vertical blank, or (@next_one) of the first
 * one whose deadline is still to come; FALSE if not known.
 */
static gboolean
get_atomic_crtc_deadline (MetaKmsImplSimple *impl_simple,
                          AtomicCrtc        *ac,
                          gboolean           next_one,
                          int64_t           *deadline_us)
{
  CachedModeSet *cached_mode_set = get_cached_mode_set (impl_simple, ac->crtc);
  drmModeModeInfo *mode;
  uint64_t sequence, vblank_ns;
  int64_t frame_us, vblank_us, lead_us, next_us, now_us;

  if (ac->vrr_enabled || !cached_mode_set || !cached_mode_set->drm_mode)
    return FALSE;

  mode = cached_mode_set->drm_mode;
  if (mode->clock == 0 || mode->htotal == 0 ||
      mode->vtotal <= mode->vdisplay ||
      (mode->flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN)))
    return FALSE;

  /* The last vertical blank's timestamp: the end of it, when the frame
   * then taken started to show */
  if (drmCrtcGetSequence (ac->adev->fd, ac->crtc_id, &sequence, &vblank_ns) != 0)
    return FALSE;

  frame_us = (int64_t) mode->htotal * mode->vtotal * 1000 / mode->clock;
  vblank_us = (int64_t) mode->htotal * (mode->vtotal - mode->vdisplay) *
              1000 / mode->clock;
  if (frame_us <= 0)
    return FALSE;

  lead_us = vblank_us + DEADLINE_EVASION_US;
  now_us = g_get_monotonic_time ();
  next_us = (int64_t) (vblank_ns / 1000) + frame_us;
  if (next_us <= now_us)
    next_us += ((now_us - next_us) / frame_us + 1) * frame_us;
  if (next_one && next_us - lead_us <= now_us)
    next_us += frame_us;

  *deadline_us = next_us - lead_us;
  return TRUE;
}

static void commit_held_atomic_commit (MetaKmsImplSimple *impl_simple,
                                       AtomicCrtc        *ac);

static void
log_deadline_stats (AtomicCrtc *ac)
{
  int64_t now_us = g_get_monotonic_time ();

  if (!is_kms_atomic_debug () ||
      now_us - ac->deadline_stats.window_start_us < G_USEC_PER_SEC)
    return;

  if (ac->deadline_stats.held || ac->deadline_stats.late ||
      ac->deadline_stats.cursor)
    g_message ("KMSDEADLINE crtc %u held=%d late=%d retried=%d cursor=%d",
               ac->crtc_id, ac->deadline_stats.held, ac->deadline_stats.late,
               ac->deadline_stats.retried, ac->deadline_stats.cursor);

  memset (&ac->deadline_stats, 0, sizeof (ac->deadline_stats));
  ac->deadline_stats.window_start_us = now_us;
}

static gboolean
atomic_crtc_deadline_reached (int          fd,
                              GIOCondition condition,
                              gpointer     user_data)
{
  AtomicCommitData *data = user_data;
  AtomicCrtc *ac = data->ac;
  uint64_t expirations;

  while (read (fd, &expirations, sizeof (expirations)) == -1 && errno == EINTR)
    ;

  if (ac->held_commit)
    commit_held_atomic_commit (data->impl_simple, ac);
  else
    send_atomic_cursor_commit (data->impl_simple, ac, TRUE);

  log_deadline_stats (ac);

  return G_SOURCE_CONTINUE;
}

static gboolean
arm_atomic_crtc_deadline_at (MetaKmsImplSimple *impl_simple,
                             AtomicCrtc        *ac,
                             int64_t            deadline_us)
{
  struct itimerspec timer_spec = { 0 };

  if (!ac->deadline_source)
    {
      AtomicCommitData *data;

      ac->deadline_fd = timerfd_create (CLOCK_MONOTONIC,
                                        TFD_NONBLOCK | TFD_CLOEXEC);
      if (ac->deadline_fd < 0)
        {
          ac->deadline_fd = 0;
          return FALSE;
        }

      data = g_new0 (AtomicCommitData, 1);
      data->impl_simple = impl_simple;
      data->ac = ac;
      ac->deadline_source = g_unix_fd_source_new (ac->deadline_fd, G_IO_IN);
      g_source_set_priority (ac->deadline_source, G_PRIORITY_HIGH);
      g_source_set_callback (ac->deadline_source,
                             G_SOURCE_FUNC (atomic_crtc_deadline_reached),
                             data, g_free);
      g_source_attach (ac->deadline_source,
                       g_main_context_get_thread_default ());
    }

  timer_spec.it_value.tv_sec = deadline_us / G_USEC_PER_SEC;
  timer_spec.it_value.tv_nsec = (deadline_us % G_USEC_PER_SEC) * 1000;

  return timerfd_settime (ac->deadline_fd, TFD_TIMER_ABSTIME,
                          &timer_spec, NULL) == 0;
}

/* Has @ac's waiting state sent at its next deadline still to come */
static gboolean
arm_atomic_crtc_deadline (MetaKmsImplSimple *impl_simple,
                          AtomicCrtc        *ac)
{
  int64_t deadline_us;

  if (!get_atomic_crtc_deadline (impl_simple, ac, TRUE, &deadline_us))
    return FALSE;

  return arm_atomic_crtc_deadline_at (impl_simple, ac, deadline_us);
}

typedef enum
{
  HOLD_NOT_HELD,
  HOLD_HELD,
  HOLD_REFUSED,
} HoldResult;

/* Keeps @commit, a page flip on its own, for its CRTC's deadline, if it
 * comes before it and a test commit accepts it (HOLD_REFUSED, with @ret,
 * when not) */
static HoldResult
hold_atomic_commit (MetaKmsImplSimple   *impl_simple,
                    AtomicCommit        *commit,
                    MetaKmsPageFlipData *page_flip_data,
                    int                 *ret)
{
  AtomicCrtc *ac = g_hash_table_lookup (commit->adev->crtcs, commit->crtc);
  int64_t deadline_us;

  if (!ac || !ac->usable || commit->adev->disabled)
    return HOLD_NOT_HELD;

  if (!get_atomic_crtc_deadline (impl_simple, ac, FALSE, &deadline_us))
    return HOLD_NOT_HELD;

  if (deadline_us <= g_get_monotonic_time ())
    {
      ac->deadline_stats.late++;
      return HOLD_NOT_HELD;
    }

  /* A page flip still waiting (not to happen: the next frame is drawn once
   * the last one is shown) gives way */
  discard_held_atomic_commit (ac, NULL);

  *ret = drmModeAtomicCommit (commit->adev->fd, commit->req,
                              DRM_MODE_ATOMIC_TEST_ONLY, NULL);
  if (*ret != 0)
    return HOLD_REFUSED;

  if (!arm_atomic_crtc_deadline_at (impl_simple, ac, deadline_us))
    return HOLD_NOT_HELD;

  commit->held = TRUE;
  ac->held_commit = commit;
  ac->held_page_flip_data = meta_kms_page_flip_data_ref (page_flip_data);
  ac->held_retries = 0;
  ac->deadline_stats.held++;
  atomic_crtc_flip_issued (impl_simple, commit->crtc);

  return HOLD_HELD;
}

static void
release_held_atomic_commit (AtomicCrtc *ac)
{
  AtomicCommit *commit = g_steal_pointer (&ac->held_commit);

  g_clear_pointer (&ac->held_page_flip_data, meta_kms_page_flip_data_unref);
  commit->held = FALSE;
  atomic_commit_free (commit);
}

/* Drops @ac's page flip waiting for its deadline, reporting it discarded */
static void
discard_held_atomic_commit (AtomicCrtc   *ac,
                            const GError *error)
{
  GList *l;

  if (!ac->held_commit)
    return;

  for (l = ac->held_commit->color_crtcs; l; l = l->next)
    meta_kms_crtc_color_state_discarded (l->data);

  meta_kms_page_flip_data_discard_in_impl (ac->held_page_flip_data, error);
  release_held_atomic_commit (ac);
  ac->flip_issued_us = 0;
}

/* @ac's deadline: sends its page flip, with the cursor state and gamma
 * update waiting now */
static void
commit_held_atomic_commit (MetaKmsImplSimple *impl_simple,
                           AtomicCrtc        *ac)
{
  AtomicCommit *commit = ac->held_commit;
  g_autoptr (GError) error = NULL;
  GList *l;
  int ret;

  if (ac->dirty)
    {
      if (!add_atomic_cursor_properties (ac, commit->req))
        {
          g_set_error (&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                       "Can't set the cursor of CRTC %u atomically",
                       ac->crtc_id);
          discard_held_atomic_commit (ac, error);
          return;
        }
      if (!g_list_find (commit->cursor_crtcs, ac))
        commit->cursor_crtcs = g_list_prepend (commit->cursor_crtcs, ac);
    }

  if (ac->color_dirty && !g_list_find (commit->color_crtcs, ac->crtc))
    {
      if (add_atomic_crtc_color (ac, commit->req, commit->blobs))
        {
          commit->color_crtcs = g_list_prepend (commit->color_crtcs, ac->crtc);
          atomic_commit_add_color_ac (commit, ac);
        }
    }

  ret = drmModeAtomicCommit (commit->adev->fd, commit->req,
                             DRM_MODE_ATOMIC_NONBLOCK |
                             DRM_MODE_PAGE_FLIP_EVENT,
                             meta_kms_page_flip_data_ref (ac->held_page_flip_data));
  if (ret == 0)
    {
      commit->adev->refused_flips = 0;
      for (l = commit->color_crtcs; l; l = l->next)
        meta_kms_crtc_color_state_committed (l->data);
      for (l = commit->color_acs; l; l = l->next)
        atomic_crtc_color_committed (l->data, atomic_commit_get_color_generation (commit, l->data));
      for (l = commit->cursor_crtcs; l; l = l->next)
        atomic_crtc_committed (l->data);

      release_held_atomic_commit (ac);
      atomic_crtc_flip_issued (impl_simple, ac->crtc);
      return;
    }

  meta_kms_page_flip_data_unref (ac->held_page_flip_data);

  /* The previous commit isn't done yet: at the next deadline */
  if (ret == -EBUSY && ac->held_retries++ < HELD_COMMIT_MAX_RETRIES &&
      arm_atomic_crtc_deadline (impl_simple, ac))
    {
      ac->deadline_stats.retried++;
      return;
    }

  if (commit->log)
    g_message ("KMSATOMIC %s FAILED at the deadline (%s):%s",
               meta_kms_device_get_path (commit->adev->device),
               g_strerror (-ret), commit->log->str);

  g_set_error (&error, G_IO_ERROR, g_io_error_from_errno (-ret),
               "Page flip of CRTC %u failed: %s",
               ac->crtc_id, g_strerror (-ret));
  discard_held_atomic_commit (ac, error);
}

/* Sends @commit; FALSE with @error if refused. A non-blocking page flip
 * refused because the CRTC is busy is retried a frame later, as a legacy
 * one is. */
static gboolean
send_atomic_commit (MetaKmsImplSimple  *impl_simple,
                    MetaKmsUpdate      *update,
                    AtomicCommit       *commit,
                    GError            **error)
{
  MetaKmsImpl *impl = META_KMS_IMPL (impl_simple);
  MetaKmsPageFlip *page_flip = commit->page_flip;
  g_autoptr (MetaKmsPageFlipData) page_flip_data = NULL;
  uint32_t flags = 0;
  GList *l;
  int ret;

  /* A commit for the whole device changes modes: its page flips are
   * reported from an idle callback */
  if (!commit->crtc)
    page_flip = NULL;

  if (!page_flip)
    commit->blocking = TRUE;

  if (commit->allow_modeset)
    flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
  if (!commit->blocking)
    flags |= DRM_MODE_ATOMIC_NONBLOCK;

  if (page_flip)
    page_flip_data = meta_kms_page_flip_data_new (impl,
                                                  page_flip->crtc,
                                                  page_flip->feedback,
                                                  page_flip->user_data);

  /* After a mode set the frame is reported from an idle callback instead */
  if (page_flip && !commit->allow_modeset)
    {
      flags |= DRM_MODE_PAGE_FLIP_EVENT;
      if (page_flip->async && !commit->blocking)
        flags |= DRM_MODE_PAGE_FLIP_ASYNC;
    }

  /* Nothing to change (a DPMS update for a connector without CRTC) */
  if (!page_flip && !commit->page_flips &&
      drmModeAtomicGetCursor (commit->req) == 0)
    return TRUE;

  /* A page flip on its own waits for the CRTC's deadline, once it's known
   * to be accepted (see "Deadline commits") */
  if (page_flip && commit->crtc &&
      (flags & DRM_MODE_PAGE_FLIP_EVENT) &&
      (flags & DRM_MODE_ATOMIC_NONBLOCK) &&
      !(flags & DRM_MODE_PAGE_FLIP_ASYNC))
    {
      switch (hold_atomic_commit (impl_simple, commit, page_flip_data, &ret))
        {
        case HOLD_HELD:
          /* Accepted (it was tested), so not refused */
          commit->adev->refused_flips = 0;
          return TRUE;
        case HOLD_REFUSED:
          goto refused;
        case HOLD_NOT_HELD:
          break;
        }
    }

  ret = drmModeAtomicCommit (commit->adev->fd, commit->req, flags,
                             (flags & DRM_MODE_PAGE_FLIP_EVENT) ?
                             meta_kms_page_flip_data_ref (page_flip_data) :
                             NULL);

  /* The driver may not flip this buffer at once: at the vertical blank */
  if (ret == -EINVAL && (flags & DRM_MODE_PAGE_FLIP_ASYNC))
    {
      meta_topic (META_DEBUG_KMS,
                  "CRTC %u: driver refused an atomic flip at once, "
                  "flipping at the vertical blank\n",
                  commit->crtc ? meta_kms_crtc_get_id (commit->crtc) : 0);
      meta_kms_page_flip_data_unref (page_flip_data);
      flags &= ~DRM_MODE_PAGE_FLIP_ASYNC;
      ret = drmModeAtomicCommit (commit->adev->fd, commit->req, flags,
                                 meta_kms_page_flip_data_ref (page_flip_data));
    }

  if (ret != 0 && (flags & DRM_MODE_PAGE_FLIP_EVENT))
    meta_kms_page_flip_data_unref (page_flip_data);

refused:
  if (ret == -EBUSY && page_flip && !commit->blocking)
    {
      AtomicCrtc *ac = commit->crtc ?
        g_hash_table_lookup (commit->adev->crtcs, commit->crtc) : NULL;
      MetaKmsPlaneAssignment *plane_assignment;

      /* Retried as it is at the CRTC's next deadline, as a held page flip
       * refused at its own is: a legacy flip carries only the buffer, and
       * would drop the format, rects and plane color pipeline the commit
       * sets */
      if (ac && ac->usable && !commit->adev->disabled && !ac->held_commit &&
          arm_atomic_crtc_deadline (impl_simple, ac))
        {
          commit->held = TRUE;
          ac->held_commit = commit;
          ac->held_page_flip_data = meta_kms_page_flip_data_ref (page_flip_data);
          ac->held_retries = 1;
          ac->deadline_stats.retried++;
          atomic_crtc_flip_issued (impl_simple, page_flip->crtc);
          return TRUE;
        }

      plane_assignment =
        meta_kms_update_get_primary_plane_assignment (update, page_flip->crtc);

      for (l = commit->color_crtcs; l; l = l->next)
        meta_kms_crtc_color_state_discarded (l->data);

      schedule_retry_page_flip (impl_simple,
                                page_flip->crtc,
                                plane_assignment ? plane_assignment->fb_id : 0,
                                get_cached_crtc_refresh_rate (impl_simple,
                                                              page_flip->crtc),
                                page_flip_data,
                                NULL, NULL);
      atomic_crtc_flip_issued (impl_simple, page_flip->crtc);
      return TRUE;
    }

  if (ret != 0)
    {
      for (l = commit->color_crtcs; l; l = l->next)
        meta_kms_crtc_color_state_discarded (l->data);

      if (commit->log)
        g_message ("KMSATOMIC %s FAILED (%s):%s",
                   meta_kms_device_get_path (commit->adev->device),
                   g_strerror (-ret), commit->log->str);

      if (commit->crtc)
        g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-ret),
                     "Atomic commit on %s, CRTC %u failed: %s",
                     meta_kms_device_get_path (commit->adev->device),
                     meta_kms_crtc_get_id (commit->crtc), g_strerror (-ret));
      else
        g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-ret),
                     "Atomic commit on %s failed: %s",
                     meta_kms_device_get_path (commit->adev->device),
                     g_strerror (-ret));

      /* A refused direct scanout is followed by a composited frame, which
       * goes through; frames refused on and on would leave the CRTC frozen.
       * A refused mode set (a mode the monitor can't take) doesn't count. */
      if (page_flip && !commit->blocking &&
          ++commit->adev->refused_flips >= MAX_REFUSED_FLIPS)
        commit->adev->disable_ret = ret;

      return FALSE;
    }

  if (page_flip)
    commit->adev->refused_flips = 0;

  if (commit->log &&
      (!commit->crtc || commit->blocking ||
       strstr (commit->log->str, "plane-color")))
    g_message ("KMSATOMIC %s%s%s:%s",
               meta_kms_device_get_path (commit->adev->device),
               commit->allow_modeset ? " modeset" : "",
               commit->blocking ? " blocking" : "",
               commit->log->str);

  for (l = commit->color_crtcs; l; l = l->next)
    meta_kms_crtc_color_state_committed (l->data);
  for (l = commit->color_acs; l; l = l->next)
    atomic_crtc_color_committed (l->data, atomic_commit_get_color_generation (commit, l->data));
  for (l = commit->cursor_crtcs; l; l = l->next)
    atomic_crtc_committed (l->data);

  if (!commit->crtc)
    {
      for (l = commit->page_flips; l; l = l->next)
        {
          MetaKmsPageFlip *device_page_flip = l->data;
          MetaKmsPageFlipData *device_page_flip_data;

          device_page_flip_data =
            meta_kms_page_flip_data_new (impl,
                                         device_page_flip->crtc,
                                         device_page_flip->feedback,
                                         device_page_flip->user_data);
          queue_mode_set_fallback_feedback (impl_simple, device_page_flip_data);
          meta_kms_page_flip_data_unref (device_page_flip_data);
        }
    }

  if (page_flip)
    {
      if (commit->allow_modeset)
        queue_mode_set_fallback_feedback (impl_simple, page_flip_data);
      else
        atomic_crtc_flip_issued (impl_simple, page_flip->crtc);
    }

  return TRUE;
}

static void
add_crtc_once (GList       **crtcs,
               MetaKmsCrtc  *crtc)
{
  if (!g_list_find (*crtcs, crtc))
    *crtcs = g_list_append (*crtcs, crtc);
}

/* The commits for @device's part of @update (see "Atomic KMS" above) */
static GList *
create_atomic_commits (AtomicDevice  *adev,
                       MetaKmsUpdate *update)
{
  MetaKmsDevice *device = adev->device;
  g_autoptr (GList) crtcs = NULL;
  GList *commits = NULL;
  gboolean whole_device = FALSE;
  GList *l;

  for (l = meta_kms_update_get_mode_sets (update); l; l = l->next)
    {
      if (meta_kms_crtc_get_device (((MetaKmsModeSet *) l->data)->crtc) == device)
        whole_device = TRUE;
    }
  for (l = meta_kms_update_get_connector_properties (update); l; l = l->next)
    {
      MetaKmsConnectorProperty *connector_property = l->data;

      if (meta_kms_connector_get_device (connector_property->connector) ==
          device)
        whole_device = TRUE;
    }

  if (whole_device)
    return g_list_append (NULL, atomic_commit_new (adev, NULL));

  for (l = meta_kms_update_get_crtc_gammas (update); l; l = l->next)
    {
      MetaKmsCrtc *crtc = ((MetaKmsCrtcGamma *) l->data)->crtc;

      if (meta_kms_crtc_get_device (crtc) == device)
        add_crtc_once (&crtcs, crtc);
    }
  for (l = meta_kms_update_get_crtc_properties (update); l; l = l->next)
    {
      MetaKmsCrtc *crtc = ((MetaKmsCrtcProperty *) l->data)->crtc;

      if (meta_kms_crtc_get_device (crtc) == device)
        add_crtc_once (&crtcs, crtc);
    }
  for (l = meta_kms_update_get_plane_assignments (update); l; l = l->next)
    {
      MetaKmsPlaneAssignment *plane_assignment = l->data;

      if (meta_kms_plane_get_device (plane_assignment->plane) == device)
        add_crtc_once (&crtcs, plane_assignment->crtc);
    }
  for (l = meta_kms_update_get_page_flips (update); l; l = l->next)
    {
      MetaKmsCrtc *crtc = ((MetaKmsPageFlip *) l->data)->crtc;

      if (meta_kms_crtc_get_device (crtc) == device)
        add_crtc_once (&crtcs, crtc);
    }

  for (l = crtcs; l; l = l->next)
    commits = g_list_append (commits, atomic_commit_new (adev, l->data));

  return commits;
}

static void
remember_mode_sets (MetaKmsImplSimple *impl_simple,
                    MetaKmsUpdate     *update)
{
  GList *l;

  for (l = meta_kms_update_get_mode_sets (update); l; l = l->next)
    {
      MetaKmsModeSet *mode_set = l->data;

      if (mode_set->drm_mode)
        g_hash_table_replace (impl_simple->cached_mode_sets,
                              mode_set->crtc,
                              cached_mode_set_new (mode_set->connectors,
                                                   mode_set->drm_mode));
      else
        g_hash_table_remove (impl_simple->cached_mode_sets, mode_set->crtc);
    }

  mode_set_color_properties (update, COLOR_PROPERTIES_REMEMBER);
}

/* Keeps the gamma update for the CRTC's next page flip, or a commit of its
 * own when it isn't flipping (see schedule_atomic_cursor_commit()): a
 * Night Light fade sends one every 50 ms, which as blocking commits each
 * waited for a vertical blank in the compositor, and a newer one replaces
 * one still waiting */
static void
store_atomic_crtc_color (MetaKmsImplSimple *impl_simple,
                         AtomicCrtc        *ac,
                         MetaKmsCrtcGamma  *gamma)
{
  g_clear_pointer (&ac->color_ramp, g_free);
  ac->color_size = 0;
  if (gamma->size > 0 && gamma->red)
    {
      ac->color_ramp = g_new (uint16_t, 3 * gamma->size);
      memcpy (ac->color_ramp, gamma->red, gamma->size * sizeof (uint16_t));
      memcpy (ac->color_ramp + gamma->size, gamma->green,
              gamma->size * sizeof (uint16_t));
      memcpy (ac->color_ramp + 2 * gamma->size, gamma->blue,
              gamma->size * sizeof (uint16_t));
      ac->color_size = gamma->size;
    }
  ac->color_dirty = TRUE;
  ac->color_generation++;

  schedule_atomic_cursor_commit (impl_simple, ac);
}

/* Takes an update with only gamma updates (see store_atomic_crtc_color()),
 * if every CRTC in it can */
static gboolean
store_gamma_only_update (MetaKmsImplSimple *impl_simple,
                         MetaKmsUpdate     *update)
{
  GList *l;

  if (!meta_kms_update_get_crtc_gammas (update) ||
      meta_kms_update_get_mode_sets (update) ||
      meta_kms_update_get_crtc_properties (update) ||
      meta_kms_update_get_connector_properties (update) ||
      meta_kms_update_get_plane_assignments (update) ||
      meta_kms_update_get_page_flips (update))
    return FALSE;

  for (l = meta_kms_update_get_crtc_gammas (update); l; l = l->next)
    {
      MetaKmsCrtcGamma *gamma = l->data;
      MetaKmsDevice *device = meta_kms_crtc_get_device (gamma->crtc);
      AtomicDevice *adev = g_hash_table_lookup (impl_simple->atomic_devices,
                                                device);

      if (!adev || adev->disabled ||
          !get_atomic_crtc (adev, device, gamma->crtc))
        return FALSE;
    }

  for (l = meta_kms_update_get_crtc_gammas (update); l; l = l->next)
    {
      MetaKmsCrtcGamma *gamma = l->data;
      MetaKmsDevice *device = meta_kms_crtc_get_device (gamma->crtc);
      AtomicDevice *adev = g_hash_table_lookup (impl_simple->atomic_devices,
                                                device);

      store_atomic_crtc_color (impl_simple,
                               get_atomic_crtc (adev, device, gamma->crtc),
                               gamma);
    }

  return TRUE;
}

/*
 * HDR signals refused.
 *
 * A link may not carry an HDR signal in a mode it carries SDR in (amdgpu
 * refuses it for the bandwidth). Before a commit setting modes and an HDR
 * signal goes out it is tested; one the driver refuses as invalid (or as
 * beyond the link, -ENOSPC from DP MST) is tested again with the HDR signals
 * left out a connector more at a time, until it goes through, then with
 * each put back that it still goes through with. The connectors left
 * without are sent SDR, and their refusal is remembered
 * (meta_kms_connector_hdr_signal_refused ()): the monitors are set up anew
 * in SDR. Other failures (busy, no master, no memory, an HDR metadata blob
 * gone) are none of HDR's doing, and the commit goes out as it is.
 */

/* The mode 'connector' is in after 'update': its mode set's, or its last */
static const drmModeModeInfo *
get_connector_drm_mode (MetaKmsImplSimple *impl_simple,
                        MetaKmsUpdate     *update,
                        MetaKmsConnector  *connector)
{
  GHashTableIter iter;
  gpointer value;
  GList *l;

  for (l = meta_kms_update_get_mode_sets (update); l; l = l->next)
    {
      MetaKmsModeSet *mode_set = l->data;

      if (g_list_find (mode_set->connectors, connector))
        return mode_set->drm_mode;
    }

  g_hash_table_iter_init (&iter, impl_simple->cached_mode_sets);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      CachedModeSet *cached_mode_set = value;

      if (g_list_find (cached_mode_set->connectors, connector))
        return cached_mode_set->drm_mode;
    }

  return NULL;
}

static void
add_sdr_signal (drmModeAtomicReq *req,
                MetaKmsConnector *connector)
{
  uint32_t colorspace_prop_id, hdr_metadata_prop_id;
  uint64_t colorspace_value;

  if (!meta_kms_connector_get_sdr_signal (connector,
                                          &colorspace_prop_id,
                                          &colorspace_value,
                                          &hdr_metadata_prop_id))
    return;

  /* set again later in the request, so these values are the ones sent */
  drmModeAtomicAddProperty (req, meta_kms_connector_get_id (connector),
                            colorspace_prop_id, colorspace_value);
  if (hdr_metadata_prop_id)
    drmModeAtomicAddProperty (req, meta_kms_connector_get_id (connector),
                              hdr_metadata_prop_id, 0);
}

static gboolean
is_refused_as_invalid (int ret)
{
  return ret == -EINVAL || ret == -ERANGE || ret == -ENOSPC;
}

/* Whether the HDR metadata blobs 'update' sets on 'device' all exist: one
 * gone would be refused as invalid as well */
static gboolean
hdr_metadata_blobs_exist (MetaKmsUpdate *update,
                          MetaKmsDevice *device,
                          int            fd)
{
  GList *l;

  for (l = meta_kms_update_get_connector_properties (update); l; l = l->next)
    {
      MetaKmsConnectorProperty *connector_property = l->data;
      MetaKmsConnector *connector = connector_property->connector;
      uint32_t colorspace_prop_id, hdr_metadata_prop_id;
      uint64_t colorspace_value;
      drmModePropertyBlobRes *blob;

      if (meta_kms_connector_get_device (connector) != device ||
          !connector_property->value ||
          !meta_kms_connector_get_sdr_signal (connector,
                                              &colorspace_prop_id,
                                              &colorspace_value,
                                              &hdr_metadata_prop_id) ||
          connector_property->prop_id != hdr_metadata_prop_id)
        continue;

      blob = drmModeGetPropertyBlob (fd, connector_property->value);
      if (!blob)
        return FALSE;
      drmModeFreePropertyBlob (blob);
    }

  return TRUE;
}

/* The tile group of 'connector' (0: not tiled) */
static uint32_t
get_tile_group (MetaKmsConnector *connector)
{
  const MetaKmsConnectorState *state =
    meta_kms_connector_get_current_state (connector);

  return state ? state->tile_info.group_id : 0;
}

/* Whether 'connector' sends the HDR color space 'update' asks for
 * already (new HDR metadata or not) */
static gboolean
sends_hdr_already (MetaKmsUpdate    *update,
                   MetaKmsConnector *connector,
                   int               fd)
{
  uint32_t colorspace_prop_id, hdr_metadata_prop_id;
  uint64_t colorspace_value;
  GList *l;

  if (!meta_kms_connector_get_sdr_signal (connector,
                                          &colorspace_prop_id,
                                          &colorspace_value,
                                          &hdr_metadata_prop_id))
    return FALSE;

  for (l = meta_kms_update_get_connector_properties (update); l; l = l->next)
    {
      MetaKmsConnectorProperty *connector_property = l->data;

      if (connector_property->connector == connector &&
          connector_property->prop_id == colorspace_prop_id)
        return connector_property_is_current (fd,
                                              meta_kms_connector_get_id (connector),
                                              colorspace_prop_id,
                                              connector_property->value);
    }

  return FALSE;
}

/* Sets 'connector' in 'sdr', and the other tiles of its monitor */
static void
set_sdr (GPtrArray *connectors,
         gboolean  *sdr,
         guint      index,
         gboolean   value)
{
  uint32_t group = get_tile_group (g_ptr_array_index (connectors, index));
  guint i;

  for (i = 0; i < connectors->len; i++)
    {
      if (i == index ||
          (group && get_tile_group (g_ptr_array_index (connectors, i)) == group))
        sdr[i] = value;
    }
}

/* Adds the RGB range and color format of the last successful mode set on
 * the connectors 'update' sets modes for to 'req': FALSE if none */
static gboolean
add_good_color_properties (MetaKmsUpdate    *update,
                           AtomicCommit     *commit,
                           drmModeAtomicReq *req)
{
  gboolean any = FALSE;
  GList *l, *k;

  for (l = meta_kms_update_get_mode_sets (update); l; l = l->next)
    {
      MetaKmsModeSet *mode_set = l->data;

      for (k = mode_set->connectors; k; k = k->next)
        {
          MetaKmsConnector *connector = k->data;
          uint32_t rgb_range_prop_id, color_format_prop_id;
          uint64_t rgb_range_value, color_format_value;

          if (meta_kms_connector_get_device (connector) != commit->adev->device ||
              !meta_kms_connector_get_good_color_properties (connector,
                                                             &rgb_range_prop_id,
                                                             &rgb_range_value,
                                                             &color_format_prop_id,
                                                             &color_format_value))
            continue;

          if (rgb_range_prop_id)
            drmModeAtomicAddProperty (req, meta_kms_connector_get_id (connector),
                                      rgb_range_prop_id, rgb_range_value);
          if (color_format_prop_id)
            drmModeAtomicAddProperty (req, meta_kms_connector_get_id (connector),
                                      color_format_prop_id, color_format_value);
          any = TRUE;
        }
    }

  return any;
}

/* Whether the commit goes through with the last working RGB range and color
 * format: then it is sent with them, HDR kept (as the legacy path goes
 * back to them, see mode_set_color_properties()) */
static gboolean
goes_with_good_color_properties (MetaKmsUpdate *update,
                                 AtomicCommit  *commit)
{
  drmModeAtomicReq *req = drmModeAtomicDuplicate (commit->req);
  int ret = -EINVAL;

  if (!req)
    return FALSE;

  if (add_good_color_properties (update, commit, req))
    ret = drmModeAtomicCommit (commit->adev->fd, req,
                               DRM_MODE_ATOMIC_TEST_ONLY |
                               DRM_MODE_ATOMIC_ALLOW_MODESET,
                               NULL);
  drmModeAtomicFree (req);

  if (ret != 0)
    return FALSE;

  g_warning ("Mode set refused with the color format and RGB range asked "
             "for; using the last working ones");
  ATOMIC_LOG (commit, " good-color-properties");
  add_good_color_properties (update, commit, commit->req);
  return TRUE;
}

/* Tests the commit with the connectors marked in 'sdr' sent SDR, and with
 * the last working RGB range and color format of 'good_update' if given */
static int
test_with_sdr (AtomicCommit  *commit,
               GPtrArray     *connectors,
               gboolean      *sdr,
               MetaKmsUpdate *good_update)
{
  drmModeAtomicReq *req = drmModeAtomicDuplicate (commit->req);
  unsigned int i;
  int ret;

  if (!req)
    return -ENOMEM;

  if (good_update)
    add_good_color_properties (good_update, commit, req);
  for (i = 0; i < connectors->len; i++)
    {
      if (sdr[i])
        add_sdr_signal (req, g_ptr_array_index (connectors, i));
    }
  ret = drmModeAtomicCommit (commit->adev->fd, req,
                             DRM_MODE_ATOMIC_TEST_ONLY |
                             DRM_MODE_ATOMIC_ALLOW_MODESET,
                             NULL);
  drmModeAtomicFree (req);

  return ret;
}

/* The smallest set of connectors in SDR the commit goes through with: a
 * connector more in SDR at a time, until it goes through, then each put back
 * that it still goes through with. FALSE if there is none, or on a failure
 * that isn't HDR's to judge before one is found. */
static gboolean
find_sdr_set (AtomicCommit  *commit,
              GPtrArray     *connectors,
              gboolean      *sdr,
              MetaKmsUpdate *good_update)
{
  unsigned int i, n;
  int ret;

  memset (sdr, 0, sizeof (gboolean) * connectors->len);
  for (n = 0; n < connectors->len; n++)
    {
      set_sdr (connectors, sdr, n, TRUE);
      ret = test_with_sdr (commit, connectors, sdr, good_update);
      if (ret == 0)
        break;
      if (!is_refused_as_invalid (ret))
        return FALSE;
    }
  if (n == connectors->len)
    return FALSE;

  for (i = 0; i < n; i++)
    {
      if (!sdr[i])
        continue;
      set_sdr (connectors, sdr, i, FALSE);
      ret = test_with_sdr (commit, connectors, sdr, good_update);
      if (ret != 0)
        set_sdr (connectors, sdr, i, TRUE);
      /* the set found goes through: kept as it is on another failure */
      if (ret != 0 && !is_refused_as_invalid (ret))
        break;
    }

  return TRUE;
}

static void
drop_refused_hdr_signals (MetaKmsImplSimple *impl_simple,
                          MetaKmsUpdate     *update,
                          AtomicCommit      *commit)
{
  MetaKmsDevice *device = commit->adev->device;
  g_autoptr (GPtrArray) connectors = g_ptr_array_new ();
  g_autoptr (GPtrArray) sending = g_ptr_array_new ();
  g_autofree gboolean *sdr = NULL;
  unsigned int i;
  GList *l;
  int ret;

  if (commit->crtc || !meta_kms_update_get_mode_sets (update))
    return;

  /* The connectors to send HDR newly first (a monitor switched to HDR by
   * passthrough), then the ones sending it already: the one a refused HDR
   * signal is taken off is the one that asks for it newly */
  for (l = meta_kms_update_get_connector_properties (update); l; l = l->next)
    {
      MetaKmsConnectorProperty *connector_property = l->data;
      MetaKmsConnector *connector = connector_property->connector;

      if (meta_kms_connector_get_device (connector) == device &&
          meta_kms_connector_is_hdr_signal (connector,
                                            connector_property->prop_id,
                                            connector_property->value) &&
          get_connector_drm_mode (impl_simple, update, connector) &&
          !g_ptr_array_find (connectors, connector, NULL) &&
          !g_ptr_array_find (sending, connector, NULL))
        {
          if (sends_hdr_already (update, connector, commit->adev->fd))
            g_ptr_array_add (sending, connector);
          else
            g_ptr_array_add (connectors, connector);
        }
    }
  for (i = 0; i < sending->len; i++)
    {
      if (!g_ptr_array_find (connectors, g_ptr_array_index (sending, i), NULL))
        g_ptr_array_add (connectors, g_ptr_array_index (sending, i));
    }
  if (connectors->len == 0)
    return;

  sdr = g_new0 (gboolean, connectors->len);
  ret = test_with_sdr (commit, connectors, sdr, NULL);
  if (!is_refused_as_invalid (ret) ||
      !hdr_metadata_blobs_exist (update, device, commit->adev->fd))
    return;

  /* A color format or RGB range the mode can't be sent in isn't HDR's
   * doing: the last working ones are sent, HDR kept */
  if (goes_with_good_color_properties (update, commit))
    return;

  /* in SDR, then in SDR with the last working color format and RGB range
   * as well (neither alone may do) */
  if (find_sdr_set (commit, connectors, sdr, NULL))
    ;
  else if (find_sdr_set (commit, connectors, sdr, update))
    {
      ATOMIC_LOG (commit, " good-color-properties");
      add_good_color_properties (update, commit, commit->req);
    }
  else
    return;

  for (i = 0; i < connectors->len; i++)
    {
      MetaKmsConnector *connector = g_ptr_array_index (connectors, i);

      if (!sdr[i])
        continue;

      HdrRefusal *refusal;

      ATOMIC_LOG (commit, " conn[%u sdr]", meta_kms_connector_get_id (connector));
      add_sdr_signal (commit->req, connector);

      /* remembered once the commit goes out (process_update_atomic()) */
      refusal = g_new0 (HdrRefusal, 1);
      refusal->connector = connector;
      refusal->mode = *get_connector_drm_mode (impl_simple, update, connector);
      commit->hdr_refusals = g_list_append (commit->hdr_refusals, refusal);
    }
}

/*
 * Sends @update as atomic commits. Returns NULL, with nothing sent, when
 * the legacy path should take it (an atomic mode set refused: the legacy
 * path retries with other color formats).
 */
static MetaKmsFeedback *
process_update_atomic (MetaKmsImplSimple *impl_simple,
                       MetaKmsUpdate     *update,
                       GList             *devices)
{
  MetaKmsImpl *impl = META_KMS_IMPL (impl_simple);
  GList *commits = NULL;
  GList *sent_flips = NULL;
  GError *error = NULL;
  gboolean any_sent = FALSE;
  AtomicDevice *disable_adev = NULL;
  GList *l;

  for (l = devices; l; l = l->next)
    {
      AtomicDevice *adev = g_hash_table_lookup (impl_simple->atomic_devices,
                                                l->data);

      commits = g_list_concat (commits, create_atomic_commits (adev, update));
    }

  /* A page flip waiting for its deadline gives way to anything else for
   * its CRTC (a mode set for the whole device) */
  for (l = commits; l; l = l->next)
    {
      AtomicCommit *commit = l->data;
      GHashTableIter iter;
      gpointer value;

      g_hash_table_iter_init (&iter, commit->adev->crtcs);
      while (g_hash_table_iter_next (&iter, NULL, &value))
        {
          AtomicCrtc *ac = value;

          if (!commit->crtc || ac->crtc == commit->crtc)
            discard_held_atomic_commit (ac, NULL);
        }
    }

  for (l = commits; l; l = l->next)
    {
      AtomicCommit *commit = l->data;

      if (!build_atomic_commit (commit, update, &error))
        {
          GList *k;

          for (k = commit->color_crtcs; k; k = k->next)
            meta_kms_crtc_color_state_discarded (k->data);
          break;
        }

      drop_refused_hdr_signals (impl_simple, update, commit);

      if (!send_atomic_commit (impl_simple, update, commit, &error))
        {
          disable_adev = commit->adev;
          break;
        }

      for (GList *r = commit->hdr_refusals; r; r = r->next)
        {
          HdrRefusal *refusal = r->data;

          meta_kms_connector_hdr_signal_refused (refusal->connector,
                                                 &refusal->mode);
        }

      any_sent = TRUE;
      sent_flips = g_list_concat (sent_flips,
                                  g_list_copy (commit->page_flips));
    }

  g_list_free_full (commits, atomic_commit_free_unless_held);

  /* Page flips refused on and on: legacy mode setting from now on */
  if (disable_adev && disable_adev->disable_ret)
    {
      int ret = disable_adev->disable_ret;

      disable_adev->disable_ret = 0;
      atomic_device_disable (disable_adev, "drmModeAtomicCommit", ret);
    }

  if (error && !any_sent && meta_kms_update_get_mode_sets (update))
    {
      static gboolean warned = FALSE;

      if (!warned)
        {
          warned = TRUE;
          g_warning ("%s; using legacy calls for this update", error->message);
        }
      g_error_free (error);
      g_list_free (sent_flips);
      return NULL;
    }

  if (error)
    {
      GList *failed_planes = generate_all_failed_feedbacks (update);

      for (l = meta_kms_update_get_page_flips (update); l; l = l->next)
        {
          if (!g_list_find (sent_flips, l->data))
            discard_page_flip (impl, update, l->data);
        }
      g_list_free (sent_flips);

      return meta_kms_feedback_new_failed (failed_planes, error);
    }

  g_list_free (sent_flips);
  remember_mode_sets (impl_simple, update);

  return meta_kms_feedback_new_passed ();
}

static MetaKmsFeedback *
meta_kms_impl_simple_process_update (MetaKmsImpl   *impl,
                                     MetaKmsUpdate *update)
{
  GError *error = NULL;
  GList *failed_planes;
  GList *l;

  meta_assert_in_kms_impl (meta_kms_impl_get_kms (impl));

  /* Atomic, unless a device can't (see "Atomic KMS" above); cursor-only
   * updates go out as before, through atomic cursor commits */
  if (!is_cursor_only_update (update))
    {
      MetaKmsImplSimple *impl_simple = META_KMS_IMPL_SIMPLE (impl);
      g_autoptr (GList) devices = get_atomic_update_devices (impl_simple,
                                                              update);

      if (devices)
        {
          MetaKmsFeedback *feedback;

          if (store_gamma_only_update (impl_simple, update))
            return meta_kms_feedback_new_passed ();

          feedback = process_update_atomic (impl_simple, update, devices);
          if (feedback)
            return feedback;
        }
    }

  if (!process_entries (impl,
                        update,
                        meta_kms_update_get_connector_properties (update),
                        process_connector_property,
                        &error))
    goto err_planes_not_assigned;

  if (!process_entries (impl,
                        update,
                        meta_kms_update_get_crtc_gammas (update),
                        process_crtc_color_pipeline_before_mode_set,
                        &error))
    goto err_planes_not_assigned;

  if (!process_entries (impl,
                        update,
                        meta_kms_update_get_mode_sets (update),
                        process_mode_set,
                        &error))
    {
      /*
       * A color format or RGB range the sink cannot take with the mode (such
       * as YCbCr 4:2:0 for a mode without 4:2:0 support) makes the driver
       * refuse the mode set.  Rather than failing the whole update, which
       * leaves the outputs without a mode, retry with the RGB range and
       * color format of the last successful mode set, then with both on
       * automatic.
       */
      if (!mode_set_color_properties (update, COLOR_PROPERTIES_RESTORE_GOOD))
        goto err_planes_not_assigned;

      g_warning ("%s; retrying with the last working color format and "
                 "RGB range", error->message);
      g_clear_error (&error);
      if (!process_entries (impl,
                            update,
                            meta_kms_update_get_mode_sets (update),
                            process_mode_set,
                            &error))
        {
          mode_set_color_properties (update,
                                     COLOR_PROPERTIES_RESTORE_AUTOMATIC);
          g_warning ("%s; retrying with automatic color format and RGB "
                     "range", error->message);
          g_clear_error (&error);
          if (!process_entries (impl,
                                update,
                                meta_kms_update_get_mode_sets (update),
                                process_mode_set,
                                &error))
            goto err_planes_not_assigned;
        }
    }

  mode_set_color_properties (update, COLOR_PROPERTIES_REMEMBER);

  if (!process_entries (impl,
                        update,
                        meta_kms_update_get_mode_sets (update),
                        process_bt2100_after_mode_set,
                        &error))
    goto err_planes_not_assigned;

  if (!process_entries (impl,
                        update,
                        meta_kms_update_get_crtc_gammas (update),
                        process_crtc_gamma,
                        &error))
    goto err_planes_not_assigned;

  if (!process_entries (impl,
                        update,
                        meta_kms_update_get_crtc_properties (update),
                        process_crtc_property,
                        &error))
    goto err_planes_not_assigned;

  failed_planes = process_plane_assignments (impl, update);
  if (failed_planes)
    {
      g_set_error (&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Failed to assign one or more planes");
      goto err_planes_assigned;
    }

  if (!process_entries (impl,
                        update,
                        meta_kms_update_get_page_flips (update),
                        process_page_flip,
                        &error))
    goto err_planes_assigned;

  return meta_kms_feedback_new_passed ();

err_planes_not_assigned:
  failed_planes = generate_all_failed_feedbacks (update);

err_planes_assigned:
  for (l = meta_kms_update_get_page_flips (update); l; l = l->next)
    {
      MetaKmsPageFlip *page_flip = l->data;

      discard_page_flip (impl, update, page_flip);
    }

  return meta_kms_feedback_new_failed (failed_planes, error);
}

static void
flush_postponed_page_flip_datas (MetaKmsImplSimple *impl_simple)
{
  invoke_page_flip_datas (impl_simple->postponed_page_flip_datas,
                          meta_kms_page_flip_data_flipped_in_impl);
  clear_page_flip_datas (&impl_simple->postponed_page_flip_datas);

  invoke_page_flip_datas (impl_simple->postponed_mode_set_fallback_datas,
                          meta_kms_page_flip_data_mode_set_fallback_in_impl);
  clear_page_flip_datas (&impl_simple->postponed_mode_set_fallback_datas);
}

static void
meta_kms_impl_simple_handle_page_flip_callback (MetaKmsImpl         *impl,
                                                MetaKmsPageFlipData *page_flip_data)
{
  MetaKmsImplSimple *impl_simple = META_KMS_IMPL_SIMPLE (impl);

  atomic_crtc_flipped (impl_simple,
                       meta_kms_page_flip_data_get_crtc (page_flip_data));

  if (impl_simple->pending_page_flip_retries)
    {
      impl_simple->postponed_page_flip_datas =
        g_list_append (impl_simple->postponed_page_flip_datas,
                       meta_kms_page_flip_data_ref (page_flip_data));
    }
  else
    {
      meta_kms_page_flip_data_flipped_in_impl (page_flip_data);
    }

  meta_kms_page_flip_data_unref (page_flip_data);
}

static void
meta_kms_impl_simple_discard_pending_page_flips (MetaKmsImpl *impl)
{
  MetaKmsImplSimple *impl_simple = META_KMS_IMPL_SIMPLE (impl);
  GHashTableIter iter;
  gpointer value;
  GList *l;

  g_hash_table_iter_init (&iter, impl_simple->atomic_devices);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      AtomicDevice *adev = value;
      GHashTableIter crtc_iter;
      gpointer ac;

      g_hash_table_iter_init (&crtc_iter, adev->crtcs);
      while (g_hash_table_iter_next (&crtc_iter, NULL, &ac))
        discard_held_atomic_commit (ac, NULL);
    }

  if (!impl_simple->pending_page_flip_retries)
    return;

  for (l = impl_simple->pending_page_flip_retries; l; l = l->next)
    {
      RetryPageFlipData *retry_page_flip_data = l->data;
      MetaKmsPageFlipData *page_flip_data;

      page_flip_data = g_steal_pointer (&retry_page_flip_data->page_flip_data);
      meta_kms_page_flip_data_discard_in_impl (page_flip_data, NULL);
      retry_page_flip_data_free (retry_page_flip_data);
    }
  g_clear_pointer (&impl_simple->pending_page_flip_retries, g_list_free);

  g_clear_pointer (&impl_simple->retry_page_flips_source,
                   g_source_destroy);
}

static void
meta_kms_impl_simple_dispatch_idle (MetaKmsImpl *impl)
{
  MetaKmsImplSimple *impl_simple = META_KMS_IMPL_SIMPLE (impl);

  if (impl_simple->mode_set_fallback_feedback_source)
    mode_set_fallback_feedback_idle (impl_simple);
}

static void
meta_kms_impl_simple_notify_device_created (MetaKmsImpl   *impl,
                                            MetaKmsDevice *device)
{
  MetaKmsImplDevice *impl_device = meta_kms_device_get_impl_device (device);
  GList *l;

  /* Decide on atomic cursor updates now: the cursor renderer only uses the
   * hardware cursor of a device with slow cursor updates if they are atomic */
  get_atomic_device (META_KMS_IMPL_SIMPLE (impl), device,
                     meta_kms_impl_device_get_fd (impl_device));

  for (l = meta_kms_device_get_crtcs (device); l; l = l->next)
    {
      MetaKmsCrtc *crtc = l->data;
      MetaKmsPlane *plane;

      plane = meta_kms_device_get_cursor_plane_for (device, crtc);
      if (plane)
        continue;

      meta_kms_device_add_fake_plane_in_impl (device,
                                              META_KMS_PLANE_TYPE_CURSOR,
                                              crtc);
    }
}

static void
meta_kms_impl_simple_finalize (GObject *object)
{
  MetaKmsImplSimple *impl_simple = META_KMS_IMPL_SIMPLE (object);

  g_list_free_full (impl_simple->pending_page_flip_retries,
                    (GDestroyNotify) retry_page_flip_data_free);
  g_list_free_full (impl_simple->postponed_page_flip_datas,
                    (GDestroyNotify) meta_kms_page_flip_data_unref);
  g_list_free_full (impl_simple->postponed_mode_set_fallback_datas,
                    (GDestroyNotify) meta_kms_page_flip_data_unref);
  g_clear_pointer (&impl_simple->mode_set_fallback_feedback_source,
                   g_source_destroy);
  g_hash_table_destroy (impl_simple->cached_mode_sets);
  g_hash_table_destroy (impl_simple->atomic_devices);

  G_OBJECT_CLASS (meta_kms_impl_simple_parent_class)->finalize (object);
}

static void
meta_kms_impl_simple_init (MetaKmsImplSimple *impl_simple)
{
  impl_simple->cached_mode_sets =
    g_hash_table_new_full (NULL,
                           NULL,
                           NULL,
                           (GDestroyNotify) cached_mode_set_free);
  impl_simple->atomic_devices =
    g_hash_table_new_full (NULL, NULL, NULL, atomic_device_free);
}

static void
meta_kms_impl_simple_class_init (MetaKmsImplSimpleClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  MetaKmsImplClass *impl_class = META_KMS_IMPL_CLASS (klass);

  object_class->finalize = meta_kms_impl_simple_finalize;

  impl_class->process_update = meta_kms_impl_simple_process_update;
  impl_class->handle_page_flip_callback = meta_kms_impl_simple_handle_page_flip_callback;
  impl_class->discard_pending_page_flips = meta_kms_impl_simple_discard_pending_page_flips;
  impl_class->dispatch_idle = meta_kms_impl_simple_dispatch_idle;
  impl_class->notify_device_created = meta_kms_impl_simple_notify_device_created;
}
