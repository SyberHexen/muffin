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

#include "config.h"

#include "backends/native/meta-kms-crtc.h"

#include <errno.h>
#include <math.h>
#include <string.h>
#include <drm_mode.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include "backends/native/meta-kms-crtc-private.h"

#include "backends/meta-color-transform.h"
#include "backends/native/meta-kms-device-private.h"
#include "backends/native/meta-kms-private.h"
#include "backends/native/meta-kms-impl-device.h"
#include "backends/native/meta-kms-plane.h"
#include "backends/native/meta-kms-update.h"
#include "backends/native/meta-kms-update-private.h"

struct _MetaKmsCrtc
{
  GObject parent;

  MetaKmsDevice *device;

  uint32_t id;
  int idx;

  MetaKmsCrtcState current_state;

  uint32_t vrr_enabled_prop_id;

  /* The CRTC's color pipeline: DEGAMMA_LUT, CTM, GAMMA_LUT (0 if missing) */
  struct {
    uint32_t degamma_lut_prop_id;
    uint64_t degamma_lut_size;
    uint32_t ctm_prop_id;
    uint32_t gamma_lut_prop_id;
    uint64_t gamma_lut_size;

    /* SDR colors are converted to the display's primaries in it: a 2.2
     * decode, this matrix in linear light, a 2.2 encode and the gamma ramp */
    gboolean sdr_to_display;
    float to_display[9];

    /* Our DEGAMMA_LUT and CTM are set */
    gboolean programmed;
    gboolean warned;

    /* The output configuration said whether to map colors: until then a
     * pipeline another Muffin (the login window) set is left alone */
    gboolean decided;
  } color_pipeline;

  /* A BT.2100 view converted to PQ by its primary plane's color pipeline
   * (see meta_kms_crtc_set_bt2100_in_plane()) */
  struct {
    MetaKmsPlane *plane;        /* NULL: converted in the view */
    float sdr_white;            /* nits */

    /* The plane we set the pipeline on, until cleared */
    MetaKmsPlane *programmed_plane;
    /* Looked for a pipeline another display server left on the plane */
    gboolean checked_leftover;
    /* The output configuration said whether the plane converts the view
     * (see meta_kms_crtc_set_bt2100_in_plane()): until then, a pipeline
     * another display server left is left alone */
    gboolean decided;
    /* What the plane shows (see meta_kms_crtc_add_plane_color()) */
    MetaKmsPlaneColor plane_color;
    MetaKmsYuvMatrix plane_yuv;
    /* An HDR10 buffer's tone mapping (content, display peak, cd/m²) */
    float plane_peaks[2];
    /* A BT.1886 buffer decoded as compositing decodes it */
    gboolean plane_bt1886;

    /* The ramp last programmed, to program it again after a mode set */
    int ramp_size;
    uint16_t *ramp;               /* red, green, blue */
  } bt2100;

  /* Without a BT.2100 view in the plane: a YCbCr client buffer scanned out
   * is converted to R'G'B' by the primary plane's color pipeline, with only
   * its YUV operation (see meta_kms_crtc_add_plane_color()) */
  struct {
    MetaKmsPlane *plane;          /* the plane we set it on, or NULL */
    MetaKmsYuvMatrix matrix;
    gboolean bt1886;              /* and a BT.1886 buffer's decoding */
  } yuv_plane;

  /* Color state added to an atomic commit, taken as current once it went
   * through (see meta_kms_crtc_color_state_committed()) */
  struct {
    gboolean added;
    MetaKmsPlane *bt2100_plane;
    gboolean sdr_mapped;
    int ramp_size;
    uint16_t *ramp;

    gboolean plane_color_set;
    MetaKmsPlaneColor plane_color;
    MetaKmsYuvMatrix plane_yuv;
    float plane_peaks[2];
    gboolean plane_bt1886;

    gboolean yuv_plane_set;
    MetaKmsPlane *yuv_plane;
    MetaKmsYuvMatrix yuv_matrix;
    gboolean yuv_bt1886;
  } pending;

  /* The gamma ramp clients asked for: on outputs in the BT.2100 color mode
   * the compositor applies it before converting to PQ, and the hardware
   * ramp stays neutral */
  struct {
    int size;
    uint16_t *red;
    uint16_t *green;
    uint16_t *blue;
  } wanted_gamma;
};

G_DEFINE_TYPE (MetaKmsCrtc, meta_kms_crtc, G_TYPE_OBJECT)

void
meta_kms_crtc_set_gamma (MetaKmsCrtc    *crtc,
                         MetaKmsUpdate  *update,
                         int             size,
                         const uint16_t *red,
                         const uint16_t *green,
                         const uint16_t *blue)
{
  meta_kms_update_set_crtc_gamma (update, crtc, size, red, green, blue);
}

void
meta_kms_crtc_set_wanted_gamma (MetaKmsCrtc    *crtc,
                                int             size,
                                const uint16_t *red,
                                const uint16_t *green,
                                const uint16_t *blue)
{
  g_clear_pointer (&crtc->wanted_gamma.red, g_free);
  g_clear_pointer (&crtc->wanted_gamma.green, g_free);
  g_clear_pointer (&crtc->wanted_gamma.blue, g_free);
  crtc->wanted_gamma.size = size;
  if (size > 0)
    {
      crtc->wanted_gamma.red = g_memdup2 (red, size * sizeof (*red));
      crtc->wanted_gamma.green = g_memdup2 (green, size * sizeof (*green));
      crtc->wanted_gamma.blue = g_memdup2 (blue, size * sizeof (*blue));
    }
}

/* The gamma ramp clients asked for; FALSE if none */
gboolean
meta_kms_crtc_get_wanted_gamma (MetaKmsCrtc     *crtc,
                                int             *size,
                                const uint16_t **red,
                                const uint16_t **green,
                                const uint16_t **blue)
{
  if (crtc->wanted_gamma.size <= 0)
    return FALSE;

  *size = crtc->wanted_gamma.size;
  *red = crtc->wanted_gamma.red;
  *green = crtc->wanted_gamma.green;
  *blue = crtc->wanted_gamma.blue;
  return TRUE;
}

/* Sets a neutral ramp of the hardware's size, if it has one */
void
meta_kms_crtc_set_neutral_gamma (MetaKmsCrtc   *crtc,
                                 MetaKmsUpdate *update)
{
  int size = crtc->current_state.gamma.size;
  g_autofree uint16_t *ramp = NULL;
  int i;

  if (size <= 1)
    return;

  ramp = g_new (uint16_t, size);
  for (i = 0; i < size; i++)
    ramp[i] = (uint16_t) ((i * 65535) / (size - 1));
  meta_kms_update_set_crtc_gamma (update, crtc, size, ramp, ramp, ramp);
}

MetaKmsDevice *
meta_kms_crtc_get_device (MetaKmsCrtc *crtc)
{
  return crtc->device;
}

const MetaKmsCrtcState *
meta_kms_crtc_get_current_state (MetaKmsCrtc *crtc)
{
  return &crtc->current_state;
}

uint32_t
meta_kms_crtc_get_id (MetaKmsCrtc *crtc)
{
  return crtc->id;
}

int
meta_kms_crtc_get_idx (MetaKmsCrtc *crtc)
{
  return crtc->idx;
}

static void
read_gamma_state (MetaKmsCrtc       *crtc,
                  MetaKmsImplDevice *impl_device,
                  drmModeCrtc       *drm_crtc)
{
  MetaKmsCrtcState *current_state = &crtc->current_state;

  if (current_state->gamma.size != drm_crtc->gamma_size)
    {
      current_state->gamma.size = drm_crtc->gamma_size;

      current_state->gamma.red = g_realloc_n (current_state->gamma.red,
                                              drm_crtc->gamma_size,
                                              sizeof (uint16_t));
      current_state->gamma.green = g_realloc_n (current_state->gamma.green,
                                                drm_crtc->gamma_size,
                                                sizeof (uint16_t));
      current_state->gamma.blue = g_realloc_n (current_state->gamma.blue,
                                               drm_crtc->gamma_size,
                                               sizeof (uint16_t));
    }

  drmModeCrtcGetGamma (meta_kms_impl_device_get_fd (impl_device),
                       crtc->id,
                       current_state->gamma.size,
                       current_state->gamma.red,
                       current_state->gamma.green,
                       current_state->gamma.blue);
}

static void
meta_kms_crtc_read_state (MetaKmsCrtc       *crtc,
                          MetaKmsImplDevice *impl_device,
                          drmModeCrtc       *drm_crtc)
{
  crtc->current_state.rect = (MetaRectangle) {
    .x = drm_crtc->x,
    .y = drm_crtc->y,
    .width = drm_crtc->width,
    .height = drm_crtc->height,
  };

  crtc->current_state.is_drm_mode_valid = drm_crtc->mode_valid;
  crtc->current_state.drm_mode = drm_crtc->mode;

  read_gamma_state (crtc, impl_device, drm_crtc);
}

void
meta_kms_crtc_update_state (MetaKmsCrtc *crtc)
{
  MetaKmsImplDevice *impl_device;
  drmModeCrtc *drm_crtc;

  impl_device = meta_kms_device_get_impl_device (crtc->device);
  drm_crtc = drmModeGetCrtc (meta_kms_impl_device_get_fd (impl_device),
                             crtc->id);
  if (!drm_crtc)
    {
      crtc->current_state.rect = (MetaRectangle) { };
      crtc->current_state.is_drm_mode_valid = FALSE;
      return;
    }

  meta_kms_crtc_read_state (crtc, impl_device, drm_crtc);
  drmModeFreeCrtc (drm_crtc);
}

static void
clear_gamma_state (MetaKmsCrtc *crtc)
{
  crtc->current_state.gamma.size = 0;
  g_clear_pointer (&crtc->current_state.gamma.red, g_free);
  g_clear_pointer (&crtc->current_state.gamma.green, g_free);
  g_clear_pointer (&crtc->current_state.gamma.blue, g_free);
}

