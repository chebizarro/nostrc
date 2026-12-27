#include "gh-agent-event-row.h"
#include "gh-announce.h"
#include "gh-agent-event.h"

#include <adwaita.h>
#include <glib/gi18n.h>

struct _GhAgentEventRow {
  GtkBox parent_instance;
  GtkImage *icon;
  GtkLabel *primary;
  GtkLabel *detail;
  GtkWidget *spinner;
  GtkBox *body;
  GtkExpander *expander;
  GtkLabel *reasoning;
  GhAgentActivityItem *activity;
  gulong presentation_handler;
  gchar *summary;
};

G_DEFINE_FINAL_TYPE(GhAgentEventRow, gh_agent_event_row, GTK_TYPE_BOX)

GtkWidget *
gh_agent_event_row_new(void)
{
  return g_object_new(GH_TYPE_AGENT_EVENT_ROW, NULL);
}

static GParamSpec *summary_prop;

static void
set_summary(GhAgentEventRow *self, gchar *summary)
{
  if (g_strcmp0(self->summary, summary) == 0) {
    g_free(summary);
    return;
  }
  g_free(self->summary);
  self->summary = summary;
  if (*summary)
    gtk_accessible_update_property(GTK_ACCESSIBLE(self), GTK_ACCESSIBLE_PROPERTY_LABEL, summary, -1);
  else
    gtk_accessible_reset_property(GTK_ACCESSIBLE(self), GTK_ACCESSIBLE_PROPERTY_LABEL);
  g_object_notify_by_pspec(G_OBJECT(self), summary_prop);
}

static void
disconnect_activity(GhAgentEventRow *self)
{
  if (self->activity)
    g_clear_signal_handler(&self->presentation_handler, self->activity);
  g_clear_object(&self->activity);
}

static void
clear_body(GhAgentEventRow *self)
{
  GtkWidget *child;
  if (self->reasoning)
    gtk_label_set_text(self->reasoning, "");
  self->reasoning = NULL;
  self->expander = NULL;
  while ((child = gtk_widget_get_first_child(GTK_WIDGET(self->body))))
    gtk_box_remove(self->body, child);
}

static void
show_spinner(GhAgentEventRow *self, gboolean visible)
{
  gtk_widget_set_visible(self->spinner, visible);
#if !ADW_CHECK_VERSION(1, 6, 0)
  gtk_spinner_set_spinning(GTK_SPINNER(self->spinner), visible);
#endif
}

static GtkWidget *
plain_label(const gchar *text)
{
  GtkWidget *label = gtk_label_new(text);
  gtk_label_set_wrap(GTK_LABEL(label), TRUE);
  gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_xalign(GTK_LABEL(label), 0);
  gtk_label_set_max_width_chars(GTK_LABEL(label), 52);
  return label;
}

static const gchar *
status_text(const GhAgentActivityPresentation *p)
{
  if (p->outcome_unknown)
    return _("Outcome unknown");
  switch (p->state) {
  case GH_AGENT_ACTIVITY_RUNNING:   return _("Working…");
  case GH_AGENT_ACTIVITY_WAITING:   return _("Waiting");
  case GH_AGENT_ACTIVITY_DONE:
    return p->type == GH_AGENT_ACTIVITY_PLAN ? _("Plan complete") : _("Done");
  case GH_AGENT_ACTIVITY_FAILED:    return _("Failed");
  case GH_AGENT_ACTIVITY_DECLINED:  return _("Declined");
  case GH_AGENT_ACTIVITY_CANCELLED: return _("Stopped");
  }
  return "";
}

static const gchar *
activity_icon(const GhAgentActivityPresentation *p)
{
  if (p->type == GH_AGENT_ACTIVITY_TOOL) {
    const gchar *kind = p->fields.tool_kind;
    if (!g_strcmp0(kind, "command")) return "computer-symbolic";
    if (!g_strcmp0(kind, "edit")) return "text-x-generic-symbolic";
    if (!g_strcmp0(kind, "read")) return "document-open-symbolic";
    if (!g_strcmp0(kind, "search")) return "system-search-symbolic";
    if (!g_strcmp0(kind, "fetch")) return "folder-download-symbolic";
    if (!g_strcmp0(kind, "mcp")) return "package-x-generic-symbolic";
    if (!g_strcmp0(kind, "subagent")) return "system-users-symbolic";
    return "open-menu-symbolic";
  }
  return p->type == GH_AGENT_ACTIVITY_PLAN ? "view-list-bullet-symbolic" : "media-playback-start-symbolic";
}

