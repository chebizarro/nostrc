#include "gh-timeline-merge.h"

static GPtrArray *
merge(GhTimelinePlacement *values, guint count)
{
  g_autoptr(GArray) placements = g_array_sized_new(FALSE, FALSE, sizeof(*values), count);
  g_array_append_vals(placements, values, count);
  return gh_timeline_merge(placements);
}

static void
partitions(void)
{
  GhTimelinePlacement values[] = {
    { (gpointer)"early", 9, "f", NULL, 0, FALSE, FALSE },
    { (gpointer)"a", 10, "a", "turn-1", 9, FALSE, FALSE },
    { (gpointer)"b", 10, "b", NULL, 0, FALSE, FALSE },
    { (gpointer)"c", 10, "c", "turn-2", 30, FALSE, FALSE },
    { (gpointer)"d", 10, "d", "turn-1", 1, FALSE, FALSE },
    { (gpointer)"e", 10, "e", "turn-2", 20, FALSE, FALSE },
    { (gpointer)"timer", 10, NULL, NULL, 0, TRUE, FALSE },
  };
  g_autoptr(GPtrArray) ordered = merge(values, G_N_ELEMENTS(values));
  const gchar *expected[] = { "early", "d", "b", "e", "a", "c", "timer" };
  for (guint i = 0; i < G_N_ELEMENTS(expected); i++)
    g_assert_cmpstr(ordered->pdata[i], ==, expected[i]);
}

static void
reanchor(void)
{
  GhTimelinePlacement values[] = {
    { (gpointer)"before", 1, "a", NULL, 0, FALSE, FALSE },
    { (gpointer)"activity", 5, "b", "turn", 3, FALSE, FALSE },
    { (gpointer)"chat", 3, "c", NULL, 0, FALSE, FALSE },
    { (gpointer)"after", 6, "d", NULL, 0, FALSE, FALSE },
  };
  g_autoptr(GPtrArray) provisional = merge(values, G_N_ELEMENTS(values));
  g_assert_true(provisional->pdata[2] == values[1].item);
  values[1].at = 2;
  values[1].id = "root";
  values[1].seq = 1;
  g_autoptr(GPtrArray) rooted = merge(values, G_N_ELEMENTS(values));
  g_assert_true(rooted->pdata[1] == provisional->pdata[2]);
  GhTimelineSplice splice = gh_timeline_merge_splice(provisional, rooted);
  g_assert_cmpuint(splice.position, ==, 1);
  g_assert_cmpuint(splice.removed, ==, 2);
  g_assert_cmpuint(splice.added, ==, 2);
  /* Only presentation content changed: same placement and same row identity. */
  g_autoptr(GPtrArray) edited = merge(values, G_N_ELEMENTS(values));
  splice = gh_timeline_merge_splice(rooted, edited);
  g_assert_cmpuint(splice.removed, ==, 0);
  g_assert_cmpuint(splice.added, ==, 0);
}

static void
live_slot(void)
{
  GhTimelinePlacement values[] = {
    { (gpointer)"turn", 1, "a", "turn", 1, FALSE, FALSE },
    { (gpointer)"tool", 2, "b", "turn", 8, FALSE, FALSE },
    { (gpointer)"chat", 3, "c", NULL, 0, FALSE, FALSE },
    { (gpointer)"reasoning", 9, "d", "turn", 4, FALSE, TRUE },
    { (gpointer)"orphan", 0, "e", "missing", 1, FALSE, TRUE },
  };
  g_autoptr(GPtrArray) ordered = merge(values, G_N_ELEMENTS(values));
  const gchar *expected[] = { "turn", "reasoning", "tool", "chat", "orphan" };
  for (guint i = 0; i < G_N_ELEMENTS(expected); i++)
    g_assert_cmpstr(ordered->pdata[i], ==, expected[i]);
}

static void
boundary(void)
{
  g_assert_false(gh_timeline_merge_in_window(9, "z", 10, "b", 11, "y"));
  g_assert_false(gh_timeline_merge_in_window(10, "a", 10, "b", 11, "y"));
  g_assert_true(gh_timeline_merge_in_window(10, "b", 10, "b", 11, "y"));
  g_assert_true(gh_timeline_merge_in_window(11, "y", 10, "b", 11, "y"));
  g_assert_false(gh_timeline_merge_in_window(11, "z", 10, "b", 11, "y"));
  g_assert_true(gh_timeline_merge_in_window(10, "any", 10, NULL, 10, NULL));
}

int
main(int argc, char **argv)
{
  g_test_init(&argc, &argv, NULL);
  g_test_add_func("/groundhog/timeline-merge/partitions", partitions);
  g_test_add_func("/groundhog/timeline-merge/reanchor", reanchor);
  g_test_add_func("/groundhog/timeline-merge/live-slot", live_slot);
  g_test_add_func("/groundhog/timeline-merge/window-boundary", boundary);
  return g_test_run();
}