void
meta_kms_crtc_predict_state (MetaKmsCrtc   *crtc,
                             MetaKmsUpdate *update)
{
  GList *mode_sets;
  GList *crtc_gammas;
  GList *l;

  mode_sets = meta_kms_update_get_mode_sets (update);
  for (l = mode_sets; l; l = l->next)
    {
      MetaKmsModeSet *mode_set = l->data;

      if (mode_set->crtc != crtc)
        continue;

      if (mode_set->drm_mode)
        {
          MetaKmsPlaneAssignment *plane_assignment;

          plane_assignment =
            meta_kms_update_get_primary_plane_assignment (update, crtc);

          crtc->current_state.rect =
            meta_fixed_16_rectangle_to_rectangle (plane_assignment->src_rect);
          crtc->current_state.is_drm_mode_valid = TRUE;
          crtc->current_state.drm_mode = *mode_set->drm_mode;
        }
      else
        {
          crtc->current_state.rect = (MetaRectangle) { 0 };
          crtc->current_state.is_drm_mode_valid = FALSE;
          crtc->current_state.drm_mode = (drmModeModeInfo) { 0 };
        }

      break;
    }

  crtc_gammas = meta_kms_update_get_crtc_gammas (update);
  for (l = crtc_gammas; l; l = l->next)
    {
      MetaKmsCrtcGamma *gamma = l->data;

      if (gamma->crtc != crtc)
        continue;

      clear_gamma_state (crtc);
      crtc->current_state.gamma.size = gamma->size;
      crtc->current_state.gamma.red =
        g_memdup2 (gamma->red, gamma->size * sizeof (uint16_t));
      crtc->current_state.gamma.green =
        g_memdup2 (gamma->green, gamma->size * sizeof (uint16_t));
      crtc->current_state.gamma.blue =
        g_memdup2 (gamma->blue, gamma->size * sizeof (uint16_t));

      break;
    }
}

static void
find_crtc_props (MetaKmsCrtc       *crtc,
                 MetaKmsImplDevice *impl_device)
{
  int fd = meta_kms_impl_device_get_fd (impl_device);
  drmModeObjectProperties *props;
  uint32_t i;

  props = drmModeObjectGetProperties (fd, crtc->id, DRM_MODE_OBJECT_CRTC);
  if (!props)
    return;

  for (i = 0; i < props->count_props; i++)
    {
      drmModePropertyRes *prop = drmModeGetProperty (fd, props->props[i]);

      if (!prop)
        continue;

      if (strcmp (prop->name, "VRR_ENABLED") == 0)
        crtc->vrr_enabled_prop_id = prop->prop_id;
      else if (strcmp (prop->name, "DEGAMMA_LUT") == 0)
        crtc->color_pipeline.degamma_lut_prop_id = prop->prop_id;
      else if (strcmp (prop->name, "DEGAMMA_LUT_SIZE") == 0)
        crtc->color_pipeline.degamma_lut_size = props->prop_values[i];
      else if (strcmp (prop->name, "CTM") == 0)
        crtc->color_pipeline.ctm_prop_id = prop->prop_id;
      else if (strcmp (prop->name, "GAMMA_LUT") == 0)
        crtc->color_pipeline.gamma_lut_prop_id = prop->prop_id;
      else if (strcmp (prop->name, "GAMMA_LUT_SIZE") == 0)
        crtc->color_pipeline.gamma_lut_size = props->prop_values[i];
      drmModeFreeProperty (prop);
    }

  drmModeFreeObjectProperties (props);
}

uint32_t
meta_kms_crtc_get_vrr_enabled_prop_id (MetaKmsCrtc *crtc)
{
  return crtc->vrr_enabled_prop_id;
}

gboolean
meta_kms_crtc_supports_color_pipeline (MetaKmsCrtc *crtc)
{
  return crtc->color_pipeline.degamma_lut_prop_id &&
         crtc->color_pipeline.degamma_lut_size >= 2 &&
         crtc->color_pipeline.ctm_prop_id &&
         crtc->color_pipeline.gamma_lut_prop_id &&
         crtc->color_pipeline.gamma_lut_size >= 2;
}

/**
 * meta_kms_crtc_set_sdr_to_display:
 * @to_display: (nullable): linear BT.709 to the display's linear RGB, row
 *   major, or %NULL to stop
 *
 * Has the CRTC's color pipeline show SDR colors in the display's primaries
 * from the next gamma update on: see meta_kms_crtc_program_color_pipeline().
 */
/* The color state is the impl context's: the main context changes and
 * reads it in tasks (the KMS thread may be committing it meanwhile) */
typedef struct
{
  MetaKmsCrtc *crtc;
  const float *to_display;
  MetaKmsPlane *plane;
  float sdr_white;
} ColorStateTask;

static gpointer
set_sdr_to_display_in_impl (MetaKmsImpl  *impl,
                            gpointer      user_data,
                            GError      **error)
{
  ColorStateTask *task = user_data;
  MetaKmsCrtc *crtc = task->crtc;

  crtc->color_pipeline.sdr_to_display = task->to_display != NULL;
  crtc->color_pipeline.decided = TRUE;
  if (task->to_display)
    memcpy (crtc->color_pipeline.to_display, task->to_display,
            sizeof (crtc->color_pipeline.to_display));

  return GINT_TO_POINTER (TRUE);
}

void
meta_kms_crtc_set_sdr_to_display (MetaKmsCrtc *crtc,
                                  const float  to_display[9])
{
  ColorStateTask task = { .crtc = crtc, .to_display = to_display };

  meta_kms_run_impl_task_sync (meta_kms_device_get_kms (crtc->device),
                               set_sdr_to_display_in_impl, &task, NULL);
}

gboolean
meta_kms_crtc_has_sdr_to_display (MetaKmsCrtc *crtc)
{
  return crtc->color_pipeline.sdr_to_display;
}

static gpointer
is_color_pipeline_programmed_in_impl (MetaKmsImpl  *impl,
                                      gpointer      user_data,
                                      GError      **error)
{
  MetaKmsCrtc *crtc = user_data;

  return GINT_TO_POINTER (crtc->color_pipeline.programmed);
}

gboolean
meta_kms_crtc_is_color_pipeline_programmed (MetaKmsCrtc *crtc)
{
  return GPOINTER_TO_INT (
    meta_kms_run_impl_task_sync (meta_kms_device_get_kms (crtc->device),
                                 is_color_pipeline_programmed_in_impl,
                                 crtc, NULL));
}

/* The same 2.2 power as the view's to-display conversion (see
 * meta_color_transform_get_composite_to_display_snippet()) */
#define SDR_GAMMA 2.2

static uint64_t
get_object_prop_value (int      fd,
                       uint32_t object_id,
                       uint32_t object_type,
                       uint32_t prop_id)
{
  drmModeObjectProperties *props;
  uint64_t value = 0;
  uint32_t i;

  props = drmModeObjectGetProperties (fd, object_id, object_type);
  if (!props)
    return 0;

  for (i = 0; i < props->count_props; i++)
    {
      if (props->props[i] == prop_id)
        value = props->prop_values[i];
    }
  drmModeFreeObjectProperties (props);

  return value;
}

static uint64_t
get_crtc_prop_value (int      fd,
                     uint32_t crtc_id,
                     uint32_t prop_id)
{
  drmModeObjectProperties *props;
  uint64_t value = 0;
  uint32_t i;

  props = drmModeObjectGetProperties (fd, crtc_id, DRM_MODE_OBJECT_CRTC);
  if (!props)
    return 0;

  for (i = 0; i < props->count_props; i++)
    {
      if (props->props[i] == prop_id)
        value = props->prop_values[i];
    }
  drmModeFreeObjectProperties (props);

  return value;
}

/* Sets a blob property of the CRTC to @data (NULL: no blob), unless it is
 * that already: re-programming the pipeline with the same values makes
 * amdgpu show a frame without it */
static gboolean
set_crtc_blob_prop (int           fd,
                    uint32_t      crtc_id,
                    uint32_t      prop_id,
                    const void   *data,
                    size_t        length,
                    GError      **error)
{
  uint64_t current_blob_id;
  uint32_t blob_id = 0;
  int ret;

  current_blob_id = get_crtc_prop_value (fd, crtc_id, prop_id);
  if (!data && current_blob_id == 0)
    return TRUE;

  if (data && current_blob_id != 0)
    {
      drmModePropertyBlobRes *blob = drmModeGetPropertyBlob (fd, current_blob_id);
      gboolean same = blob && blob->length == length &&
                      memcmp (blob->data, data, length) == 0;

      drmModeFreePropertyBlob (blob);
      if (same)
        return TRUE;
    }

  if (data)
    {
      ret = drmModeCreatePropertyBlob (fd, data, length, &blob_id);
      if (ret != 0)
        {
          g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-ret),
                       "Creating a color pipeline blob for CRTC %u failed: %s",
                       crtc_id, g_strerror (-ret));
          return FALSE;
        }
    }

  ret = drmModeObjectSetProperty (fd, crtc_id, DRM_MODE_OBJECT_CRTC,
                                  prop_id, blob_id);
  if (blob_id)
    drmModeDestroyPropertyBlob (fd, blob_id);

  if (ret != 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-ret),
                   "Setting the color pipeline of CRTC %u failed: %s",
                   crtc_id, g_strerror (-ret));
      return FALSE;
    }

  return TRUE;
}

/* Whether the CRTC's blob property @prop_id already holds @data */
static gboolean
crtc_blob_prop_is (int         fd,
                   uint32_t    crtc_id,
                   uint32_t    prop_id,
                   const void *data,
                   size_t      length)
{
  uint64_t blob_id = get_crtc_prop_value (fd, crtc_id, prop_id);
  drmModePropertyBlobRes *blob;
  gboolean same;

  if (blob_id == 0)
    return FALSE;

  blob = drmModeGetPropertyBlob (fd, blob_id);
  same = blob && blob->length == length && memcmp (blob->data, data, length) == 0;
  drmModeFreePropertyBlob (blob);

  return same;
}

/* Sets the blob properties that change in one atomic commit, so the display
 * takes them on the same frame (legacy property sets are each a commit of
 * their own, waiting for a vertical blank). FALSE if the device has no
 * atomic support on this file (the caller sets them one by one). */
