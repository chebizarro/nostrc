/* SPDX-License-Identifier: MIT */
#include "gnostr-reference-resolver-ndb.h"
#include <glib/gstdio.h>
#include <nostr-event.h>
#include <nostr/nip19/nip19.h>
#include <nostr-gobject-1.0/storage_ndb.h>

static const char key[] = "1111111111111111111111111111111111111111111111111111111111111111";
static const char other_key[] = "2222222222222222222222222222222222222222222222222222222222222222";

static gchar *ingest(int kind, const char *identifier, int timestamp,
                     const char *content, const char *secret)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, kind);
  nostr_event_set_created_at(event, timestamp);
  nostr_event_set_content(event, content);
  nostr_event_set_tags(event, nostr_tags_new(1, nostr_tag_new("d", identifier, NULL)));
  g_assert_cmpint(nostr_event_sign(event, secret), ==, 0);
  g_autofree gchar *json = nostr_event_serialize_compact(event);
  gchar *author = g_strdup(nostr_event_get_pubkey(event));
  nostr_event_free(event);
  g_assert_cmpint(storage_ndb_ingest_event_json_sync(json), ==, 0);
  return author;
}

static GnNostrResolvedNote *resolve(GnNostrReferenceResolver *resolver, int kind,
                                     gchar *author, const char *identifier)
{
  NostrEntityPointer pointer = {
    .public_key = author, .kind = kind, .identifier = (char *)identifier,
  };
  g_autofree gchar *naddr = NULL;
  g_assert_cmpint(nostr_nip19_encode_naddr(&pointer, &naddr), ==, 0);
  g_autoptr(GnNostrReference) reference = gn_nostr_reference_parse(naddr);
  g_assert_nonnull(reference);
  return gn_nostr_reference_resolver_resolve_local(resolver, reference);
}

static void test_address(void)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *dbdir = g_dir_make_tmp("gnostr-reference-XXXXXX", &error);
  g_assert_no_error(error);
  g_assert_cmpint(storage_ndb_init(dbdir,
      "{\"mapsize\":67108864,\"ingester_threads\":1}", &error), ==, 1);
  g_assert_no_error(error);

  const char *identifier = "article-\"quoted\"";
  g_autofree gchar *author = ingest(30023, identifier, 1700000000, "old", key);
  g_autofree gchar *new_author = ingest(30023, identifier, 1700000001, "new", key);
  g_autofree gchar *other_kind = ingest(30024, identifier, 1700000002, "other kind", key);
  g_autofree gchar *other_tag = ingest(30023, "other", 1700000003, "other tag", key);
  g_autofree gchar *other_author = ingest(30023, identifier, 1700000004, "other author", other_key);

  g_autoptr(GnNostrReferenceResolver) resolver =
      g_object_new(GNOSTR_TYPE_REFERENCE_RESOLVER_NDB, NULL);
  g_autoptr(GnNostrResolvedNote) hit = resolve(resolver, 30023, author, identifier);
  g_assert_nonnull(hit);
  g_assert_cmpstr(hit->event->content, ==, "new");
  g_assert_null(resolve(resolver, 30025, author, identifier));
  g_assert_null(resolve(resolver, 30024, other_author, identifier));
  g_assert_null(resolve(resolver, 30023, author, "missing"));

  g_autofree gchar *empty_tag = ingest(30023, "", 1700000005, "empty tag", key);
  g_autoptr(GnNostrResolvedNote) empty = resolve(resolver, 30023, author, "");
  g_assert_nonnull(empty);
  g_assert_cmpstr(empty->event->content, ==, "empty tag");

  storage_ndb_shutdown();
  g_autoptr(GDir) dir = g_dir_open(dbdir, 0, &error);
  g_assert_no_error(error);
  const gchar *name;
  while ((name = g_dir_read_name(dir))) {
    g_autofree gchar *path = g_build_filename(dbdir, name, NULL);
    g_assert_cmpint(g_remove(path), ==, 0);
  }
  g_assert_cmpint(g_rmdir(dbdir), ==, 0);
}

int main(int argc, char **argv)
{
  g_test_init(&argc, &argv, NULL);
  g_test_add_func("/gnostr/reference-resolver/local-naddr", test_address);
  return g_test_run();
}
