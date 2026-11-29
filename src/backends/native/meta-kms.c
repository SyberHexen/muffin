/*
 * Copyright (C) 2018 Red Hat
 * Copyright 2020 DisplayLink (UK) Ltd.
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

#include "backends/native/meta-kms-private.h"

#include "backends/native/meta-backend-native.h"
#include "backends/native/meta-kms-device-private.h"
#include "backends/native/meta-kms-impl.h"
#include "backends/native/meta-kms-impl-simple.h"
#include "backends/native/meta-kms-update-private.h"
#include "backends/native/meta-udev.h"
#include "cogl/cogl.h"

#include <gio/gio.h>

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "backends/native/meta-kms-crtc.h"
#include "backends/native/meta-kms-impl-device.h"

/**
 * SECTION:kms
 * @short description: KMS abstraction
 * @title: KMS abstraction
 *
 * The KMS abstraction consists of various building blocks for helping out with
 * interacting with the various drm API's, enabling users to use a
 * transactional API, aiming to hide all interaction with the underlying APIs.
 *
 * The subsystem defines two separate contexts, the "main" context, and the
 * "impl" context. The main context is the context of which muffin as a whole
 * runs in. It uses the main GLib main loop and main context and always runs in
 * the main thread.
 *
 * The impl context is where all underlying API is being executed. It runs in
 * a thread of its own, at real-time priority when that's allowed, so that
 * page flips are handled and committed in time whatever the main thread is
 * busy with (MUFFIN_DEBUG_KMS_THREAD=0 runs it in the main thread). The main
 * context hands it tasks and waits for them (meta_kms_run_impl_task_sync()),
 * and it hands the main context callbacks (meta_kms_queue_callback()). KMS
 * object state the main context reads is only changed in tasks it waits for.
 *
 * The public facing MetaKms API is always assumed to be executed from the main
 * context.
 *
 * The KMS abstraction consists of the following public components:
 *
 * #MetaKms:
 *
 * Main entry point; used by the native backend to create devices, post updates
 * etc.
 *
 * #MetaKmsDevice:
 *
 * A device (usually /dev/dri/cardN, where N being a number). Used to get KMS
 * objects, such as connectors, CRTCs, planes, as well as basic meta data such
 * as device path etc.
 *
 * #MetaKmsCrtc:
 *
 * Represents a CRTC. It manages a representation of the current CRTC state,
 * including current mode, coordinates, possible clones.
 *
 * #MetaKmsConnector:
 *
 * Represents a connector, e.g. a display port connection. It also manages a
 * representation of the current state, including meta data such as physical
 * dimension of the connected, available modes, EDID, tile info etc. It also
 * contains helper functions for configuration, as well as methods for adding
 * configuration to a transaction (See #MetaKmsUpdate).
 *
 * #MetaKmsPlane:
 *
 * Represents a hardware plane. A plane is used to define the content of what
 * should be presented on a CRTC. Planes can either be primary planes, used as
 * a backdrop for CRTCs, overlay planes, and cursor planes.
 *
 * #MetaKmsUpdate:
 *
 * A KMS transaction object, meant to be processed potentially atomically when
 * posted. An update consists of plane assignments, mode sets and KMS object
 * property entries. The user adds updates to the object, and then posts it via
 * MetaKms. It will then be processed by the MetaKms backend (See
 * #MetaKmsImpl), potentially atomically.
 *
 *
 * There are also these private objects, without public facing API:
 *
 * #MetaKmsImpl:
 *
 * The KMS backend implementation, running in the impl context. #MetaKmsImpl
 * itself is an abstract object, with potentially multiple implementations.
 * Currently only #MetaKmsImplSimple exists.
 *
 * #MetaKmsImplSimple:
 *
 * A KMS backend implementation using the non-atomic drmMode* API. While it's
 * interacted with using the transactional API, the #MetaKmsUpdate is processed
 * non-atomically.
 *
 * #MetaKmsImplDevice:
 *
 * An object linked to a #MetaKmsDevice, but where it is executed in the impl
 * context. It takes care of the updating of the various KMS object (CRTC,
 * connector, ..) states.
 *
 * #MetaKmsPageFlip:
 *
 * A object representing a page flip. It's created when a page flip is queued,
 * and contains information necessary to provide feedback to the one requesting
 * the page flip.
 *
 */

enum
{
  RESOURCES_CHANGED,

  N_SIGNALS
};

static int signals[N_SIGNALS];

typedef struct _MetaKmsCallbackData
{
  MetaKmsCallback callback;
  gpointer user_data;
  GDestroyNotify user_data_destroy;
} MetaKmsCallbackData;

typedef struct _MetaKmsSimpleImplSource
{
  GSource source;
  MetaKms *kms;
} MetaKmsSimpleImplSource;

typedef struct _MetaKmsFdImplSource
{
  GSource source;

  gpointer fd_tag;
  MetaKms *kms;

  MetaKmsImplTaskFunc dispatch;
  gpointer user_data;
} MetaKmsFdImplSource;

struct _MetaKms
{
  GObject parent;

  MetaBackend *backend;

  gulong hotplug_handler_id;
  gulong removed_handler_id;