static gboolean
set_crtc_blob_props_atomic (int          fd,
                            uint32_t     crtc_id,
                            int          n_props,
                            uint32_t    *prop_ids,
                            const void **data,
                            size_t      *lengths)
{
  drmModeAtomicReq *req;
  uint32_t blob_ids[3] = { 0 };
  gboolean any = FALSE;
  int i;
  int ret;

  req = drmModeAtomicAlloc ();
  for (i = 0; i < n_props; i++)
    {
      if (crtc_blob_prop_is (fd, crtc_id, prop_ids[i], data[i], lengths[i]))
        continue;

      if (drmModeCreatePropertyBlob (fd, data[i], lengths[i], &blob_ids[i]) != 0 ||
          drmModeAtomicAddProperty (req, crtc_id, prop_ids[i], blob_ids[i]) < 0)
        {
          ret = -1;
          goto out;
        }
      any = TRUE;
    }

  ret = any ? drmModeAtomicCommit (fd, req, 0, NULL) : 0;

out:
  drmModeAtomicFree (req);
  for (i = 0; i < n_props; i++)
    {
      if (blob_ids[i])
        drmModeDestroyPropertyBlob (fd, blob_ids[i]);
    }

  return ret == 0;
}

/* The gamma ramp's value at @x (0..1), interpolated */
static uint16_t
sample_ramp (int             size,
             const uint16_t *ramp,
             double          x)
{
  double position;
  int i;
  double frac;

  if (size < 2 || !ramp)
    return (uint16_t) (CLAMP (x, 0.0, 1.0) * 65535.0 + 0.5);

  position = CLAMP (x, 0.0, 1.0) * (size - 1);
  i = MIN ((int) position, size - 2);
  frac = position - i;

  return (uint16_t) (ramp[i] * (1.0 - frac) + ramp[i + 1] * frac + 0.5);
}

/**
 * meta_kms_crtc_program_color_pipeline:
 *
 * Shows SDR colors in the display's primaries (see
 * meta_kms_crtc_set_sdr_to_display()), with the gamma ramp @red, @green,
 * @blue applied on top as it would be to the signal: DEGAMMA_LUT decodes
 * the signal (2.2 power), CTM converts its linear BT.709 colors to the
 * display's primaries, GAMMA_LUT encodes them again and applies the ramp.
 * The display engine does that for everything shown, so the output keeps
 * direct scanout.
 */
gboolean
meta_kms_crtc_program_color_pipeline (MetaKmsCrtc     *crtc,
                                      int              fd,
                                      int              size,
                                      const uint16_t  *red,
                                      const uint16_t  *green,
                                      const uint16_t  *blue,
                                      GError         **error)
{
  int degamma_size = (int) crtc->color_pipeline.degamma_lut_size;
  int gamma_size = (int) crtc->color_pipeline.gamma_lut_size;
  g_autofree struct drm_color_lut *degamma = NULL;
  g_autofree struct drm_color_lut *gamma = NULL;
  struct drm_color_ctm ctm;
  int i;

  degamma = g_new0 (struct drm_color_lut, degamma_size);
  for (i = 0; i < degamma_size; i++)
    {
      double l = pow ((double) i / (degamma_size - 1), SDR_GAMMA);
      uint16_t v = (uint16_t) (l * 65535.0 + 0.5);

      degamma[i] = (struct drm_color_lut) { .red = v, .green = v, .blue = v };
    }

  /* S31.32 sign-magnitude, row major */
  for (i = 0; i < 9; i++)
    {
      double v = crtc->color_pipeline.to_display[i];

      ctm.matrix[i] = (v < 0.0 ? (UINT64_C (1) << 63) : 0) |
                      (uint64_t) (fabs (v) * 4294967296.0 + 0.5);
    }

  gamma = g_new0 (struct drm_color_lut, gamma_size);
  for (i = 0; i < gamma_size; i++)
    {
      double e = pow ((double) i / (gamma_size - 1), 1.0 / SDR_GAMMA);

      gamma[i] = (struct drm_color_lut) {
        .red = sample_ramp (size, red, e),
        .green = sample_ramp (size, green, e),
        .blue = sample_ramp (size, blue, e),
      };
    }

  {
    uint32_t prop_ids[] = {
      crtc->color_pipeline.degamma_lut_prop_id,
      crtc->color_pipeline.ctm_prop_id,
      crtc->color_pipeline.gamma_lut_prop_id,
    };
    const void *data[] = { degamma, &ctm, gamma };
    size_t lengths[] = {
      degamma_size * sizeof (*degamma),
      sizeof (ctm),
      gamma_size * sizeof (*gamma),
    };

    if (set_crtc_blob_props_atomic (fd, crtc->id, 3, prop_ids, data, lengths))
      {
        crtc->color_pipeline.programmed = TRUE;
        return TRUE;
      }
  }

  if (!set_crtc_blob_prop (fd, crtc->id,
                           crtc->color_pipeline.degamma_lut_prop_id,
                           degamma, degamma_size * sizeof (*degamma),
                           error) ||
      !set_crtc_blob_prop (fd, crtc->id,
                           crtc->color_pipeline.ctm_prop_id,
                           &ctm, sizeof (ctm), error) ||
      !set_crtc_blob_prop (fd, crtc->id,
                           crtc->color_pipeline.gamma_lut_prop_id,
                           gamma, gamma_size * sizeof (*gamma), error))
    {
      if (!crtc->color_pipeline.warned)
        {
          crtc->color_pipeline.warned = TRUE;
          g_warning ("Could not map SDR colors to the display's primaries "
                     "in CRTC %u's color pipeline: %s", crtc->id,
                     (*error)->message);
        }
      return FALSE;
    }

  crtc->color_pipeline.programmed = TRUE;
  return TRUE;
}

/**
 * meta_kms_crtc_set_gamma_without_mapping:
 *
 * For a gamma update of a CRTC that doesn't map SDR colors (see
 * meta_kms_crtc_set_sdr_to_display()), deals with a decode and matrix in
 * its color pipeline, which we or another display server (the login
 * window's Muffin) set:
 *
 * - Before the output configuration decided whether to map colors, the
 *   pipeline is left as it is and the update is skipped: a Muffin that
 *   starts would otherwise take out the login window's pipeline only to
 *   set it again once configured, showing the display's own colors in
 *   between.
 * - Once decided against mapping, the decode, the matrix and the new ramp
 *   are set in one atomic commit: taking out the decode alone shows a
 *   frame with the matrix and the encode applied to the signal, much too
 *   bright.
 *
 * Returns: %TRUE if the update was dealt with, %FALSE if the caller sets
 *   the gamma ramp the usual way
 */
gboolean
meta_kms_crtc_set_gamma_without_mapping (MetaKmsCrtc    *crtc,
                                         int             fd,
                                         int             size,
                                         const uint16_t *red,
                                         const uint16_t *green,
                                         const uint16_t *blue)
{
  int gamma_size = (int) crtc->color_pipeline.gamma_lut_size;
  g_autofree struct drm_color_lut *gamma = NULL;
  drmModeAtomicReq *req;
  uint32_t gamma_blob_id = 0;
  int ret;
  int i;

  if (!meta_kms_crtc_supports_color_pipeline (crtc))
    return FALSE;

  if (!get_crtc_prop_value (fd, crtc->id,
                            crtc->color_pipeline.degamma_lut_prop_id) &&
      !get_crtc_prop_value (fd, crtc->id,
                            crtc->color_pipeline.ctm_prop_id))
    {
      crtc->color_pipeline.programmed = FALSE;
      return FALSE;
    }

  if (!crtc->color_pipeline.decided)
    return TRUE;

  gamma = g_new0 (struct drm_color_lut, gamma_size);
  for (i = 0; i < gamma_size; i++)
    {
      double x = (double) i / (gamma_size - 1);

      gamma[i] = (struct drm_color_lut) {
        .red = sample_ramp (size, red, x),
        .green = sample_ramp (size, green, x),
        .blue = sample_ramp (size, blue, x),
      };
    }

  req = drmModeAtomicAlloc ();
  ret = drmModeCreatePropertyBlob (fd, gamma, gamma_size * sizeof (*gamma),
                                   &gamma_blob_id);
  if (ret == 0 &&
      drmModeAtomicAddProperty (req, crtc->id,
                                crtc->color_pipeline.degamma_lut_prop_id, 0) >= 0 &&
      drmModeAtomicAddProperty (req, crtc->id,
                                crtc->color_pipeline.ctm_prop_id, 0) >= 0 &&
      drmModeAtomicAddProperty (req, crtc->id,
                                crtc->color_pipeline.gamma_lut_prop_id,
                                gamma_blob_id) >= 0)
    ret = drmModeAtomicCommit (fd, req, 0, NULL);
  else
    ret = -1;
  drmModeAtomicFree (req);
  if (gamma_blob_id)
    drmModeDestroyPropertyBlob (fd, gamma_blob_id);

  if (ret == 0)
    {
      crtc->color_pipeline.programmed = FALSE;
      return TRUE;
    }

  /* Without atomic support on this file: one by one */
  meta_kms_crtc_clear_color_pipeline (crtc, fd);
  return FALSE;
}

/**
 * meta_kms_crtc_clear_color_pipeline:
 *
 * Takes the decode and the matrix out of the CRTC's color pipeline, if we
 * or another display server put them there; the gamma ramp is set the
 * usual way.
 */
void
meta_kms_crtc_clear_color_pipeline (MetaKmsCrtc *crtc,
                                    int          fd)
{
  g_autoptr (GError) error = NULL;

  if (!meta_kms_crtc_supports_color_pipeline (crtc))
    return;

  if (!set_crtc_blob_prop (fd, crtc->id,
                           crtc->color_pipeline.degamma_lut_prop_id,
                           NULL, 0, &error) ||
      !set_crtc_blob_prop (fd, crtc->id,
                           crtc->color_pipeline.ctm_prop_id,
                           NULL, 0, &error))
    g_warning ("Clearing CRTC %u's color pipeline failed: %s", crtc->id,
               error->message);

  crtc->color_pipeline.programmed = FALSE;
}

/* BT.709 to BT.2020 primaries in linear light, row major (ITU-R BT.2087),
 * as meta_cc_bt709_to_bt2020 in meta-color-transform.c */
static const double bt709_to_bt2020[9] = {
  0.627403896, 0.329283039, 0.043313065,
  0.069097289, 0.919540395, 0.011362316,
  0.016391439, 0.088013308, 0.895595253,
};

