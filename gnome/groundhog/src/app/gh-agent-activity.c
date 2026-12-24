#include "gh-agent-activity.h"

#include <string.h>

static void
wipe_text(gchar *text)
{
  for (volatile gchar *p = text; p && *p; p++)
    *p = 0;
}

void
gh_agent_activity_step_free(GhAgentActivityStep *step)
{
  if (step) {
    g_free(step->text);
    g_free(step);
  }
}

static void
fields_clear(GhAgentActivityFields *fields)
{
  g_free(fields->started_by);
  g_free(fields->tool_kind);
  g_free(fields->tool_name);
  g_free(fields->command);
  g_free(fields->path);
  g_free(fields->query);
  g_clear_pointer(&fields->entries, g_ptr_array_unref);
  g_free(fields->note);
}

void
gh_agent_activity_event_free(GhAgentActivityEvent *event)
{
  if (!event)
    return;
  g_free(event->event_id);
  g_free(event->root_id);
  g_free(event->raw_json);
  g_free(event->author);
  g_free(event->room_key);
  g_free(event->wire_type);
  g_free(event->title);
  g_free(event->harness);
  g_free(event->item_id);
  g_free(event->session_id);
  g_free(event->turn_id);
  g_free(event->request_id);
  if (event->type == GH_AGENT_ACTIVITY_REASONING)
    wipe_text(event->content);
  g_free(event->content);
  fields_clear(&event->fields);
  g_free(event);
}

void
gh_agent_activity_presentation_free(GhAgentActivityPresentation *p)
{
  if (!p)
    return;
  g_free(p->title);
  if (p->type == GH_AGENT_ACTIVITY_REASONING)
    wipe_text(p->fallback);
  g_free(p->fallback);
  g_free(p->request_id);
  g_free(p->turn_id);
  g_free(p->session_scope);
  g_free(p->anchor_id);
  fields_clear(&p->fields);
  g_free(p);
}

gboolean
gh_agent_activity_decimal(const gchar *text, gint64 *out)
{
  if (!text || !*text || (*text == '0' && text[1]))
    return FALSE;
  gint64 n = 0;
  for (; *text; text++) {
    int digit = *text - '0';
    if (digit < 0 || digit > 9 || n > (G_MAXINT64 - digit) / 10)
      return FALSE;
    n = n * 10 + digit;
  }
  *out = n;
  return TRUE;
}

gboolean
gh_agent_activity_state_is_terminal(GhAgentActivityState state)
{
  return state >= GH_AGENT_ACTIVITY_DONE && state <= GH_AGENT_ACTIVITY_CANCELLED;
}

gchar *
gh_agent_activity_compact_text(const gchar *raw, guint max_chars)
{
  if (!raw || !g_utf8_validate(raw, -1, NULL))
    return NULL;
  GString *out = g_string_sized_new(MIN(strlen(raw), (gsize)max_chars * 4));
  gboolean space = FALSE;
  guint chars = 0;
  for (const gchar *p = raw; *p && chars < max_chars; p = g_utf8_next_char(p)) {
    gunichar c = g_utf8_get_char(p);
    GUnicodeType type = g_unichar_type(c);
    if (g_unichar_isspace(c)) {
      space = out->len > 0;
      continue;
    }
    /* Peer text must not control direction or apparent text of a row. */
    if (type == G_UNICODE_FORMAT || type == G_UNICODE_CONTROL ||
        type == G_UNICODE_SURROGATE || type == G_UNICODE_UNASSIGNED)
      continue;
    if (space) {
      g_string_append_c(out, ' ');
      space = FALSE;
      if (++chars == max_chars)
        break;
    }
    g_string_append_unichar(out, c);
    chars++;
  }
  return g_string_free(out, out->len == 0);
}

