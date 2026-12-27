#pragma once

#include <gtk/gtk.h>

G_BEGIN_DECLS

/* Groundhog's only way to call gtk_accessible_announce().
 *
 * GTK (4.14 to current main) calls the AT context's announce() vfunc
 * without a NULL check, and GtkTestATContext does not implement it. GTK
 * uses that context when it has no other backend: always on macOS, and on
 * Linux when no AT-SPI bus can be reached. Announcing on it from a realized
 * widget jumps to address 0 (nostrc-0cfsg.36.31, .36.32). Nothing listens
 * on that context, so the announcement is dropped there, as it is without
 * any context (GTK_A11Y=none); every other context gets GTK's own call. */
static inline gboolean
gh_accessible_can_announce(GtkAccessible *accessible)
{
  if (!GTK_IS_ACCESSIBLE(accessible))
    return FALSE;
  g_autoptr(GtkATContext) context = gtk_accessible_get_at_context(accessible);
  GType fallback = g_type_from_name("GtkTestATContext");
  return context && !(fallback && G_TYPE_CHECK_INSTANCE_TYPE(context, fallback));
}

static inline void
gh_accessible_announce(GtkAccessible *accessible, const gchar *message,
                       GtkAccessibleAnnouncementPriority priority)
{
  if (gh_accessible_can_announce(accessible))
    gtk_accessible_announce(accessible, message, priority);
}

G_END_DECLS