/* S31.32 sign-magnitude, as KMS color properties take numbers */
static uint64_t
to_s31_32 (double v)
{
  return (v < 0.0 ? (UINT64_C (1) << 63) : 0) |
         (uint64_t) (fabs (v) * 4294967296.0 + 0.5);
}

static MetaKmsPlane * get_plane_with_bt2100_pipeline (MetaKmsCrtc *crtc,
                                                      int          fd);

static gboolean add_hdr10_scanout_pipeline (MetaKmsCrtc       *crtc,
                                            int                fd,
                                            drmModeAtomicReq  *req,
                                            GArray            *blobs,
                                            MetaKmsYuvMatrix   yuv,
                                            const float        peaks[2],
                                            int                size,
                                            const uint16_t    *red,
                                            const uint16_t    *green,
                                            const uint16_t    *blue,
                                            GError           **error);

/**
 * meta_kms_crtc_set_bt2100_in_plane:
 * @plane: (nullable): the CRTC's primary plane, with a BT.2100 pipeline
 *   (see meta_kms_plane_get_bt2100_pipeline()), or %NULL to stop
 * @sdr_white: the output's SDR white level, in nits
 *
 * Has the plane's color pipeline convert the view (composited in its SDR
 * encoding) to PQ from the next gamma update on, instead of the view: see
 * meta_kms_crtc_program_bt2100_in_plane().
 */
static gpointer
set_bt2100_in_plane_in_impl (MetaKmsImpl  *impl,
                             gpointer      user_data,
                             GError      **error)
{
  ColorStateTask *task = user_data;
  MetaKmsCrtc *crtc = task->crtc;

  if (task->plane != crtc->bt2100.plane)
    {
      crtc->bt2100.plane_color = META_KMS_PLANE_COLOR_COMPOSITED;
      crtc->bt2100.plane_yuv = META_KMS_YUV_MATRIX_NONE;
      crtc->bt2100.plane_bt1886 = FALSE;
    }

  crtc->bt2100.plane = task->plane;
  crtc->bt2100.sdr_white = task->sdr_white;
  crtc->bt2100.decided = TRUE;

  return GINT_TO_POINTER (TRUE);
}

void
meta_kms_crtc_set_bt2100_in_plane (MetaKmsCrtc  *crtc,
                                   MetaKmsPlane *plane,
                                   float         sdr_white)
{
  ColorStateTask task = {
    .crtc = crtc,
    .plane = plane,
    .sdr_white = sdr_white,
  };

  g_return_if_fail (!plane || meta_kms_plane_get_bt2100_pipeline (plane));

  meta_kms_run_impl_task_sync (meta_kms_device_get_kms (crtc->device),
                               set_bt2100_in_plane_in_impl, &task, NULL);
}

/**
 * meta_kms_crtc_keeps_leftover_bt2100_in_plane:
 *
 * Whether a gamma update leaves the CRTC's color state as it is: before the
 * output configuration decided whether the plane converts the view, while
 * a pipeline another display server (the login window's Muffin) left is on
 * the plane. Taking it out only to set it again once configured would show
 * the view unconverted in between (oversaturated), as the CRTC's pipeline
 * is left alone (see meta_kms_crtc_set_gamma_without_mapping()).
 */
gboolean
meta_kms_crtc_keeps_leftover_bt2100_in_plane (MetaKmsCrtc *crtc,
                                              int          fd)
{
  return !crtc->bt2100.decided &&
         !crtc->bt2100.programmed_plane &&
         get_plane_with_bt2100_pipeline (crtc, fd) != NULL;
}

gboolean
meta_kms_crtc_wants_bt2100_in_plane (MetaKmsCrtc *crtc)
{
  return crtc->bt2100.plane != NULL;
}

/**
 * meta_kms_crtc_can_take_plane_pipeline:
 *
 * Whether a client buffer can be shown through the primary plane's color
 * pipeline (its YCbCr conversion, its decoding): where the plane converts
 * the view to PQ, or where the CRTC doesn't map SDR colors to the
 * display's primaries, which takes its DEGAMMA_LUT (amdgpu refuses a plane
 * pipeline next to one).
 */
gboolean
meta_kms_crtc_can_take_plane_pipeline (MetaKmsCrtc *crtc)
{
  return crtc->bt2100.plane != NULL || !crtc->color_pipeline.sdr_to_display;
}

gboolean
meta_kms_crtc_is_bt2100_in_plane_programmed (MetaKmsCrtc *crtc)
{
  return crtc->bt2100.programmed_plane != NULL;
}

static gboolean
add_atomic_property (drmModeAtomicReq *req,
                     uint32_t          object_id,
                     uint32_t          prop_id,
                     uint64_t          value)
{
  /* A property the object doesn't have needs no setting */
  if (!prop_id)
    return TRUE;

  return drmModeAtomicAddProperty (req, object_id, prop_id, value) >= 0;
}

/**
 * meta_kms_crtc_program_bt2100_in_plane:
 *
 * Sets the plane color pipeline chosen with
 * meta_kms_crtc_set_bt2100_in_plane() in one atomic commit: the 2.2 decode
 * of the SDR encoding (which keeps values past SDR white), SDR white scaled
 * to its PQ level, BT.709 to BT.2020 and the PQ encode. The CRTC's own
 * decode, matrix and ramp go out in the same commit: amdgpu refuses a
 * DEGAMMA_LUT next to a plane color pipeline, and the PQ signal takes no
 * ramp: the gamma ramp @red, @green, @blue (Night Light, color correction)
 * goes in the plane's 3D LUT instead, applied to the SDR encoding as the
 * view's conversion would (see meta_color_transform_get_pq_lut3d()). The
 * plane keeps the pipeline through page flips and mode sets.
 */
/* Adds the plane color pipeline chosen with meta_kms_crtc_set_bt2100_in_plane()
 * to @req, and the CRTC's own decode, matrix and ramp taken out; the blobs
 * it creates are appended to @blobs, to be destroyed after the commit */
/* A 3D LUT blob of @n³ R, G, B triplets (see
 * meta_color_transform_get_pq_lut3d()), appended to @blobs */
static gboolean
create_lut3d_blob (int           fd,
                   GArray       *blobs,
                   int           n,
                   const float  *lut,
                   uint32_t     *blob_id,
                   GError      **error)
{
  g_autofree struct drm_color_lut32 *entries = NULL;
  int j;

  entries = g_new0 (struct drm_color_lut32, n * n * n);
  for (j = 0; j < n * n * n; j++)
    {
      entries[j].red = (uint32_t) (CLAMP (lut[3 * j], 0.0f, 1.0f) * 4294967295.0 + 0.5);
      entries[j].green = (uint32_t) (CLAMP (lut[3 * j + 1], 0.0f, 1.0f) * 4294967295.0 + 0.5);
      entries[j].blue = (uint32_t) (CLAMP (lut[3 * j + 2], 0.0f, 1.0f) * 4294967295.0 + 0.5);
    }

  if (drmModeCreatePropertyBlob (fd, entries, sizeof (*entries) * n * n * n,
                                 blob_id) != 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
                   "Creating the 3D LUT failed: %s", g_strerror (errno));
      return FALSE;
    }
  g_array_append_val (blobs, *blob_id);

  return TRUE;
}

static gboolean
add_yuv_op (drmModeAtomicReq             *req,
            const MetaKmsBt2100Pipeline  *pipeline,
            MetaKmsYuvMatrix              yuv)
{
  const MetaKmsColorop *op;

  if (pipeline->yuv_op < 0)
    return yuv == META_KMS_YUV_MATRIX_NONE;

  op = &pipeline->ops[pipeline->yuv_op];
  if (yuv == META_KMS_YUV_MATRIX_NONE)
    return add_atomic_property (req, op->id, op->bypass_prop_id, 1);

  if (op->yuv_matrix_types[yuv] < 0)
    return FALSE;

  return add_atomic_property (req, op->id, op->bypass_prop_id, 0) &&
         add_atomic_property (req, op->id, op->fixed_matrix_type_prop_id,
                              (uint64_t) op->yuv_matrix_types[yuv]);
}

/* The YUV matrix the plane's pipeline has, or is to have after the commit
 * being built */
static MetaKmsYuvMatrix
get_plane_yuv (MetaKmsCrtc *crtc)
{
  return crtc->pending.plane_color_set ? crtc->pending.plane_yuv :
                                         crtc->bt2100.plane_yuv;
}

/* Whether the plane's pipeline decodes BT.1886, or is to after the commit
 * being built */
static gboolean
get_plane_bt1886 (MetaKmsCrtc *crtc)
{
  return crtc->pending.plane_color_set ? crtc->pending.plane_bt1886 :
                                         crtc->bt2100.plane_bt1886;
}

