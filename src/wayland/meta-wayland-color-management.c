/*
 * Wayland Support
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

/*
 * A subset of wp_color_management_v1: parametric image descriptions with
 * the named transfer functions advertised below, named primaries or any
 * given as chromaticities, target color volumes within or beyond the
 * primary one (which compositing keeps, clipping only at the output), and
 * the
 * Windows scRGB and BT.2100 ones. The descriptions let clients tell Muffin
 * what their content is, which it converts to the colors windows are
 * composited in (see meta-color-transform.c), and let it tell clients what
 * each output expects.
 */

#include "config.h"

#include <math.h>
#include <string.h>

#include "wayland/meta-wayland-color-management.h"

#include "backends/meta-color-transform.h"
#include "backends/meta-logical-monitor.h"
#include "backends/meta-monitor.h"
#include "backends/meta-monitor-manager-private.h"
#include "backends/meta-output.h"
#include "core/window-private.h"
#include "wayland/meta-wayland-outputs.h"
#include "wayland/meta-wayland-private.h"
#include "wayland/meta-wayland-surface.h"
#include "wayland/meta-wayland-versions.h"

#include "color-management-v1-server-protocol.h"

struct _MetaWaylandColorDescription
{
  grefcount ref_count;
  uint64_t id;

  uint32_t tf;
  /* Named primaries, or 0 for primaries given as chromaticities; a set
   * given so that equals a named one is taken as that one */
  uint32_t primaries;
  /* The primaries' chromaticities, x and y of red, green, blue and white,
   * times 1000000 */
  int32_t primaries_xy[8];

  /* Primary color volume, in cd/m² */
  double min_lum;
  double max_lum;
  double reference_lum;

  /* For the extended linear transfer function: what 1.0 is, in cd/m², when
   * it is absolute (Windows scRGB); 0 when it is relative to reference
   * white, at max_lum */
  double linear_unit;

  /* Target color volume (mastering display), when given */
  gboolean has_target_primaries;
  int32_t target_primaries[8];
  gboolean has_target_luminance;
  double target_min_lum;
  double target_max_lum;
  uint32_t max_cll;
  uint32_t max_fall;
};

typedef struct
{
  MetaWaylandCompositor *compositor;
  /* wp_color_management_output_v1 resources */
  GList *output_resources;
  /* wp_color_management_surface_feedback_v1 resources */
  GList *feedback_resources;
  MetaWaylandColorDescription *sdr_output;
  /* Descriptions of HDR displays (get_hdr_output_description()), reused
   * while a display's values don't change, so its id stays the same */
  GList *hdr_outputs;
} MetaWaylandColorManager;

typedef struct
{
  MetaWaylandColorManager *manager;
  struct wl_resource *resource;
  /* The wl_output it was created for; NULL once that is gone */
  struct wl_resource *output_resource;
  struct wl_listener output_destroy_listener;
  uint64_t sent_id;
} ColorManagementOutput;

typedef struct
{
  MetaWaylandColorDescription *description;
  /* Whether get_information is allowed on it */
  gboolean allow_information;
} ImageDescription;

typedef struct
{
  uint32_t tf;
  uint32_t primaries;
  gboolean has_primaries_xy;
  int32_t primaries_xy[8];
  gboolean has_luminances;
  double min_lum;
  double max_lum;
  double reference_lum;
  gboolean has_target_primaries;
  int32_t target_primaries[8];
  gboolean has_target_luminance;
  double target_min_lum;
  double target_max_lum;
  gboolean has_max_cll;
  uint32_t max_cll;
  gboolean has_max_fall;
  uint32_t max_fall;
} ParametricCreator;

static MetaWaylandColorManager *color_manager;
static uint64_t next_description_id = 1;

/* Chromaticities, x and y of red, green, blue and white, times 1000000 */
static const int32_t primaries_srgb[8] = {
  640000, 330000, 300000, 600000, 150000, 60000, 312700, 329000,
};
static const int32_t primaries_display_p3[8] = {
  680000, 320000, 265000, 690000, 150000, 60000, 312700, 329000,
};
static const int32_t primaries_bt2020[8] = {
  708000, 292000, 170000, 797000, 131000, 46000, 312700, 329000,
};

static const int32_t *
get_named_primaries (uint32_t primaries)
{
  switch (primaries)
    {
    case WP_COLOR_MANAGER_V1_PRIMARIES_SRGB:
      return primaries_srgb;
    case WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3:
      return primaries_display_p3;
    case WP_COLOR_MANAGER_V1_PRIMARIES_BT2020:
      return primaries_bt2020;
    default:
      return NULL;
    }
}

/* The named primaries @xy are, if any */
static uint32_t
find_named_primaries (const int32_t xy[8])
{
  static const uint32_t named[] = {
    WP_COLOR_MANAGER_V1_PRIMARIES_SRGB,
    WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3,
    WP_COLOR_MANAGER_V1_PRIMARIES_BT2020,
  };
  size_t i;

  for (i = 0; i < G_N_ELEMENTS (named); i++)
    {
      if (memcmp (get_named_primaries (named[i]), xy, sizeof (int32_t) * 8) == 0)
        return named[i];
    }

  return 0;
}

/* Whether the point (@x, @y) is inside the triangle @t (x and y of three
 * corners), not on or near an edge */
static gboolean
is_inside_triangle (const double t[6],
                    double       x,
                    double       y)
{
  double area, a, b, c;

  area = (t[2] - t[0]) * (t[5] - t[1]) - (t[4] - t[0]) * (t[3] - t[1]);
  if (fabs (area) < 1e-6)
    return FALSE;

  /* Barycentric weights of the point, all positive inside */
  a = ((t[2] - x) * (t[5] - y) - (t[4] - x) * (t[3] - y)) / area;
  b = ((t[4] - x) * (t[1] - y) - (t[0] - x) * (t[5] - y)) / area;
  c = ((t[0] - x) * (t[3] - y) - (t[2] - x) * (t[1] - y)) / area;

  return a > 1e-4 && b > 1e-4 && c > 1e-4;
}

/* Whether colors can be converted from the primaries @xy to BT.709: the
 * three primaries span a triangle, and the white is inside it and inside
 * BT.709's (the conversion keeps the white, with BT.709's primaries
 * around it; a white on or beyond an edge leaves no matrix) */
static gboolean
are_usable_primaries (const int32_t xy[8])
{
  static const double bt709[6] = { 0.64, 0.33, 0.30, 0.60, 0.15, 0.06 };
  double p[8];
  int i;

  for (i = 0; i < 8; i++)
    p[i] = xy[i] / 1000000.0;

  return is_inside_triangle (p, p[6], p[7]) &&
         is_inside_triangle (bt709, p[6], p[7]);
}

static gboolean
is_supported_tf (uint32_t tf)
{
  switch (tf)
    {
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB:
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22:
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886:
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR:
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ:
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG:
      return TRUE;
    default:
      return FALSE;
    }
}