  MetaKmsImpl *impl;
  gboolean in_impl_task;
  gboolean waiting_for_impl_task;

  /* The impl context's thread; NULL when it runs in the main thread */
  GThread *impl_thread;
  GMainContext *impl_context;
  GMainLoop *impl_loop;
  GMutex task_mutex;
  GCond task_cond;

  /* Real-time scheduling of the impl thread, through RealtimeKit; left off
   * while something in it may take long without sleeping */
  GDBusConnection *rtkit_bus;
  uint32_t realtime_priority;
  int realtime_inhibitors;
  /* Asking again while RealtimeKit is busy (system sleep) */
  GSource *realtime_retry_source;
  int realtime_retries;

  GList *devices;

  gboolean last_frames_kept;

  MetaKmsUpdate *pending_update;

  /* Queued in the impl context, called in the main one */
  GMutex callbacks_mutex;
  GCond callbacks_cond;
  GList *pending_callbacks;
  guint callback_source_id;
};

G_DEFINE_TYPE (MetaKms, meta_kms, G_TYPE_OBJECT)

MetaKmsUpdate *
meta_kms_ensure_pending_update (MetaKms *kms)
{
  if (!kms->pending_update)
    kms->pending_update = meta_kms_update_new ();

  return meta_kms_get_pending_update (kms);
}

MetaKmsUpdate *
meta_kms_get_pending_update (MetaKms *kms)
{
  return kms->pending_update;
}

static void
meta_kms_predict_states_in_impl (MetaKms       *kms,
                                 MetaKmsUpdate *update)
{
  meta_assert_in_kms_impl (kms);

  g_list_foreach (kms->devices,
                  (GFunc) meta_kms_device_predict_states_in_impl,
                  update);
}

static gpointer
meta_kms_process_update_in_impl (MetaKmsImpl  *impl,
                                 gpointer      user_data,
                                 GError      **error)
{
  g_autoptr (MetaKmsUpdate) update = user_data;
  MetaKms *kms = meta_kms_impl_get_kms (impl);
  MetaKmsFeedback *feedback;
  gboolean sets_modes;

  /* A mode set (or a connector property, committed with one) can take the
   * drivers longer than a real-time thread may run without sleeping */
  sets_modes = meta_kms_update_get_mode_sets (update) ||
               meta_kms_update_get_connector_properties (update);
  if (sets_modes)
    meta_kms_inhibit_realtime_in_impl (kms);

  feedback = meta_kms_impl_process_update (impl, update);
  meta_kms_predict_states_in_impl (kms, update);

  if (sets_modes)
    meta_kms_uninhibit_realtime_in_impl (kms);

  return feedback;
}

static MetaKmsFeedback *
meta_kms_post_update_sync (MetaKms       *kms,
                           MetaKmsUpdate *update)
{
  meta_kms_update_seal (update);

  COGL_TRACE_BEGIN_SCOPED (MetaKmsPostUpdateSync,
                           "KMS (post update)");

  return meta_kms_run_impl_task_sync (kms,
                                      meta_kms_process_update_in_impl,
                                      update,
                                      NULL);
}

MetaKmsFeedback *
meta_kms_post_pending_update_sync (MetaKms *kms)
{
  return meta_kms_post_update_sync (kms,
                                    g_steal_pointer (&kms->pending_update));
}

static gpointer
meta_kms_discard_pending_page_flips_in_impl (MetaKmsImpl  *impl,
                                             gpointer      user_data,
                                             GError      **error)
{
  meta_kms_impl_discard_pending_page_flips (impl);
  return GINT_TO_POINTER (TRUE);
}

void
meta_kms_discard_pending_page_flips (MetaKms *kms)
{
  meta_kms_run_impl_task_sync (kms,
                               meta_kms_discard_pending_page_flips_in_impl,
                               NULL,
                               NULL);
}

static void
meta_kms_callback_data_free (MetaKmsCallbackData *callback_data)
{
  if (callback_data->user_data_destroy)
    callback_data->user_data_destroy (callback_data->user_data);
  g_slice_free (MetaKmsCallbackData, callback_data);
}

/* Calls the callbacks queued so far; @source_done when called by their
 * source, otherwise it's removed (until the next one is queued) */
static int
flush_callbacks (MetaKms  *kms,
                 gboolean  source_done)
{
  GList *callbacks, *l;
  int callback_count = 0;

  meta_assert_not_in_kms_impl (kms);

  g_mutex_lock (&kms->callbacks_mutex);
  callbacks = g_steal_pointer (&kms->pending_callbacks);
  if (source_done)
    kms->callback_source_id = 0;
  else
    g_clear_handle_id (&kms->callback_source_id, g_source_remove);
  g_mutex_unlock (&kms->callbacks_mutex);

  for (l = callbacks; l; l = l->next)
    {
      MetaKmsCallbackData *callback_data = l->data;

      callback_data->callback (kms, callback_data->user_data);
      meta_kms_callback_data_free (callback_data);
      callback_count++;
    }

  g_list_free (callbacks);

  return callback_count;
}