static gboolean
add_bt2100_in_plane (MetaKmsCrtc       *crtc,
                     int                fd,
                     drmModeAtomicReq  *req,
                     GArray            *blobs,
                     int                size,
                     const uint16_t    *red,
                     const uint16_t    *green,
                     const uint16_t    *blue,
                     MetaKmsYuvMatrix   yuv,
                     gboolean           bt1886,
                     GError           **error)
{
  MetaKmsPlane *plane = crtc->bt2100.plane;
  const MetaKmsBt2100Pipeline *pipeline;
  uint32_t plane_id;
  gboolean has_scale = FALSE;
  uint64_t matrix[12];
  uint32_t matrix_blob_id = 0;
  uint32_t lut3d_blob_id = 0;
  gboolean neutral;
  gboolean added;
  double scale;
  int i;

  g_return_val_if_fail (plane, FALSE);

  pipeline = meta_kms_plane_get_bt2100_pipeline (plane);
  plane_id = meta_kms_plane_get_id (plane);

  /* The PQ 125 curve has 1.0 at 80 nits */
  scale = crtc->bt2100.sdr_white / 80.0;

  for (i = 0; i < pipeline->n_ops; i++)
    {
      if (pipeline->ops[i].role == META_KMS_COLOROP_ROLE_SCALE)
        has_scale = TRUE;
    }

  /* Without a multiplier, the matrix scales too */
  for (i = 0; i < 3; i++)
    {
      int j;

      for (j = 0; j < 3; j++)
        matrix[i * 4 + j] = to_s31_32 (bt709_to_bt2020[i * 3 + j] *
                                       (has_scale ? 1.0 : scale));
      matrix[i * 4 + 3] = 0;
    }

  if (drmModeCreatePropertyBlob (fd, matrix, sizeof (matrix),
                                 &matrix_blob_id) != 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
                   "Creating the color matrix failed: %s",
                   g_strerror (errno));
      return FALSE;
    }
  g_array_append_val (blobs, matrix_blob_id);

  neutral = size < 2 ||
            meta_color_transform_is_ramp_neutral (size, red, green, blue);

  /* The 3D LUT applies the ramp, and decodes a BT.1886 buffer's signal as
   * compositing does where the plane decoded the SDR encoding */
  for (i = 0; i < pipeline->n_ops && (!neutral || bt1886); i++)
    {
      const MetaKmsColorop *op = &pipeline->ops[i];
      int n = (int) op->lut3d_size;
      g_autofree float *lut = NULL;

      if (op->role != META_KMS_COLOROP_ROLE_LUT3D)
        continue;

      lut = g_new (float, 3 * n * n * n);
      meta_color_transform_get_sdr_pq_lut3d (n, crtc->bt2100.sdr_white, bt1886,
                                             neutral ? 0 : size,
                                             red, green, blue, lut);
      if (!create_lut3d_blob (fd, blobs, n, lut, &lut3d_blob_id, error))
        return FALSE;
    }

  added = add_atomic_property (req, plane_id,
                               pipeline->color_pipeline_prop_id,
                               pipeline->color_pipeline);

  for (i = 0; i < pipeline->n_ops && added; i++)
    {
      const MetaKmsColorop *op = &pipeline->ops[i];
      gboolean bypass;

      if (op->role == META_KMS_COLOROP_ROLE_YUV)
        {
          added = add_yuv_op (req, pipeline, yuv);
          continue;
        }

      bypass = op->role == META_KMS_COLOROP_ROLE_BYPASS ||
               (op->role == META_KMS_COLOROP_ROLE_LUT3D && !lut3d_blob_id);
      added = add_atomic_property (req, op->id, op->bypass_prop_id, bypass);

      switch (op->role)
        {
        case META_KMS_COLOROP_ROLE_BYPASS:
        case META_KMS_COLOROP_ROLE_YUV:
          break;
        case META_KMS_COLOROP_ROLE_LUT3D:
          if (lut3d_blob_id)
            added = added &&
                    add_atomic_property (req, op->id, op->data_prop_id,
                                         lut3d_blob_id);
          break;
        case META_KMS_COLOROP_ROLE_DECODE:
        case META_KMS_COLOROP_ROLE_ENCODE:
          added = added &&
                  add_atomic_property (req, op->id, op->curve_1d_type_prop_id,
                                       op->curve_1d_type);
          break;
        case META_KMS_COLOROP_ROLE_SCALE:
          added = added &&
                  add_atomic_property (req, op->id, op->multiplier_prop_id,
                                       to_s31_32 (scale));
          break;
        case META_KMS_COLOROP_ROLE_MATRIX:
          added = added &&
                  add_atomic_property (req, op->id, op->data_prop_id,
                                       matrix_blob_id);
          break;
        }
    }

  added = added &&
          add_atomic_property (req, crtc->id,
                               crtc->color_pipeline.degamma_lut_prop_id, 0) &&
          add_atomic_property (req, crtc->id,
                               crtc->color_pipeline.ctm_prop_id, 0) &&
          add_atomic_property (req, crtc->id,
                               crtc->color_pipeline.gamma_lut_prop_id, 0);
  if (!added)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                   "Adding plane %u's color pipeline to the commit failed",
                   plane_id);
      return FALSE;
    }

  return TRUE;
}

static void
destroy_blobs (int     fd,
               GArray *blobs)
{
  unsigned int i;

  for (i = 0; i < blobs->len; i++)
    drmModeDestroyPropertyBlob (fd, g_array_index (blobs, uint32_t, i));
  g_array_set_size (blobs, 0);
}

/* The ramp the plane pipeline was last set with, for setting it again */
static void
store_bt2100_ramp (MetaKmsCrtc    *crtc,
                   int             size,
                   const uint16_t *red,
                   const uint16_t *green,
                   const uint16_t *blue)
{
  uint16_t *ramp = NULL;

  if (size > 0 && red)
    {
      ramp = g_new (uint16_t, 3 * size);
      memcpy (ramp, red, size * sizeof (uint16_t));
      memcpy (ramp + size, green, size * sizeof (uint16_t));
      memcpy (ramp + 2 * size, blue, size * sizeof (uint16_t));
    }

  g_free (crtc->bt2100.ramp);
  crtc->bt2100.ramp = ramp;
  crtc->bt2100.ramp_size = ramp ? size : 0;
}

/**
 * meta_kms_crtc_program_bt2100_in_plane:
 *
 * Sets the plane color pipeline chosen with
 * meta_kms_crtc_set_bt2100_in_plane() in one atomic commit: the 2.2 decode
 * of the SDR encoding (which keeps values past SDR white), SDR white scaled
 * to its PQ level, BT.709 to BT.2020 and the PQ encode. The CRTC's own
 * decode, matrix and ramp go out in the same commit: amdgpu refuses a
 * DEGAMMA_LUT next to a plane color pipeline, and the PQ signal takes no
 * ramp: the gamma ramp @red, @green, @blue (Night Light, color correction)
 * goes in the plane's 3D LUT instead, applied to the SDR encoding as the
 * view's conversion would (see meta_color_transform_get_pq_lut3d()). The
 * plane keeps the pipeline through page flips. For the legacy KMS path;
 * atomic commits add it with meta_kms_crtc_add_color_state().
 */
gboolean
meta_kms_crtc_program_bt2100_in_plane (MetaKmsCrtc     *crtc,
                                       int              fd,
                                       int              size,
                                       const uint16_t  *red,
                                       const uint16_t  *green,
                                       const uint16_t  *blue,
                                       GError         **error)
{
  g_autoptr (GArray) blobs = g_array_new (FALSE, FALSE, sizeof (uint32_t));
  drmModeAtomicReq *req;
  int ret;

  req = drmModeAtomicAlloc ();
  if (!add_bt2100_in_plane (crtc, fd, req, blobs, size, red, green, blue,
                            crtc->bt2100.plane_yuv, crtc->bt2100.plane_bt1886,
                            error))
    {
      drmModeAtomicFree (req);
      destroy_blobs (fd, blobs);
      return FALSE;
    }

  ret = drmModeAtomicCommit (fd, req, 0, NULL);
  drmModeAtomicFree (req);
  destroy_blobs (fd, blobs);

  if (ret != 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (-ret),
                   "Setting plane %u's color pipeline for CRTC %u failed: %s",
                   meta_kms_plane_get_id (crtc->bt2100.plane), crtc->id,
                   g_strerror (-ret));
      return FALSE;
    }

  crtc->bt2100.programmed_plane = crtc->bt2100.plane;
  crtc->bt2100.checked_leftover = TRUE;
  crtc->color_pipeline.programmed = FALSE;
  if (red != crtc->bt2100.ramp)
    store_bt2100_ramp (crtc, size, red, green, blue);

  return TRUE;
}

/* Adds blob property @prop_id of @object_id set to @data (NULL: no blob) to
 * @req, unless it holds that already: re-programming the pipeline with the
 * same values makes amdgpu show a frame without it */
static gboolean
add_blob_property (int                fd,
                   drmModeAtomicReq  *req,
                   GArray            *blobs,
                   uint32_t           object_id,
                   uint32_t           object_type,
                   uint32_t           prop_id,
                   const void        *data,
                   size_t             length)
{
  uint64_t current_blob_id;
  uint32_t blob_id = 0;

  if (!prop_id)
    return TRUE;

  current_blob_id = get_object_prop_value (fd, object_id, object_type,
                                           prop_id);
  if (!data)
    return current_blob_id == 0 ||
           drmModeAtomicAddProperty (req, object_id, prop_id, 0) >= 0;

  if (current_blob_id != 0)
    {
      drmModePropertyBlobRes *blob = drmModeGetPropertyBlob (fd,
                                                             current_blob_id);
      gboolean same = blob && blob->length == length &&
                      memcmp (blob->data, data, length) == 0;

      drmModeFreePropertyBlob (blob);
      if (same)
        return TRUE;
    }

  if (drmModeCreatePropertyBlob (fd, data, length, &blob_id) != 0)
    return FALSE;
  g_array_append_val (blobs, blob_id);

  return drmModeAtomicAddProperty (req, object_id, prop_id, blob_id) >= 0;
}

/* The ramp in GAMMA_LUT form: @size entries, each the ramp at x^@power */
static struct drm_color_lut *
make_gamma_lut (int             lut_size,
                double          power,
                int             size,
                const uint16_t *red,
                const uint16_t *green,
                const uint16_t *blue)
{
  struct drm_color_lut *lut = g_new0 (struct drm_color_lut, lut_size);
  int i;

  for (i = 0; i < lut_size; i++)
    {
      double x = pow ((double) i / (lut_size - 1), power);

      lut[i] = (struct drm_color_lut) {
        .red = sample_ramp (size, red, x),
        .green = sample_ramp (size, green, x),
        .blue = sample_ramp (size, blue, x),
      };
    }

  return lut;
}

/* Adds the SDR colors mapped to the display's primaries (see
 * meta_kms_crtc_program_color_pipeline()) to @req */