/* The default luminances each transfer function implies */
static void
get_default_luminances (uint32_t  tf,
                        double   *min_lum,
                        double   *max_lum,
                        double   *reference_lum)
{
  switch (tf)
    {
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ:
      *min_lum = 0.005;
      *max_lum = 10000.0;
      *reference_lum = 203.0;
      break;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG:
      *min_lum = 0.005;
      *max_lum = 1000.0;
      *reference_lum = 203.0;
      break;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886:
      *min_lum = 0.01;
      *max_lum = 100.0;
      *reference_lum = 100.0;
      break;
    default:
      *min_lum = 0.2;
      *max_lum = 80.0;
      *reference_lum = 80.0;
      break;
    }
}

static MetaWaylandColorDescription *
color_description_new (uint32_t tf,
                       uint32_t primaries)
{
  MetaWaylandColorDescription *description;

  description = g_new0 (MetaWaylandColorDescription, 1);
  g_ref_count_init (&description->ref_count);
  description->id = next_description_id++;
  description->tf = tf;
  description->primaries = primaries;
  if (primaries)
    memcpy (description->primaries_xy, get_named_primaries (primaries),
            sizeof (description->primaries_xy));
  get_default_luminances (tf,
                          &description->min_lum,
                          &description->max_lum,
                          &description->reference_lum);

  return description;
}

MetaWaylandColorDescription *
meta_wayland_color_description_ref (MetaWaylandColorDescription *description)
{
  g_ref_count_inc (&description->ref_count);
  return description;
}

void
meta_wayland_color_description_unref (MetaWaylandColorDescription *description)
{
  if (g_ref_count_dec (&description->ref_count))
    g_free (description);
}

/* HDR content: PQ or HLG, or linear content brighter than reference
 * white */
gboolean
meta_wayland_color_description_is_hdr (MetaWaylandColorDescription *description)
{
  if (!description)
    return FALSE;

  switch (description->tf)
    {
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ:
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG:
      return TRUE;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR:
      return description->linear_unit > 0 ||
             description->max_lum > description->reference_lum;
    default:
      return FALSE;
    }
}

/**
 * meta_wayland_color_description_get_conversion: (skip)
 * @decode: (out): how the content is encoded
 * @to_bt709: (out): its linear RGB to linear BT.709, row major
 * @unit_nits: (out): what 1.0 of linear content is, in cd/m², or 0
 * @unit_relative: (out): when @unit_nits is 0, what 1.0 of linear content
 *   is relative to SDR white
 *
 * Returns: whether the content of @description needs converting to the
 *   colors windows are composited in: everything but SDR content with
 *   BT.709 primaries, which is composited as is
 */
gboolean
meta_wayland_color_description_get_conversion (MetaWaylandColorDescription *description,
                                               MetaColorTransformDecode    *decode,
                                               float                        to_bt709[9],
                                               float                       *unit_nits,
                                               float                       *unit_relative)
{
  if (!description)
    return FALSE;

  switch (description->tf)
    {
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB:
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22:
      if (description->primaries == WP_COLOR_MANAGER_V1_PRIMARIES_SRGB)
        return FALSE;
      *decode = META_COLOR_TRANSFORM_DECODE_SDR;
      break;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886:
      *decode = META_COLOR_TRANSFORM_DECODE_BT1886;
      break;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR:
      *decode = META_COLOR_TRANSFORM_DECODE_LINEAR;
      break;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ:
      *decode = META_COLOR_TRANSFORM_DECODE_PQ;
      break;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG:
      *decode = META_COLOR_TRANSFORM_DECODE_HLG;
      break;
    default:
      return FALSE;
    }

  meta_color_transform_get_to_bt709 (description->primaries_xy, to_bt709);

  *unit_nits = description->linear_unit;
  *unit_relative = description->reference_lum > 0 ?
    description->max_lum / description->reference_lum : 1.0;

  return TRUE;
}

gboolean
meta_wayland_color_description_needs_conversion (MetaWaylandColorDescription *description)
{
  MetaColorTransformDecode decode;
  float to_bt709[9];
  float unit_nits, unit_relative;

  return meta_wayland_color_description_get_conversion (description, &decode,
                                                        to_bt709, &unit_nits,
                                                        &unit_relative);
}

static MetaWaylandColorDescription *
get_surface_preferred_description (MetaWaylandSurface *surface);

/* The peak luminance of HDR content, in cd/m², for tone mapping: its
 * maximum content light level, else the peak of its mastering display,
 * else the peak of the display the surface was told to render for (its
 * preferred description): content without metadata is taken as made for
 * it. 0 (not tone mapped) for SDR content, and for HLG, which is shown for
 * the display's peak instead. */
float
meta_wayland_color_description_get_content_peak (MetaWaylandColorDescription *description,
                                                 MetaWaylandSurface          *surface)
{
  MetaWaylandColorDescription *preferred;

  if (!meta_wayland_color_description_is_hdr (description) ||
      description->tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG)
    return 0.0f;
  if (description->max_cll > 0)
    return description->max_cll;
  if (description->has_target_luminance &&
      description->target_max_lum > 0)
    return description->target_max_lum;

  preferred = surface ? get_surface_preferred_description (surface) : NULL;
  if (preferred && preferred->has_target_luminance &&
      preferred->target_max_lum > 0)
    return preferred->target_max_lum;

  /* The most common HDR10 grading target */
  return 1000.0f;
}

gboolean
meta_wayland_color_description_is_hdr10 (MetaWaylandColorDescription *description)
{
  return description &&
         description->tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ &&
         description->primaries == WP_COLOR_MANAGER_V1_PRIMARIES_BT2020;
}

/* Whether @description is BT.1886 video in BT.709 primaries: what it needs
 * compositing is only its decoding (a 2.4 power) */
gboolean
meta_wayland_color_description_is_bt1886 (MetaWaylandColorDescription *description)
{
  return description &&
         description->tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886 &&
         description->primaries == WP_COLOR_MANAGER_V1_PRIMARIES_SRGB;
}

/* What an output expects, from the color mode of its main output */
#define MAX_HDR_OUTPUT_DESCRIPTIONS 8

static gboolean
hdr_output_description_matches (MetaWaylandColorDescription *description,
                                double                       reference_lum,
                                double                       min_lum,
                                double                       max_lum,
                                uint32_t                     max_fall,
                                gboolean                     has_primaries,
                                const int32_t               *primaries)
{
  return description->reference_lum == reference_lum &&
         description->target_min_lum == min_lum &&
         description->target_max_lum == max_lum &&
         description->max_fall == max_fall &&
         description->has_target_primaries == has_primaries &&
         (!has_primaries ||
          memcmp (description->target_primaries, primaries,
                  sizeof (description->target_primaries)) == 0);
}

/* What an HDR display is described to clients as (their preferred
 * description, and the output's image description): HDR10, i.e. PQ with
 * BT.2020 primaries, shown on that display, with its luminances and
 * primaries as the target color volume, as in the HDR_OUTPUT_METADATA
 * Muffin sends for it (meta-kms-connector.c), and SDR white at the
 * luminance it's shown at as reference. Clients then make their content for
 * the display itself. A display of unknown peak is described as a 1000 nit
 * BT.2020 display, as in the metadata. */