static void
refresh_reasoning(GhAgentEventRow *self)
{
  if (!self->reasoning)
    return;
  const GhAgentActivityPresentation *p = self->activity ?
    gh_agent_activity_item_get_presentation(self->activity) : NULL;
  gboolean show = p && p->type == GH_AGENT_ACTIVITY_REASONING &&
    p->live_deadline > g_get_real_time();
  gtk_label_set_text(self->reasoning, show && p->fallback &&
    gtk_expander_get_expanded(self->expander) ? p->fallback : "");
  gtk_widget_set_visible(GTK_WIDGET(self), show);
}

static void
render_activity(GhAgentEventRow *self, GParamSpec *prop)
{
  const GhAgentActivityPresentation *p = self->activity ?
    gh_agent_activity_item_get_presentation(self->activity) : NULL;
  if (self->reasoning && p && p->type == GH_AGENT_ACTIVITY_REASONING) {
    refresh_reasoning(self);
    return;
  }
  gboolean expanded = self->expander && gtk_expander_get_expanded(self->expander);
  clear_body(self);
  gtk_widget_set_visible(GTK_WIDGET(self), p != NULL);
  gtk_label_set_text(self->detail, "");
  gtk_widget_set_visible(GTK_WIDGET(self->detail), FALSE);
  gboolean spinning = p && !p->outcome_unknown && p->state == GH_AGENT_ACTIVITY_RUNNING &&
    (p->type == GH_AGENT_ACTIVITY_TURN || p->type == GH_AGENT_ACTIVITY_TOOL);
  show_spinner(self, spinning);
  gtk_image_set_from_icon_name(self->icon, NULL);
  gtk_label_set_text(self->primary, "");
  if (!p) {
    set_summary(self, g_strdup(""));
    return;
  }
  if (p->type == GH_AGENT_ACTIVITY_REASONING) {
    self->expander = GTK_EXPANDER(gtk_expander_new(_("Thinking…")));
    self->reasoning = GTK_LABEL(plain_label(""));
    gtk_expander_set_child(self->expander, GTK_WIDGET(self->reasoning));
    g_signal_connect_swapped(self->expander, "notify::expanded", G_CALLBACK(refresh_reasoning), self);
    g_signal_connect_swapped(self->expander, "map", G_CALLBACK(refresh_reasoning), self);
    gtk_box_append(self->body, GTK_WIDGET(self->expander));
    set_summary(self, g_strdup(_("Thinking…")));
    refresh_reasoning(self);
    return;
  }
  if (p->type == GH_AGENT_ACTIVITY_PLAN && p->state == GH_AGENT_ACTIVITY_CANCELLED &&
      (!p->fields.entries || !p->fields.entries->len)) {
    const gchar *text = p->fallback && *p->fallback ? p->fallback : _("Plan cleared");
    gtk_label_set_text(self->primary, text);
    set_summary(self, g_strdup(text));
    return;
  }

  gtk_image_set_from_icon_name(self->icon, activity_icon(p));
  const gchar *title = p->title ? p->title : p->fallback;
  gtk_label_set_text(self->primary, title ? title : "");
  const gchar *status = status_text(p);
  g_autofree gchar *duration = p->fields.duration_ms.present && p->state == GH_AGENT_ACTIVITY_DONE ?
    g_strdup_printf(_("%s · %" G_GINT64_FORMAT " ms"), status, p->fields.duration_ms.value) :
    g_strdup(status);
  const gchar *status_icon = p->state == GH_AGENT_ACTIVITY_DONE ? "object-select-symbolic" :
    gh_agent_activity_state_is_terminal(p->state) ? "process-stop-symbolic" : NULL;
  GtkWidget *status_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  if (status_icon) {
    GtkWidget *icon = g_object_new(GTK_TYPE_IMAGE, "icon-name", status_icon, "accessible-role",
                                    GTK_ACCESSIBLE_ROLE_PRESENTATION, NULL);
    gtk_box_append(GTK_BOX(status_row), icon);
  }
  gtk_box_append(GTK_BOX(status_row), plain_label(duration));
  gtk_box_append(self->body, status_row);
  if (p->type == GH_AGENT_ACTIVITY_GENERIC && p->title && p->fallback &&
      g_strcmp0(p->title, p->fallback))
    gtk_box_append(self->body, plain_label(p->fallback));
  const gchar *detail = p->fields.command ? p->fields.command :
                        p->fields.path ? p->fields.path : p->fields.query;
  if (detail && *detail) {
    GtkWidget *label = plain_label(detail);
    gtk_widget_add_css_class(label, "monospace");
    if (g_utf8_strlen(detail, -1) > 60) {
      self->expander = GTK_EXPANDER(gtk_expander_new(_("Tool Details")));
      gtk_expander_set_child(self->expander, label);
      gtk_expander_set_expanded(self->expander, expanded);
      gtk_box_append(self->body, GTK_WIDGET(self->expander));
    } else {
      gtk_box_append(self->body, label);
    }
  }

  if (p->fields.note && *p->fields.note)
    gtk_box_append(self->body, plain_label(p->fields.note));
  if (p->fields.entries) {
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_add_css_class(card, "card");
    gtk_box_append(self->body, card);
    for (guint i = 0; i < p->fields.entries->len; i++) {
      const GhAgentActivityStep *step = p->fields.entries->pdata[i];
      const gchar *state = step->state == GH_AGENT_ACTIVITY_STEP_DONE ? _("Done") :
        step->state == GH_AGENT_ACTIVITY_STEP_RUNNING ? _("In progress") : _("Pending");
      g_autofree gchar *text = g_strdup_printf(_("%s — %s"), step->text, state);
      gtk_box_append(GTK_BOX(card), plain_label(text));
    }
  }
  if (p->peer_shortened) {
    GtkWidget *label = plain_label(_("Shortened"));
    gtk_widget_add_css_class(label, "dim-label");
    gtk_box_append(self->body, label);
  }

  gchar *summary = title ? g_strdup_printf(_("%s. %s"), title, duration) : g_strdup(duration);
  gboolean changed = g_strcmp0(self->summary, summary) != 0;
  set_summary(self, summary);
  if (prop && changed && gtk_widget_get_mapped(GTK_WIDGET(self)))
    gh_accessible_announce(GTK_ACCESSIBLE(self), self->summary, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_LOW);
}