static gboolean
add_sdr_mapping (MetaKmsCrtc       *crtc,
                 int                fd,
                 drmModeAtomicReq  *req,
                 GArray            *blobs,
                 int                size,
                 const uint16_t    *red,
                 const uint16_t    *green,
                 const uint16_t    *blue)
{
  int degamma_size = (int) crtc->color_pipeline.degamma_lut_size;
  int gamma_size = (int) crtc->color_pipeline.gamma_lut_size;
  g_autofree struct drm_color_lut *degamma = NULL;
  g_autofree struct drm_color_lut *gamma = NULL;
  struct drm_color_ctm ctm;
  int i;

  degamma = g_new0 (struct drm_color_lut, degamma_size);
  for (i = 0; i < degamma_size; i++)
    {
      double l = pow ((double) i / (degamma_size - 1), SDR_GAMMA);
      uint16_t v = (uint16_t) (l * 65535.0 + 0.5);

      degamma[i] = (struct drm_color_lut) { .red = v, .green = v, .blue = v };
    }

  for (i = 0; i < 9; i++)
    ctm.matrix[i] = to_s31_32 (crtc->color_pipeline.to_display[i]);

  gamma = make_gamma_lut (gamma_size, 1.0 / SDR_GAMMA, size, red, green, blue);

  return add_blob_property (fd, req, blobs, crtc->id, DRM_MODE_OBJECT_CRTC,
                            crtc->color_pipeline.degamma_lut_prop_id,
                            degamma, degamma_size * sizeof (*degamma)) &&
         add_blob_property (fd, req, blobs, crtc->id, DRM_MODE_OBJECT_CRTC,
                            crtc->color_pipeline.ctm_prop_id,
                            &ctm, sizeof (ctm)) &&
         add_blob_property (fd, req, blobs, crtc->id, DRM_MODE_OBJECT_CRTC,
                            crtc->color_pipeline.gamma_lut_prop_id,
                            gamma, gamma_size * sizeof (*gamma));
}

/* The primary plane with a BT.2100 pipeline set, ours or one another
 * display server left there (as the CRTC's pipeline is left at exit, so the
 * next one takes over without a frame in other colors), or NULL */
static MetaKmsPlane *
get_plane_with_bt2100_pipeline (MetaKmsCrtc *crtc,
                                int          fd)
{
  MetaKmsPlane *primary;
  const MetaKmsBt2100Pipeline *pipeline;

  if (crtc->bt2100.programmed_plane)
    return crtc->bt2100.programmed_plane;

  if (crtc->bt2100.checked_leftover)
    return NULL;

  primary = meta_kms_device_get_primary_plane_for (crtc->device, crtc);
  pipeline = primary ? meta_kms_plane_get_bt2100_pipeline (primary) : NULL;
  if (pipeline &&
      get_object_prop_value (fd, meta_kms_plane_get_id (primary),
                             DRM_MODE_OBJECT_PLANE,
                             pipeline->color_pipeline_prop_id))
    return primary;

  return NULL;
}

/**
 * meta_kms_crtc_add_color_state:
 * @blobs: (element-type uint32_t): the blobs created, to destroy after the
 *   commit
 *
 * Adds what a gamma update with the ramp @red, @green, @blue sets to an
 * atomic commit, as the legacy path does with separate calls:
 *
 * - With the view converted to PQ by the primary plane (see
 *   meta_kms_crtc_set_bt2100_in_plane()), the plane's color pipeline, the
 *   ramp in its 3D LUT, and the CRTC's decode, matrix and ramp out.
 * - Otherwise a plane pipeline set before is taken out, and:
 *   - with SDR colors mapped to the display's primaries (see
 *     meta_kms_crtc_set_sdr_to_display()), the CRTC's decode, matrix and
 *     the ramp after the encode;
 *   - else the ramp alone, once the output configuration decided against
 *     mapping (a pipeline another Muffin set is left alone before that, see
 *     meta_kms_crtc_set_gamma_without_mapping()).
 *
 * Call meta_kms_crtc_color_state_committed() once the commit went through.
 */
gboolean
meta_kms_crtc_add_color_state (MetaKmsCrtc       *crtc,
                               int                fd,
                               drmModeAtomicReq  *req,
                               GArray            *blobs,
                               int                size,
                               const uint16_t    *red,
                               const uint16_t    *green,
                               const uint16_t    *blue,
                               GError           **error)
{
  MetaKmsPlane *set_plane;
  gboolean added = TRUE;

  g_clear_pointer (&crtc->pending.ramp, g_free);
  crtc->pending.added = TRUE;
  crtc->pending.bt2100_plane = NULL;
  crtc->pending.sdr_mapped = FALSE;
  crtc->pending.ramp_size = 0;

  if (crtc->bt2100.plane)
    {
      /* A client buffer in the PQ signal is scanned out past the conversion,
       * with the ramp in its own pipeline (see
       * meta_kms_crtc_add_plane_color()) */
      gboolean scanning_out_pq =
        crtc->bt2100.programmed_plane == crtc->bt2100.plane &&
        crtc->bt2100.plane_color == META_KMS_PLANE_COLOR_SCANOUT_PQ;

      if (scanning_out_pq)
        {
          if (!add_hdr10_scanout_pipeline (crtc, fd, req, blobs,
                                           crtc->bt2100.plane_yuv,
                                           crtc->bt2100.plane_peaks,
                                           size, red, green, blue, error))
            return FALSE;
        }
      else if (!add_bt2100_in_plane (crtc, fd, req, blobs, size, red, green,
                                     blue, get_plane_yuv (crtc),
                                     get_plane_bt1886 (crtc), error))
        return FALSE;

      crtc->pending.bt2100_plane = crtc->bt2100.plane;
      if (size > 0 && red)
        {
          crtc->pending.ramp = g_new (uint16_t, 3 * size);
          memcpy (crtc->pending.ramp, red, size * sizeof (uint16_t));
          memcpy (crtc->pending.ramp + size, green, size * sizeof (uint16_t));
          memcpy (crtc->pending.ramp + 2 * size, blue, size * sizeof (uint16_t));
          crtc->pending.ramp_size = size;
        }
      return TRUE;
    }

  /* Before the output configuration decided, a pipeline another Muffin
   * left stays, with the ramp (see
   * meta_kms_crtc_keeps_leftover_bt2100_in_plane()) */
  if (meta_kms_crtc_keeps_leftover_bt2100_in_plane (crtc, fd))
    {
      crtc->pending.added = FALSE;
      return TRUE;
    }

  set_plane = get_plane_with_bt2100_pipeline (crtc, fd);
  if (set_plane)
    {
      const MetaKmsBt2100Pipeline *pipeline =
        meta_kms_plane_get_bt2100_pipeline (set_plane);

      added = add_atomic_property (req, meta_kms_plane_get_id (set_plane),
                                   pipeline->color_pipeline_prop_id, 0);
    }

  if (crtc->color_pipeline.sdr_to_display)
    {
      added = added && add_sdr_mapping (crtc, fd, req, blobs,
                                        size, red, green, blue);
      crtc->pending.sdr_mapped = TRUE;
    }
  else if (crtc->color_pipeline.decided ||
           !meta_kms_crtc_supports_color_pipeline (crtc))
    {
      int gamma_size = (int) crtc->color_pipeline.gamma_lut_size;
      g_autofree struct drm_color_lut *gamma = NULL;

      if (gamma_size >= 2)
        gamma = make_gamma_lut (gamma_size, 1.0, size, red, green, blue);

      added = added &&
              add_blob_property (fd, req, blobs, crtc->id,
                                 DRM_MODE_OBJECT_CRTC,
                                 crtc->color_pipeline.degamma_lut_prop_id,
                                 NULL, 0) &&
              add_blob_property (fd, req, blobs, crtc->id,
                                 DRM_MODE_OBJECT_CRTC,
                                 crtc->color_pipeline.ctm_prop_id,
                                 NULL, 0) &&
              (!gamma ||
               add_blob_property (fd, req, blobs, crtc->id,
                                  DRM_MODE_OBJECT_CRTC,
                                  crtc->color_pipeline.gamma_lut_prop_id,
                                  gamma, gamma_size * sizeof (*gamma)));
    }
  else
    {
      /* Undecided: whatever the CRTC has stays */
      crtc->pending.sdr_mapped = crtc->color_pipeline.programmed;
    }

  if (!added)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Adding CRTC %u's color state to the commit failed",
                   crtc->id);
      return FALSE;
    }

  return TRUE;
}

/*
 * Adds @plane's color pipeline with only its YUV operation, converting a
 * YCbCr buffer to R'G'B' with @yuv, to @req: for a buffer whose R'G'B' the
 * output takes as it is (an HDR10 buffer on a BT.2100 output, SDR content on
 * an output in another color mode). amdgpu refuses a plane pipeline next to
 * a CRTC DEGAMMA_LUT: a CRTC mapping SDR colors to the display's primaries
 * can't have it.
 */
static gboolean
add_sdr_plane_pipeline (MetaKmsCrtc       *crtc,
                        int                fd,
                        drmModeAtomicReq  *req,
                        GArray            *blobs,
                        MetaKmsPlane      *plane,
                        MetaKmsYuvMatrix   yuv,
                        gboolean           bt1886,
                        GError           **error);

static gboolean
add_yuv_only_pipeline (MetaKmsCrtc       *crtc,
                       drmModeAtomicReq  *req,
                       MetaKmsPlane      *plane,
                       MetaKmsYuvMatrix   yuv,
                       GError           **error)
{
  return add_sdr_plane_pipeline (crtc, -1, req, NULL, plane, yuv, FALSE, error);
}

/*
 * Adds @plane's color pipeline for a client buffer whose signal the output
 * takes (no BT.2100 view in the plane): its YCbCr conversion (@yuv), and
 * with @bt1886 its decoding as compositing does (a 2.4 power) to the SDR
 * encoding, in the 3D LUT; the rest is bypassed.
 */