static gboolean
callback_idle (gpointer user_data)
{
  MetaKms *kms = user_data;

  flush_callbacks (kms, TRUE);

  return G_SOURCE_REMOVE;
}

void
meta_kms_queue_callback (MetaKms         *kms,
                         MetaKmsCallback  callback,
                         gpointer         user_data,
                         GDestroyNotify   user_data_destroy)
{
  MetaKmsCallbackData *callback_data;

  callback_data = g_slice_new0 (MetaKmsCallbackData);
  *callback_data = (MetaKmsCallbackData) {
    .callback = callback,
    .user_data = user_data,
    .user_data_destroy = user_data_destroy,
  };
  g_mutex_lock (&kms->callbacks_mutex);
  kms->pending_callbacks = g_list_append (kms->pending_callbacks,
                                          callback_data);
  /* In the main context, from either thread */
  if (!kms->callback_source_id)
    kms->callback_source_id = g_idle_add (callback_idle, kms);
  g_cond_broadcast (&kms->callbacks_cond);
  g_mutex_unlock (&kms->callbacks_mutex);
}

gboolean
meta_kms_has_impl_thread (MetaKms *kms)
{
  return kms->impl_thread != NULL;
}

/* Waits up to @timeout_us for the impl thread to queue a callback (a page
 * flip handled, say); TRUE if there is one */
gboolean
meta_kms_wait_for_callbacks (MetaKms *kms,
                             int64_t  timeout_us)
{
  int64_t end_time = g_get_monotonic_time () + timeout_us;
  gboolean queued;

  meta_assert_not_in_kms_impl (kms);

  g_mutex_lock (&kms->callbacks_mutex);
  while (!kms->pending_callbacks &&
         g_cond_wait_until (&kms->callbacks_cond, &kms->callbacks_mutex,
                            end_time))
    ;
  queued = kms->pending_callbacks != NULL;
  g_mutex_unlock (&kms->callbacks_mutex);

  return queued;
}

int
meta_kms_flush_callbacks (MetaKms *kms)
{
  return flush_callbacks (kms, FALSE);
}

typedef struct _MetaKmsImplTask
{
  MetaKms *kms;
  MetaKmsImplTaskFunc func;
  gpointer user_data;
  GError **error;

  gpointer ret;
  gboolean done;
} MetaKmsImplTask;

static gboolean
run_impl_task_in_thread (gpointer user_data)
{
  MetaKmsImplTask *task = user_data;
  MetaKms *kms = task->kms;
  gpointer ret;

  ret = task->func (kms->impl, task->user_data, task->error);

  g_mutex_lock (&kms->task_mutex);
  task->ret = ret;
  task->done = TRUE;
  g_cond_broadcast (&kms->task_cond);
  g_mutex_unlock (&kms->task_mutex);

  return G_SOURCE_REMOVE;
}

gpointer
meta_kms_run_impl_task_sync (MetaKms              *kms,
                             MetaKmsImplTaskFunc   func,
                             gpointer              user_data,
                             GError              **error)
{
  gpointer ret;

  if (kms->impl_thread)
    {
      MetaKmsImplTask task = {
        .kms = kms,
        .func = func,
        .user_data = user_data,
        .error = error,
      };
      GSource *source;

      /* A task of a task */
      if (g_thread_self () == kms->impl_thread)
        return func (kms->impl, user_data, error);

      kms->waiting_for_impl_task = TRUE;

      source = g_idle_source_new ();
      g_source_set_priority (source, G_PRIORITY_HIGH);
      g_source_set_callback (source, run_impl_task_in_thread, &task, NULL);
      g_source_attach (source, kms->impl_context);
      g_source_unref (source);

      g_mutex_lock (&kms->task_mutex);
      while (!task.done)
        g_cond_wait (&kms->task_cond, &kms->task_mutex);
      g_mutex_unlock (&kms->task_mutex);

      kms->waiting_for_impl_task = FALSE;

      return task.ret;
    }

  kms->in_impl_task = TRUE;
  kms->waiting_for_impl_task = TRUE;
  ret = func (kms->impl, user_data, error);
  kms->waiting_for_impl_task = FALSE;
  kms->in_impl_task = FALSE;

  return ret;
}

/* The devices' file descriptors, kept by keep_last_frames_in_impl () */
static int device_fds[8];
static unsigned int n_device_fds;