static MetaWaylandColorDescription *
get_hdr_output_description (MetaOutput *output)
{
  float peak = meta_output_get_hdr_peak_luminance (output);
  /* The EDID's frame average and minimum describe the display only along
   * with its peak; a peak the user set comes alone */
  gboolean from_edid = !output->hdr_peak_luminance;
  double reference_lum = meta_output_get_sdr_white_level (output);
  double min_lum, max_lum;
  uint32_t max_fall;
  gboolean has_primaries = output->has_edid_primaries;
  int32_t primaries[8] = { 0 };
  MetaWaylandColorDescription *description;
  GList *l;
  int i;

  if (peak > 0)
    {
      max_lum = peak;
      min_lum = from_edid && output->edid_min_luminance > 0 ?
                output->edid_min_luminance : 0.005;
      max_fall = from_edid && output->edid_max_frame_avg > 0 ?
                 (uint32_t) roundf (output->edid_max_frame_avg) :
                 (uint32_t) roundf (peak);
    }
  else
    {
      max_lum = 1000.0;
      min_lum = 0.005;
      max_fall = 400;
    }

  if (has_primaries)
    {
      for (i = 0; i < 8; i++)
        primaries[i] = (int32_t) round (output->edid_primaries[i] * 1000000.0);
    }

  for (l = color_manager->hdr_outputs; l; l = l->next)
    {
      if (hdr_output_description_matches (l->data, reference_lum,
                                          min_lum, max_lum, max_fall,
                                          has_primaries, primaries))
        return l->data;
    }

  description =
    color_description_new (WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ,
                           WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
  description->reference_lum = reference_lum;
  description->has_target_luminance = TRUE;
  description->target_min_lum = min_lum;
  description->target_max_lum = max_lum;
  description->max_cll = (uint32_t) round (max_lum);
  description->max_fall = max_fall;
  if (has_primaries)
    {
      description->has_target_primaries = TRUE;
      memcpy (description->target_primaries, primaries,
              sizeof (description->target_primaries));
    }

  color_manager->hdr_outputs = g_list_prepend (color_manager->hdr_outputs,
                                               description);
  if (g_list_length (color_manager->hdr_outputs) > MAX_HDR_OUTPUT_DESCRIPTIONS)
    {
      GList *last = g_list_last (color_manager->hdr_outputs);

      meta_wayland_color_description_unref (last->data);
      color_manager->hdr_outputs =
        g_list_delete_link (color_manager->hdr_outputs, last);
    }

  return description;
}

static MetaWaylandColorDescription *
get_logical_monitor_description (MetaLogicalMonitor *logical_monitor)
{
  GList *monitors;

  if (!logical_monitor)
    return color_manager->sdr_output;

  monitors = meta_logical_monitor_get_monitors (logical_monitor);
  if (monitors)
    {
      MetaOutput *output = meta_monitor_get_main_output (monitors->data);

      if (output->color_mode == META_OUTPUT_COLOR_MODE_BT2100)
        return get_hdr_output_description (output);
    }

  return color_manager->sdr_output;
}

/* wp_image_description_info_v1 */

static void
send_information (struct wl_resource          *info_resource,
                  MetaWaylandColorDescription *description)
{
  const int32_t *p = description->primaries_xy;
  const int32_t *t;

  wp_image_description_info_v1_send_primaries (info_resource,
                                               p[0], p[1], p[2], p[3],
                                               p[4], p[5], p[6], p[7]);
  if (description->primaries)
    wp_image_description_info_v1_send_primaries_named (info_resource,
                                                       description->primaries);
  wp_image_description_info_v1_send_tf_named (info_resource, description->tf);
  wp_image_description_info_v1_send_luminances (info_resource,
                                                (uint32_t) (description->min_lum * 10000.0 + 0.5),
                                                (uint32_t) (description->max_lum + 0.5),
                                                (uint32_t) (description->reference_lum + 0.5));

  t = description->has_target_primaries ? description->target_primaries : p;
  wp_image_description_info_v1_send_target_primaries (info_resource,
                                                      t[0], t[1], t[2], t[3],
                                                      t[4], t[5], t[6], t[7]);

  if (description->has_target_luminance)
    wp_image_description_info_v1_send_target_luminance (info_resource,
                                                        (uint32_t) (description->target_min_lum * 10000.0 + 0.5),
                                                        (uint32_t) (description->target_max_lum + 0.5));
  else
    wp_image_description_info_v1_send_target_luminance (info_resource,
                                                        (uint32_t) (description->min_lum * 10000.0 + 0.5),
                                                        (uint32_t) (description->max_lum + 0.5));

  if (description->max_cll)
    wp_image_description_info_v1_send_target_max_cll (info_resource,
                                                      description->max_cll);
  if (description->max_fall)
    wp_image_description_info_v1_send_target_max_fall (info_resource,
                                                       description->max_fall);

  wp_image_description_info_v1_send_done (info_resource);
  wl_resource_destroy (info_resource);
}

/* wp_image_description_v1 */

static void
image_description_destructor (struct wl_resource *resource)
{
  ImageDescription *image_description = wl_resource_get_user_data (resource);

  g_clear_pointer (&image_description->description,
                   meta_wayland_color_description_unref);
  g_free (image_description);
}

static void
image_description_destroy (struct wl_client   *client,
                           struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
image_description_get_information (struct wl_client   *client,
                                   struct wl_resource *resource,
                                   uint32_t            id)
{
  ImageDescription *image_description = wl_resource_get_user_data (resource);
  struct wl_resource *info_resource;

  if (!image_description->description)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_V1_ERROR_NOT_READY,
                              "image description is not ready");
      return;
    }

  if (!image_description->allow_information)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_V1_ERROR_NO_INFORMATION,
                              "get_information is not allowed on this "
                              "image description");
      return;
    }

  info_resource = wl_resource_create (client,
                                      &wp_image_description_info_v1_interface,
                                      wl_resource_get_version (resource),
                                      id);
  send_information (info_resource, image_description->description);
}

static const struct wp_image_description_v1_interface image_description_interface = {
  .destroy = image_description_destroy,
  .get_information = image_description_get_information,
};

static struct wl_resource *
create_image_description (struct wl_client            *client,
                          int                          version,
                          uint32_t                     id,
                          MetaWaylandColorDescription *description,
                          gboolean                     allow_information)
{
  ImageDescription *image_description;
  struct wl_resource *resource;

  image_description = g_new0 (ImageDescription, 1);
  image_description->allow_information = allow_information;

  resource = wl_resource_create (client,
                                 &wp_image_description_v1_interface,
                                 version, id);
  wl_resource_set_implementation (resource,
                                  &image_description_interface,
                                  image_description,
                                  image_description_destructor);

  if (!description)
    {
      wp_image_description_v1_send_failed (resource,
                                           WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED,
                                           "unsupported image description");
      return resource;
    }

  image_description->description =
    meta_wayland_color_description_ref (description);

  if (version >= WP_IMAGE_DESCRIPTION_V1_READY2_SINCE_VERSION)
    wp_image_description_v1_send_ready2 (resource,
                                         description->id >> 32,
                                         description->id & 0xffffffff);
  else
    wp_image_description_v1_send_ready (resource,
                                        description->id & 0xffffffff);

  return resource;
}

