/*
 * Copyright (C) 2016  Red Hat Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library. If not, see <http://www.gnu.org/licenses/>.
 *
 * Author: Jonas Ådahl <jadahl@gmail.com>
 */

#include "config.h"

#include <glib-object.h>
#include <linux/input.h>

#include "backends/native/meta-input-device-native.h"
#include "backends/native/meta-keymap-native.h"
#include "backends/native/meta-seat-native.h"
#include "backends/native/meta-virtual-input-device-native.h"
#include "clutter/clutter-muffin.h"
#include "meta/util.h"

enum
{
  PROP_0,

  PROP_SEAT,

  PROP_LAST
};

static GParamSpec *obj_props[PROP_LAST];

struct _MetaVirtualInputDeviceNative
{
  ClutterVirtualInputDevice parent;

  ClutterInputDevice *device;
  MetaSeatNative *seat;
  int button_count[KEY_CNT];

  /* keyval -> the key and level it was pressed with + 1, for its release
   * (a shortcut's keyval may come from another layout only while its
   * modifier is down, see pick_keycode_for_keyval ()) */
  GHashTable *pressed_keyvals;
};

G_DEFINE_TYPE (MetaVirtualInputDeviceNative,
               meta_virtual_input_device_native,
               CLUTTER_TYPE_VIRTUAL_INPUT_DEVICE)

typedef enum _EvdevButtonType
{
  EVDEV_BUTTON_TYPE_NONE,
  EVDEV_BUTTON_TYPE_KEY,
  EVDEV_BUTTON_TYPE_BUTTON,
} EvdevButtonType;

static int
update_button_count (MetaVirtualInputDeviceNative *virtual_evdev,
                     uint32_t                      button,
                     uint32_t                      state)
{
  if (state)
    return ++virtual_evdev->button_count[button];
  else
    return --virtual_evdev->button_count[button];
}

static EvdevButtonType
get_button_type (uint16_t code)
{
  switch (code)
    {
    case BTN_TOOL_PEN:
    case BTN_TOOL_RUBBER:
    case BTN_TOOL_BRUSH:
    case BTN_TOOL_PENCIL:
    case BTN_TOOL_AIRBRUSH:
    case BTN_TOOL_MOUSE:
    case BTN_TOOL_LENS:
    case BTN_TOOL_QUINTTAP:
    case BTN_TOOL_DOUBLETAP:
    case BTN_TOOL_TRIPLETAP:
    case BTN_TOOL_QUADTAP:
    case BTN_TOOL_FINGER:
    case BTN_TOUCH:
      return EVDEV_BUTTON_TYPE_NONE;
    }

  if (code >= KEY_ESC && code <= KEY_MICMUTE)
    return EVDEV_BUTTON_TYPE_KEY;
  if (code >= BTN_MISC && code <= BTN_GEAR_UP)
    return EVDEV_BUTTON_TYPE_BUTTON;
  if (code >= KEY_OK && code <= KEY_LIGHTS_TOGGLE)
    return EVDEV_BUTTON_TYPE_KEY;
  if (code >= BTN_DPAD_UP && code <= BTN_DPAD_RIGHT)
    return EVDEV_BUTTON_TYPE_BUTTON;
  if (code >= KEY_ALS_TOGGLE && code <= KEY_KBDINPUTASSIST_CANCEL)
    return EVDEV_BUTTON_TYPE_KEY;
  if (code >= BTN_TRIGGER_HAPPY && code <= BTN_TRIGGER_HAPPY40)
    return EVDEV_BUTTON_TYPE_BUTTON;
  return EVDEV_BUTTON_TYPE_NONE;
}