static gpointer
keep_last_frames_in_impl (MetaKmsImpl  *impl,
                          gpointer      user_data,
                          GError      **error)
{
  MetaKms *kms = user_data;
  GList *l;

  for (l = kms->devices; l; l = l->next)
    {
      MetaKmsDevice *device = l->data;
      int fd = meta_kms_impl_device_get_fd (meta_kms_device_get_impl_device (device));
      GList *k;

      if (fd < 0)
        continue;

      /* For keep_devices_open_after_exit (), outside the impl task */
      if (n_device_fds < G_N_ELEMENTS (device_fds))
        device_fds[n_device_fds++] = fd;

      for (k = meta_kms_device_get_crtcs (device); k; k = k->next)
        {
          MetaKmsCrtc *crtc = k->data;
          drmModeCrtc *drm_crtc;

          drm_crtc = drmModeGetCrtc (fd, meta_kms_crtc_get_id (crtc));
          if (!drm_crtc)
            continue;

#ifdef HAVE_DRM_MODE_CLOSE_FB
          if (drm_crtc->buffer_id)
            {
              int ret = drmModeCloseFB (fd, drm_crtc->buffer_id);

              if (ret == 0)
                {
                  g_message ("Leaving the last frame of CRTC %u on %s up",
                             drm_crtc->crtc_id, meta_kms_device_get_path (device));
                }
              else if (ret != -EINVAL && ret != -ENOTTY && ret != -ENOENT)
                {
                  g_warning ("Could not leave the last frame of CRTC %u up: %s",
                             drm_crtc->crtc_id, g_strerror (-ret));
                }
            }
#else
          /* libdrm before 2.4.119 has no drmModeCloseFB (): the displays
           * go dark when the devices close, as they did */
#endif

          drmModeFreeCrtc (drm_crtc);
        }
    }

  return GINT_TO_POINTER (TRUE);
}

/**
 * meta_kms_prepare_shutdown:
 *
 * Leaves what the displays show up when Muffin exits.  Closing the devices
 * would otherwise remove the framebuffers being scanned out, which turns
 * those displays off until the next display server (the display manager's
 * login window, or the next session) lights them again: a TV then loses
 * the signal and re-syncs.  With the framebuffers closed (Linux 6.8 and
 * later), the kernel keeps showing them until the next display server
 * replaces them, as display servers hand over to each other.
 *
 * Nothing may be drawn after this.
 */
/* How long the devices stay open after Muffin has exited */
#define KEEP_DEVICES_OPEN_S 3

/*
 * The frames left up stay on screen only while the devices stay open: when a
 * device's last user closes it, the kernel puts its console framebuffer back
 * up (drm_client_dev_restore ()), black, until the next display server (the
 * login screen, or the session after it) takes the device and draws, a
 * second or so later. The session's other users of the devices (Xwayland,
 * applications) are mostly gone by then, so keep them open a moment longer
 * from a child process, which holds nothing else and ignores the signals the
 * session's processes are stopped with. It is no master of the devices: the
 * session's master status goes when logind drops it, on the same files.
 */
static void
keep_devices_open_after_exit (MetaKms *kms)
{
  struct sigaction ignore = { 0 };
  long max_fd;
  int fd;
  unsigned int i;

  if (n_device_fds == 0 || fork () != 0)
    return;

  /* The child: only async-signal-safe calls from here on */
  ignore.sa_handler = SIG_IGN;
  sigaction (SIGTERM, &ignore, NULL);
  sigaction (SIGHUP, &ignore, NULL);
  sigaction (SIGINT, &ignore, NULL);

  max_fd = sysconf (_SC_OPEN_MAX);
  if (max_fd < 0 || max_fd > 65536)
    max_fd = 65536;

  for (fd = 0; fd < max_fd; fd++)
    {
      gboolean keep = FALSE;

      for (i = 0; i < n_device_fds; i++)
        keep = keep || fd == device_fds[i];

      if (!keep)
        close (fd);
    }

  sleep (KEEP_DEVICES_OPEN_S);
  _exit (0);
}

void
meta_kms_prepare_shutdown (MetaKms *kms)
{
  if (kms->last_frames_kept)
    return;

  kms->last_frames_kept = TRUE;
  meta_kms_run_impl_task_sync (kms, keep_last_frames_in_impl, kms, NULL);
  keep_devices_open_after_exit (kms);
}

/* However Muffin exits: it also exits right away (exit ()) when it loses
 * Xwayland, which at logout is stopped with the rest of the session */
static MetaKms *exiting_kms;

static void
keep_last_frames_at_exit (void)
{
  if (exiting_kms)
    meta_kms_prepare_shutdown (exiting_kms);
}

static gboolean
simple_impl_source_dispatch (GSource     *source,
                             GSourceFunc  callback,
                             gpointer     user_data)
{
  MetaKmsSimpleImplSource *simple_impl_source =
    (MetaKmsSimpleImplSource *) source;
  MetaKms *kms = simple_impl_source->kms;
  gboolean ret;

  kms->in_impl_task = TRUE;
  ret = callback (user_data);
  kms->in_impl_task = FALSE;

  return ret;
}

static GSourceFuncs simple_impl_source_funcs = {
  .dispatch = simple_impl_source_dispatch,
};

GSource *
meta_kms_add_source_in_impl (MetaKms        *kms,
                             GSourceFunc     func,
                             gpointer        user_data,
                             GDestroyNotify  user_data_destroy)
{
  GSource *source;
  MetaKmsSimpleImplSource *simple_impl_source;

  meta_assert_in_kms_impl (kms);

  source = g_source_new (&simple_impl_source_funcs,
                         sizeof (MetaKmsSimpleImplSource));
  simple_impl_source = (MetaKmsSimpleImplSource *) source;
  simple_impl_source->kms = kms;

  g_source_set_callback (source, func, user_data, user_data_destroy);
  g_source_set_ready_time (source, 0);
  g_source_attach (source, g_main_context_get_thread_default ());

  return source;
}

