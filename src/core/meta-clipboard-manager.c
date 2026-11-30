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
 *
 * Author: Carlos Garnacho <carlosg@gnome.org>
 */

#include "config.h"

#include "core/meta-clipboard-manager.h"
#include "core/meta-selection-source-memory-private.h"
#include "meta/meta-selection-source-memory.h"

#define MAX_TEXT_SIZE (4 * 1024 * 1024) /* 4MB */
#define MAX_IMAGE_SIZE (200 * 1024 * 1024) /* 200MB */

/* What a format carries: one of each is kept, so that the clipboard stays
 * usable the ways it was offered (copied files paste as files in a file
 * manager and as their paths in an editor) */
typedef enum
{
  FORMAT_KIND_COPIED_FILES,
  FORMAT_KIND_URI_LIST,
  FORMAT_KIND_IMAGE,
  FORMAT_KIND_TEXT,
  N_FORMAT_KINDS
} FormatKind;

/* Supported mimetype globs, from least to most preferred within each kind */
static struct {
  const char *mimetype_glob;
  ssize_t max_transfer_size;
  FormatKind kind;
} supported_mimetypes[] = {
  { "image/tiff",                   MAX_IMAGE_SIZE, FORMAT_KIND_IMAGE },
  { "image/bmp",                    MAX_IMAGE_SIZE, FORMAT_KIND_IMAGE },
  { "image/gif",                    MAX_IMAGE_SIZE, FORMAT_KIND_IMAGE },
  { "image/jpeg",                   MAX_IMAGE_SIZE, FORMAT_KIND_IMAGE },
  { "image/webp",                   MAX_IMAGE_SIZE, FORMAT_KIND_IMAGE },
  { "image/png",                    MAX_IMAGE_SIZE, FORMAT_KIND_IMAGE },
  { "image/svg+xml",                MAX_IMAGE_SIZE, FORMAT_KIND_IMAGE },
  { "text/plain",                   MAX_TEXT_SIZE,  FORMAT_KIND_TEXT },
  { "text/plain;charset=utf-8",     MAX_TEXT_SIZE,  FORMAT_KIND_TEXT },
  { "text/uri-list",                MAX_TEXT_SIZE,  FORMAT_KIND_URI_LIST },
  /* Copy or cut, then the URIs: what GTK file managers paste */
  { "x-special/gnome-copied-files", MAX_TEXT_SIZE,  FORMAT_KIND_COPIED_FILES },
};

typedef struct
{
  char *mimetype;
  GBytes *content;
} SavedFormat;

typedef struct
{
  MetaDisplay *display;
  guint serial;
  SavedFormat *format;
  GOutputStream *output;
} Transfer;

static void
saved_format_free (SavedFormat *format)
{
  g_free (format->mimetype);
  g_clear_pointer (&format->content, g_bytes_unref);
  g_free (format);
}

static gboolean
mimetype_match (const char *mimetype,
                int        *idx,
                gssize     *max_transfer_size,
                FormatKind *kind)
{
  int i;

  for (i = 0; i < G_N_ELEMENTS (supported_mimetypes); i++)
    {
      if (g_pattern_match_simple (supported_mimetypes[i].mimetype_glob, mimetype))
        {
          *max_transfer_size = supported_mimetypes[i].max_transfer_size;
          *kind = supported_mimetypes[i].kind;
          *idx = i;
          return TRUE;
        }
    }

  return FALSE;
}

static void
transfer_cb (MetaSelection *selection,
             GAsyncResult  *result,
             Transfer      *transfer)
{
  MetaDisplay *display = transfer->display;
  GError *error = NULL;

  if (!meta_selection_transfer_finish (selection, result, &error))
    {
      /* Failing to copy a clipboard that has changed since is no news */
      if (transfer->serial == display->saved_clipboard_serial)
        g_warning ("Failed to store clipboard: %s", error->message);
      g_error_free (error);
    }
  /* A copy of a clipboard that has changed since is no use */
  else if (transfer->serial == display->saved_clipboard_serial)
    {
      g_output_stream_close (transfer->output, NULL, NULL);
      transfer->format->content =
        g_memory_output_stream_steal_as_bytes (G_MEMORY_OUTPUT_STREAM (transfer->output));
    }

  g_object_unref (transfer->output);
  g_free (transfer);
}