/* wp_color_management_output_v1 */

static MetaLogicalMonitor *
get_cm_output_logical_monitor (ColorManagementOutput *cm_output)
{
  MetaWaylandOutput *wayland_output;

  if (!cm_output->output_resource)
    return NULL;

  wayland_output = wl_resource_get_user_data (cm_output->output_resource);
  if (!wayland_output)
    return NULL;

  return wayland_output->logical_monitor;
}

static void
cm_output_destructor (struct wl_resource *resource)
{
  ColorManagementOutput *cm_output = wl_resource_get_user_data (resource);

  if (cm_output->output_resource)
    wl_list_remove (&cm_output->output_destroy_listener.link);

  if (color_manager)
    color_manager->output_resources =
      g_list_remove (color_manager->output_resources, resource);

  g_free (cm_output);
}

static void
on_output_resource_destroyed (struct wl_listener *listener,
                              void               *data)
{
  ColorManagementOutput *cm_output =
    wl_container_of (listener, cm_output, output_destroy_listener);

  wl_list_remove (&cm_output->output_destroy_listener.link);
  cm_output->output_resource = NULL;
}

static void
cm_output_destroy (struct wl_client   *client,
                   struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
cm_output_get_image_description (struct wl_client   *client,
                                 struct wl_resource *resource,
                                 uint32_t            id)
{
  ColorManagementOutput *cm_output = wl_resource_get_user_data (resource);
  MetaWaylandColorDescription *description = NULL;

  /* An output that is gone has no description; tell the client so */
  if (cm_output->output_resource &&
      wl_resource_get_user_data (cm_output->output_resource))
    description =
      get_logical_monitor_description (get_cm_output_logical_monitor (cm_output));

  if (!description)
    {
      struct wl_resource *description_resource;

      description_resource =
        create_image_description (client, wl_resource_get_version (resource),
                                  id, NULL, FALSE);
      wp_image_description_v1_send_failed (description_resource,
                                           WP_IMAGE_DESCRIPTION_V1_CAUSE_NO_OUTPUT,
                                           "the output is gone");
      return;
    }

  cm_output->sent_id = description->id;
  create_image_description (client, wl_resource_get_version (resource),
                            id, description, TRUE);
}

static const struct wp_color_management_output_v1_interface cm_output_interface = {
  .destroy = cm_output_destroy,
  .get_image_description = cm_output_get_image_description,
};

/* wp_color_management_surface_v1 */

static void
cm_surface_destructor (struct wl_resource *resource)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (resource);
  MetaWaylandSurfaceState *pending;

  if (!surface)
    return;

  /* Destroying the object unsets the description on the next commit */
  pending = meta_wayland_surface_get_pending_state (surface);
  g_clear_pointer (&pending->color_description,
                   meta_wayland_color_description_unref);
  pending->has_new_color_description = TRUE;

  surface->color_management.resource = NULL;
}

static void
cm_surface_destroy (struct wl_client   *client,
                    struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
cm_surface_set_image_description (struct wl_client   *client,
                                  struct wl_resource *resource,
                                  struct wl_resource *description_resource,
                                  uint32_t            render_intent)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (resource);
  ImageDescription *image_description =
    wl_resource_get_user_data (description_resource);
  MetaWaylandSurfaceState *pending;

  if (!surface)
    {
      wl_resource_post_error (resource,
                              WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT,
                              "the wl_surface is gone");
      return;
    }

  if (render_intent != WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL)
    {
      wl_resource_post_error (resource,
                              WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_RENDER_INTENT,
                              "unsupported render intent %u", render_intent);
      return;
    }

  if (!image_description->description)
    {
      wl_resource_post_error (resource,
                              WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_IMAGE_DESCRIPTION,
                              "the image description is not ready");
      return;
    }

  pending = meta_wayland_surface_get_pending_state (surface);
  g_clear_pointer (&pending->color_description,
                   meta_wayland_color_description_unref);
  pending->color_description =
    meta_wayland_color_description_ref (image_description->description);
  pending->has_new_color_description = TRUE;
}

static void
cm_surface_unset_image_description (struct wl_client   *client,
                                    struct wl_resource *resource)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (resource);
  MetaWaylandSurfaceState *pending;

  if (!surface)
    {
      wl_resource_post_error (resource,
                              WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT,
                              "the wl_surface is gone");
      return;
    }

  pending = meta_wayland_surface_get_pending_state (surface);
  g_clear_pointer (&pending->color_description,
                   meta_wayland_color_description_unref);
  pending->has_new_color_description = TRUE;
}

static const struct wp_color_management_surface_v1_interface cm_surface_interface = {
  .destroy = cm_surface_destroy,
  .set_image_description = cm_surface_set_image_description,
  .unset_image_description = cm_surface_unset_image_description,
};

/* wp_color_management_surface_feedback_v1 */

static MetaWaylandColorDescription *
get_surface_preferred_description (MetaWaylandSurface *surface)
{
  return get_logical_monitor_description (
    meta_wayland_surface_get_preferred_scale_monitor (surface));
}

static void
cm_feedback_destructor (struct wl_resource *resource)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (resource);

  if (color_manager)
    color_manager->feedback_resources =
      g_list_remove (color_manager->feedback_resources, resource);

  if (surface)
    surface->color_management.feedback_resources =
      g_list_remove (surface->color_management.feedback_resources, resource);
}

static void
cm_feedback_destroy (struct wl_client   *client,
                     struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
cm_feedback_get_preferred (struct wl_client   *client,
                           struct wl_resource *resource,
                           uint32_t            id)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (resource);
  MetaWaylandColorDescription *description;

  if (!surface)
    {
      wl_resource_post_error (resource,
                              WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_ERROR_INERT,
                              "the wl_surface is gone");
      return;
    }

  description = get_surface_preferred_description (surface);
  surface->color_management.preferred_id = description->id;
  create_image_description (client, wl_resource_get_version (resource),
                            id, description, TRUE);
}

static const struct wp_color_management_surface_feedback_v1_interface cm_feedback_interface = {
  .destroy = cm_feedback_destroy,
  .get_preferred = cm_feedback_get_preferred,
  /* Every description here is parametric */
  .get_preferred_parametric = cm_feedback_get_preferred,
};

static void
send_preferred_changed (struct wl_resource          *resource,
                        MetaWaylandColorDescription *description)
{
  if (wl_resource_get_version (resource) >=
      WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_PREFERRED_CHANGED2_SINCE_VERSION)
    wp_color_management_surface_feedback_v1_send_preferred_changed2 (resource,
                                                                      description->id >> 32,
                                                                      description->id & 0xffffffff);
  else
    wp_color_management_surface_feedback_v1_send_preferred_changed (resource,
                                                                     description->id & 0xffffffff);
}