static gboolean
add_sdr_plane_pipeline (MetaKmsCrtc       *crtc,
                        int                fd,
                        drmModeAtomicReq  *req,
                        GArray            *blobs,
                        MetaKmsPlane      *plane,
                        MetaKmsYuvMatrix   yuv,
                        gboolean           bt1886,
                        GError           **error)
{
  const MetaKmsBt2100Pipeline *pipeline =
    meta_kms_plane_get_bt2100_pipeline (plane);
  uint32_t plane_id = meta_kms_plane_get_id (plane);
  uint32_t lut3d_blob_id = 0;
  gboolean added;
  int i;

  if (yuv != META_KMS_YUV_MATRIX_NONE &&
      !meta_kms_plane_supports_yuv_matrix (plane, yuv))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                   "Plane %u can't convert this YCbCr buffer", plane_id);
      return FALSE;
    }

  if (crtc->color_pipeline.programmed)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                   "CRTC %u maps its colors with a DEGAMMA_LUT, which "
                   "excludes plane %u's color pipeline", crtc->id, plane_id);
      return FALSE;
    }

  for (i = 0; i < pipeline->n_ops && bt1886; i++)
    {
      const MetaKmsColorop *op = &pipeline->ops[i];
      int n = (int) op->lut3d_size;
      g_autofree float *lut = NULL;

      if (op->role != META_KMS_COLOROP_ROLE_LUT3D)
        continue;

      lut = g_new (float, 3 * n * n * n);
      meta_color_transform_get_bt1886_lut3d (n, lut);
      if (!create_lut3d_blob (fd, blobs, n, lut, &lut3d_blob_id, error))
        return FALSE;
    }

  added = add_atomic_property (req, plane_id,
                               pipeline->color_pipeline_prop_id,
                               pipeline->color_pipeline);

  for (i = 0; i < pipeline->n_ops && added; i++)
    {
      const MetaKmsColorop *op = &pipeline->ops[i];

      if (op->role == META_KMS_COLOROP_ROLE_YUV)
        added = add_yuv_op (req, pipeline, yuv);
      else if (op->role == META_KMS_COLOROP_ROLE_LUT3D && lut3d_blob_id)
        added = add_atomic_property (req, op->id, op->bypass_prop_id, 0) &&
                add_atomic_property (req, op->id, op->data_prop_id,
                                     lut3d_blob_id);
      else
        added = add_atomic_property (req, op->id, op->bypass_prop_id, 1);
    }

  if (!added)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                   "Adding plane %u's color pipeline to the commit failed",
                   plane_id);
      return FALSE;
    }

  return TRUE;
}

/**
 * meta_kms_crtc_add_bt2100_in_plane_again:
 *
 * For a commit allowed to change modes without a gamma update for the
 * CRTC: adds the plane color pipeline with the last ramp, if the view is
 * converted in the plane. amdgpu (display engines before DCN 3.2) rebuilds
 * every plane of such a commit from the colorops it carries; kernels without
 * "drm/amd/display: pull colorops into state when recreating a plane" would
 * otherwise drop the pipeline.
 */
gboolean
meta_kms_crtc_add_bt2100_in_plane_again (MetaKmsCrtc       *crtc,
                                         int                fd,
                                         drmModeAtomicReq  *req,
                                         GArray            *blobs,
                                         GError           **error)
{
  int size = crtc->bt2100.ramp_size;
  const uint16_t *ramp = crtc->bt2100.ramp;

  /* A YCbCr buffer's conversion, without a BT.2100 view in the plane */
  if (!crtc->bt2100.plane)
    return !crtc->yuv_plane.plane ||
           add_sdr_plane_pipeline (crtc, fd, req, blobs, crtc->yuv_plane.plane,
                                   crtc->yuv_plane.matrix,
                                   crtc->yuv_plane.bt1886, error);

  if (crtc->bt2100.programmed_plane != crtc->bt2100.plane)
    return TRUE;

  /* An HDR10 buffer, past the conversion */
  if (crtc->bt2100.plane_color == META_KMS_PLANE_COLOR_SCANOUT_PQ)
    return add_hdr10_scanout_pipeline (crtc, fd, req, blobs,
                                       crtc->bt2100.plane_yuv,
                                       crtc->bt2100.plane_peaks,
                                       size,
                                       ramp,
                                       ramp ? ramp + size : NULL,
                                       ramp ? ramp + 2 * size : NULL,
                                       error);

  return add_bt2100_in_plane (crtc, fd, req, blobs, size,
                              ramp,
                              ramp ? ramp + size : NULL,
                              ramp ? ramp + 2 * size : NULL,
                              crtc->bt2100.plane_yuv,
                              crtc->bt2100.plane_bt1886, error);
}

/**
 * meta_kms_crtc_color_state_committed:
 *
 * The commit with the color state added by meta_kms_crtc_add_color_state()
 * went through: it is the CRTC's now.
 */
void
meta_kms_crtc_color_state_committed (MetaKmsCrtc *crtc)
{
  if (crtc->pending.plane_color_set)
    {
      crtc->pending.plane_color_set = FALSE;
      crtc->bt2100.plane_color = crtc->pending.plane_color;
      crtc->bt2100.plane_yuv = crtc->pending.plane_yuv;
      crtc->bt2100.plane_peaks[0] = crtc->pending.plane_peaks[0];
      crtc->bt2100.plane_peaks[1] = crtc->pending.plane_peaks[1];
      crtc->bt2100.plane_bt1886 = crtc->pending.plane_bt1886;
    }

  if (crtc->pending.yuv_plane_set)
    {
      crtc->pending.yuv_plane_set = FALSE;
      crtc->yuv_plane.plane = crtc->pending.yuv_plane;
      crtc->yuv_plane.matrix = crtc->pending.yuv_matrix;
      crtc->yuv_plane.bt1886 = crtc->pending.yuv_bt1886;
    }

  if (!crtc->pending.added)
    return;

  crtc->pending.added = FALSE;
  crtc->bt2100.programmed_plane = crtc->pending.bt2100_plane;
  crtc->bt2100.checked_leftover = TRUE;
  crtc->color_pipeline.programmed = crtc->pending.sdr_mapped;

  if (crtc->pending.bt2100_plane)
    {
      g_free (crtc->bt2100.ramp);
      crtc->bt2100.ramp = g_steal_pointer (&crtc->pending.ramp);
      crtc->bt2100.ramp_size = crtc->pending.ramp_size;
    }
  g_clear_pointer (&crtc->pending.ramp, g_free);
}

/**
 * meta_kms_crtc_color_state_discarded:
 *
 * The commit with the color state added by meta_kms_crtc_add_color_state()
 * failed: the CRTC keeps the state it had.
 */
void
meta_kms_crtc_color_state_discarded (MetaKmsCrtc *crtc)
{
  crtc->pending.added = FALSE;
  crtc->pending.plane_color_set = FALSE;
  crtc->pending.yuv_plane_set = FALSE;
  g_clear_pointer (&crtc->pending.ramp, g_free);
}

/**
 * meta_kms_crtc_destroy_blobs:
 *
 * Destroys the blobs an atomic commit was built with (the kernel keeps
 * its own references to those it took).
 */
void
meta_kms_crtc_destroy_blobs (int     fd,
                             GArray *blobs)
{
  destroy_blobs (fd, blobs);
}

/**
 * meta_kms_crtc_add_plane_color:
 * @color: what the primary plane shows in this commit
 * @added: (out): whether anything was added, so the commit's outcome must
 *   be told (meta_kms_crtc_color_state_committed() or _discarded())
 *
 * For a CRTC whose primary plane converts its view to PQ: when what the
 * plane shows changes, adds the plane's color pipeline for it. A client
 * buffer already in the PQ signal (HDR10) is shown past the pipeline; the
 * view, and a client buffer in the encoding the view is composited in, go
 * through it, with all of its state: the plane is rebuilt for the buffer's
 * format, which drops a pipeline it isn't given on amdgpu before DCN 3.2.
 */
/*
 * Adds the plane's color pipeline for an HDR10 buffer scanned out on an
 * output whose plane converts its view to PQ: the buffer already is the PQ
 * signal, so it skips the conversion, but gets what compositing it would
 * do: its tone mapping from the content's to the display's peak (@peaks,
 * see meta_color_transform_get_hdr10_lut3d()) and the gamma ramp, in the
 * 3D LUT, and its YCbCr conversion. With none of them, the pipeline goes
 * out.
 */
static gboolean
add_hdr10_scanout_pipeline (MetaKmsCrtc       *crtc,
                            int                fd,
                            drmModeAtomicReq  *req,
                            GArray            *blobs,
                            MetaKmsYuvMatrix   yuv,
                            const float        peaks[2],
                            int                size,
                            const uint16_t    *red,
                            const uint16_t    *green,
                            const uint16_t    *blue,
                            GError           **error)
{
  MetaKmsPlane *plane = crtc->bt2100.plane;
  const MetaKmsBt2100Pipeline *pipeline =
    meta_kms_plane_get_bt2100_pipeline (plane);
  uint32_t plane_id = meta_kms_plane_get_id (plane);
  gboolean tone_map = peaks[1] > 0.0f && peaks[0] > peaks[1];
  gboolean ramp = size >= 2 && red &&
                  !meta_color_transform_is_ramp_neutral (size, red, green, blue);
  uint32_t lut3d_blob_id = 0;
  gboolean added;
  int i;

  if (!tone_map && !ramp)
    {
      if (yuv != META_KMS_YUV_MATRIX_NONE)
        return add_yuv_only_pipeline (crtc, req, plane, yuv, error);

      if (!add_atomic_property (req, plane_id,
                                pipeline->color_pipeline_prop_id, 0))
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                       "Can't take plane %u's color pipeline out", plane_id);
          return FALSE;
        }
      return TRUE;
    }

  for (i = 0; i < pipeline->n_ops; i++)
    {
      const MetaKmsColorop *op = &pipeline->ops[i];
      int n = (int) op->lut3d_size;
      g_autofree float *lut = NULL;

      if (op->role != META_KMS_COLOROP_ROLE_LUT3D)
        continue;

      lut = g_new (float, 3 * n * n * n);
      meta_color_transform_get_hdr10_lut3d (n, crtc->bt2100.sdr_white,
                                            peaks[0], peaks[1],
                                            ramp ? size : 0,
                                            red, green, blue, lut);
      if (!create_lut3d_blob (fd, blobs, n, lut, &lut3d_blob_id, error))
        return FALSE;
    }

  added = add_atomic_property (req, plane_id,
                               pipeline->color_pipeline_prop_id,
                               pipeline->color_pipeline);

  for (i = 0; i < pipeline->n_ops && added; i++)
    {
      const MetaKmsColorop *op = &pipeline->ops[i];

      switch (op->role)
        {
        case META_KMS_COLOROP_ROLE_YUV:
          added = add_yuv_op (req, pipeline, yuv);
          break;
        case META_KMS_COLOROP_ROLE_LUT3D:
          added = add_atomic_property (req, op->id, op->bypass_prop_id, 0) &&
                  add_atomic_property (req, op->id, op->data_prop_id,
                                       lut3d_blob_id);
          break;
        default:
          added = add_atomic_property (req, op->id, op->bypass_prop_id, 1);
          break;
        }
    }

  if (!added)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                   "Adding plane %u's HDR10 pipeline to the commit failed",
                   plane_id);
      return FALSE;
    }

  return TRUE;
}

