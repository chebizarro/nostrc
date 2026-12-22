#include "gh-timeline-merge.h"

static gint
compare_int(gint64 a, gint64 b)
{
  return (a > b) - (a < b);
}

static gint
chronological(gconstpointer left, gconstpointer right)
{
  const GhTimelinePlacement *a = *(GhTimelinePlacement *const *)left;
  const GhTimelinePlacement *b = *(GhTimelinePlacement *const *)right;
  gint time = compare_int(a->at, b->at);
  if (time)
    return time;
  if (a->timer != b->timer)
    return a->timer ? 1 : -1;
  return g_strcmp0(a->id, b->id);
}

static gint
sequence(gconstpointer left, gconstpointer right)
{
  const GhTimelinePlacement *a = *(GhTimelinePlacement *const *)left;
  const GhTimelinePlacement *b = *(GhTimelinePlacement *const *)right;
  gint seq = compare_int(a->seq, b->seq);
  return seq ? seq : g_strcmp0(a->id, b->id);
}

static void
partition_second(GPtrArray *ordered, guint from, guint to)
{
  g_autoptr(GHashTable) partitions = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
    (GDestroyNotify)g_array_unref);
  for (guint i = from; i < to; i++) {
    const GhTimelinePlacement *p = ordered->pdata[i];
    if (!p->scope)
      continue;
    GArray *slots = g_hash_table_lookup(partitions, p->scope);
    if (!slots) {
      slots = g_array_new(FALSE, FALSE, sizeof(guint));
      g_hash_table_insert(partitions, (gpointer)p->scope, slots);
    }
    g_array_append_val(slots, i);
  }
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, partitions);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    GArray *slots = value;
    if (slots->len < 2)
      continue;
    g_autoptr(GPtrArray) entries = g_ptr_array_sized_new(slots->len);
    for (guint i = 0; i < slots->len; i++)
      g_ptr_array_add(entries, ordered->pdata[g_array_index(slots, guint, i)]);
    g_ptr_array_sort(entries, sequence);
    for (guint i = 0; i < slots->len; i++)
      ordered->pdata[g_array_index(slots, guint, i)] = entries->pdata[i];
  }
}

GPtrArray *
gh_timeline_merge(const GArray *placements)
{
  GPtrArray *ordered = g_ptr_array_sized_new(placements->len);
  g_autoptr(GPtrArray) live = g_ptr_array_new();
  for (guint i = 0; i < placements->len; i++) {
    GhTimelinePlacement *p = &g_array_index(placements, GhTimelinePlacement, i);
    g_ptr_array_add(p->live ? live : ordered, p);
  }
  g_ptr_array_sort(ordered, chronological);
  for (guint from = 0; from < ordered->len;) {
    gint64 at = ((GhTimelinePlacement *)ordered->pdata[from])->at;
    guint to = from + 1;
    while (to < ordered->len && ((GhTimelinePlacement *)ordered->pdata[to])->at == at)
      to++;
    if (to - from > 1)
      partition_second(ordered, from, to);
    from = to;
  }

  g_ptr_array_sort(live, sequence);
  for (guint i = 0; i < live->len; i++) {
    GhTimelinePlacement *p = live->pdata[i];
    guint anchor = ordered->len;
    for (guint j = 0; p->scope && j < ordered->len; j++) {
      GhTimelinePlacement *candidate = ordered->pdata[j];
      if (g_strcmp0(candidate->scope, p->scope))
        continue;
      if (anchor == ordered->len || candidate->seq <= p->seq)
        anchor = j + 1;
      if (candidate->seq > p->seq)
        break;
    }
    g_ptr_array_insert(ordered, anchor, p);
  }

  for (guint i = 0; i < ordered->len; i++)
    ordered->pdata[i] = ((GhTimelinePlacement *)ordered->pdata[i])->item;
  return ordered;
}

GhTimelineSplice
gh_timeline_merge_splice(const GPtrArray *old, const GPtrArray *next)
{
  guint prefix = 0;
  guint common = MIN(old->len, next->len);
  while (prefix < common && old->pdata[prefix] == next->pdata[prefix])
    prefix++;
  guint suffix = 0;
  while (prefix + suffix < common &&
         old->pdata[old->len - suffix - 1] == next->pdata[next->len - suffix - 1])
    suffix++;
  return (GhTimelineSplice){ prefix, old->len - prefix - suffix, next->len - prefix - suffix };
}


gboolean
gh_timeline_merge_in_window(gint64 at, const gchar *id,
                            gint64 first, const gchar *first_id, gint64 last, const gchar *last_id)
{
  return at >= first && at <= last &&
    (at != first || !first_id || g_strcmp0(id, first_id) >= 0) &&
    (at != last || !last_id || g_strcmp0(id, last_id) <= 0);
}