GhAgentActivityPresentation *
gh_agent_activity_presentation_new(const GhAgentActivityEvent *anchor,
                                   const GhAgentActivityEvent *winner)
{
  GhAgentActivityPresentation *p = g_new0(GhAgentActivityPresentation, 1);
  p->type = winner->type;
  p->state = winner->state;
  p->title = gh_agent_activity_compact_text(winner->title, 140);
  p->turn_id = g_strdup(anchor->turn_id);
  if (anchor->backend == GH_AGENT_ACTIVITY_MLS && anchor->session_id && *anchor->session_id)
    p->session_scope = g_strdup_printf("%zu:%s:%s", strlen(anchor->harness),
                                       anchor->harness, anchor->session_id);
  p->request_id = g_strdup(anchor->request_id);
  p->anchor_id = g_strdup(anchor->event_id);
  p->created_at = anchor->created_at;
  p->wire_seq = anchor->wire_seq;
  p->provisional = g_strcmp0(anchor->event_id, anchor->root_id) != 0;
  p->peer_shortened = winner->peer_shortened;
  for (guint i = 0; i < GH_AGENT_ACTIVITY_N_CUTS; i++)
    p->peer_shortened |= winner->cuts[i].present;

  const GhAgentActivityFields *src = &winner->fields;
  GhAgentActivityFields *dst = &p->fields;
  switch (p->type) {
  case GH_AGENT_ACTIVITY_TURN:
    dst->started_by = gh_agent_activity_compact_text(src->started_by, 64);
    dst->duration_ms = src->duration_ms;
    break;
  case GH_AGENT_ACTIVITY_TOOL:
    dst->tool_kind = gh_agent_activity_compact_text(src->tool_kind, 64);
    dst->tool_name = gh_agent_activity_compact_text(src->tool_name, 64);
    if (!g_strcmp0(src->tool_kind, "command"))
      dst->command = gh_agent_activity_compact_text(src->command, 300);
    else if (!g_strcmp0(src->tool_kind, "edit") || !g_strcmp0(src->tool_kind, "read"))
      dst->path = gh_agent_activity_compact_text(src->path, 300);
    else if (!g_strcmp0(src->tool_kind, "search") || !g_strcmp0(src->tool_kind, "fetch"))
      dst->query = gh_agent_activity_compact_text(src->query, 300);
    dst->duration_ms = src->duration_ms;
    break;
  case GH_AGENT_ACTIVITY_PLAN:
    dst->note = gh_agent_activity_compact_text(src->note, 160);
    dst->entries = g_ptr_array_new_with_free_func((GDestroyNotify)gh_agent_activity_step_free);
    for (guint i = 0; src->entries && i < MIN(src->entries->len, 15u); i++) {
      const GhAgentActivityStep *step = g_ptr_array_index(src->entries, i);
      GhAgentActivityStep *copy = g_new0(GhAgentActivityStep, 1);
      copy->text = gh_agent_activity_compact_text(step->text, 160);
      copy->state = step->state;
      g_ptr_array_add(dst->entries, copy);
    }
    if (src->entries && !src->entries->len && p->state == GH_AGENT_ACTIVITY_CANCELLED)
      p->fallback = gh_agent_activity_compact_text(winner->content, 160);
    break;
  case GH_AGENT_ACTIVITY_REASONING:
    p->fallback = gh_agent_activity_compact_text(winner->content, 2048);
    break;
  case GH_AGENT_ACTIVITY_GENERIC:
    p->fallback = gh_agent_activity_compact_text(winner->content, 160);
    break; /* Never render an unknown body's raw JSON. */
  }
  return p;
}

static gboolean
fields_equal(const GhAgentActivityFields *a, const GhAgentActivityFields *b)
{
  if (g_strcmp0(a->started_by, b->started_by) || g_strcmp0(a->tool_kind, b->tool_kind) ||
      g_strcmp0(a->tool_name, b->tool_name) || g_strcmp0(a->command, b->command) ||
      g_strcmp0(a->path, b->path) || g_strcmp0(a->query, b->query) || g_strcmp0(a->note, b->note) ||
      a->duration_ms.present != b->duration_ms.present ||
      (a->duration_ms.present && a->duration_ms.value != b->duration_ms.value))
    return FALSE;
  guint n = a->entries ? a->entries->len : 0;
  if (n != (b->entries ? b->entries->len : 0))
    return FALSE;
  for (guint i = 0; i < n; i++) {
    const GhAgentActivityStep *x = g_ptr_array_index(a->entries, i);
    const GhAgentActivityStep *y = g_ptr_array_index(b->entries, i);
    if (x->state != y->state || g_strcmp0(x->text, y->text))
      return FALSE;
  }
  return TRUE;
}

