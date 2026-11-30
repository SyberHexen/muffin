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

#include "meta/meta-selection-source-memory.h"

#include "core/meta-selection-source-memory-private.h"

struct _MetaSelectionSourceMemory
{
  MetaSelectionSource parent_instance;
  /* The formats, most preferred first: char * and GBytes * at the same index */
  GPtrArray *mimetypes;
  GPtrArray *contents;
};

G_DEFINE_TYPE (MetaSelectionSourceMemory,
               meta_selection_source_memory,
               META_TYPE_SELECTION_SOURCE)

static void
meta_selection_source_memory_read_async (MetaSelectionSource *source,
                                         const char          *mimetype,
                                         GCancellable        *cancellable,
                                         GAsyncReadyCallback  callback,
                                         gpointer             user_data)
{
  MetaSelectionSourceMemory *source_mem = META_SELECTION_SOURCE_MEMORY (source);
  GInputStream *stream;
  g_autoptr (GTask) task = NULL;
  guint i;

  for (i = 0; i < source_mem->mimetypes->len; i++)
    {
      if (g_strcmp0 (mimetype, g_ptr_array_index (source_mem->mimetypes, i)) == 0)
        break;
    }

  if (i == source_mem->mimetypes->len)
    {
      g_task_report_new_error (source, callback, user_data,
                               meta_selection_source_memory_read_async,
                               G_IO_ERROR, G_IO_ERROR_FAILED,
                               "Mimetype not in selection");
      return;
    }

  task = g_task_new (source, cancellable, callback, user_data);
  g_task_set_source_tag (task, meta_selection_source_memory_read_async);

  stream = g_memory_input_stream_new_from_bytes (g_ptr_array_index (source_mem->contents, i));
  g_task_return_pointer (task, stream, g_object_unref);
}

static GInputStream *
meta_selection_source_memory_read_finish (MetaSelectionSource  *source,
                                          GAsyncResult         *result,
                                          GError              **error)
{
  g_assert (g_task_get_source_tag (G_TASK (result)) ==
            meta_selection_source_memory_read_async);
  return g_task_propagate_pointer (G_TASK (result), error);
}

static GList *
meta_selection_source_memory_get_mimetypes (MetaSelectionSource *source)
{
  MetaSelectionSourceMemory *source_mem = META_SELECTION_SOURCE_MEMORY (source);
  GList *mimetypes = NULL;
  guint i;

  for (i = source_mem->mimetypes->len; i > 0; i--)
    {
      mimetypes = g_list_prepend (mimetypes,
                                  g_strdup (g_ptr_array_index (source_mem->mimetypes, i - 1)));
    }

  return mimetypes;
}

static void
meta_selection_source_memory_finalize (GObject *object)
{
  MetaSelectionSourceMemory *source_mem = META_SELECTION_SOURCE_MEMORY (object);

  g_clear_pointer (&source_mem->contents, g_ptr_array_unref);
  g_clear_pointer (&source_mem->mimetypes, g_ptr_array_unref);

  G_OBJECT_CLASS (meta_selection_source_memory_parent_class)->finalize (object);
}

static void
meta_selection_source_memory_class_init (MetaSelectionSourceMemoryClass *klass)
{
  MetaSelectionSourceClass *source_class = META_SELECTION_SOURCE_CLASS (klass);
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = meta_selection_source_memory_finalize;

  source_class->read_async = meta_selection_source_memory_read_async;
  source_class->read_finish = meta_selection_source_memory_read_finish;
  source_class->get_mimetypes = meta_selection_source_memory_get_mimetypes;
}

static void
meta_selection_source_memory_init (MetaSelectionSourceMemory *source)
{
  source->mimetypes = g_ptr_array_new_with_free_func (g_free);
  source->contents = g_ptr_array_new_with_free_func ((GDestroyNotify) g_bytes_unref);
}

static void
add_format (MetaSelectionSourceMemory *source,
            const char                *mimetype,
            GBytes                    *content)
{
  g_ptr_array_add (source->mimetypes, g_strdup (mimetype));
  g_ptr_array_add (source->contents, g_bytes_ref (content));
}

MetaSelectionSource *
meta_selection_source_memory_new (const char  *mimetype,
                                  GBytes      *content)
{
  MetaSelectionSourceMemory *source;

  g_return_val_if_fail (mimetype != NULL, NULL);
  g_return_val_if_fail (content != NULL, NULL);

  source = g_object_new (META_TYPE_SELECTION_SOURCE_MEMORY, NULL);
  add_format (source, mimetype, content);

  return META_SELECTION_SOURCE (source);
}

/*
 * meta_selection_source_memory_new_for_formats:
 * @mimetypes: (element-type utf8): the mimetypes, most preferred first
 * @contents: (element-type GBytes): the content for each of @mimetypes
 *
 * Returns: a source offering the same content in several formats
 */
MetaSelectionSource *
meta_selection_source_memory_new_for_formats (GPtrArray *mimetypes,
                                              GPtrArray *contents)
{
  MetaSelectionSourceMemory *source;
  guint i;

  g_return_val_if_fail (mimetypes->len > 0, NULL);
  g_return_val_if_fail (mimetypes->len == contents->len, NULL);

  source = g_object_new (META_TYPE_SELECTION_SOURCE_MEMORY, NULL);
  for (i = 0; i < mimetypes->len; i++)
    {
      add_format (source,
                  g_ptr_array_index (mimetypes, i),
                  g_ptr_array_index (contents, i));
    }

  return META_SELECTION_SOURCE (source);
}
