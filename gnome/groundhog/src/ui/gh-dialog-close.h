#pragma once

#include <adwaita.h>

typedef struct {
  double opacity;
  gboolean sensitive;
  guint tick;
  gulong closed;
} GhDialogEarlyClose;

static inline void
gh_dialog_restore_after_early_close(AdwDialog *dialog, gpointer data)
{
  (void)data;
  GtkWidget *widget = GTK_WIDGET(dialog);
  GhDialogEarlyClose *pending = g_object_steal_data(G_OBJECT(dialog), "gh-dialog-early-close");
  gtk_widget_remove_tick_callback(widget, pending->tick);
  g_signal_handler_disconnect(dialog, pending->closed);
  gtk_widget_set_sensitive(widget, pending->sensitive);
  gtk_widget_set_opacity(widget, pending->opacity);
  g_free(pending);
}

static inline gboolean
gh_dialog_finish_early_close(GtkWidget *widget, GdkFrameClock *clock, gpointer data)
{
  (void)clock;
  (void)data;
  if (!gtk_widget_get_parent(widget)) {
    /* The host can go away without emitting closed. */
    gh_dialog_restore_after_early_close(ADW_DIALOG(widget), NULL);
    return G_SOURCE_REMOVE;
  }
  adw_dialog_force_close(ADW_DIALOG(widget));
  return G_SOURCE_CONTINUE;
}

/* Older libadwaita opens the sheet on later map ticks. A force-close before
 * that can be lost. Keep the invalidated dialog inert and finish closing
 * it when the host can remove it. Restore its state for template dialogs
 * that are reused on the next presentation. */
static inline void
gh_dialog_force_close(AdwDialog *dialog)
{
  GtkWidget *widget = GTK_WIDGET(dialog);
  GtkWidget *child = adw_dialog_get_child(dialog);
  if (g_object_get_data(G_OBJECT(dialog), "gh-dialog-early-close"))
    return;
  if (adw_get_minor_version() < 9 && gtk_widget_get_parent(widget) &&
      (!child || !gtk_widget_get_mapped(child))) {
    GhDialogEarlyClose *pending = g_new0(GhDialogEarlyClose, 1);
    pending->opacity = gtk_widget_get_opacity(widget);
    pending->sensitive = gtk_widget_get_sensitive(widget);
    g_object_set_data_full(G_OBJECT(dialog), "gh-dialog-early-close", pending, g_free);
    pending->closed = g_signal_connect(dialog, "closed",
      G_CALLBACK(gh_dialog_restore_after_early_close), NULL);
    pending->tick = gtk_widget_add_tick_callback(widget, gh_dialog_finish_early_close, NULL, NULL);
    gtk_widget_set_sensitive(widget, FALSE);
    gtk_widget_set_opacity(widget, 0);
  }
  adw_dialog_force_close(dialog);
}