void
meta_wayland_color_management_update_surface (MetaWaylandSurface *surface)
{
  MetaWaylandColorDescription *description;
  GList *l;

  if (!color_manager || !surface->color_management.feedback_resources)
    return;

  description = get_surface_preferred_description (surface);
  if (description->id == surface->color_management.preferred_id)
    return;

  surface->color_management.preferred_id = description->id;
  for (l = surface->color_management.feedback_resources; l; l = l->next)
    send_preferred_changed (l->data, description);
}

void
meta_wayland_color_management_surface_destroyed (MetaWaylandSurface *surface)
{
  GList *l;

  if (surface->color_management.resource)
    {
      wl_resource_set_user_data (surface->color_management.resource, NULL);
      surface->color_management.resource = NULL;
    }

  for (l = surface->color_management.feedback_resources; l; l = l->next)
    wl_resource_set_user_data (l->data, NULL);
  g_clear_pointer (&surface->color_management.feedback_resources, g_list_free);

  g_clear_pointer (&surface->color_management.description,
                   meta_wayland_color_description_unref);
}

/* wp_image_description_creator_params_v1 */

static void
creator_params_destructor (struct wl_resource *resource)
{
  g_free (wl_resource_get_user_data (resource));
}

static void
creator_params_create (struct wl_client   *client,
                       struct wl_resource *resource,
                       uint32_t            id)
{
  ParametricCreator *creator = wl_resource_get_user_data (resource);
  g_autoptr (MetaWaylandColorDescription) description = NULL;

  if (!creator->tf || (!creator->primaries && !creator->has_primaries_xy))
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INCOMPLETE_SET,
                              "a transfer function and primaries are required");
      return;
    }

  if (creator->has_primaries_xy && !are_usable_primaries (creator->primaries_xy))
    {
      /* Nothing could be converted from them */
      create_image_description (client, wl_resource_get_version (resource),
                                id, NULL, FALSE);
      wl_resource_destroy (resource);
      return;
    }

  description = color_description_new (creator->tf, creator->primaries);
  if (creator->has_primaries_xy)
    memcpy (description->primaries_xy, creator->primaries_xy,
            sizeof (description->primaries_xy));

  if (creator->has_luminances)
    {
      description->min_lum = creator->min_lum;
      description->max_lum = creator->max_lum;
      description->reference_lum = creator->reference_lum;

      /* PQ always reaches 10000 cd/m² above its minimum */
      if (creator->tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ)
        description->max_lum = creator->min_lum + 10000.0;
    }

  if (creator->has_target_primaries)
    {
      description->has_target_primaries = TRUE;
      memcpy (description->target_primaries, creator->target_primaries,
              sizeof (description->target_primaries));
    }

  if (creator->has_target_luminance)
    {
      description->has_target_luminance = TRUE;
      description->target_min_lum = creator->target_min_lum;
      description->target_max_lum = creator->target_max_lum;
    }

  description->max_cll = creator->has_max_cll ? creator->max_cll : 0;
  description->max_fall = creator->has_max_fall ? creator->max_fall : 0;

  create_image_description (client, wl_resource_get_version (resource),
                            id, description, FALSE);
  wl_resource_destroy (resource);
}

static void
creator_params_set_tf_named (struct wl_client   *client,
                             struct wl_resource *resource,
                             uint32_t            tf)
{
  ParametricCreator *creator = wl_resource_get_user_data (resource);

  if (creator->tf)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "the transfer function is already set");
      return;
    }

  if (!is_supported_tf (tf))
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF,
                              "unsupported transfer function %u", tf);
      return;
    }

  creator->tf = tf;
}

static void
creator_params_set_tf_power (struct wl_client   *client,
                             struct wl_resource *resource,
                             uint32_t            eexp)
{
  wl_resource_post_error (resource,
                          WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
                          "set_tf_power is not supported");
}

static void
creator_params_set_primaries_named (struct wl_client   *client,
                                    struct wl_resource *resource,
                                    uint32_t            primaries)
{
  ParametricCreator *creator = wl_resource_get_user_data (resource);

  if (creator->primaries || creator->has_primaries_xy)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "the primaries are already set");
      return;
    }

  if (!get_named_primaries (primaries))
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_PRIMARIES_NAMED,
                              "unsupported primaries %u", primaries);
      return;
    }

  creator->primaries = primaries;
}

static void
creator_params_set_primaries (struct wl_client   *client,
                              struct wl_resource *resource,
                              int32_t             r_x,
                              int32_t             r_y,
                              int32_t             g_x,
                              int32_t             g_y,
                              int32_t             b_x,
                              int32_t             b_y,
                              int32_t             w_x,
                              int32_t             w_y)
{
  ParametricCreator *creator = wl_resource_get_user_data (resource);
  const int32_t xy[8] = { r_x, r_y, g_x, g_y, b_x, b_y, w_x, w_y };

  if (creator->primaries || creator->has_primaries_xy)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "the primaries are already set");
      return;
    }

  /* A named set given as chromaticities is that set, so that it is
   * treated as such (HDR10 passthrough, video planes) */
  creator->primaries = find_named_primaries (xy);
  if (!creator->primaries)
    {
      creator->has_primaries_xy = TRUE;
      memcpy (creator->primaries_xy, xy, sizeof (creator->primaries_xy));
    }
}

static void
creator_params_set_luminances (struct wl_client   *client,
                               struct wl_resource *resource,
                               uint32_t            min_lum,
                               uint32_t            max_lum,
                               uint32_t            reference_lum)
{
  ParametricCreator *creator = wl_resource_get_user_data (resource);
  double min = min_lum / 10000.0;

  if (creator->has_luminances)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "the luminances are already set");
      return;
    }

  if (max_lum <= min || reference_lum <= min)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                              "max and reference luminance must exceed the "
                              "minimum");
      return;
    }

  creator->has_luminances = TRUE;
  creator->min_lum = min;
  creator->max_lum = max_lum;
  creator->reference_lum = reference_lum;
}

static void
creator_params_set_mastering_display_primaries (struct wl_client   *client,
                                                struct wl_resource *resource,
                                                int32_t             r_x,
                                                int32_t             r_y,
                                                int32_t             g_x,
                                                int32_t             g_y,
                                                int32_t             b_x,
                                                int32_t             b_y,
                                                int32_t             w_x,
                                                int32_t             w_y)
{
  ParametricCreator *creator = wl_resource_get_user_data (resource);

  if (creator->has_target_primaries)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "the mastering display primaries are already set");
      return;
    }

  creator->has_target_primaries = TRUE;
  creator->target_primaries[0] = r_x;
  creator->target_primaries[1] = r_y;
  creator->target_primaries[2] = g_x;
  creator->target_primaries[3] = g_y;
  creator->target_primaries[4] = b_x;
  creator->target_primaries[5] = b_y;
  creator->target_primaries[6] = w_x;
  creator->target_primaries[7] = w_y;
}

static void
creator_params_set_mastering_luminance (struct wl_client   *client,
                                        struct wl_resource *resource,
                                        uint32_t            min_lum,
                                        uint32_t            max_lum)
{
  ParametricCreator *creator = wl_resource_get_user_data (resource);
  double min = min_lum / 10000.0;

  if (creator->has_target_luminance)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "the mastering luminance is already set");
      return;
    }

  if (max_lum <= min)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                              "max luminance must exceed the minimum");
      return;
    }

  creator->has_target_luminance = TRUE;
  creator->target_min_lum = min;
  creator->target_max_lum = max_lum;
}