void
gh_agent_event_row_set_activity(GhAgentEventRow *self, GhAgentActivityItem *item)
{
  g_return_if_fail(GH_IS_AGENT_EVENT_ROW(self));
  if (item && item == self->activity)
    return;
  disconnect_activity(self);
  clear_body(self); /* don't carry the expanded state to a different item */
  if (item) {
    self->activity = g_object_ref(item);
    self->presentation_handler = g_signal_connect_swapped(item, "notify::presentation",
      G_CALLBACK(render_activity), self);
  }
  render_activity(self, NULL);
}

void
gh_agent_event_row_set_message(GhAgentEventRow *self, GhMessage *message)
{
  g_return_if_fail(GH_IS_AGENT_EVENT_ROW(self));
  disconnect_activity(self);
  clear_body(self);
  show_spinner(self, FALSE);
  g_autoptr(GhAgentEvent) event = message ? gh_agent_event_parse_message(message) : NULL;
  gtk_widget_set_visible(GTK_WIDGET(self), event != NULL);
  gtk_image_set_from_icon_name(self->icon, event ? event->icon_name : NULL);
  gtk_label_set_text(self->primary, event ? event->text : "");
  gtk_label_set_text(self->detail, event && event->detail ? event->detail : "");
  gtk_widget_set_visible(GTK_WIDGET(self->detail), event && event->detail);
  set_summary(self, event ? g_strdup_printf("%s%s%s", event->text,
    event->detail ? ". " : "", event->detail ? event->detail : "") : g_strdup(""));
}

const gchar *
gh_agent_event_row_get_summary(GhAgentEventRow *self)
{
  g_return_val_if_fail(GH_IS_AGENT_EVENT_ROW(self), NULL);
  return self->summary;
}

static void
gh_agent_event_row_dispose(GObject *object)
{
  disconnect_activity(GH_AGENT_EVENT_ROW(object));
  G_OBJECT_CLASS(gh_agent_event_row_parent_class)->dispose(object);
}