static void
release_pressed_buttons (ClutterVirtualInputDevice *virtual_device)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);
  int code;
  uint64_t time_us;

  time_us = g_get_monotonic_time ();

  meta_topic (META_DEBUG_INPUT,
              "Releasing pressed buttons while destroying virtual input device "
              "(device %p)\n", virtual_device);

  for (code = 0; code < G_N_ELEMENTS (virtual_evdev->button_count); code++)
    {
      if (virtual_evdev->button_count[code] == 0)
        continue;

      switch (get_button_type (code))
        {
        case EVDEV_BUTTON_TYPE_KEY:
          clutter_virtual_input_device_notify_key (virtual_device,
                                                   time_us,
                                                   code,
                                                   CLUTTER_KEY_STATE_RELEASED);
          break;
        case EVDEV_BUTTON_TYPE_BUTTON:
          clutter_virtual_input_device_notify_button (virtual_device,
                                                      time_us,
                                                      code,
                                                      CLUTTER_BUTTON_STATE_RELEASED);
          break;
        case EVDEV_BUTTON_TYPE_NONE:
          g_assert_not_reached ();
        }
    }
}

static void
meta_virtual_input_device_native_notify_relative_motion (ClutterVirtualInputDevice *virtual_device,
                                                         uint64_t                   time_us,
                                                         double                     dx,
                                                         double                     dy)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);

  g_return_if_fail (virtual_evdev->device != NULL);

  if (time_us == CLUTTER_CURRENT_TIME)
    time_us = g_get_monotonic_time ();

  meta_seat_native_notify_relative_motion (virtual_evdev->seat,
                                           virtual_evdev->device,
                                           time_us,
                                           dx, dy,
                                           dx, dy);
}

static void
meta_virtual_input_device_native_notify_absolute_motion (ClutterVirtualInputDevice *virtual_device,
                                                         uint64_t                   time_us,
                                                         double                     x,
                                                         double                     y)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);

  g_return_if_fail (virtual_evdev->device != NULL);

  if (time_us == CLUTTER_CURRENT_TIME)
    time_us = g_get_monotonic_time ();

  meta_seat_native_notify_absolute_motion (virtual_evdev->seat,
                                           virtual_evdev->device,
                                           time_us,
                                           x, y,
                                           NULL);
}

static int
translate_to_evdev_button (int clutter_button)
{
  switch (clutter_button)
    {
    case CLUTTER_BUTTON_PRIMARY:
      return BTN_LEFT;
    case CLUTTER_BUTTON_SECONDARY:
      return BTN_RIGHT;
    case CLUTTER_BUTTON_MIDDLE:
      return BTN_MIDDLE;
    default:
      /*
       * For compatibility reasons, all additional buttons go after the old
       * 4-7 scroll ones.
       */
      return clutter_button + (BTN_LEFT - 1) - 4;
    }
}

static void
meta_virtual_input_device_native_notify_button (ClutterVirtualInputDevice *virtual_device,
                                                uint64_t                   time_us,
                                                uint32_t                   button,
                                                ClutterButtonState         button_state)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);
  int button_count;
  int evdev_button;

  g_return_if_fail (virtual_evdev->device != NULL);

  if (time_us == CLUTTER_CURRENT_TIME)
    time_us = g_get_monotonic_time ();

  evdev_button = translate_to_evdev_button (button);

  if (get_button_type (evdev_button) != EVDEV_BUTTON_TYPE_BUTTON)
    {
      g_warning ("Unknown/invalid virtual device button 0x%x pressed",
                 evdev_button);
      return;
    }

  button_count = update_button_count (virtual_evdev, evdev_button, button_state);
  if (button_count < 0 || button_count > 1)
    {
      g_warning ("Received multiple virtual 0x%x button %s (ignoring)", evdev_button,
                 button_state == CLUTTER_BUTTON_STATE_PRESSED ? "presses" : "releases");
      update_button_count (virtual_evdev, evdev_button, 1 - button_state);
      return;
    }

  meta_topic (META_DEBUG_INPUT,
              "Emitting virtual button-%s of button 0x%x (device %p)\n",
              button_state == CLUTTER_BUTTON_STATE_PRESSED ? "press" : "release",
              evdev_button, virtual_device);

  meta_seat_native_notify_button (virtual_evdev->seat,
                                  virtual_evdev->device,
                                  time_us,
                                  evdev_button,
                                  button_state);
}