static void
creator_params_set_max_cll (struct wl_client   *client,
                            struct wl_resource *resource,
                            uint32_t            max_cll)
{
  ParametricCreator *creator = wl_resource_get_user_data (resource);

  if (creator->has_max_cll)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "max_cll is already set");
      return;
    }

  creator->has_max_cll = TRUE;
  creator->max_cll = max_cll;
}

static void
creator_params_set_max_fall (struct wl_client   *client,
                             struct wl_resource *resource,
                             uint32_t            max_fall)
{
  ParametricCreator *creator = wl_resource_get_user_data (resource);

  if (creator->has_max_fall)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "max_fall is already set");
      return;
    }

  creator->has_max_fall = TRUE;
  creator->max_fall = max_fall;
}

static const struct wp_image_description_creator_params_v1_interface creator_params_interface = {
  .create = creator_params_create,
  .set_tf_named = creator_params_set_tf_named,
  .set_tf_power = creator_params_set_tf_power,
  .set_primaries_named = creator_params_set_primaries_named,
  .set_primaries = creator_params_set_primaries,
  .set_luminances = creator_params_set_luminances,
  .set_mastering_display_primaries = creator_params_set_mastering_display_primaries,
  .set_mastering_luminance = creator_params_set_mastering_luminance,
  .set_max_cll = creator_params_set_max_cll,
  .set_max_fall = creator_params_set_max_fall,
};

/* wp_color_manager_v1 */

static void
color_manager_destroy (struct wl_client   *client,
                       struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
color_manager_get_output (struct wl_client   *client,
                          struct wl_resource *resource,
                          uint32_t            id,
                          struct wl_resource *output_resource)
{
  ColorManagementOutput *cm_output;

  cm_output = g_new0 (ColorManagementOutput, 1);
  cm_output->manager = color_manager;
  cm_output->resource = wl_resource_create (client,
                                            &wp_color_management_output_v1_interface,
                                            wl_resource_get_version (resource),
                                            id);
  wl_resource_set_implementation (cm_output->resource,
                                  &cm_output_interface,
                                  cm_output,
                                  cm_output_destructor);

  cm_output->output_resource = output_resource;
  cm_output->output_destroy_listener.notify = on_output_resource_destroyed;
  wl_resource_add_destroy_listener (output_resource,
                                    &cm_output->output_destroy_listener);

  color_manager->output_resources =
    g_list_prepend (color_manager->output_resources, cm_output->resource);
}

static void
color_manager_get_surface (struct wl_client   *client,
                           struct wl_resource *resource,
                           uint32_t            id,
                           struct wl_resource *surface_resource)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (surface_resource);
  struct wl_resource *cm_surface_resource;

  if (surface->color_management.resource)
    {
      wl_resource_post_error (resource,
                              WP_COLOR_MANAGER_V1_ERROR_SURFACE_EXISTS,
                              "the surface already has a color management "
                              "object");
      return;
    }

  cm_surface_resource =
    wl_resource_create (client,
                        &wp_color_management_surface_v1_interface,
                        wl_resource_get_version (resource),
                        id);
  wl_resource_set_implementation (cm_surface_resource,
                                  &cm_surface_interface,
                                  surface,
                                  cm_surface_destructor);

  surface->color_management.resource = cm_surface_resource;
}

static void
color_manager_get_surface_feedback (struct wl_client   *client,
                                    struct wl_resource *resource,
                                    uint32_t            id,
                                    struct wl_resource *surface_resource)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (surface_resource);
  struct wl_resource *feedback_resource;

  feedback_resource =
    wl_resource_create (client,
                        &wp_color_management_surface_feedback_v1_interface,
                        wl_resource_get_version (resource),
                        id);
  wl_resource_set_implementation (feedback_resource,
                                  &cm_feedback_interface,
                                  surface,
                                  cm_feedback_destructor);

  surface->color_management.feedback_resources =
    g_list_prepend (surface->color_management.feedback_resources,
                    feedback_resource);
  color_manager->feedback_resources =
    g_list_prepend (color_manager->feedback_resources, feedback_resource);

  if (!surface->color_management.preferred_id)
    surface->color_management.preferred_id =
      get_surface_preferred_description (surface)->id;
}

static void
color_manager_create_icc_creator (struct wl_client   *client,
                                  struct wl_resource *resource,
                                  uint32_t            id)
{
  wl_resource_post_error (resource,
                          WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE,
                          "ICC profiles are not supported");
}

static void
color_manager_create_parametric_creator (struct wl_client   *client,
                                         struct wl_resource *resource,
                                         uint32_t            id)
{
  struct wl_resource *creator_resource;

  creator_resource =
    wl_resource_create (client,
                        &wp_image_description_creator_params_v1_interface,
                        wl_resource_get_version (resource),
                        id);
  wl_resource_set_implementation (creator_resource,
                                  &creator_params_interface,
                                  g_new0 (ParametricCreator, 1),
                                  creator_params_destructor);
}

/* Windows scRGB: BT.709 primaries, extended linear, 1.0 at 80 cd/m², up to
 * 125.0 at 10000 cd/m²; reference white taken as 203 cd/m² */