static gboolean
meta_kms_fd_impl_source_check (GSource *source)
{
  MetaKmsFdImplSource *fd_impl_source = (MetaKmsFdImplSource *) source;

  return g_source_query_unix_fd (source, fd_impl_source->fd_tag) & G_IO_IN;
}

static gboolean
meta_kms_fd_impl_source_dispatch (GSource     *source,
                                  GSourceFunc  callback,
                                  gpointer     user_data)
{
  MetaKmsFdImplSource *fd_impl_source = (MetaKmsFdImplSource *) source;
  MetaKms *kms = fd_impl_source->kms;
  gpointer ret;
  GError *error = NULL;

  kms->in_impl_task = TRUE;
  ret = fd_impl_source->dispatch (kms->impl,
                                  fd_impl_source->user_data,
                                  &error);
  kms->in_impl_task = FALSE;

  if (!GPOINTER_TO_INT (ret))
    {
      g_warning ("Failed to dispatch fd source: %s", error->message);
      g_error_free (error);
    }

  return G_SOURCE_CONTINUE;
}

static GSourceFuncs fd_impl_source_funcs = {
  NULL,
  meta_kms_fd_impl_source_check,
  meta_kms_fd_impl_source_dispatch
};

GSource *
meta_kms_register_fd_in_impl (MetaKms             *kms,
                              int                  fd,
                              MetaKmsImplTaskFunc  dispatch,
                              gpointer             user_data)
{
  GSource *source;
  MetaKmsFdImplSource *fd_impl_source;

  meta_assert_in_kms_impl (kms);

  source = g_source_new (&fd_impl_source_funcs, sizeof (MetaKmsFdImplSource));
  fd_impl_source = (MetaKmsFdImplSource *) source;
  fd_impl_source->dispatch = dispatch;
  fd_impl_source->user_data = user_data;
  fd_impl_source->kms = kms;
  fd_impl_source->fd_tag = g_source_add_unix_fd (source, fd,
                                                 G_IO_IN | G_IO_ERR);

  g_source_attach (source, g_main_context_get_thread_default ());

  return source;
}

gboolean
meta_kms_in_impl_task (MetaKms *kms)
{
  if (kms->impl_thread)
    return g_thread_self () == kms->impl_thread;

  return kms->in_impl_task;
}

gboolean
meta_kms_is_waiting_for_impl_task (MetaKms *kms)
{
  return kms->waiting_for_impl_task;
}

static MetaKmsResourceChanges
meta_kms_update_states_in_impl (MetaKms *kms)
{
  MetaKmsResourceChanges changes = META_KMS_RESOURCE_CHANGE_NONE;
  GList *l;

  COGL_TRACE_BEGIN_SCOPED (MetaKmsUpdateStates,
                           "KMS (update states)");

  meta_assert_in_kms_impl (kms);

  /* Probing connectors (reading EDIDs) can take long */
  meta_kms_inhibit_realtime_in_impl (kms);

  for (l = kms->devices; l; l = l->next)
    changes |= meta_kms_device_update_states_in_impl (l->data);

  meta_kms_uninhibit_realtime_in_impl (kms);

  return changes;
}

static gpointer
update_states_in_impl (MetaKmsImpl  *impl,
                       gpointer      user_data,
                       GError      **error)
{
  MetaKms *kms = meta_kms_impl_get_kms (impl);

  return GINT_TO_POINTER (meta_kms_update_states_in_impl (kms));
}

static MetaKmsResourceChanges
meta_kms_update_states_sync (MetaKms *kms)
{
  gpointer ret;

  ret = meta_kms_run_impl_task_sync (kms, update_states_in_impl, NULL, NULL);
  return GPOINTER_TO_INT (ret);
}

/* Main context: the outputs are read again (see
 * meta_kms_connector_hdr_signal_refused ()) */
void
meta_kms_emit_resources_changed (MetaKms *kms)
{
  g_signal_emit (kms, signals[RESOURCES_CHANGED], 0);
}

static void
handle_hotplug_event (MetaKms *kms)
{
  if (meta_kms_update_states_sync (kms) == META_KMS_RESOURCE_CHANGE_NONE)
    {
      meta_topic (META_DEBUG_KMS, "Ignoring hotplug event: no resource changes\n");
      return;
    }

  g_signal_emit (kms, signals[RESOURCES_CHANGED], 0);
}

static void
on_udev_hotplug (MetaUdev *udev,
                 MetaKms  *kms)
{
  handle_hotplug_event (kms);
}

static void
on_udev_device_removed (MetaUdev    *udev,
                        GUdevDevice *device,
                        MetaKms     *kms)
{
  handle_hotplug_event (kms);
}

MetaBackend *
meta_kms_get_backend (MetaKms *kms)
{
  return kms->backend;
}

static gpointer
notify_device_created_in_impl (MetaKmsImpl  *impl,
                               gpointer      user_data,
                               GError      **error)
{
  MetaKmsDevice *device = user_data;

  meta_kms_impl_notify_device_created (impl, device);

  return GINT_TO_POINTER (TRUE);
}