static void apply_level_modifiers (ClutterVirtualInputDevice *virtual_device,
                                   uint64_t                   time_us,
                                   uint32_t                   level,
                                   uint32_t                   key_state);

/* Forgets the keyvals pressed on a key (@evcode, or all if 0) that isn't
 * held anymore, letting go of the Shift or AltGr they were pressed with */
static void
forget_pressed_keyvals (MetaVirtualInputDeviceNative *virtual_evdev,
                        uint64_t                      time_us,
                        uint32_t                      evcode)
{
  ClutterVirtualInputDevice *virtual_device =
    CLUTTER_VIRTUAL_INPUT_DEVICE (virtual_evdev);
  GHashTableIter iter;
  gpointer value;

  if (!virtual_evdev->pressed_keyvals)
    return;

  g_hash_table_iter_init (&iter, virtual_evdev->pressed_keyvals);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      /* stored: (xkb keycode << 8 | level) + 1; xkb keycodes are evcodes + 8 */
      guint keycode = (GPOINTER_TO_UINT (value) - 1) >> 8;
      guint level = (GPOINTER_TO_UINT (value) - 1) & 0xff;

      if (evcode && keycode != evcode + 8)
        continue;

      g_hash_table_iter_remove (&iter);
      if (level > 0 && virtual_evdev->device)
        apply_level_modifiers (virtual_device, time_us, level,
                               CLUTTER_KEY_STATE_RELEASED);
    }
}

static void
meta_virtual_input_device_native_notify_key (ClutterVirtualInputDevice *virtual_device,
                                             uint64_t                   time_us,
                                             uint32_t                   key,
                                             ClutterKeyState            key_state)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);
  int key_count;

  g_return_if_fail (virtual_evdev->device != NULL);

  if (time_us == CLUTTER_CURRENT_TIME)
    time_us = g_get_monotonic_time ();

  if (get_button_type (key) != EVDEV_BUTTON_TYPE_KEY)
    {
      g_warning ("Unknown/invalid virtual device key 0x%x pressed\n", key);
      return;
    }

  key_count = update_button_count (virtual_evdev, key, key_state);
  if (key_count < 0 || key_count > 1)
    {
      g_warning ("Received multiple virtual 0x%x key %s (ignoring)", key,
                 key_state == CLUTTER_KEY_STATE_PRESSED ? "presses" : "releases");
      update_button_count (virtual_evdev, key, 1 - key_state);
      return;
    }

  /* A keyval pressed on this key isn't held anymore */
  if (!key_state)
    forget_pressed_keyvals (virtual_evdev, time_us, key);

  meta_topic (META_DEBUG_INPUT,
              "Emitting virtual key-%s of key 0x%x (device %p)\n",
              key_state == CLUTTER_KEY_STATE_PRESSED ? "press" : "release",
              key, virtual_device);

  meta_seat_native_notify_key (virtual_evdev->seat,
                               virtual_evdev->device,
                               time_us,
                               key,
                               key_state,
                               TRUE);
}

static gboolean
pick_keycode_for_keyval_in_layout (struct xkb_keymap *xkb_keymap,
                                   xkb_layout_index_t layout,
                                   gint               max_levels,
                                   guint              keyval,
                                   guint             *keycode_out,
                                   guint             *level_out)
{
  xkb_keycode_t min_keycode, max_keycode;
  guint keycode;

  min_keycode = xkb_keymap_min_keycode (xkb_keymap);
  max_keycode = xkb_keymap_max_keycode (xkb_keymap);
  for (keycode = min_keycode; keycode <= max_keycode; keycode++)
    {
      gint num_levels, level;
      num_levels = xkb_keymap_num_levels_for_key (xkb_keymap, keycode, layout);
      if (max_levels > 0)
        num_levels = MIN (num_levels, max_levels);
      for (level = 0; level < num_levels; level++)
        {
          const xkb_keysym_t *syms;
          gint num_syms, sym;
          num_syms = xkb_keymap_key_get_syms_by_level (xkb_keymap, keycode, layout, level, &syms);
          for (sym = 0; sym < num_syms; sym++)
            {
              if (syms[sym] == keyval)
                {
                  *keycode_out = keycode;
                  if (level_out)
                    *level_out = level;
                  return TRUE;
                }
            }
        }
    }

  return FALSE;
}