static void
save_format (MetaDisplay   *display,
             MetaSelection *selection,
             const char    *mimetype,
             gssize         max_transfer_size)
{
  SavedFormat *format;
  Transfer *transfer;

  format = g_new0 (SavedFormat, 1);
  format->mimetype = g_strdup (mimetype);
  g_ptr_array_add (display->saved_clipboard, format);

  transfer = g_new0 (Transfer, 1);
  transfer->display = display;
  transfer->serial = display->saved_clipboard_serial;
  transfer->format = format;
  transfer->output = g_memory_output_stream_new_resizable ();
  meta_selection_transfer_async (selection,
                                 META_SELECTION_CLIPBOARD,
                                 mimetype,
                                 max_transfer_size,
                                 transfer->output,
                                 NULL,
                                 (GAsyncReadyCallback) transfer_cb,
                                 transfer);
}

static void
take_over_clipboard (MetaDisplay   *display,
                     MetaSelection *selection)
{
  g_autoptr (GPtrArray) mimetypes = NULL;
  g_autoptr (GPtrArray) contents = NULL;
  MetaSelectionSource *source;
  guint i;

  mimetypes = g_ptr_array_new ();
  contents = g_ptr_array_new ();

  for (i = 0; i < display->saved_clipboard->len; i++)
    {
      SavedFormat *format = g_ptr_array_index (display->saved_clipboard, i);

      if (!format->content)
        continue;

      g_ptr_array_add (mimetypes, format->mimetype);
      g_ptr_array_add (contents, format->content);
    }

  if (mimetypes->len == 0)
    return;

  source = meta_selection_source_memory_new_for_formats (mimetypes, contents);
  g_set_object (&display->selection_source, source);
  meta_selection_set_owner (selection, META_SELECTION_CLIPBOARD, source);
  g_object_unref (source);
}

static void
owner_changed_cb (MetaSelection       *selection,
                  MetaSelectionType    selection_type,
                  MetaSelectionSource *new_owner,
                  MetaDisplay         *display)
{
  if (selection_type != META_SELECTION_CLIPBOARD)
    return;

  if (new_owner && new_owner != display->selection_source)
    {
      GList *mimetypes, *l;
      const char *best[N_FORMAT_KINDS] = { NULL, };
      int best_idx[N_FORMAT_KINDS];
      gssize transfer_size[N_FORMAT_KINDS];
      int kind;

      /* New selection source, find the best mimetype of each kind in order
       * to keep a copy of it.
       */
      g_clear_object (&display->selection_source);
      g_ptr_array_set_size (display->saved_clipboard, 0);
      display->saved_clipboard_serial++;

      for (kind = 0; kind < N_FORMAT_KINDS; kind++)
        best_idx[kind] = -1;

      mimetypes = meta_selection_get_mimetypes (selection, selection_type);

      for (l = mimetypes; l; l = l->next)
        {
          gssize max_transfer_size;
          FormatKind format_kind;
          int idx;

          if (!mimetype_match (l->data, &idx, &max_transfer_size, &format_kind))
            continue;

          if (best_idx[format_kind] < idx)
            {
              best_idx[format_kind] = idx;
              best[format_kind] = l->data;
              transfer_size[format_kind] = max_transfer_size;
            }
        }

      for (kind = 0; kind < N_FORMAT_KINDS; kind++)
        {
          if (best[kind])
            save_format (display, selection, best[kind], transfer_size[kind]);
        }

      g_list_free_full (mimetypes, g_free);
    }
  else if (!new_owner && display->saved_clipboard->len > 0)
    {
      /* Old owner is gone, time to take over */
      take_over_clipboard (display, selection);
    }
}

void
meta_clipboard_manager_init (MetaDisplay *display)
{
  MetaSelection *selection;

  display->saved_clipboard =
    g_ptr_array_new_with_free_func ((GDestroyNotify) saved_format_free);

  selection = meta_display_get_selection (display);
  g_signal_connect_after (selection, "owner-changed",
                          G_CALLBACK (owner_changed_cb), display);
}

void
meta_clipboard_manager_shutdown (MetaDisplay *display)
{
  MetaSelection *selection;

  g_clear_object (&display->selection_source);
  g_clear_pointer (&display->saved_clipboard, g_ptr_array_unref);
  display->saved_clipboard_serial++;
  selection = meta_display_get_selection (display);
  g_signal_handlers_disconnect_by_func (selection, owner_changed_cb, display);
}