static void
gh_agent_event_row_get_property(GObject *object, guint id, GValue *value, GParamSpec *prop)
{
  if (id == 1)
    g_value_set_string(value, gh_agent_event_row_get_summary(GH_AGENT_EVENT_ROW(object)));
  else
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, prop);
}

static void
gh_agent_event_row_finalize(GObject *object)
{
  g_free(GH_AGENT_EVENT_ROW(object)->summary);
  G_OBJECT_CLASS(gh_agent_event_row_parent_class)->finalize(object);
}

static void
gh_agent_event_row_class_init(GhAgentEventRowClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->finalize = gh_agent_event_row_finalize;
  object_class->dispose = gh_agent_event_row_dispose;
  object_class->get_property = gh_agent_event_row_get_property;
  summary_prop = g_param_spec_string("summary", NULL, NULL, "", G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  g_object_class_install_property(object_class, 1, summary_prop);
  /* A labelled group, so screen readers announce the summary label rather
   * than skipping a generic box (nostrc-gofet.10). */
  gtk_widget_class_set_accessible_role(GTK_WIDGET_CLASS(klass), GTK_ACCESSIBLE_ROLE_GROUP);
}

static void
gh_agent_event_row_init(GhAgentEventRow *self)
{
  gtk_orientable_set_orientation(GTK_ORIENTABLE(self), GTK_ORIENTATION_HORIZONTAL);
  gtk_widget_set_halign(GTK_WIDGET(self), GTK_ALIGN_CENTER);
  gtk_widget_set_margin_top(GTK_WIDGET(self), 6);
  gtk_widget_set_margin_bottom(GTK_WIDGET(self), 6);
  gtk_widget_set_margin_start(GTK_WIDGET(self), 12);
  gtk_widget_set_margin_end(GTK_WIDGET(self), 12);
  gtk_box_set_spacing(GTK_BOX(self), 6);
  gtk_widget_add_css_class(GTK_WIDGET(self), "groundhog-timeline-event");
  gtk_widget_add_css_class(GTK_WIDGET(self), "groundhog-agent-event");
  /* The icon repeats the event kind already in the summary: decorative. */
  self->icon = GTK_IMAGE(g_object_new(GTK_TYPE_IMAGE, "accessible-role",
                                      GTK_ACCESSIBLE_ROLE_PRESENTATION, NULL));
  gtk_image_set_pixel_size(self->icon, 12);
  gtk_box_append(GTK_BOX(self), GTK_WIDGET(self->icon));
#if ADW_CHECK_VERSION(1, 6, 0)
  /* Use the native spinner when building against 1.6+ headers. */
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  self->spinner = adw_spinner_new();
  G_GNUC_END_IGNORE_DEPRECATIONS
#else
  self->spinner = gtk_spinner_new();
#endif
  gtk_widget_set_valign(GTK_WIDGET(self->icon), GTK_ALIGN_START);
  gtk_widget_set_valign(self->spinner, GTK_ALIGN_START);
  gtk_widget_set_size_request(self->spinner, 12, 12);
  gtk_box_append(GTK_BOX(self), self->spinner);
  show_spinner(self, FALSE);
  GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
  gtk_box_append(GTK_BOX(self), column);
  self->primary = GTK_LABEL(gtk_label_new(NULL));
  gtk_label_set_wrap(self->primary, TRUE);
  gtk_label_set_selectable(self->primary, TRUE);
  gtk_widget_add_css_class(GTK_WIDGET(self->primary), "caption");
  gtk_widget_add_css_class(GTK_WIDGET(self->primary), "dim-label");
  gtk_box_append(GTK_BOX(column), GTK_WIDGET(self->primary));
  self->detail = GTK_LABEL(gtk_label_new(NULL));
  gtk_widget_add_css_class(GTK_WIDGET(self->detail), "caption");
  gtk_widget_add_css_class(GTK_WIDGET(self->detail), "dim-label");
  gtk_box_append(GTK_BOX(column), GTK_WIDGET(self->detail));
  self->body = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 3));
  gtk_box_append(GTK_BOX(column), GTK_WIDGET(self->body));
  self->summary = g_strdup("");
  gtk_widget_set_visible(GTK_WIDGET(self), FALSE);
}