/* Whether a key of another layout can type a shortcut in @layout: not if
 * @layout itself has a Latin letter or another ASCII character there, which
 * applications would match instead (Ctrl+W on an AZERTY key that is Z) */
static gboolean
key_free_in_layout (struct xkb_keymap *xkb_keymap,
                    xkb_layout_index_t layout,
                    xkb_keycode_t      keycode)
{
  const xkb_keysym_t *syms;
  int num_syms, i;

  num_syms = xkb_keymap_key_get_syms_by_level (xkb_keymap, keycode, layout,
                                               0, &syms);
  for (i = 0; i < num_syms; i++)
    {
      if (syms[i] >= 0x20 && syms[i] <= 0x7e)
        return FALSE;
    }

  return TRUE;
}

/* The US layout, for the place of a Latin letter no loaded layout has */
static struct xkb_keymap *
get_us_keymap (void)
{
  static struct xkb_keymap *us_keymap;
  static gboolean tried;

  /* compiled once: not again if it failed */
  if (!tried)
    {
      /* evdev keycodes, as the session's keymap (meta-keymap-native.c) */
      struct xkb_rule_names names = { .rules = "evdev", .model = "pc105",
                                      .layout = "us", .options = "" };
      struct xkb_context *context =
        xkb_context_new (XKB_CONTEXT_NO_ENVIRONMENT_NAMES);

      tried = TRUE;
      if (context)
        {
          us_keymap = xkb_keymap_new_from_names (context, &names,
                                                 XKB_KEYMAP_COMPILE_NO_FLAGS);
          xkb_context_unref (context);
        }
    }

  return us_keymap;
}

/* The key typing @keyval: in the current layout. For a shortcut (Ctrl, Alt
 * or Super down) also in another layout, else at a Latin letter's place in
 * the US layout, as from a real keyboard: Ctrl+V with a Russian layout,
 * which applications match by the Latin layout's key. Text isn't typed from
 * another layout: it would come out in the current one's letters. */
static gboolean
pick_keycode_for_keyval (ClutterVirtualInputDevice *virtual_device,
                         gboolean                   allow_other_layouts,
                         guint                      keyval,
                         guint                     *keycode_out,
                         guint                     *level_out)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);
  ClutterBackend *backend;
  ClutterKeymap *keymap;
  struct xkb_keymap *xkb_keymap;
  struct xkb_keymap *us_keymap;
  struct xkb_state  *state;
  xkb_layout_index_t layout, other, num_layouts;

  backend = clutter_get_default_backend ();
  keymap = clutter_seat_get_keymap (clutter_backend_get_default_seat (backend));
  xkb_keymap = meta_keymap_native_get_keyboard_map (META_KEYMAP_NATIVE (keymap));
  state = virtual_evdev->seat->xkb;

  layout = xkb_state_serialize_layout (state, XKB_STATE_LAYOUT_EFFECTIVE);

  /* The current layout's key for it, as a real keyboard types it */
  if (pick_keycode_for_keyval_in_layout (xkb_keymap, layout, 0, keyval,
                                         keycode_out, level_out))
    return TRUE;

  /* Other layouts for shortcuts only (Ctrl, Alt or Super down) */
  if (!allow_other_layouts ||
      (xkb_state_mod_name_is_active (state, XKB_MOD_NAME_CTRL,
                                     XKB_STATE_MODS_EFFECTIVE) <= 0 &&
       xkb_state_mod_name_is_active (state, XKB_MOD_NAME_ALT,
                                     XKB_STATE_MODS_EFFECTIVE) <= 0 &&
       xkb_state_mod_name_is_active (state, XKB_MOD_NAME_LOGO,
                                     XKB_STATE_MODS_EFFECTIVE) <= 0))
    return FALSE;

  /* From another layout only plain or shifted: the AltGr key the third
   * level needs is the current layout's, which may not have one */
  num_layouts = xkb_keymap_num_layouts (xkb_keymap);
  for (other = 0; other < num_layouts; other++)
    {
      if (other != layout &&
          pick_keycode_for_keyval_in_layout (xkb_keymap, other, 2, keyval,
                                             keycode_out, level_out) &&
          key_free_in_layout (xkb_keymap, layout, *keycode_out))
        return TRUE;
    }

  /* The keycodes are the same evdev ones in every keymap */
  if (!((keyval >= XKB_KEY_a && keyval <= XKB_KEY_z) ||
        (keyval >= XKB_KEY_A && keyval <= XKB_KEY_Z)))
    return FALSE;

  us_keymap = get_us_keymap ();
  if (us_keymap &&
      pick_keycode_for_keyval_in_layout (us_keymap, 0, 2, keyval,
                                         keycode_out, level_out) &&
      key_free_in_layout (xkb_keymap, layout, *keycode_out))
    return TRUE;

  return FALSE;
}