MetaKmsDevice *
meta_kms_create_device (MetaKms            *kms,
                        const char         *path,
                        MetaKmsDeviceFlag   flags,
                        GError            **error)
{
  MetaKmsDevice *device;

  device = meta_kms_device_new (kms, path, flags, error);
  if (!device)
    return NULL;

  meta_kms_run_impl_task_sync (kms, notify_device_created_in_impl,
                               device, NULL);

  kms->devices = g_list_append (kms->devices, device);

  return device;
}

static gboolean
get_rtkit_property (GDBusConnection  *bus,
                    const char       *name,
                    GVariant        **value)
{
  g_autoptr (GVariant) reply = NULL;

  reply = g_dbus_connection_call_sync (bus,
                                       "org.freedesktop.RealtimeKit1",
                                       "/org/freedesktop/RealtimeKit1",
                                       "org.freedesktop.DBus.Properties",
                                       "Get",
                                       g_variant_new ("(ss)",
                                                      "org.freedesktop.RealtimeKit1",
                                                      name),
                                       G_VARIANT_TYPE ("(v)"),
                                       G_DBUS_CALL_FLAGS_NONE,
                                       -1, NULL, NULL);
  if (!reply)
    return FALSE;

  g_variant_get (reply, "(v)", value);
  return TRUE;
}

/* The impl thread, for the CPU time limit's signal handler */
static pid_t realtime_thread_tid;
static volatile sig_atomic_t realtime_thread_stalled;

/* The impl thread ran past the soft limit of real-time CPU time without
 * sleeping: it stalls, or something takes the drivers far longer than it
 * should. Take it off real-time scheduling before the hard limit has the
 * kernel kill Muffin. (Async-signal-safe.) */
static void
on_cpu_time_limit (int signum)
{
  struct sched_param param = { 0 };

  /* RealtimeKit sets SCHED_RESET_ON_FORK, which the thread may not clear */
  if (realtime_thread_tid > 0)
    syscall (SYS_sched_setscheduler, realtime_thread_tid,
             SCHED_OTHER | SCHED_RESET_ON_FORK, &param);
  realtime_thread_stalled = 1;
}

static gboolean
request_realtime (MetaKms  *kms,
                  GError  **error)
{
  g_autoptr (GVariant) reply = NULL;

  reply = g_dbus_connection_call_sync (kms->rtkit_bus,
                                       "org.freedesktop.RealtimeKit1",
                                       "/org/freedesktop/RealtimeKit1",
                                       "org.freedesktop.RealtimeKit1",
                                       "MakeThreadRealtime",
                                       g_variant_new ("(tu)",
                                                      (guint64) realtime_thread_tid,
                                                      kms->realtime_priority),
                                       NULL,
                                       G_DBUS_CALL_FLAGS_NONE,
                                       -1, NULL, error);
  return reply != NULL;
}

#define REALTIME_RETRY_INTERVAL_MS 1000
#define REALTIME_MAX_RETRIES 10

static void handle_realtime_refused (MetaKms      *kms,
                                     const GError *error);

/* RealtimeKit refuses requests while the system goes to sleep or wakes up
 * (it takes real-time scheduling away from all threads, and gives it back
 * to the ones it knows): that is no lasting refusal */
static gboolean
is_realtime_busy (const GError *error)
{
  return error && strstr (error->message, "Device or resource busy") != NULL;
}

static gboolean
retry_realtime (gpointer user_data)
{
  MetaKms *kms = user_data;
  g_autoptr (GError) error = NULL;

  /* The end of the inhibition asks again */
  if (!kms->rtkit_bus || kms->realtime_inhibitors > 0)
    goto done;

  if (request_realtime (kms, &error))
    goto done;

  if (is_realtime_busy (error) && ++kms->realtime_retries < REALTIME_MAX_RETRIES)
    return G_SOURCE_CONTINUE;

  g_warning ("KMS thread lost its real-time priority: %s", error->message);

done:
  g_clear_pointer (&kms->realtime_retry_source, g_source_unref);
  return G_SOURCE_REMOVE;
}

static void
handle_realtime_refused (MetaKms      *kms,
                         const GError *error)
{
  if (!is_realtime_busy (error))
    {
      g_warning ("KMS thread lost its real-time priority: %s", error->message);
      return;
    }

  if (kms->realtime_retry_source)
    return;

  kms->realtime_retries = 0;
  kms->realtime_retry_source = g_timeout_source_new (REALTIME_RETRY_INTERVAL_MS);
  g_source_set_callback (kms->realtime_retry_source, retry_realtime, kms, NULL);
  g_source_attach (kms->realtime_retry_source, g_main_context_get_thread_default ());
}

/**
 * meta_kms_inhibit_realtime_in_impl:
 *
 * Takes the impl thread off real-time scheduling until
 * meta_kms_uninhibit_realtime_in_impl(), around work that may take long
 * without sleeping (a mode set): a real-time thread doing that for longer
 * than RealtimeKit's limit gets Muffin killed.
 */