gchar *
gh_agent_activity_item_dup_sequence_scope(const GhAgentActivityItem *item)
{
  const GhAgentActivityPresentation *p = gh_agent_activity_item_get_presentation(item);
  GhAgentActivityBackend backend = gh_agent_activity_item_get_backend(item);
  const gchar *author = gh_agent_activity_item_get_author(item);
  if (backend == GH_AGENT_ACTIVITY_MLS)
    return p->session_scope ? g_strdup_printf("%d:%s:%s", backend, author, p->session_scope) : NULL;
  return g_strdup_printf("%d:%s:%s:%s", backend, author, p->request_id, p->turn_id);
}

static gboolean
presentation_equal(const GhAgentActivityPresentation *a, const GhAgentActivityPresentation *b)
{
  return a == b || (a && b && a->type == b->type && a->state == b->state &&
    a->created_at == b->created_at && a->wire_seq == b->wire_seq &&
    a->live_deadline == b->live_deadline &&
    a->provisional == b->provisional && a->outcome_unknown == b->outcome_unknown &&
    a->peer_shortened == b->peer_shortened && !g_strcmp0(a->title, b->title) &&
    !g_strcmp0(a->fallback, b->fallback) && !g_strcmp0(a->anchor_id, b->anchor_id) &&
    !g_strcmp0(a->request_id, b->request_id) && !g_strcmp0(a->turn_id, b->turn_id) &&
    !g_strcmp0(a->session_scope, b->session_scope) &&
    fields_equal(&a->fields, &b->fields));
}

struct _GhAgentActivityItem {
  GObject parent_instance;
  GhAgentActivityBackend backend;
  gchar *room_key, *author, *root_id;
  GhAgentActivityPresentation *presentation;
};

G_DEFINE_FINAL_TYPE(GhAgentActivityItem, gh_agent_activity_item, G_TYPE_OBJECT)

static GParamSpec *presentation_prop;

static void
item_finalize(GObject *object)
{
  GhAgentActivityItem *self = GH_AGENT_ACTIVITY_ITEM(object);
  g_free(self->room_key);
  g_free(self->author);
  g_free(self->root_id);
  gh_agent_activity_presentation_free(self->presentation);
  G_OBJECT_CLASS(gh_agent_activity_item_parent_class)->finalize(object);
}

static void
item_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  if (id == 1)
    g_value_set_pointer(value, GH_AGENT_ACTIVITY_ITEM(object)->presentation);
  else
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
gh_agent_activity_item_class_init(GhAgentActivityItemClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->finalize = item_finalize;
  object_class->get_property = item_get_property;
  presentation_prop = g_param_spec_pointer("presentation", NULL, NULL,
    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  g_object_class_install_property(object_class, 1, presentation_prop);
}

static void
gh_agent_activity_item_init(GhAgentActivityItem *self)
{
  (void)self;
}

GhAgentActivityItem *
gh_agent_activity_item_new(GhAgentActivityBackend backend, const gchar *room_key,
                           const gchar *author, const gchar *root_id)
{
  GhAgentActivityItem *self = g_object_new(GH_TYPE_AGENT_ACTIVITY_ITEM, NULL);
  self->backend = backend;
  self->room_key = g_strdup(room_key);
  self->author = g_strdup(author);
  self->root_id = g_strdup(root_id);
  return self;
}

GhAgentActivityBackend
gh_agent_activity_item_get_backend(const GhAgentActivityItem *self) { return self->backend; }
const gchar *
gh_agent_activity_item_get_room_key(const GhAgentActivityItem *self) { return self->room_key; }
const gchar *
gh_agent_activity_item_get_author(const GhAgentActivityItem *self) { return self->author; }
const gchar *
gh_agent_activity_item_get_root_id(const GhAgentActivityItem *self) { return self->root_id; }
const GhAgentActivityPresentation *
gh_agent_activity_item_get_presentation(const GhAgentActivityItem *self) { return self->presentation; }

void
gh_agent_activity_item_replace_presentation(GhAgentActivityItem *self,
                                             GhAgentActivityPresentation *next)
{
  if (self->presentation == next)
    return;
  if (presentation_equal(self->presentation, next)) {
    gh_agent_activity_presentation_free(next);
    return;
  }
  gh_agent_activity_presentation_free(self->presentation);
  self->presentation = next;
  g_object_notify_by_pspec(G_OBJECT(self), presentation_prop);
}