static void
apply_level_modifiers (ClutterVirtualInputDevice *virtual_device,
                       uint64_t                   time_us,
                       uint32_t                   level,
                       uint32_t                   key_state)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);
  guint keysym, keycode, evcode;

  if (level == 0)
    return;

  if (level == 1)
    {
      keysym = XKB_KEY_Shift_L;
    }
  else if (level == 2)
    {
      keysym = XKB_KEY_ISO_Level3_Shift;
    }
  else
    {
      g_warning ("Unhandled level: %d\n", level);
      return;
    }

  /* the current layout's: one of another layout is another key here */
  if (!pick_keycode_for_keyval (virtual_device, FALSE, keysym,
                                &keycode, NULL))
    return;

  clutter_input_device_keycode_to_evdev (virtual_evdev->device,
                                         keycode, &evcode);

  meta_topic (META_DEBUG_INPUT,
              "Emitting virtual key-%s of modifier key 0x%x (device %p)\n",
              key_state == CLUTTER_KEY_STATE_PRESSED ? "press" : "release",
              evcode, virtual_device);

  meta_seat_native_notify_key (virtual_evdev->seat,
                               virtual_evdev->device,
                               time_us,
                               evcode,
                               key_state,
                               TRUE);
}

static void
meta_virtual_input_device_native_notify_keyval (ClutterVirtualInputDevice *virtual_device,
                                                uint64_t                   time_us,
                                                uint32_t                   keyval,
                                                ClutterKeyState            key_state)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);
  int key_count;
  guint keycode = 0, level = 0, evcode = 0;
  gpointer pressed = NULL;

  g_return_if_fail (virtual_evdev->device != NULL);

  if (time_us == CLUTTER_CURRENT_TIME)
    time_us = g_get_monotonic_time ();

  /* A keyval held (pressed again, or released) keeps its key, while that
   * key is down (it may have been released by its keycode) */
  if (g_hash_table_lookup_extended (virtual_evdev->pressed_keyvals,
                                    GUINT_TO_POINTER (keyval), NULL,
                                    (gpointer *) &pressed))
    {
      guint held_evcode = 0;

      keycode = (GPOINTER_TO_UINT (pressed) - 1) >> 8;
      level = (GPOINTER_TO_UINT (pressed) - 1) & 0xff;
      clutter_input_device_keycode_to_evdev (virtual_evdev->device,
                                             keycode, &held_evcode);
      if (key_state && (held_evcode >= KEY_CNT ||
                        virtual_evdev->button_count[held_evcode] <= 0))
        {
          g_hash_table_remove (virtual_evdev->pressed_keyvals,
                               GUINT_TO_POINTER (keyval));
          pressed = NULL;
        }
    }

  if (!pressed &&
      !pick_keycode_for_keyval (virtual_device, TRUE,
                                keyval, &keycode, &level))
    {
      g_warning ("No keycode found for keyval %x", keyval);
      return;
    }

  clutter_input_device_keycode_to_evdev (virtual_evdev->device,
                                         keycode, &evcode);

  if (get_button_type (evcode) != EVDEV_BUTTON_TYPE_KEY)
    {
      g_warning ("Unknown/invalid virtual device key 0x%x pressed\n", evcode);
      return;
    }

  key_count = update_button_count (virtual_evdev, evcode, key_state);
  if (key_count < 0 || key_count > 1)
    {
      g_warning ("Received multiple virtual 0x%x key %s (ignoring)", evcode,
                 key_state == CLUTTER_KEY_STATE_PRESSED ? "presses" : "releases");
      update_button_count (virtual_evdev, evcode, 1 - key_state);
      return;
    }

  meta_topic (META_DEBUG_INPUT,
              "Emitting virtual key-%s of key 0x%x with modifier level %d, "
              "press count %d (device %p)\n",
              key_state == CLUTTER_KEY_STATE_PRESSED ? "press" : "release",
              evcode, level, key_count, virtual_device);

  if (key_state)
    {
      apply_level_modifiers (virtual_device, time_us, level, key_state);
      g_hash_table_insert (virtual_evdev->pressed_keyvals,
                           GUINT_TO_POINTER (keyval),
                           GUINT_TO_POINTER (((keycode << 8) | level) + 1));
    }

  meta_seat_native_notify_key (virtual_evdev->seat,
                               virtual_evdev->device,
                               time_us,
                               evcode,
                               key_state,
                               TRUE);

  if (!key_state)
    {
      /* no keyval is held on that key anymore */
      g_hash_table_remove (virtual_evdev->pressed_keyvals,
                           GUINT_TO_POINTER (keyval));
      forget_pressed_keyvals (virtual_evdev, time_us, evcode);
      apply_level_modifiers (virtual_device, time_us, level, key_state);
    }
}