void
meta_kms_inhibit_realtime_in_impl (MetaKms *kms)
{
  struct sched_param param = { 0 };

  meta_assert_in_kms_impl (kms);

  if (!kms->rtkit_bus || kms->realtime_inhibitors++ > 0)
    return;

  /* RealtimeKit sets SCHED_RESET_ON_FORK, which the thread may not clear */
  if (sched_setscheduler (0, SCHED_OTHER | SCHED_RESET_ON_FORK, &param) != 0)
    g_warning ("KMS thread can't leave real-time scheduling: %s",
               g_strerror (errno));
}

void
meta_kms_uninhibit_realtime_in_impl (MetaKms *kms)
{
  g_autoptr (GError) error = NULL;

  meta_assert_in_kms_impl (kms);

  if (!kms->rtkit_bus)
    return;

  g_return_if_fail (kms->realtime_inhibitors > 0);
  if (--kms->realtime_inhibitors > 0)
    return;

  if (realtime_thread_stalled)
    {
      g_warning ("KMS thread stalled: no real-time priority from now on");
      g_clear_object (&kms->rtkit_bus);
      return;
    }

  if (!request_realtime (kms, &error))
    handle_realtime_refused (kms, error);
}

/* Has RealtimeKit give the impl thread real-time scheduling (the highest
 * priority it allows), as the process may not set it itself */
static void
make_thread_realtime (MetaKms *kms)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GDBusConnection) bus = NULL;
  g_autoptr (GVariant) max_priority = NULL;
  g_autoptr (GVariant) max_rttime = NULL;
  struct sigaction action = { 0 };
  struct rlimit rlimit;
  int64_t rttime_max;

  bus = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
  if (!bus)
    {
      g_warning ("KMS thread stays at normal priority: %s", error->message);
      return;
    }

  if (!get_rtkit_property (bus, "MaxRealtimePriority", &max_priority) ||
      !get_rtkit_property (bus, "RTTimeUSecMax", &max_rttime) ||
      !g_variant_is_of_type (max_priority, G_VARIANT_TYPE_INT32) ||
      !g_variant_is_of_type (max_rttime, G_VARIANT_TYPE_INT64))
    {
      g_warning ("KMS thread stays at normal priority: no RealtimeKit");
      return;
    }

  /* RealtimeKit only serves processes limiting how long a real-time thread
   * may run without sleeping (the hard limit, at which the kernel kills the
   * process). The soft limit, at half of it, warns first (SIGXCPU): the
   * thread then goes off real-time scheduling. */
  rttime_max = g_variant_get_int64 (max_rttime);
  action.sa_handler = on_cpu_time_limit;
  sigemptyset (&action.sa_mask);
  action.sa_flags = SA_RESTART;
  if (sigaction (SIGXCPU, &action, NULL) != 0)
    {
      g_warning ("KMS thread stays at normal priority: %s",
                 g_strerror (errno));
      return;
    }

  rlimit.rlim_cur = rttime_max / 2;
  rlimit.rlim_max = rttime_max;
  if (setrlimit (RLIMIT_RTTIME, &rlimit) != 0)
    {
      g_warning ("KMS thread stays at normal priority: %s",
                 g_strerror (errno));
      return;
    }

  realtime_thread_tid = syscall (SYS_gettid);
  kms->rtkit_bus = g_steal_pointer (&bus);
  kms->realtime_priority = MAX (g_variant_get_int32 (max_priority), 1);

  if (!request_realtime (kms, &error))
    {
      g_warning ("KMS thread stays at normal priority: %s", error->message);
      g_clear_object (&kms->rtkit_bus);
      return;
    }

  g_message ("KMS thread runs at real-time priority %u",
             kms->realtime_priority);
}

/* Has RealtimeKit give the impl thread the highest priority it allows
 * without real-time scheduling (the lowest nice level). Unlike a real-time
 * thread, it can't get Muffin killed when the kernel keeps it busy for
 * long, as under heavy memory pressure; it is scheduled ahead of normal
 * processes all the same. */
static void
make_thread_high_priority (void)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GDBusConnection) bus = NULL;
  g_autoptr (GVariant) min_nice = NULL;
  g_autoptr (GVariant) reply = NULL;
  int32_t nice_level;

  bus = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
  if (!bus)
    {
      g_warning ("KMS thread stays at normal priority: %s", error->message);
      return;
    }

  if (!get_rtkit_property (bus, "MinNiceLevel", &min_nice) ||
      !g_variant_is_of_type (min_nice, G_VARIANT_TYPE_INT32))
    {
      g_warning ("KMS thread stays at normal priority: no RealtimeKit");
      return;
    }

  nice_level = g_variant_get_int32 (min_nice);
  if (nice_level >= 0)
    {
      g_warning ("KMS thread stays at normal priority: RealtimeKit allows "
                 "no higher priority");
      return;
    }

  reply = g_dbus_connection_call_sync (bus,
                                       "org.freedesktop.RealtimeKit1",
                                       "/org/freedesktop/RealtimeKit1",
                                       "org.freedesktop.RealtimeKit1",
                                       "MakeThreadHighPriority",
                                       g_variant_new ("(ti)",
                                                      (guint64) syscall (SYS_gettid),
                                                      nice_level),
                                       NULL,
                                       G_DBUS_CALL_FLAGS_NONE,
                                       -1, NULL, &error);
  if (!reply)
    {
      g_warning ("KMS thread stays at normal priority: %s", error->message);
      return;
    }

  g_message ("KMS thread runs at high priority (nice level %d)", nice_level);
}