static void
color_manager_create_windows_scrgb (struct wl_client   *client,
                                    struct wl_resource *resource,
                                    uint32_t            id)
{
  g_autoptr (MetaWaylandColorDescription) description = NULL;

  description = color_description_new (WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR,
                                        WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
  description->min_lum = 0.0;
  description->max_lum = 10000.0;
  description->reference_lum = 203.0;
  description->linear_unit = 80.0;

  create_image_description (client, wl_resource_get_version (resource),
                            id, description, FALSE);
}

/* Windows BT.2100: HDR10, reference white taken as 203 cd/m² */
static void
color_manager_create_windows_bt2100 (struct wl_client   *client,
                                     struct wl_resource *resource,
                                     uint32_t            id)
{
  g_autoptr (MetaWaylandColorDescription) description = NULL;

  description = color_description_new (WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ,
                                        WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);

  create_image_description (client, wl_resource_get_version (resource),
                            id, description, FALSE);
}

static void
color_manager_get_image_description (struct wl_client   *client,
                                     struct wl_resource *resource,
                                     uint32_t            id,
                                     struct wl_resource *reference)
{
  /* No interface Muffin implements hands out references */
  create_image_description (client, wl_resource_get_version (resource),
                            id, NULL, FALSE);
}

static const struct wp_color_manager_v1_interface color_manager_interface = {
  .destroy = color_manager_destroy,
  .get_output = color_manager_get_output,
  .get_surface = color_manager_get_surface,
  .get_surface_feedback = color_manager_get_surface_feedback,
  .create_icc_creator = color_manager_create_icc_creator,
  .create_parametric_creator = color_manager_create_parametric_creator,
  .create_windows_scrgb = color_manager_create_windows_scrgb,
  .get_image_description = color_manager_get_image_description,
  .create_windows_bt2100 = color_manager_create_windows_bt2100,
};

static void
color_manager_bind (struct wl_client *client,
                    void             *data,
                    uint32_t          version,
                    uint32_t          id)
{
  struct wl_resource *resource;

  resource = wl_resource_create (client, &wp_color_manager_v1_interface,
                                 version, id);
  wl_resource_set_implementation (resource, &color_manager_interface,
                                  data, NULL);

  wp_color_manager_v1_send_supported_intent (resource,
                                             WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);

  wp_color_manager_v1_send_supported_feature (resource,
                                              WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC);
  wp_color_manager_v1_send_supported_feature (resource,
                                              WP_COLOR_MANAGER_V1_FEATURE_SET_PRIMARIES);
  wp_color_manager_v1_send_supported_feature (resource,
                                              WP_COLOR_MANAGER_V1_FEATURE_SET_LUMINANCES);
  wp_color_manager_v1_send_supported_feature (resource,
                                              WP_COLOR_MANAGER_V1_FEATURE_SET_MASTERING_DISPLAY_PRIMARIES);
  wp_color_manager_v1_send_supported_feature (resource,
                                              WP_COLOR_MANAGER_V1_FEATURE_EXTENDED_TARGET_VOLUME);
  wp_color_manager_v1_send_supported_feature (resource,
                                              WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_SCRGB);
  if (version >= WP_COLOR_MANAGER_V1_CREATE_WINDOWS_BT2100_SINCE_VERSION)
    wp_color_manager_v1_send_supported_feature (resource,
                                                WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_BT2100);

  wp_color_manager_v1_send_supported_tf_named (resource,
                                               WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
  wp_color_manager_v1_send_supported_tf_named (resource,
                                               WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
  wp_color_manager_v1_send_supported_tf_named (resource,
                                               WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886);
  wp_color_manager_v1_send_supported_tf_named (resource,
                                               WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
  wp_color_manager_v1_send_supported_tf_named (resource,
                                               WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR);
  wp_color_manager_v1_send_supported_tf_named (resource,
                                               WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG);

  wp_color_manager_v1_send_supported_primaries_named (resource,
                                                      WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
  wp_color_manager_v1_send_supported_primaries_named (resource,
                                                      WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3);
  wp_color_manager_v1_send_supported_primaries_named (resource,
                                                      WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);

  wp_color_manager_v1_send_done (resource);
}

static void
on_monitors_changed (MetaMonitorManager *monitor_manager,
                     gpointer            user_data)
{
  GList *l;

  for (l = color_manager->output_resources; l; l = l->next)
    {
      ColorManagementOutput *cm_output = wl_resource_get_user_data (l->data);
      MetaWaylandColorDescription *description;

      if (!cm_output->sent_id)
        continue;

      description =
        get_logical_monitor_description (get_cm_output_logical_monitor (cm_output));
      if (description->id == cm_output->sent_id)
        continue;

      cm_output->sent_id = description->id;
      wp_color_management_output_v1_send_image_description_changed (l->data);
    }

  for (l = color_manager->feedback_resources; l; l = l->next)
    {
      MetaWaylandSurface *surface = wl_resource_get_user_data (l->data);

      if (surface)
        meta_wayland_color_management_update_surface (surface);
    }
}

/* HDR passthrough */

/* Delays before switching, so a mode switch (which blanks the monitor) is not
 * started by a window only briefly fullscreen, or undone while the views are
 * rebuilt for the previous switch */
#define PASSTHROUGH_ON_DELAY_MS 300
#define PASSTHROUGH_OFF_DELAY_MS 1500

typedef struct
{
  gboolean enabled;
  /* connector -> whether a fullscreen window there shows HDR10 */
  GHashTable *wanted;
  /* Connectors Muffin switched to BT.2100 itself, and so may switch back */
  GHashTable *switched;
  /* Connectors where switching failed; not retried until wanted again */
  GHashTable *refused;
  guint timeout_id;
} Passthrough;

static Passthrough passthrough;

static gboolean
surface_tree_is_hdr (MetaWaylandSurface *surface)
{
  MetaWaylandSurface *subsurface;

  if (meta_wayland_color_description_is_hdr (surface->color_management.description))
    return TRUE;

  META_WAYLAND_SURFACE_FOREACH_SUBSURFACE (surface, subsurface)
    {
      if (surface_tree_is_hdr (subsurface))
        return TRUE;
    }

  return FALSE;
}

static gboolean
monitor_supports_bt2100 (MetaMonitor *monitor)
{
  return (meta_monitor_get_supported_color_modes (monitor) &
          (1u << META_OUTPUT_COLOR_MODE_BT2100)) != 0;
}

static MetaMonitorManager *
get_monitor_manager (void)
{
  return meta_backend_get_monitor_manager (meta_get_backend ());
}

/* The color mode the configuration asks of @monitor. Passthrough goes by it
 * rather than the output's: an output that can't send HDR in its mode (see
 * meta_kms_connector_prepare_hdr_signal ()) stays SDR when asked, and its
 * configuration isn't taken for the user's. */
static MetaOutputColorMode
get_configured_color_mode (MetaMonitor *monitor)
{
  return meta_monitor_get_requested_color_mode (monitor);
}

static gboolean
apply_passthrough (gpointer user_data)
{
  MetaMonitorManager *monitor_manager = get_monitor_manager ();
  g_autoptr (GList) keys = NULL;
  GList *connectors, *l;

  passthrough.timeout_id = 0;

  /* Not while a display change waits for the user to keep or revert it:
   * a configuration applied now would become what is kept or reverted to */
  if (monitor_manager->persistent_timeout_id)
    {
      passthrough.timeout_id = g_timeout_add (1000, apply_passthrough, NULL);
      return G_SOURCE_REMOVE;
    }

  /* Applying a configuration can re-enter through monitors-changed */
  keys = g_hash_table_get_keys (passthrough.wanted);
  connectors = g_list_copy_deep (keys, (GCopyFunc) g_strdup, NULL);

  for (l = connectors; l; l = l->next)
    {
      const char *connector = l->data;
      g_autoptr (GError) error = NULL;
      MetaMonitor *monitor;
      MetaOutputColorMode current, target;
      gpointer wanted_value;
      gboolean wanted;

      if (!g_hash_table_lookup_extended (passthrough.wanted, connector,
                                         NULL, &wanted_value))
        continue;
      wanted = GPOINTER_TO_INT (wanted_value);

      monitor = meta_monitor_manager_get_monitor_from_connector (monitor_manager,
                                                                 connector);
      if (!monitor)
        continue;

      current = get_configured_color_mode (monitor);

      /* Switched back by someone else: no longer ours to undo */
      if (current == META_OUTPUT_COLOR_MODE_DEFAULT)
        g_hash_table_remove (passthrough.switched, connector);

      /* not switched on where the display refuses HDR in its mode */
      if (wanted && current == META_OUTPUT_COLOR_MODE_DEFAULT &&
          !g_hash_table_contains (passthrough.refused, connector) &&
          !meta_monitor_is_hdr_refused (monitor))
        target = META_OUTPUT_COLOR_MODE_BT2100;
      else if (!wanted && current == META_OUTPUT_COLOR_MODE_BT2100 &&
               g_hash_table_contains (passthrough.switched, connector))
        target = META_OUTPUT_COLOR_MODE_DEFAULT;
      else
        continue;

      g_message ("HDR passthrough: switching %s to %s", connector,
                 target == META_OUTPUT_COLOR_MODE_BT2100 ?
                 "BT.2100 for a fullscreen HDR10 window" : "SDR");

      if (!meta_monitor_manager_set_monitor_color_mode (monitor_manager,
                                                        monitor, target,
                                                        &error))
        {
          g_warning ("HDR passthrough: could not switch %s: %s",
                     connector, error->message);
          if (target == META_OUTPUT_COLOR_MODE_BT2100)
            g_hash_table_add (passthrough.refused, g_strdup (connector));
          continue;
        }

      if (target == META_OUTPUT_COLOR_MODE_BT2100)
        g_hash_table_add (passthrough.switched, g_strdup (connector));
      else
        g_hash_table_remove (passthrough.switched, connector);
    }

  g_list_free_full (connectors, g_free);

  return G_SOURCE_REMOVE;
}

/* Whether HDR passthrough has switched the output on @connector to the
 * BT.2100 color mode, rather than its configuration */
gboolean
meta_wayland_color_management_is_auto_switched (const char *connector)
{
  return passthrough.switched &&
         g_hash_table_contains (passthrough.switched, connector);
}

/* The user chose the color mode of the output on @connector (applied): one
 * HDR passthrough switched it to is the user's now, not switched back.
 * Returns whether passthrough had switched it. */
gboolean
meta_wayland_color_management_color_mode_chosen (const char *connector)
{
  return passthrough.switched &&
         g_hash_table_remove (passthrough.switched, connector);
}

/* The configuration the user chose the color mode in was reverted: the
 * output is HDR passthrough's again */
void
meta_wayland_color_management_color_mode_unchosen (const char *connector)
{
  if (passthrough.switched)
    g_hash_table_add (passthrough.switched, g_strdup (connector));
}

void
meta_wayland_color_management_update_fullscreen (GHashTable *fullscreen_windows)
{
  MetaMonitorManager *monitor_manager;
  GList *logical_monitors, *l, *k;
  gboolean switch_on = FALSE, switch_off = FALSE;

  if (!passthrough.enabled)
    return;

  monitor_manager = get_monitor_manager ();
  g_hash_table_remove_all (passthrough.wanted);

  /* A monitor passthrough switched on stops being its own once it is gone
   * or no longer in BT.2100 (the user or a reconfiguration took it out): it
   * isn't switched back off for a later choice that is the user's. One kept
   * out of automatic switching since stays, and is switched back below. */
  if (passthrough.switched)
    {
      GHashTableIter iter;
      const char *connector;

      g_hash_table_iter_init (&iter, passthrough.switched);
      while (g_hash_table_iter_next (&iter, (gpointer *) &connector, NULL))
        {
          MetaMonitor *monitor =
            meta_monitor_manager_get_monitor_from_connector (monitor_manager,
                                                             connector);

          if (!monitor ||
              get_configured_color_mode (monitor) != META_OUTPUT_COLOR_MODE_BT2100)
            g_hash_table_iter_remove (&iter);
        }
    }

  logical_monitors =
    meta_monitor_manager_get_logical_monitors (monitor_manager);
  for (l = logical_monitors; l; l = l->next)
    {
      MetaLogicalMonitor *logical_monitor = l->data;
      MetaWindow *window = g_hash_table_lookup (fullscreen_windows,
                                                logical_monitor);
      gboolean wanted;

      wanted = window && window->surface &&
               surface_tree_is_hdr (window->surface);

      for (k = meta_logical_monitor_get_monitors (logical_monitor); k; k = k->next)
        {
          MetaMonitor *monitor = k->data;
          const char *connector = meta_monitor_get_connector (monitor);
          MetaOutputColorMode current;
          gboolean monitor_wanted;

          if (!monitor_supports_bt2100 (monitor))
            continue;

          /* A monitor the user keeps out of automatic switching is never
           * switched on, and switched back if it was before */
          monitor_wanted = wanted && meta_monitor_get_hdr_auto_switch (monitor);

          g_hash_table_insert (passthrough.wanted, g_strdup (connector),
                               GINT_TO_POINTER (monitor_wanted));
          if (!monitor_wanted)
            g_hash_table_remove (passthrough.refused, connector);

          current = get_configured_color_mode (monitor);
          if (monitor_wanted && current == META_OUTPUT_COLOR_MODE_DEFAULT &&
              !g_hash_table_contains (passthrough.refused, connector) &&
              !meta_monitor_is_hdr_refused (monitor))
            switch_on = TRUE;
          else if (!monitor_wanted && current == META_OUTPUT_COLOR_MODE_BT2100 &&
                   g_hash_table_contains (passthrough.switched, connector))
            switch_off = TRUE;
        }
    }

  g_clear_handle_id (&passthrough.timeout_id, g_source_remove);

  if (switch_on || switch_off)
    {
      passthrough.timeout_id =
        g_timeout_add (switch_on ? PASSTHROUGH_ON_DELAY_MS :
                                   PASSTHROUGH_OFF_DELAY_MS,
                       apply_passthrough, NULL);
      g_source_set_name_by_id (passthrough.timeout_id,
                               "[muffin] HDR passthrough");
    }
}

void
meta_wayland_init_color_management (MetaWaylandCompositor *compositor)
{
  MetaBackend *backend = meta_get_backend ();
  MetaMonitorManager *monitor_manager =
    meta_backend_get_monitor_manager (backend);

  if (g_getenv ("MUFFIN_DEBUG_DISABLE_COLOR_MANAGEMENT"))
    {
      g_message ("wp_color_manager_v1 disabled by "
                 "MUFFIN_DEBUG_DISABLE_COLOR_MANAGEMENT");
      return;
    }

  color_manager = g_new0 (MetaWaylandColorManager, 1);
  color_manager->compositor = compositor;

  color_manager->sdr_output =
    color_description_new (WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22,
                           WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);


  passthrough.enabled = !g_getenv ("MUFFIN_DEBUG_DISABLE_HDR_PASSTHROUGH");
  passthrough.wanted = g_hash_table_new_full (g_str_hash, g_str_equal,
                                              g_free, NULL);
  passthrough.switched = g_hash_table_new_full (g_str_hash, g_str_equal,
                                                g_free, NULL);
  passthrough.refused = g_hash_table_new_full (g_str_hash, g_str_equal,
                                               g_free, NULL);

  /* After the wl_outputs, which are updated on the same signal */
  g_signal_connect (monitor_manager, "monitors-changed-internal",
                    G_CALLBACK (on_monitors_changed), NULL);

  if (wl_global_create (compositor->wayland_display,
                        &wp_color_manager_v1_interface,
                        META_WP_COLOR_MANAGEMENT_V1_VERSION,
                        color_manager,
                        color_manager_bind) == NULL)
    g_error ("Failed to register a global wp_color_manager_v1 object");
}