static void
direction_to_discrete (ClutterScrollDirection direction,
                       double                *discrete_dx,
                       double                *discrete_dy)
{
  switch (direction)
    {
    case CLUTTER_SCROLL_UP:
      *discrete_dx = 0.0;
      *discrete_dy = -1.0;
      break;
    case CLUTTER_SCROLL_DOWN:
      *discrete_dx = 0.0;
      *discrete_dy = 1.0;
      break;
    case CLUTTER_SCROLL_LEFT:
      *discrete_dx = -1.0;
      *discrete_dy = 0.0;
      break;
    case CLUTTER_SCROLL_RIGHT:
      *discrete_dx = 1.0;
      *discrete_dy = 0.0;
      break;
    case CLUTTER_SCROLL_SMOOTH:
      g_assert_not_reached ();
      break;
    }
}

static void
meta_virtual_input_device_native_notify_discrete_scroll (ClutterVirtualInputDevice *virtual_device,
                                                         uint64_t                   time_us,
                                                         ClutterScrollDirection     direction,
                                                         ClutterScrollSource        scroll_source)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);
  double discrete_dx = 0.0, discrete_dy = 0.0;

  g_return_if_fail (virtual_evdev->device != NULL);

  if (time_us == CLUTTER_CURRENT_TIME)
    time_us = g_get_monotonic_time ();

  direction_to_discrete (direction, &discrete_dx, &discrete_dy);

  meta_seat_native_notify_discrete_scroll (virtual_evdev->seat,
                                           virtual_evdev->device,
                                           time_us,
                                           discrete_dx * 120.0,
                                           discrete_dy * 120.0,
                                           scroll_source);
}

static void
meta_virtual_input_device_native_notify_scroll_continuous (ClutterVirtualInputDevice *virtual_device,
                                                           uint64_t                   time_us,
                                                           double                     dx,
                                                           double                     dy,
                                                           ClutterScrollSource        scroll_source,
                                                           ClutterScrollFinishFlags   finish_flags)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);

  g_return_if_fail (virtual_evdev->device != NULL);

  if (time_us == CLUTTER_CURRENT_TIME)
    time_us = g_get_monotonic_time ();

  meta_seat_native_notify_scroll_continuous (virtual_evdev->seat,
                                             virtual_evdev->device,
                                             time_us,
                                             dx, dy,
                                             scroll_source,
                                             CLUTTER_SCROLL_FINISHED_NONE);
}