/* High priority by default; MUFFIN_DEBUG_KMS_SCHEDULING_PRIORITY selects
 * "realtime" (for experiments: the kernel kills Muffin when a real-time
 * thread runs too long without sleeping) or "normal". */
static void
set_thread_scheduling (MetaKms *kms)
{
  const char *priority = g_getenv ("MUFFIN_DEBUG_KMS_SCHEDULING_PRIORITY");

  if (g_strcmp0 (priority, "realtime") == 0)
    make_thread_realtime (kms);
  else if (g_strcmp0 (priority, "normal") == 0)
    g_message ("KMS thread runs at normal priority");
  else
    make_thread_high_priority ();
}

static gpointer
impl_thread_func (gpointer user_data)
{
  MetaKms *kms = user_data;

  g_main_context_push_thread_default (kms->impl_context);

  set_thread_scheduling (kms);
  g_main_loop_run (kms->impl_loop);
  if (kms->realtime_retry_source)
    {
      g_source_destroy (kms->realtime_retry_source);
      g_clear_pointer (&kms->realtime_retry_source, g_source_unref);
    }
  g_clear_object (&kms->rtkit_bus);

  g_main_context_pop_thread_default (kms->impl_context);

  return NULL;
}

static void
start_impl_thread (MetaKms *kms)
{
  if (g_strcmp0 (g_getenv ("MUFFIN_DEBUG_KMS_THREAD"), "0") == 0)
    {
      g_message ("KMS runs in the main thread (MUFFIN_DEBUG_KMS_THREAD=0)");
      return;
    }

  kms->impl_context = g_main_context_new ();
  kms->impl_loop = g_main_loop_new (kms->impl_context, FALSE);
  kms->impl_thread = g_thread_new ("KMS thread", impl_thread_func, kms);
}

static void
stop_impl_thread (MetaKms *kms)
{
  if (!kms->impl_thread)
    return;

  g_main_loop_quit (kms->impl_loop);
  g_thread_join (g_steal_pointer (&kms->impl_thread));
  g_clear_pointer (&kms->impl_loop, g_main_loop_unref);
  g_clear_pointer (&kms->impl_context, g_main_context_unref);
}

MetaKms *
meta_kms_new (MetaBackend  *backend,
              GError      **error)
{
  MetaBackendNative *backend_native = META_BACKEND_NATIVE (backend);
  MetaUdev *udev = meta_backend_native_get_udev (backend_native);
  MetaKms *kms;

  kms = g_object_new (META_TYPE_KMS, NULL);
  kms->backend = backend;
  kms->impl = META_KMS_IMPL (meta_kms_impl_simple_new (kms, error));
  if (!kms->impl)
    {
      g_object_unref (kms);
      return NULL;
    }

  start_impl_thread (kms);

  kms->hotplug_handler_id =
    g_signal_connect (udev, "hotplug", G_CALLBACK (on_udev_hotplug), kms);
  kms->removed_handler_id =
    g_signal_connect (udev, "device-removed",
                      G_CALLBACK (on_udev_device_removed), kms);

  if (!exiting_kms)
    {
      exiting_kms = kms;
      atexit (keep_last_frames_at_exit);
    }

  return kms;
}

static void
meta_kms_finalize (GObject *object)
{
  MetaKms *kms = META_KMS (object);
  MetaBackendNative *backend_native = META_BACKEND_NATIVE (kms->backend);
  MetaUdev *udev = meta_backend_native_get_udev (backend_native);
  GList *l;

  if (exiting_kms == kms)
    exiting_kms = NULL;

  g_list_free_full (kms->devices, g_object_unref);

  stop_impl_thread (kms);

  for (l = kms->pending_callbacks; l; l = l->next)
    meta_kms_callback_data_free (l->data);
  g_list_free (kms->pending_callbacks);

  g_clear_handle_id (&kms->callback_source_id, g_source_remove);

  g_mutex_clear (&kms->task_mutex);
  g_cond_clear (&kms->task_cond);
  g_mutex_clear (&kms->callbacks_mutex);
  g_cond_clear (&kms->callbacks_cond);

  g_clear_signal_handler (&kms->hotplug_handler_id, udev);
  g_clear_signal_handler (&kms->removed_handler_id, udev);

  G_OBJECT_CLASS (meta_kms_parent_class)->finalize (object);
}

static void
meta_kms_init (MetaKms *kms)
{
  g_mutex_init (&kms->task_mutex);
  g_cond_init (&kms->task_cond);
  g_mutex_init (&kms->callbacks_mutex);
  g_cond_init (&kms->callbacks_cond);
}

static void
meta_kms_class_init (MetaKmsClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = meta_kms_finalize;

  signals[RESOURCES_CHANGED] =
    g_signal_new ("resources-changed",
                  G_TYPE_FROM_CLASS (klass),
                  G_SIGNAL_RUN_LAST,
                  0,
                  NULL, NULL, NULL,
                  G_TYPE_NONE, 0);
}