/* Without a BT.2100 view in the plane: the YCbCr conversion of a client
 * buffer scanned out (see meta_kms_crtc_add_plane_color()) */
static gboolean
add_yuv_plane (MetaKmsCrtc       *crtc,
               int                fd,
               drmModeAtomicReq  *req,
               GArray            *blobs,
               MetaKmsYuvMatrix   yuv,
               gboolean           bt1886,
               gboolean          *added,
               GError           **error)
{
  MetaKmsPlane *plane;

  if (crtc->pending.yuv_plane_set ?
      (yuv == crtc->pending.yuv_matrix && bt1886 == crtc->pending.yuv_bt1886) :
      (yuv == crtc->yuv_plane.matrix && bt1886 == crtc->yuv_plane.bt1886))
    return TRUE;

  if (yuv != META_KMS_YUV_MATRIX_NONE || bt1886)
    {
      plane = meta_kms_device_get_primary_plane_for (crtc->device, crtc);
      if (!plane || !meta_kms_plane_get_bt2100_pipeline (plane) ||
          !add_sdr_plane_pipeline (crtc, fd, req, blobs, plane, yuv, bt1886,
                                   error))
        {
          if (!plane || !meta_kms_plane_get_bt2100_pipeline (plane))
            g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                         "CRTC %u has no primary plane with a color pipeline",
                         crtc->id);
          return FALSE;
        }
    }
  else
    {
      const MetaKmsBt2100Pipeline *pipeline;

      plane = NULL;
      pipeline = crtc->yuv_plane.plane ?
        meta_kms_plane_get_bt2100_pipeline (crtc->yuv_plane.plane) : NULL;
      if (pipeline &&
          !add_atomic_property (req, meta_kms_plane_get_id (crtc->yuv_plane.plane),
                                pipeline->color_pipeline_prop_id, 0))
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                       "Can't take plane %u's color pipeline out",
                       meta_kms_plane_get_id (crtc->yuv_plane.plane));
          return FALSE;
        }
    }

  crtc->pending.yuv_plane_set = TRUE;
  crtc->pending.yuv_plane = plane;
  crtc->pending.yuv_matrix = yuv;
  crtc->pending.yuv_bt1886 = bt1886;
  *added = TRUE;

  return TRUE;
}

gboolean
meta_kms_crtc_add_plane_color (MetaKmsCrtc        *crtc,
                               int                 fd,
                               drmModeAtomicReq   *req,
                               GArray             *blobs,
                               MetaKmsPlaneColor   color,
                               MetaKmsYuvMatrix    yuv,
                               float               content_peak,
                               float               display_peak,
                               gboolean            bt1886,
                               gboolean           *added,
                               GError            **error)
{
  MetaKmsPlane *plane = crtc->bt2100.plane;
  MetaKmsPlane *set_plane;
  float peaks[2] = { 0.0f, 0.0f };
  int size;
  const uint16_t *ramp;

  *added = FALSE;

  /* Only a client buffer in the SDR encoding can be BT.1886 */
  if (color != META_KMS_PLANE_COLOR_SCANOUT)
    bt1886 = FALSE;

  if (!plane)
    return add_yuv_plane (crtc, fd, req, blobs, yuv, bt1886, added, error);

  /* Only an HDR10 buffer is tone mapped by the plane */
  if (color == META_KMS_PLANE_COLOR_SCANOUT_PQ)
    {
      peaks[0] = content_peak;
      peaks[1] = display_peak;
    }

  set_plane = crtc->pending.added ? crtc->pending.bt2100_plane :
                                    crtc->bt2100.programmed_plane;
  if (set_plane != plane ||
      (color == crtc->bt2100.plane_color && yuv == crtc->bt2100.plane_yuv &&
       peaks[0] == crtc->bt2100.plane_peaks[0] &&
       peaks[1] == crtc->bt2100.plane_peaks[1] &&
       bt1886 == crtc->bt2100.plane_bt1886))
    return TRUE;

  size = crtc->bt2100.ramp_size;
  ramp = crtc->bt2100.ramp;
  if (crtc->pending.added && crtc->pending.bt2100_plane)
    {
      size = crtc->pending.ramp_size;
      ramp = crtc->pending.ramp;
    }

  if (color == META_KMS_PLANE_COLOR_SCANOUT_PQ)
    {
      /* Past the conversion to PQ, but through what compositing would do */
      if (!add_hdr10_scanout_pipeline (crtc, fd, req, blobs, yuv, peaks, size,
                                       ramp,
                                       ramp ? ramp + size : NULL,
                                       ramp ? ramp + 2 * size : NULL,
                                       error))
        return FALSE;
    }
  else
    {
      if (!add_bt2100_in_plane (crtc, fd, req, blobs, size,
                                ramp,
                                ramp ? ramp + size : NULL,
                                ramp ? ramp + 2 * size : NULL,
                                yuv, bt1886, error))
        return FALSE;
    }

  crtc->pending.plane_color_set = TRUE;
  crtc->pending.plane_color = color;
  crtc->pending.plane_yuv = yuv;
  crtc->pending.plane_peaks[0] = peaks[0];
  crtc->pending.plane_peaks[1] = peaks[1];
  crtc->pending.plane_bt1886 = bt1886;
  *added = TRUE;

  return TRUE;
}

/**
 * meta_kms_crtc_reprogram_bt2100_in_plane:
 *
 * Sets the plane color pipeline again, with the last gamma ramp, after a
 * mode set on the CRTC: amdgpu (display engines before DCN 3.2) rebuilds a
 * plane taking part in a legacy mode set without its color pipeline, which
 * the legacy ioctl doesn't carry, so the plane then shows the view
 * unconverted although its properties still name the pipeline.
 */
gboolean
meta_kms_crtc_reprogram_bt2100_in_plane (MetaKmsCrtc  *crtc,
                                         int           fd,
                                         GError      **error)
{
  int size = crtc->bt2100.ramp_size;
  const uint16_t *ramp = crtc->bt2100.ramp;

  return meta_kms_crtc_program_bt2100_in_plane (crtc, fd, size,
                                                ramp,
                                                ramp ? ramp + size : NULL,
                                                ramp ? ramp + 2 * size : NULL,
                                                error);
}

/**
 * meta_kms_crtc_clear_bt2100_in_plane:
 *
 * Takes the color pipeline we set (see
 * meta_kms_crtc_program_bt2100_in_plane()) off its plane, so whatever the
 * plane shows next (another view, the console, another display server) is
 * not converted.
 */
void
meta_kms_crtc_clear_bt2100_in_plane (MetaKmsCrtc *crtc,
                                     int          fd)
{
  MetaKmsPlane *plane = crtc->bt2100.programmed_plane;
  const MetaKmsBt2100Pipeline *pipeline;
  drmModeAtomicReq *req;
  int ret;

  /* A pipeline is left on the plane when a display server exits (as the
   * CRTC's, so the next one, such as the session after the login window,
   * takes over without a frame in other colors): one found there the first
   * time is ours to clear */
  if (!plane && !crtc->bt2100.checked_leftover && crtc->bt2100.decided)
    {
      MetaKmsPlane *primary;

      crtc->bt2100.checked_leftover = TRUE;
      primary = meta_kms_device_get_primary_plane_for (crtc->device, crtc);
      pipeline = primary ? meta_kms_plane_get_bt2100_pipeline (primary) : NULL;
      if (pipeline &&
          get_object_prop_value (fd, meta_kms_plane_get_id (primary),
                                 DRM_MODE_OBJECT_PLANE,
                                 pipeline->color_pipeline_prop_id))
        plane = primary;
    }

  /* Or the YCbCr conversion of a buffer we scanned out */
  if (!plane)
    plane = crtc->yuv_plane.plane;
  crtc->yuv_plane.plane = NULL;
  crtc->yuv_plane.matrix = META_KMS_YUV_MATRIX_NONE;
  crtc->yuv_plane.bt1886 = FALSE;

  if (!plane)
    return;

  pipeline = meta_kms_plane_get_bt2100_pipeline (plane);

  req = drmModeAtomicAlloc ();
  if (add_atomic_property (req, meta_kms_plane_get_id (plane),
                           pipeline->color_pipeline_prop_id, 0))
    ret = drmModeAtomicCommit (fd, req, 0, NULL) == 0 ? 0 : -errno;
  else
    ret = -ENOMEM;
  drmModeAtomicFree (req);

  if (ret != 0)
    g_warning ("Clearing plane %u's color pipeline failed: %s",
               meta_kms_plane_get_id (plane), g_strerror (-ret));

  crtc->bt2100.programmed_plane = NULL;
}

MetaKmsCrtc *
meta_kms_crtc_new (MetaKmsImplDevice *impl_device,
                   drmModeCrtc       *drm_crtc,
                   int                idx)
{
  MetaKmsCrtc *crtc;

  crtc = g_object_new (META_TYPE_KMS_CRTC, NULL);
  crtc->device = meta_kms_impl_device_get_device (impl_device);
  crtc->id = drm_crtc->crtc_id;
  crtc->idx = idx;

  meta_kms_crtc_read_state (crtc, impl_device, drm_crtc);
  find_crtc_props (crtc, impl_device);

  return crtc;
}

static void
meta_kms_crtc_finalize (GObject *object)
{
  MetaKmsCrtc *crtc = META_KMS_CRTC (object);

  clear_gamma_state (crtc);

  g_free (crtc->wanted_gamma.red);
  g_free (crtc->wanted_gamma.green);
  g_free (crtc->wanted_gamma.blue);
  g_free (crtc->bt2100.ramp);
  g_free (crtc->pending.ramp);

  G_OBJECT_CLASS (meta_kms_crtc_parent_class)->finalize (object);
}

static void
meta_kms_crtc_init (MetaKmsCrtc *crtc)
{
}

static void
meta_kms_crtc_class_init (MetaKmsCrtcClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = meta_kms_crtc_finalize;
}