static void
meta_virtual_input_device_native_notify_touch_down (ClutterVirtualInputDevice *virtual_device,
                                                    uint64_t                   time_us,
                                                    int                        device_slot,
                                                    double                     x,
                                                    double                     y)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);
  MetaInputDeviceNative *device_evdev =
    META_INPUT_DEVICE_NATIVE (virtual_evdev->device);
  MetaTouchState *touch_state;

  g_return_if_fail (virtual_evdev->device != NULL);

  if (time_us == CLUTTER_CURRENT_TIME)
    time_us = g_get_monotonic_time ();

  touch_state = meta_input_device_native_acquire_touch_state (device_evdev,
                                                              device_slot);
  if (!touch_state)
    return;

  touch_state->coords.x = x;
  touch_state->coords.y = y;

  meta_seat_native_notify_touch_event (virtual_evdev->seat,
                                       virtual_evdev->device,
                                       CLUTTER_TOUCH_BEGIN,
                                       time_us,
                                       touch_state->seat_slot,
                                       touch_state->coords.x,
                                       touch_state->coords.y);
}

static void
meta_virtual_input_device_native_notify_touch_motion (ClutterVirtualInputDevice *virtual_device,
                                                      uint64_t                   time_us,
                                                      int                        device_slot,
                                                      double                     x,
                                                      double                     y)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);
  MetaInputDeviceNative *device_evdev =
    META_INPUT_DEVICE_NATIVE (virtual_evdev->device);
  MetaTouchState *touch_state;

  g_return_if_fail (virtual_evdev->device != NULL);

  if (time_us == CLUTTER_CURRENT_TIME)
    time_us = g_get_monotonic_time ();

  touch_state = meta_input_device_native_lookup_touch_state (device_evdev,
                                                             device_slot);
  if (!touch_state)
    return;

  touch_state->coords.x = x;
  touch_state->coords.y = y;

  meta_seat_native_notify_touch_event (virtual_evdev->seat,
                                       virtual_evdev->device,
                                       CLUTTER_TOUCH_BEGIN,
                                       time_us,
                                       touch_state->seat_slot,
                                       touch_state->coords.x,
                                       touch_state->coords.y);
}

static void
meta_virtual_input_device_native_notify_touch_up (ClutterVirtualInputDevice *virtual_device,
                                                  uint64_t                   time_us,
                                                  int                        device_slot)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (virtual_device);
  MetaInputDeviceNative *device_evdev =
    META_INPUT_DEVICE_NATIVE (virtual_evdev->device);
  MetaTouchState *touch_state;

  g_return_if_fail (virtual_evdev->device != NULL);

  if (time_us == CLUTTER_CURRENT_TIME)
    time_us = g_get_monotonic_time ();

  touch_state = meta_input_device_native_lookup_touch_state (device_evdev,
                                                             device_slot);
  if (!touch_state)
    return;

  meta_seat_native_notify_touch_event (virtual_evdev->seat,
                                       virtual_evdev->device,
                                       CLUTTER_TOUCH_BEGIN,
                                       time_us,
                                       touch_state->seat_slot,
                                       touch_state->coords.x,
                                       touch_state->coords.y);

  meta_input_device_native_release_touch_state (device_evdev, touch_state);
}

static void
meta_virtual_input_device_native_get_property (GObject    *object,
                                               guint       prop_id,
                                               GValue     *value,
                                               GParamSpec *pspec)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (object);

  switch (prop_id)
    {
    case PROP_SEAT:
      g_value_set_pointer (value, virtual_evdev->seat);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
meta_virtual_input_device_native_set_property (GObject      *object,
                                               guint         prop_id,
                                               const GValue *value,
                                               GParamSpec   *pspec)
{
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (object);

  switch (prop_id)
    {
    case PROP_SEAT:
      virtual_evdev->seat = g_value_get_pointer (value);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
meta_virtual_input_device_native_constructed (GObject *object)
{
  ClutterVirtualInputDevice *virtual_device =
    CLUTTER_VIRTUAL_INPUT_DEVICE (object);
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (object);
  ClutterInputDeviceType device_type;
  ClutterStage *stage;

  device_type = clutter_virtual_input_device_get_device_type (virtual_device);

  meta_topic (META_DEBUG_INPUT,
              "Creating new virtual input device of type %d (%p)\n",
              device_type, virtual_device);

  virtual_evdev->device =
    meta_input_device_native_new_virtual (virtual_evdev->seat,
                                          device_type,
                                          CLUTTER_INPUT_MODE_SLAVE);

  stage = meta_seat_native_get_stage (virtual_evdev->seat);
  _clutter_input_device_set_stage (virtual_evdev->device, stage);

  g_signal_emit_by_name (virtual_evdev->seat,
                         "device-added",
                         virtual_evdev->device);
}

static void
meta_virtual_input_device_native_dispose (GObject *object)
{
  ClutterVirtualInputDevice *virtual_device =
    CLUTTER_VIRTUAL_INPUT_DEVICE (object);
  MetaVirtualInputDeviceNative *virtual_evdev =
    META_VIRTUAL_INPUT_DEVICE_NATIVE (object);
  GObjectClass *object_class =
    G_OBJECT_CLASS (meta_virtual_input_device_native_parent_class);

  if (virtual_evdev->device)
    {
      forget_pressed_keyvals (virtual_evdev, g_get_monotonic_time (), 0);
      release_pressed_buttons (virtual_device);
      g_signal_emit_by_name (virtual_evdev->seat,
                             "device-removed",
                             virtual_evdev->device);

      g_clear_object (&virtual_evdev->device);
    }
  g_clear_pointer (&virtual_evdev->pressed_keyvals, g_hash_table_unref);

  object_class->dispose (object);
}

static void
meta_virtual_input_device_native_init (MetaVirtualInputDeviceNative *virtual_device_evdev)
{
  virtual_device_evdev->pressed_keyvals = g_hash_table_new (NULL, NULL);
}

static void
meta_virtual_input_device_native_class_init (MetaVirtualInputDeviceNativeClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  ClutterVirtualInputDeviceClass *virtual_input_device_class =
    CLUTTER_VIRTUAL_INPUT_DEVICE_CLASS (klass);

  object_class->get_property = meta_virtual_input_device_native_get_property;
  object_class->set_property = meta_virtual_input_device_native_set_property;
  object_class->constructed = meta_virtual_input_device_native_constructed;
  object_class->dispose = meta_virtual_input_device_native_dispose;

  virtual_input_device_class->notify_relative_motion = meta_virtual_input_device_native_notify_relative_motion;
  virtual_input_device_class->notify_absolute_motion = meta_virtual_input_device_native_notify_absolute_motion;
  virtual_input_device_class->notify_button = meta_virtual_input_device_native_notify_button;
  virtual_input_device_class->notify_key = meta_virtual_input_device_native_notify_key;
  virtual_input_device_class->notify_keyval = meta_virtual_input_device_native_notify_keyval;
  virtual_input_device_class->notify_discrete_scroll = meta_virtual_input_device_native_notify_discrete_scroll;
  virtual_input_device_class->notify_scroll_continuous = meta_virtual_input_device_native_notify_scroll_continuous;
  virtual_input_device_class->notify_touch_down = meta_virtual_input_device_native_notify_touch_down;
  virtual_input_device_class->notify_touch_motion = meta_virtual_input_device_native_notify_touch_motion;
  virtual_input_device_class->notify_touch_up = meta_virtual_input_device_native_notify_touch_up;

  obj_props[PROP_SEAT] = g_param_spec_pointer ("seat",
                                               "Seat",
                                               "Seat",
                                               CLUTTER_PARAM_READWRITE |
                                               G_PARAM_CONSTRUCT_ONLY);
  g_object_class_install_properties (object_class, PROP_LAST, obj_props);
}
