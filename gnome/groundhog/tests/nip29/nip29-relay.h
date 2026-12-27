/* A local NIP-29 relay for Groundhog's group service tests (charter H2 for
 * groups): a libsoup WebSocket server on 127.0.0.1 with its own keypair.
 *
 *  - NIP-11: a plain GET of the relay URL (no Upgrade) returns
 *    {"self": <relay key>, ...}; nip11_no_key leaves the key out,
 *    nip11_pubkey_only gives only "pubkey" (an administrator's key, here a
 *    member's), nip11_redirect answers 302 to another host instead;
 *    nip11_software adds "software" (the relay implementation).
 *  - Groups: it signs 39000-39003 for each group with the relay key and
 *    replaces them (and pushes them to live subscriptions) on every change.
 *    partial_members makes the 39002 list the admins only (a subset).
 *  - REQ: every stored event matching the filters (each filter's limit
 *    honoured, and max_limit when set: the relay's own cap, whatever the
 *    REQ asks; newest first), then EOSE (none with hold_eose: a backfill
 *    cut off before its end); the subscription stays live. hold_reqs keeps
 *    each REQ unanswered (in held_reqs) until nip29_release_reqs() answers
 *    those still open, so an OK can be made to come before a REQ's answer.
 *  - hold_nip11 keeps Groundhog's NIP-11 GETs unanswered until
 *    nip29_release_nip11(), so the relay key can be made to come last.
 *  - EVENT: signed and verified; a known id is OK true "duplicate:". Kinds
 *    9-12 need a member author (OK false "restricted:") and every `previous`
 *    ref must name a stored event of the group ("invalid:"). 9021 follows
 *    the group's join policy (auto, pending: OK false "restricted: ... pending
 *    approval", deny: "blocked:") after the member ("duplicate:"), invite
 *    code and closed ("restricted: ... closed") checks; an admission emits a
 *    relay-signed 9000 and a new 39002. 9022 removes the author with a
 *    relay-signed 9001. 9000/9001/9002/9005/9009 need an admin whose role
 *    allows them ("admin": all, "moderator": 9005 only) and apply the change.
 *    A member's kind 5 deletes the events it names that its author signed
 *    (NIP-09) and is kept for the other members to read.
 *  - 9007 (allow_create): creates the group named by its h tag with the
 *    author as its "admin" (OK true); without allow_create "blocked:", for a
 *    group that exists "invalid:". 9002 sets name, about, private and
 *    closed as sent (the complete metadata, as NIP-29 edits replace it).
 *  - accept_lists: also a plain relay for replaceable lists (kinds
 *    10000-19999, e.g. the 10002 relay list and the NIP-51 kind-10009 group
 *    list): the newest per author and kind is kept (NIP-01: created_at,
 *    then the lowest id) and an older one is refused with OK false
 *    "invalid: have a newer one".
 *  - NIP-42 (require_auth): each connection gets a challenge; until it has
 *    authenticated, a REQ is CLOSED "auth-required:" and an EVENT is OK false
 *    "auth-required:". refuse_auth answers every AUTH with OK false.
 * Waits iterate the default main context; their deadlines are failure
 * bounds only. Header-only; include once per test executable. */
#ifndef GH_TEST_NIP29_RELAY_H
#define GH_TEST_NIP29_RELAY_H

#include "../gh-test-port.h"

#include <gio/gio.h>
#include <libsoup/soup.h>
#include <nostr-envelope.h>
#include <nostr-event.h>
#include <nostr-filter.h>
#include <nostr-keys.h>
#include <nostr-tag.h>
#include <stdlib.h>
#include <string.h>

typedef enum { NIP29_JOIN_AUTO, NIP29_JOIN_PENDING, NIP29_JOIN_DENY } Nip29JoinPolicy;

typedef struct {
  gchar *id;
  gchar *name;
  gchar *about;
  gboolean closed;
  gboolean private_;
  gboolean restricted;
  gboolean partial_members;
  Nip29JoinPolicy join_policy;
  GHashTable *members;  /* pubkey -> 1 */
  GHashTable *admins;   /* pubkey -> role */
  GHashTable *pending;  /* pubkey -> 1 */
  GPtrArray *invites;   /* codes */
  GPtrArray *extra_tags;/* GStrv tags added to every 39000 */
} Nip29TestGroup;

typedef struct {
  SoupWebsocketConnection *connection;
  gchar *sub_id;
  NostrFilters *filters;
} Nip29Sub;

/* A REQ frame not answered yet (hold_reqs). */
typedef struct {
  SoupWebsocketConnection *connection;
  gchar *sub_id;
  gchar *text;
} Nip29HeldReq;

typedef struct {
  SoupServer *server;
  gchar *url;
  gchar *sk;
  gchar *pk;
  gint64 clock;             /* created_at of the relay's own events */
  gboolean require_auth;
  gboolean refuse_auth;
  gboolean buzz, buzz_member, buzz_hold_claim, buzz_require_receipt;
  const gchar *buzz_policy, *buzz_refusal;
  SoupServerMessage *buzz_pending_claim;
  guint buzz_claims, buzz_accepts;
  guint buzz_presence_queries, buzz_presence_writes, buzz_typing_writes;
  gboolean buzz_hold_presence, buzz_refuse_typing;
  guint buzz_presence_status;
  gboolean buzz_edits, buzz_refuse_edit, buzz_drop_edit_ok, buzz_hold_edit_head;
  SoupServerMessage *buzz_pending_edit_head;
  guint buzz_edit_queries, buzz_edit_writes, buzz_edit_status;
  const gchar *buzz_edit_head_json;
  const gchar *buzz_presence_json;
  SoupServerMessage *buzz_pending_presence;
  gboolean buzz_read_v1, buzz_hold_read;
  guint buzz_read_gets, buzz_read_posts, buzz_read_status;
  const gchar *buzz_read_sidebar, *buzz_read_first_page, *buzz_read_outcomes, *buzz_read_retry;
  gchar *buzz_read_query, *buzz_read_body;
  SoupServerMessage *buzz_pending_read;
  const gchar *buzz_dm_open_id, *buzz_dm_moved_id, *buzz_dm_result;
  gboolean buzz_dm_lose_ok, buzz_dm_hold_visibility;
  guint buzz_dm_commands;
  gboolean buzz_forum, buzz_forum_hold, buzz_forum_late_auth;
  NostrEvent *buzz_forum_pending;
  SoupWebsocketConnection *buzz_forum_connection;
  GMainLoop *buzz_forum_wait;
  gboolean buzz_search;
  SoupWebsocketConnection *buzz_search_connection;
  gchar *buzz_search_id;
  guint buzz_search_reqs;
  GMainLoop *buzz_search_wait;
  gboolean buzz_admin, buzz_admin_hold_state;
  const gchar *buzz_admin_refusal;
  gboolean buzz_community, buzz_community_hold_ok, buzz_invites_hold;
  NostrEvent *buzz_community_event;
  SoupWebsocketConnection *buzz_community_connection;
  SoupServerMessage *buzz_invites_pending;
  gchar *buzz_community_icon, *buzz_invites_body, *buzz_invites_query;
  guint buzz_invites_gets, buzz_invites_posts, buzz_invites_status;
  const gchar *buzz_invites_response;
  GHashTable *buzz_claim_ids;
  gboolean hold_eose;       /* answer a REQ's stored events but never its EOSE */
  guint max_limit;          /* stored events per filter of a REQ's answer, at most; 0: none */
  gboolean nip11_no_key;
  gboolean nip11_pubkey_only; /* "pubkey" (an admin's key) but no "self" */
  const gchar *nip11_pubkey_only_key; /* that "pubkey" */
  gboolean nip11_redirect;
  gboolean nip11_huge;
  const gchar *nip11_software; /* NIP-11 "software", if set (default documents only) */
  gboolean allow_create;    /* 9007 creates groups (G20b) */
  gboolean accept_lists;    /* replaceable lists 10000-19999 (nostrc-90jof) */
  gboolean hold_reqs;       /* REQs wait for nip29_release_reqs() */
  gboolean hold_nip11;      /* Groundhog's NIP-11 GETs wait for nip29_release_nip11() */
  GPtrArray *held_reqs;     /* Nip29HeldReq, in arrival order */
  GPtrArray *held_nip11;    /* SoupServerMessage, paused */
  GPtrArray *connections;
  GPtrArray *events;        /* NostrEvent, stored */
  GHashTable *groups;       /* id -> Nip29TestGroup */
  GPtrArray *subs;          /* Nip29Sub */
  GPtrArray *received;      /* JSON of every EVENT frame received, in order */
  gint hold_write_kind;     /* Hold a member write before both OK and echo. */
  NostrEvent *held_write;
  SoupWebsocketConnection *held_write_connection;
  GPtrArray *ok_messages;   /* "<kind> <accepted> <message>" per answered EVENT */
  GPtrArray *auth_pubkeys;
  GPtrArray *req_frames;    /* every REQ frame text */
  guint reqs;
  guint closed_reqs;
  guint nip11_gets;         /* Groundhog's NIP-11 fetches (no user agent) */
  guint auth_ok;
  guint events_seen;
} Nip29Relay;

/* ---- groups ------------------------------------------------------------- */


/* An event's canonical id as an interned string: nostr_event_get_id()
 * returns a fresh allocation, and the fixture compares ids inline, so the
 * copy is interned (reachable for LSan, never freed) and the allocation
 * released. */
static inline const char *
nip29_event_id(NostrEvent *event)
{
  char *id = nostr_event_get_id(event);
  const char *interned = id ? g_intern_string(id) : NULL;
  free(id);
  return interned;
}

static G_GNUC_UNUSED void
nip29_group_free(gpointer data)
{
  Nip29TestGroup *group = data;
  g_free(group->id);
  g_free(group->name);
  g_free(group->about);
  g_hash_table_unref(group->members);
  g_hash_table_unref(group->admins);
  g_hash_table_unref(group->pending);
  g_ptr_array_unref(group->invites);
  g_ptr_array_unref(group->extra_tags);
  g_free(group);
}

static G_GNUC_UNUSED void
nip29_sub_free(gpointer data)
{
  Nip29Sub *sub = data;
  g_free(sub->sub_id);
  nostr_filters_free(sub->filters);
  g_free(sub);
}

static G_GNUC_UNUSED void
nip29_held_req_free(gpointer data)
{
  Nip29HeldReq *held = data;
  g_object_unref(held->connection);
  g_free(held->sub_id);
  g_free(held->text);
  g_free(held);
}

/* A frame to a client that may be closing its connection (the service
 * rebuilds a relay's REQ when its groups change): dropped unless open. */
static G_GNUC_UNUSED void
nip29_send(SoupWebsocketConnection *connection, const gchar *frame)
{
  if (soup_websocket_connection_get_state(connection) == SOUP_WEBSOCKET_STATE_OPEN)
    soup_websocket_connection_send_text(connection, frame);
}

static G_GNUC_UNUSED gchar *
nip29_event_json(NostrEvent *event)
{
  char *raw = nostr_event_serialize_compact(event);
  gchar *json = g_strdup(raw);
  free(raw);
  return json;
}

static G_GNUC_UNUSED const gchar *
nip29_tag_value(NostrEvent *event, const gchar *key)
{
  NostrTags *tags = nostr_event_get_tags(event);
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (nostr_tag_size(tag) >= 2 && g_strcmp0(nostr_tag_get(tag, 0), key) == 0)
      return nostr_tag_get(tag, 1);
  }
  return NULL;
}

static G_GNUC_UNUSED NostrTag *
nip29_tag_find(NostrEvent *event, const gchar *key)
{
  NostrTags *tags = nostr_event_get_tags(event);
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (nostr_tag_size(tag) >= 1 && g_strcmp0(nostr_tag_get(tag, 0), key) == 0)
      return tag;
  }
  return NULL;
}

/* Sends every live subscription that matches event its EVENT frame. */
static G_GNUC_UNUSED void
nip29_broadcast(Nip29Relay *relay, NostrEvent *event)
{
  g_autofree gchar *json = nip29_event_json(event);
  for (guint i = 0; i < relay->subs->len; i++) {
    Nip29Sub *sub = g_ptr_array_index(relay->subs, i);
    if (!nostr_filters_match(sub->filters, event))
      continue;
    g_autofree gchar *frame = g_strdup_printf("[\"EVENT\",\"%s\",%s]", sub->sub_id, json);
    if (soup_websocket_connection_get_state(sub->connection) == SOUP_WEBSOCKET_STATE_OPEN)
      soup_websocket_connection_send_text(sub->connection, frame);
  }
}

static G_GNUC_UNUSED gboolean
nip29_stored(Nip29Relay *relay, const gchar *id)
{
  for (guint i = 0; i < relay->events->len; i++)
    if (g_strcmp0(nip29_event_id(g_ptr_array_index(relay->events, i)), id) == 0)
      return TRUE;
  return FALSE;
}

/* Stores (taking ownership) and broadcasts; an addressable 3900x replaces the
 * previous one of its kind and d. A kind 5 (NIP-09, as relay29 on khatru
 * applies it) first deletes each event its `e` tags name that its own
 * author signed; anyone else's stays. */
static G_GNUC_UNUSED void
nip29_store(Nip29Relay *relay, NostrEvent *event)
{
  gint kind = nostr_event_get_kind(event);
  NostrTags *deletes = kind == 5 ? nostr_event_get_tags(event) : NULL;
  for (size_t t = 0; deletes && t < nostr_tags_size(deletes); t++) {
    NostrTag *tag = nostr_tags_get(deletes, t);
    if (nostr_tag_size(tag) < 2 || g_strcmp0(nostr_tag_get(tag, 0), "e") != 0)
      continue;
    for (guint i = relay->events->len; i > 0; i--) {
      NostrEvent *old = g_ptr_array_index(relay->events, i - 1);
      if (g_strcmp0(nip29_event_id(old), nostr_tag_get(tag, 1)) == 0 &&
          g_strcmp0(nostr_event_get_pubkey(old), nostr_event_get_pubkey(event)) == 0)
        g_ptr_array_remove_index(relay->events, i - 1);
    }
  }
  if ((kind >= 39000 && kind < 40000) || (relay->buzz && kind == 30622)) {
    const gchar *d = nip29_tag_value(event, "d");
    for (guint i = relay->events->len; i > 0; i--) {
      NostrEvent *old = g_ptr_array_index(relay->events, i - 1);
      if (nostr_event_get_kind(old) == kind && g_strcmp0(nip29_tag_value(old, "d"), d) == 0)
        g_ptr_array_remove_index(relay->events, i - 1);
    }
  }
  if (kind >= 10000 && kind < 20000) {
    for (guint i = relay->events->len; i > 0; i--) {
      NostrEvent *old = g_ptr_array_index(relay->events, i - 1);
      if (nostr_event_get_kind(old) == kind &&
          g_strcmp0(nostr_event_get_pubkey(old), nostr_event_get_pubkey(event)) == 0)
        g_ptr_array_remove_index(relay->events, i - 1);
    }
  }
  g_ptr_array_add(relay->events, event);
  nip29_broadcast(relay, event);
}

/* The stored replaceable event of kind by author, or NULL (borrowed). */
static G_GNUC_UNUSED NostrEvent *
nip29_stored_list(Nip29Relay *relay, gint kind, const gchar *author)
{
  for (guint i = 0; i < relay->events->len; i++) {
    NostrEvent *event = g_ptr_array_index(relay->events, i);
    if (nostr_event_get_kind(event) == kind &&
        g_strcmp0(nostr_event_get_pubkey(event), author) == 0)
      return event;
  }
  return NULL;
}

/* The relay's clock for what it signs now: real time, strictly increasing.
 * History posted before a test's join uses nip29_past() instead. */
static G_GNUC_UNUSED gint64
nip29_now(Nip29Relay *relay)
{
  relay->clock = MAX(relay->clock + 1, g_get_real_time() / G_USEC_PER_SEC);
  return relay->clock;
}

static G_GNUC_UNUSED gint64
nip29_past(Nip29Relay *relay)
{
  static gint64 offset;
  (void)relay;
  return g_get_real_time() / G_USEC_PER_SEC - 3600 + ++offset;
}

/* A relay-signed event of kind with tags (taken). */
static G_GNUC_UNUSED NostrEvent *
nip29_relay_sign(Nip29Relay *relay, gint kind, NostrTags *tags, const gchar *content)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, kind);
  nostr_event_set_created_at(event, nip29_now(relay));
  nostr_event_set_content(event, content ? content : "");
  nostr_event_set_tags(event, tags);
  g_assert_cmpint(nostr_event_sign(event, relay->sk), ==, 0);
  return event;
}

static G_GNUC_UNUSED void
nip29_publish_state(Nip29Relay *relay, Nip29TestGroup *group)
{
  NostrTags *meta = nostr_tags_new(0);
  nostr_tags_append(meta, nostr_tag_new("d", group->id, NULL));
  if (group->name)
    nostr_tags_append(meta, nostr_tag_new("name", group->name, NULL));
  if (relay->buzz) {
    const gchar *type = g_object_get_data(G_OBJECT(relay->server), group->id);
    nostr_tags_append(meta, nostr_tag_new("t", type ? type : "stream", NULL));
    nostr_tags_append(meta, nostr_tag_new("P", relay->pk, NULL));
    nostr_tags_append(meta, nostr_tag_new("created_at", "1700000000", NULL));
    nostr_tags_append(meta, nostr_tag_new("join_role", "member", NULL));
    if (!group->private_)
      nostr_tags_append(meta, nostr_tag_new("public", NULL));
  }
  if (group->about)
    nostr_tags_append(meta, nostr_tag_new("about", group->about, NULL));
  if (group->private_)
    nostr_tags_append(meta, nostr_tag_new("private", NULL));
  if (group->restricted)
    nostr_tags_append(meta, nostr_tag_new("restricted", NULL));
  if (group->closed)
    nostr_tags_append(meta, nostr_tag_new("closed", NULL));
  for (guint i = 0; i < group->extra_tags->len; i++) {
    const gchar *const *extra = g_ptr_array_index(group->extra_tags, i);
    NostrTag *tag = nostr_tag_new(extra[0], NULL);
    for (guint j = 1; extra[j]; j++)
      nostr_tag_append(tag, extra[j]);
    nostr_tags_append(meta, tag);
  }
  nip29_store(relay, nip29_relay_sign(relay, 39000, meta, NULL));

  NostrTags *admins = nostr_tags_new(0);
  nostr_tags_append(admins, nostr_tag_new("d", group->id, NULL));
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init(&iter, group->admins);
  while (g_hash_table_iter_next(&iter, &key, &value))
    nostr_tags_append(admins, nostr_tag_new("p", key, value, NULL));
  nip29_store(relay, nip29_relay_sign(relay, 39001, admins, NULL));

  NostrTags *members = nostr_tags_new(0);
  nostr_tags_append(members, nostr_tag_new("d", group->id, NULL));
  if (relay->buzz) {
    const gchar *type = g_object_get_data(G_OBJECT(relay->server), group->id);
    nostr_tags_append(members, nostr_tag_new("t", type ? type : "stream", NULL));
    nostr_tags_append(members, nostr_tag_new("P", relay->pk, NULL));
  }
  g_hash_table_iter_init(&iter, group->members);
  while (g_hash_table_iter_next(&iter, &key, NULL)) {
    if (group->partial_members && !g_hash_table_contains(group->admins, key))
      continue;
    if (relay->buzz_admin) {
      const gchar *role = g_hash_table_lookup(group->admins, key);
      nostr_tags_append(members, nostr_tag_new("p", key, "", role ? role : "member", NULL));
    } else {
      nostr_tags_append(members, nostr_tag_new("p", key, NULL));
    }
  }
  nip29_store(relay, nip29_relay_sign(relay, 39002, members, NULL));

  if (relay->buzz)
    return;
  NostrTags *roles = nostr_tags_new(0);
  nostr_tags_append(roles, nostr_tag_new("d", group->id, NULL));
  nostr_tags_append(roles, nostr_tag_new("role", "admin", "everything", NULL));
  nostr_tags_append(roles, nostr_tag_new("role", "moderator", "deletes messages", NULL));
  nip29_store(relay, nip29_relay_sign(relay, 39003, roles, NULL));
}

static G_GNUC_UNUSED Nip29TestGroup *
nip29_add_group(Nip29Relay *relay, const gchar *id, const gchar *name)
{
  Nip29TestGroup *group = g_new0(Nip29TestGroup, 1);
  group->id = g_strdup(id);
  group->name = g_strdup(name);
  group->members = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  group->admins = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  group->pending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  group->invites = g_ptr_array_new_with_free_func(g_free);
  group->extra_tags = g_ptr_array_new_with_free_func((GDestroyNotify)g_strfreev);
  g_hash_table_replace(relay->groups, group->id, group);
  if (!(relay->buzz_admin && relay->buzz_admin_hold_state))
    nip29_publish_state(relay, group);
  return group;
}

static G_GNUC_UNUSED void
nip29_set_member(Nip29Relay *relay, Nip29TestGroup *group, const gchar *pubkey, const gchar *role)
{
  g_hash_table_add(group->members, g_strdup(pubkey));
  g_hash_table_remove(group->pending, pubkey);
  if (role)
    g_hash_table_replace(group->admins, g_strdup(pubkey), g_strdup(role));
  nip29_publish_state(relay, group);
}

/* A member signs something into the group (an event from someone else). */
static G_GNUC_UNUSED NostrEvent *
nip29_member_event(const gchar *sk, gint kind, gint64 created_at, const gchar *group_id,
                   const gchar *content)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, kind);
  nostr_event_set_created_at(event, created_at);
  nostr_event_set_content(event, content);
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("h", group_id, NULL));
  nostr_event_set_tags(event, tags);
  g_assert_cmpint(nostr_event_sign(event, sk), ==, 0);
  return event;
}

/* A member's reply to an earlier event: kind 9 with q and e tags (NIP-29/NIP-C7),
 * and optionally a previous tag citing an earlier event of the group. */
static G_GNUC_UNUSED NostrEvent *
nip29_member_reply(const gchar *sk, gint64 created_at, const gchar *group_id,
                   const gchar *content, const gchar *reply_to_id,
                   const gchar *reply_to_pubkey, const gchar *previous_id)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 9);
  nostr_event_set_created_at(event, created_at);
  nostr_event_set_content(event, content);
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("h", group_id, NULL));
  /* q: the root event being replied to (NIP-C7, used by NIP-29 clients). */
  if (reply_to_id)
    nostr_tags_append(tags, nostr_tag_new("q", reply_to_id, NULL));
  /* e: the event being replied to (NIP-10 marker convention). */
  if (reply_to_id)
    nostr_tags_append(tags, nostr_tag_new("e", reply_to_id, "", "reply", NULL));
  /* p: the author of the replied-to event, for notifications. */
  if (reply_to_pubkey)
    nostr_tags_append(tags, nostr_tag_new("p", reply_to_pubkey, NULL));
  /* previous: the last events the author saw, so the relay can order them. */
  if (previous_id)
    nostr_tags_append(tags, nostr_tag_new("previous", previous_id, NULL));
  nostr_event_set_tags(event, tags);
  g_assert_cmpint(nostr_event_sign(event, sk), ==, 0);
  return event;
}

/* An admin's decision on a pending join: a relay-signed 9000 and 39002. */
static G_GNUC_UNUSED void
nip29_admit(Nip29Relay *relay, Nip29TestGroup *group, const gchar *pubkey)
{
  g_hash_table_add(group->members, g_strdup(pubkey));
  g_hash_table_remove(group->pending, pubkey);
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("h", group->id, NULL));
  nostr_tags_append(tags, nostr_tag_new("p", pubkey, NULL));
  nip29_store(relay, nip29_relay_sign(relay, 9000, tags, NULL));
  nip29_publish_state(relay, group);
}

static G_GNUC_UNUSED void
nip29_remove(Nip29Relay *relay, Nip29TestGroup *group, const gchar *pubkey, const gchar *why)
{
  g_hash_table_remove(group->members, pubkey);
  g_hash_table_remove(group->admins, pubkey);
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("h", group->id, NULL));
  nostr_tags_append(tags, nostr_tag_new("p", pubkey, NULL));
  nip29_store(relay, nip29_relay_sign(relay, 9001, tags, why));
  nip29_publish_state(relay, group);
}

/* ---- wire ---------------------------------------------------------------- */

static G_GNUC_UNUSED void
nip29_ok(Nip29Relay *relay, SoupWebsocketConnection *connection, NostrEvent *event,
         gboolean accepted, const gchar *message)
{
  g_ptr_array_add(relay->ok_messages, g_strdup_printf("%d %s %s", nostr_event_get_kind(event),
                                                      accepted ? "true" : "false", message));
  g_autofree gchar *frame = g_strdup_printf("[\"OK\",\"%s\",%s,\"%s\"]",
                                            nip29_event_id(event),
                                            accepted ? "true" : "false", message);
  nip29_send(connection, frame);
}

static G_GNUC_UNUSED gboolean
nip29_authed(SoupWebsocketConnection *connection)
{
  return g_object_get_data(G_OBJECT(connection), "authed") != NULL;
}

static G_GNUC_UNUSED gboolean
nip29_previous_known(Nip29Relay *relay, NostrEvent *event)
{
  NostrTag *previous = nip29_tag_find(event, "previous");
  for (size_t i = 1; previous && i < nostr_tag_size(previous); i++) {
    const gchar *ref = nostr_tag_get(previous, i);
    gboolean found = FALSE;
    for (guint j = 0; j < relay->events->len && !found; j++)
      found = g_str_has_prefix(nip29_event_id(g_ptr_array_index(relay->events, j)), ref);
    if (!found || strlen(ref) != 8)
      return FALSE;
  }
  return TRUE;
}

/* role may perform kind? */
static G_GNUC_UNUSED gboolean
nip29_role_allows(const gchar *role, gint kind)
{
  if (g_strcmp0(role, "admin") == 0)
    return TRUE;
  return g_strcmp0(role, "moderator") == 0 && kind == 9005;
}

#ifdef GH_TEST_BUZZ
#include "../buzz/buzz-dm-relay.h"
#include "../buzz/buzz-admin-relay.h"
#endif

static NostrEvent *
nip29_forum_target(Nip29Relay *relay, const gchar *id)
{
  for (guint i = 0; id && i < relay->events->len; i++) {
    NostrEvent *event = g_ptr_array_index(relay->events, i);
    if (g_str_equal(nip29_event_id(event), id))
      return event;
  }
  return NULL;
}

static G_GNUC_UNUSED void
nip29_on_event(Nip29Relay *relay, SoupWebsocketConnection *connection, NostrEvent *event)
{
  gint kind = nostr_event_get_kind(event);
#ifdef GH_TEST_BUZZ
  if (relay->buzz && relay->buzz_dm_open_id && kind >= 41010 && kind <= 41012) {
    buzz_dm_command(relay, connection, event, kind);
    return;
  }
  if (relay->buzz && relay->buzz_community && buzz_community_handle(relay, connection, event))
    return;
  if (relay->buzz && relay->buzz_admin && buzz_admin_handle(relay, connection, event))
    return;
#endif
  const gchar *author = nostr_event_get_pubkey(event);
  Nip29TestGroup *group = g_hash_table_lookup(relay->groups, nip29_tag_value(event, "h")
                                                               ? nip29_tag_value(event, "h") : "");
  if (relay->buzz && (kind == 20001 || kind == 20002)) {
    gboolean accepted = kind == 20001 || (!relay->buzz_refuse_typing &&
      group && g_hash_table_contains(group->members, author));
    nip29_ok(relay, connection, event, accepted, accepted ? "" : "restricted: channel membership");
    if (accepted)
      nip29_broadcast(relay, event);
    nostr_event_free(event);
    return;
  }
  if (nip29_stored(relay, nip29_event_id(event))) {
    nip29_ok(relay, connection, event, TRUE, "duplicate: already have this event");
    nostr_event_free(event);
    return;
  }
  if (relay->accept_lists && kind >= 10000 && kind < 20000) {
    NostrEvent *old = nip29_stored_list(relay, kind, author);
    if (old && (nostr_event_get_created_at(old) > nostr_event_get_created_at(event) ||
                (nostr_event_get_created_at(old) == nostr_event_get_created_at(event) &&
                 g_strcmp0(nip29_event_id(old), nip29_event_id(event)) < 0))) {
      nip29_ok(relay, connection, event, FALSE, "invalid: have a newer one");
      nostr_event_free(event);
      return;
    }
    nip29_ok(relay, connection, event, TRUE, "");
    nip29_store(relay, event);
    return;
  }
  if (kind == 9007) {
    const gchar *id = nip29_tag_value(event, "h");
    if (!relay->allow_create) {
      nip29_ok(relay, connection, event, FALSE, "blocked: group creation is not allowed here");
    } else if (group) {
      nip29_ok(relay, connection, event, FALSE, "invalid: group already exists");
    } else {
      nip29_store(relay, event);
      nip29_ok(relay, connection, event, TRUE, "");
      Nip29TestGroup *created = nip29_add_group(relay, id, NULL);
      nip29_set_member(relay, created, author, "admin");
      return;
    }
    nostr_event_free(event);
    return;
  }
  if (!group) {
    nip29_ok(relay, connection, event, FALSE, "invalid: no such group");
    nostr_event_free(event);
    return;
  }
  gboolean member = g_hash_table_contains(group->members, author);
  if (!nip29_previous_known(relay, event)) {
    nip29_ok(relay, connection, event, FALSE, "invalid: unknown previous reference");
    nostr_event_free(event);
    return;
  }
  if (kind == 9021) {
    const gchar *code = nip29_tag_value(event, "code");
    gboolean invited = FALSE;
    for (guint i = 0; code && i < group->invites->len; i++)
      invited = g_str_equal(g_ptr_array_index(group->invites, i), code);
    if (member) {
      nip29_ok(relay, connection, event, FALSE, "duplicate: already a member");
    } else if (invited || (!group->closed && group->join_policy == NIP29_JOIN_AUTO)) {
      nip29_store(relay, event);
      nip29_ok(relay, connection, event, TRUE, "");
      nip29_admit(relay, group, author);
      return;
    } else if (group->closed) {
      nip29_ok(relay, connection, event, FALSE, "restricted: this group is closed");
    } else if (group->join_policy == NIP29_JOIN_PENDING) {
      g_hash_table_add(group->pending, g_strdup(author));
      nip29_ok(relay, connection, event, FALSE,
               "restricted: your join request is pending approval");
    } else {
      nip29_ok(relay, connection, event, FALSE, "blocked: you may not join this group");
    }
    nostr_event_free(event);
    return;
  }
  if (kind == 9022) {
    if (!member) {
      nip29_ok(relay, connection, event, FALSE, "invalid: not a member");
      nostr_event_free(event);
      return;
    }
    nip29_store(relay, event);
    nip29_ok(relay, connection, event, TRUE, "");
    nip29_remove(relay, group, author, "left");
    return;
  }
  if (kind >= 9000 && kind <= 9020) {
    const gchar *role = g_hash_table_lookup(group->admins, author);
    if (!nip29_role_allows(role, kind)) {
      nip29_ok(relay, connection, event, FALSE, "restricted: you are not allowed to do that");
      nostr_event_free(event);
      return;
    }
    const gchar *p = nip29_tag_value(event, "p");
    if (kind == 9000 && p) {
      g_hash_table_add(group->members, g_strdup(p));
      NostrTag *tag = nip29_tag_find(event, "p");
      if (nostr_tag_size(tag) >= 3)
        g_hash_table_replace(group->admins, g_strdup(p), g_strdup(nostr_tag_get(tag, 2)));
    } else if (kind == 9001 && p) {
      g_hash_table_remove(group->members, p);
      g_hash_table_remove(group->admins, p);
    } else if (kind == 9002) {
      g_free(group->name);
      group->name = g_strdup(nip29_tag_value(event, "name"));
      g_free(group->about);
      group->about = g_strdup(nip29_tag_value(event, "about"));
      group->closed = nip29_tag_find(event, "closed") != NULL;
      group->private_ = nip29_tag_find(event, "private") != NULL;
      g_ptr_array_set_size(group->extra_tags, 0);
      NostrTags *tags = nostr_event_get_tags(event);
      static const gchar *const known[] = { "h", "previous", "name", "picture", "banner",
                                            "about", "private", "restricted", "hidden",
                                            "closed", "livekit", "supported_kinds", "parent",
                                            "child", NULL };
      for (size_t i = 0; i < nostr_tags_size(tags); i++) {
        NostrTag *tag = nostr_tags_get(tags, i);
        if (g_strv_contains(known, nostr_tag_get(tag, 0)))
          continue;
        GStrv copy = g_new0(gchar *, nostr_tag_size(tag) + 1);
        for (size_t j = 0; j < nostr_tag_size(tag); j++)
          copy[j] = g_strdup(nostr_tag_get(tag, j));
        g_ptr_array_add(group->extra_tags, copy);
      }
    } else if (kind == 9005) {
      const gchar *e = nip29_tag_value(event, "e");
      for (guint i = relay->events->len; e && i > 0; i--)
        if (g_strcmp0(nip29_event_id(g_ptr_array_index(relay->events, i - 1)), e) == 0)
          g_ptr_array_remove_index(relay->events, i - 1);
    } else if (kind == 9009) {
      g_ptr_array_add(group->invites, g_strdup(nip29_tag_value(event, "code")));
    }
    nip29_store(relay, event);
    nip29_ok(relay, connection, event, TRUE, "");
    nip29_publish_state(relay, group);
    return;
  }
  if (relay->buzz && relay->buzz_edits && kind == 40003) {
    relay->buzz_edit_writes++;
    const gchar *target = nip29_tag_value(event, "e");
    gboolean allowed = FALSE;
    for (guint i = 0; target && i < relay->events->len; i++) {
      NostrEvent *original = g_ptr_array_index(relay->events, i);
      if (g_ascii_strcasecmp(target, nip29_event_id(original)) == 0 &&
          g_strcmp0(nip29_tag_value(original, "h"), nip29_tag_value(event, "h")) == 0 &&
          g_strcmp0(nostr_event_get_pubkey(original), nostr_event_get_pubkey(event)) == 0) {
        allowed = TRUE;
        break;
      }
    }
    if (allowed && member && relay->buzz_drop_edit_ok) {
      g_ptr_array_add(relay->events, event); /* committed without echo or OK */
      soup_websocket_connection_close(connection, SOUP_WEBSOCKET_CLOSE_GOING_AWAY, "fixture lost OK");
    } else if (allowed && member && !relay->buzz_refuse_edit) {
      nip29_store(relay, event);
      nip29_ok(relay, connection, event, TRUE, "");
    } else {
      nip29_ok(relay, connection, event, FALSE, "restricted: edit target unavailable");
      nostr_event_free(event);
    }
    return;
  }
  if (relay->buzz && relay->buzz_forum && kind >= 45001 && kind <= 45003) {
    const gchar *type = g_object_get_data(G_OBJECT(relay->server), group->id);
    const gchar *target_id = nip29_tag_value(event, "e");
    NostrEvent *target = nip29_forum_target(relay, target_id);
    gint target_kind = target ? nostr_event_get_kind(target) : 0;
    const gchar *body = nostr_event_get_content(event);
    gboolean valid = member && g_strcmp0(type, "forum") == 0;
    if (kind != 45001)
      valid &= target && (target_kind == 45001 || target_kind == 45003) &&
        g_strcmp0(nip29_tag_value(target, "h"), group->id) == 0;
    if (kind == 45002)
      valid &= g_strcmp0(body, "+") == 0 || g_strcmp0(body, "-") == 0;
    if (!valid) {
      nip29_ok(relay, connection, event, FALSE, "restricted: forum target or author unavailable");
      nostr_event_free(event);
    } else if (relay->buzz_forum_hold) {
      g_assert_null(relay->buzz_forum_pending);
      relay->buzz_forum_pending = event;
      relay->buzz_forum_connection = g_object_ref(connection);
      if (relay->buzz_forum_wait)
        g_main_loop_quit(relay->buzz_forum_wait);
    } else {
      nip29_store(relay, event);
      nip29_ok(relay, connection, event, TRUE, "");
    }
    return;
  }
  if (kind == 5 || kind == 7 || (relay->buzz ? (kind == 9 || kind == 40002)
                                               : (kind >= 9 && kind <= 12))) {
    if (!member) {
      nip29_ok(relay, connection, event, FALSE, "restricted: only members can write");
      nostr_event_free(event);
      return;
    }
    if (relay->hold_write_kind == kind) {
      g_assert_null(relay->held_write);
      relay->held_write = event;
      relay->held_write_connection = g_object_ref(connection);
      return;
    }
    nip29_store(relay, event);
    nip29_ok(relay, connection, event, TRUE, "");
    return;
  }
  nip29_ok(relay, connection, event, FALSE, "blocked: kind not supported");
  nostr_event_free(event);
}

static G_GNUC_UNUSED void
nip29_on_req(Nip29Relay *relay, SoupWebsocketConnection *connection, const gchar *text)
{
  relay->reqs++;
  g_ptr_array_add(relay->req_frames, g_strdup(text));
  NostrEnvelope *envelope = nostr_envelope_parse(text);
  g_assert_nonnull(envelope);
  g_assert_cmpint(nostr_envelope_get_type(envelope), ==, NOSTR_ENVELOPE_REQ);
  NostrReqEnvelope *req = (NostrReqEnvelope *)envelope;
  const gchar *sub_id = nostr_req_envelope_get_subscription_id(req);
  if (relay->require_auth && !nip29_authed(connection)) {
    relay->closed_reqs++;
    g_autofree gchar *frame = g_strdup_printf(
      "[\"CLOSED\",\"%s\",\"auth-required: this group is private\"]", sub_id);
    nip29_send(connection, frame);
    if (g_object_steal_data(G_OBJECT(connection), "forum-late-auth")) {
      const gchar *challenge = g_object_get_data(G_OBJECT(connection), "challenge");
      g_autofree gchar *auth = g_strdup_printf("[\"AUTH\",\"%s\"]", challenge);
      nip29_send(connection, auth);
    }
    nostr_envelope_free(envelope);
    return;
  }
  if (relay->buzz && relay->buzz_search && req->filters->count == 1 &&
      nostr_filter_get_search(&req->filters->filters[0])) {
    /* Hold this one-shot answer for the test, never register for live fan-out. */
    g_set_object(&relay->buzz_search_connection, connection);
    g_free(relay->buzz_search_id);
    relay->buzz_search_id = g_strdup(sub_id);
    relay->buzz_search_reqs++;
    if (relay->buzz_search_wait)
      g_main_loop_quit(relay->buzz_search_wait);
    nostr_envelope_free(envelope);
    return;
  }
  for (guint i = relay->subs->len; i > 0; i--) {
    Nip29Sub *old = g_ptr_array_index(relay->subs, i - 1);
    if (old->connection == connection && g_str_equal(old->sub_id, sub_id))
      g_ptr_array_remove_index(relay->subs, i - 1);
  }
  Nip29Sub *sub = g_new0(Nip29Sub, 1);
  sub->connection = connection;
  sub->sub_id = g_strdup(sub_id);
  sub->filters = req->filters;
  req->filters = NULL;
  g_ptr_array_add(relay->subs, sub);
  /* Stored matches, each filter's limit taken from the newest. */
  g_autoptr(GHashTable) sent = g_hash_table_new(g_str_hash, g_str_equal);
  for (size_t f = 0; f < sub->filters->count; f++) {
    NostrFilter *filter = &sub->filters->filters[f];
    int limit = nostr_filter_get_limit(filter);
    if (relay->max_limit && (limit <= 0 || (guint)limit > relay->max_limit))
      limit = (int)relay->max_limit;
    int taken = 0;
    for (guint i = relay->events->len; i > 0; i--) {
      NostrEvent *event = g_ptr_array_index(relay->events, i - 1);
      if (!nostr_filter_matches(filter, event))
        continue;
      if (limit > 0 && taken >= limit)
        break;
      taken++;
      if (!g_hash_table_add(sent, (gpointer)nip29_event_id(event)))
        continue;
      g_autofree gchar *json = nip29_event_json(event);
      g_autofree gchar *frame = g_strdup_printf("[\"EVENT\",\"%s\",%s]", sub_id, json);
      nip29_send(connection, frame);
    }
  }
  if (!relay->hold_eose) {
    g_autofree gchar *eose = g_strdup_printf("[\"EOSE\",\"%s\"]", sub_id);
    nip29_send(connection, eose);
  }
  nostr_envelope_free(envelope);
}

static G_GNUC_UNUSED gchar *
nip29_frame_json(const gchar *text, const gchar *prefix)
{
  gsize length = strlen(text);
  gsize skip = strlen(prefix);
  if (!g_str_has_prefix(text, prefix) || length <= skip || text[length - 1] != ']')
    return NULL;
  return g_strndup(text + skip, length - skip - 1);
}

static G_GNUC_UNUSED void
nip29_on_message(SoupWebsocketConnection *connection, SoupWebsocketDataType type, GBytes *message,
                 gpointer data)
{
  Nip29Relay *relay = data;
  if (type != SOUP_WEBSOCKET_DATA_TEXT)
    return;
  gsize length;
  const gchar *bytes = g_bytes_get_data(message, &length);
  g_autofree gchar *text = g_strndup(bytes, length);
  if (g_str_has_prefix(text, "[\"REQ\"") && relay->hold_reqs) {
    NostrEnvelope *envelope = nostr_envelope_parse(text);
    g_assert_nonnull(envelope);
    Nip29HeldReq *held = g_new0(Nip29HeldReq, 1);
    held->connection = g_object_ref(connection);
    held->sub_id = g_strdup(
      nostr_req_envelope_get_subscription_id((NostrReqEnvelope *)envelope));
    held->text = g_steal_pointer(&text);
    g_ptr_array_add(relay->held_reqs, held);
    nostr_envelope_free(envelope);
  } else if (g_str_has_prefix(text, "[\"REQ\"")) {
    nip29_on_req(relay, connection, text);
  } else if (g_str_has_prefix(text, "[\"CLOSE\"")) {
    for (guint i = relay->subs->len; i > 0; i--) {
      Nip29Sub *sub = g_ptr_array_index(relay->subs, i - 1);
      if (sub->connection == connection && strstr(text, sub->sub_id))
        g_ptr_array_remove_index(relay->subs, i - 1);
    }
    for (guint i = relay->held_reqs->len; i > 0; i--) {
      Nip29HeldReq *held = g_ptr_array_index(relay->held_reqs, i - 1);
      if (held->connection == connection && strstr(text, held->sub_id))
        g_ptr_array_remove_index(relay->held_reqs, i - 1);
    }
  } else if (g_str_has_prefix(text, "[\"EVENT\"")) {
    g_autofree gchar *json = nip29_frame_json(text, "[\"EVENT\",");
    NostrEvent *event = nostr_event_new();
    gchar id[65];
    g_assert_nonnull(json);
    g_assert_cmpint(nostr_event_deserialize_signed(event, json, NULL), ==,
                    NOSTR_EVENT_VALIDATION_OK);
    g_assert_cmpint(nostr_event_validate(event, id), ==, NOSTR_EVENT_VALIDATION_OK);
    relay->events_seen++;
    if (relay->buzz) {
      relay->buzz_presence_writes += nostr_event_get_kind(event) == 20001;
      relay->buzz_typing_writes += nostr_event_get_kind(event) == 20002;
    }
    g_ptr_array_add(relay->received, g_strdup(json));
    if (relay->require_auth && !nip29_authed(connection)) {
      nip29_ok(relay, connection, event, FALSE, "auth-required: sign in to write");
      nostr_event_free(event);
      return;
    }
    nip29_on_event(relay, connection, event);
  } else if (g_str_has_prefix(text, "[\"AUTH\"")) {
    g_autofree gchar *json = nip29_frame_json(text, "[\"AUTH\",");
    NostrEvent *event = nostr_event_new();
    gchar id[65] = { 0 };
    const gchar *challenge = g_object_get_data(G_OBJECT(connection), "challenge");
    gboolean valid = json &&
      nostr_event_deserialize_signed(event, json, NULL) == NOSTR_EVENT_VALIDATION_OK &&
      nostr_event_validate(event, id) == NOSTR_EVENT_VALIDATION_OK &&
      nostr_event_get_kind(event) == 22242 &&
      g_strcmp0(nip29_tag_value(event, "challenge"), challenge) == 0 &&
      g_strcmp0(nip29_tag_value(event, "relay"), relay->url) == 0;
    g_assert_true(valid); /* Groundhog never sends an unverified AUTH */
    g_ptr_array_add(relay->auth_pubkeys, g_strdup(nostr_event_get_pubkey(event)));
    g_autofree gchar *frame = NULL;
    if (relay->buzz && g_object_get_data(G_OBJECT(connection), "auth-attempted")) {
      frame = g_strdup_printf("[\"OK\",\"%s\",false,\"auth-required: %s\"]", id,
        nip29_authed(connection) ? "already authenticated" : "authentication already failed");
    } else if (relay->buzz && (!relay->buzz_member || relay->buzz_refusal)) {
      frame = g_strdup_printf("[\"OK\",\"%s\",false,\"%s\"]", id,
        relay->buzz_refusal ? relay->buzz_refusal : "restricted: not a relay member");
    } else if (relay->refuse_auth) {
      frame = g_strdup_printf("[\"OK\",\"%s\",false,\"restricted: not today\"]", id);
    } else {
      relay->auth_ok++;
      g_object_set_data(G_OBJECT(connection), "authed", GINT_TO_POINTER(1));
      frame = g_strdup_printf("[\"OK\",\"%s\",true,\"\"]", id);
    }
    g_object_set_data(G_OBJECT(connection), "auth-attempted", GINT_TO_POINTER(1));
    nip29_send(connection, frame);
    nostr_event_free(event);
  }
}

static G_GNUC_UNUSED void
nip29_on_closed(SoupWebsocketConnection *connection, gpointer data)
{
  Nip29Relay *relay = data;
  for (guint i = relay->subs->len; i > 0; i--) {
    Nip29Sub *sub = g_ptr_array_index(relay->subs, i - 1);
    if (sub->connection == connection)
      g_ptr_array_remove_index(relay->subs, i - 1);
  }
  for (guint i = relay->held_reqs->len; i > 0; i--) {
    Nip29HeldReq *held = g_ptr_array_index(relay->held_reqs, i - 1);
    if (held->connection == connection)
      g_ptr_array_remove_index(relay->held_reqs, i - 1);
  }
}

/* Answers the held REQs whose connections are still open, in order; later
 * REQs are answered at once. */
static G_GNUC_UNUSED void
nip29_release_reqs(Nip29Relay *relay)
{
  relay->hold_reqs = FALSE;
  g_autoptr(GPtrArray) held = relay->held_reqs;
  relay->held_reqs = g_ptr_array_new_with_free_func(nip29_held_req_free);
  for (guint i = 0; i < held->len; i++) {
    Nip29HeldReq *req = g_ptr_array_index(held, i);
    if (soup_websocket_connection_get_state(req->connection) == SOUP_WEBSOCKET_STATE_OPEN)
      nip29_on_req(relay, req->connection, req->text);
  }
}

static G_GNUC_UNUSED void
nip29_on_websocket(SoupServer *server, SoupServerMessage *message, const char *path,
                   SoupWebsocketConnection *connection, gpointer data)
{
  (void)server;
  (void)message;
  (void)path;
  Nip29Relay *relay = data;
  g_ptr_array_add(relay->connections, g_object_ref(connection));
  g_signal_connect(connection, "message", G_CALLBACK(nip29_on_message), relay);
  g_signal_connect(connection, "closed", G_CALLBACK(nip29_on_closed), relay);
  if (relay->require_auth) {
    static guint counter;
    gchar *challenge = g_strdup_printf("nip29-challenge-%u", ++counter);
    g_object_set_data_full(G_OBJECT(connection), "challenge", challenge, g_free);
    if (relay->buzz && relay->buzz_forum_late_auth)
      g_object_set_data(G_OBJECT(connection), "forum-late-auth", GINT_TO_POINTER(1));
    else {
      g_autofree gchar *frame = g_strdup_printf("[\"AUTH\",\"%s\"]", challenge);
      nip29_send(connection, frame);
    }
  }
}

static G_GNUC_UNUSED void
nip29_nip11_answer(Nip29Relay *relay, SoupServerMessage *message)
{
  if (relay->nip11_redirect) {
    soup_server_message_set_redirect(message, SOUP_STATUS_FOUND, "http://127.0.0.2:9/relay");
    return;
  }
  if (relay->nip11_huge) {
    g_autofree gchar *filler = g_strnfill(70000, 'x');
    g_autofree gchar *huge = g_strdup_printf("{\"self\":\"%s\",\"description\":\"%s\"}",
                                             relay->pk, filler);
    soup_server_message_set_status(message, SOUP_STATUS_OK, NULL);
    soup_server_message_set_response(message, "application/nostr+json", SOUP_MEMORY_COPY, huge,
                                     strlen(huge));
    return;
  }
  if (relay->buzz) {
    g_autofree gchar *key = relay->nip11_no_key ? g_strdup("") :
      g_strdup_printf(",\"self\":\"%s\"", relay->pk);
    g_autofree gchar *icon = relay->buzz_community_icon ?
      g_strdup_printf(",\"icon\":\"%s\"", relay->buzz_community_icon) : g_strdup("");
    g_autofree gchar *body = g_strdup_printf(
      "{\"name\":\"buzz test relay\",\"software\":\"https://github.com/block/buzz/\","
      "\"supported_nips\":[29,42,43%s],\"limitation\":{\"auth_required\":true,\"max_limit\":%u}%s%s%s}",
      relay->buzz_search ? ",50" : "", relay->max_limit ? relay->max_limit : 500, key, icon, relay->buzz_read_v1
      ? ",\"buzz_v1\":{\"version\":1,\"base_path\":\"/buzz/v1\",\"retention_seconds\":2592000,"
        "\"max_channels\":1,\"max_intents\":2,\"eligible_kinds\":[9,40002,45001,45003]}" : "");
    soup_server_message_set_status(message, 200, NULL);
    soup_server_message_set_response(message, "application/nostr+json", SOUP_MEMORY_COPY,
                                     body, strlen(body));
    return;
  }
  g_autofree gchar *body = relay->nip11_no_key
    ? g_strdup("{\"name\":\"nip29 test relay\",\"supported_nips\":[1,11,29,42]}")
    : relay->nip11_pubkey_only
    ? g_strdup_printf("{\"name\":\"nip29 test relay\",\"pubkey\":\"%s\","
                      "\"supported_nips\":[1,11,29,42]}", relay->nip11_pubkey_only_key)
    : g_strdup_printf("{\"name\":\"nip29 test relay\",\"self\":\"%s\",\"pubkey\":\"%s\","
                      "%s%s%s\"supported_nips\":[1,11,29,42]}", relay->pk, relay->pk,
                      relay->nip11_software ? "\"software\":\"" : "",
                      relay->nip11_software ? relay->nip11_software : "",
                      relay->nip11_software ? "\"," : "");
  soup_server_message_set_status(message, SOUP_STATUS_OK, NULL);
  soup_server_message_set_response(message, "application/nostr+json", SOUP_MEMORY_COPY, body,
                                   strlen(body));
}

/* NIP-11: answered before the WebSocket handler sees a plain GET. */
static G_GNUC_UNUSED void
nip29_on_early(SoupServer *server, SoupServerMessage *message, const char *path,
               GHashTable *query, gpointer data)
{
  (void)server;
  (void)path;
  (void)query;
  Nip29Relay *relay = data;
  SoupMessageHeaders *headers = soup_server_message_get_request_headers(message);
  if (soup_message_headers_get_one(headers, "Upgrade") ||
      (relay->buzz && (g_str_has_prefix(path, "/api/") || g_str_equal(path, "/query") ||
                       g_str_has_prefix(path, "/buzz/v1/"))))
    return;
  /* libnostr's relay transport probes NIP-11 too (with its user agent);
   * Groundhog's own fetch sends no user agent, cookie or referrer. */
  if (!soup_message_headers_get_one(headers, "User-Agent")) {
    relay->nip11_gets++;
    g_assert_null(soup_message_headers_get_one(headers, "Cookie"));
    g_assert_null(soup_message_headers_get_one(headers, "Referer"));
    g_assert_cmpstr(soup_message_headers_get_one(headers, "Accept"), ==, "application/nostr+json");
    if (relay->hold_nip11) {
      soup_server_message_pause(message);
      g_ptr_array_add(relay->held_nip11, g_object_ref(message));
      return;
    }
  }
  nip29_nip11_answer(relay, message);
}

/* Answers the held NIP-11 GETs; later ones are answered at once. */
static G_GNUC_UNUSED void
nip29_release_nip11(Nip29Relay *relay)
{
  relay->hold_nip11 = FALSE;
  for (guint i = 0; i < relay->held_nip11->len; i++) {
    SoupServerMessage *message = g_ptr_array_index(relay->held_nip11, i);
    nip29_nip11_answer(relay, message);
    soup_server_message_unpause(message);
  }
  g_ptr_array_set_size(relay->held_nip11, 0);
}

/* The local server may accept a connection the code under test has already
 * reset (it closes a publish connection once answered). libsoup then cannot
 * read the peer address (macOS getpeername() says EINVAL) and warns from
 * soup-server-connection.c. That is the harness's accept race, not the code
 * under test, so exactly that warning is not fatal. GTest clears the fatal
 * handler before each case: nip29_relay_init() arms it for the case. */
static gboolean
nip29_is_accept_race(const gchar *domain, const gchar *message)
{
  return g_strcmp0(domain, "libsoup") == 0 && message &&
         strstr(message, "could not get remote address") != NULL;
}

static GLogFunc nip29_previous_default_handler;

/* A forgiven warning goes out as an ordinary one, not "Bail out!". */
static void
nip29_log_forgiven_as_warning(const gchar *domain, GLogLevelFlags level, const gchar *message,
                              gpointer data)
{
  if (nip29_is_accept_race(domain, message))
    level &= ~G_LOG_FLAG_FATAL;
  nip29_previous_default_handler(domain, level, message, data);
}

static gboolean
nip29_fatal_unless_accept_race(const gchar *domain, GLogLevelFlags level, const gchar *message,
                               gpointer data)
{
  (void)level;
  (void)data;
  return !nip29_is_accept_race(domain, message);
}

static void
nip29_tolerate_accept_race(void)
{
  static gsize installed;
  if (g_once_init_enter(&installed)) {
    nip29_previous_default_handler =
      g_log_set_default_handler(nip29_log_forgiven_as_warning, NULL);
    g_once_init_leave(&installed, 1);
  }
  g_test_log_set_fatal_handler(nip29_fatal_unless_accept_race, NULL);
}

static G_GNUC_UNUSED void
nip29_relay_init(Nip29Relay *relay)
{
  memset(relay, 0, sizeof *relay);
  char *sk = nostr_key_generate_private();
  char *pk = nostr_key_get_public(sk);
  relay->sk = g_strdup(sk);
  relay->pk = g_strdup(pk);
  free(sk);
  free(pk);
  relay->clock = g_get_real_time() / G_USEC_PER_SEC;
  relay->connections = g_ptr_array_new_with_free_func(g_object_unref);
  relay->events = g_ptr_array_new_with_free_func((GDestroyNotify)nostr_event_free);
  relay->groups = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, nip29_group_free);
  relay->subs = g_ptr_array_new_with_free_func(nip29_sub_free);
  relay->received = g_ptr_array_new_with_free_func(g_free);
  relay->ok_messages = g_ptr_array_new_with_free_func(g_free);
  relay->auth_pubkeys = g_ptr_array_new_with_free_func(g_free);
  relay->req_frames = g_ptr_array_new_with_free_func(g_free);
  relay->held_reqs = g_ptr_array_new_with_free_func(nip29_held_req_free);
  relay->held_nip11 = g_ptr_array_new_with_free_func(g_object_unref);
  nip29_tolerate_accept_race();
  relay->server = soup_server_new(NULL, NULL);
  soup_server_add_early_handler(relay->server, "/relay", nip29_on_early, relay, NULL);
  soup_server_add_websocket_handler(relay->server, "/relay", NULL, NULL, nip29_on_websocket,
                                    relay, NULL);
  g_autoptr(GError) error = NULL;
  g_assert_true(soup_server_listen_local(relay->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
  gh_test_deepen_listen_backlog(soup_server_get_listeners(relay->server));
  GSList *uris = soup_server_get_uris(relay->server);
  relay->url = g_strdup_printf("ws://127.0.0.1:%d/relay", g_uri_get_port(uris->data));
  g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
}

static G_GNUC_UNUSED void
nip29_relay_clear(Nip29Relay *relay)
{
  nip29_release_nip11(relay);
  if (relay->buzz_pending_claim) {
    soup_server_message_unpause(relay->buzz_pending_claim);
    g_clear_object(&relay->buzz_pending_claim);
  }
  if (relay->buzz_pending_edit_head) {
    soup_server_message_unpause(relay->buzz_pending_edit_head);
    g_clear_object(&relay->buzz_pending_edit_head);
  }
  if (relay->buzz_pending_presence) {
    soup_server_message_unpause(relay->buzz_pending_presence);
    g_clear_object(&relay->buzz_pending_presence);
  }
  if (relay->buzz_pending_read) {
    soup_server_message_unpause(relay->buzz_pending_read);
    g_clear_object(&relay->buzz_pending_read);
  }
  g_free(relay->buzz_read_query);
  g_free(relay->buzz_read_body);
  g_free(relay->buzz_invites_body);
  g_free(relay->buzz_invites_query);
  g_free(relay->buzz_community_icon);
  g_clear_pointer(&relay->buzz_community_event, nostr_event_free);
  g_clear_object(&relay->buzz_community_connection);
  if (relay->buzz_invites_pending) {
    soup_server_message_unpause(relay->buzz_invites_pending);
    g_clear_object(&relay->buzz_invites_pending);
  }
  g_clear_pointer(&relay->buzz_forum_pending, nostr_event_free);
  g_clear_object(&relay->buzz_forum_connection);
  g_clear_object(&relay->buzz_search_connection);
  g_clear_pointer(&relay->buzz_search_id, g_free);
  g_clear_pointer(&relay->buzz_claim_ids, g_hash_table_unref);
  for (guint i = 0; i < relay->connections->len; i++) {
    SoupWebsocketConnection *connection = g_ptr_array_index(relay->connections, i);
    g_signal_handlers_disconnect_by_data(connection, relay);
    if (soup_websocket_connection_get_state(connection) == SOUP_WEBSOCKET_STATE_OPEN)
      soup_websocket_connection_close(connection, SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
  }
  g_ptr_array_unref(relay->subs);
  g_ptr_array_unref(relay->connections);
  g_ptr_array_unref(relay->events);
  g_hash_table_unref(relay->groups);
  g_ptr_array_unref(relay->received);
  g_clear_pointer(&relay->held_write, nostr_event_free);
  g_clear_object(&relay->held_write_connection);
  g_ptr_array_unref(relay->ok_messages);
  g_ptr_array_unref(relay->auth_pubkeys);
  g_ptr_array_unref(relay->req_frames);
  g_ptr_array_unref(relay->held_reqs);
  g_ptr_array_unref(relay->held_nip11);
  soup_server_disconnect(relay->server);
  g_object_unref(relay->server);
  g_free(relay->url);
  g_free(relay->sk);
  g_free(relay->pk);
}

/* The last EVENT frame received of kind (JSON), or NULL. */
static G_GNUC_UNUSED NostrEvent *
nip29_last_received(Nip29Relay *relay, gint kind)
{
  for (guint i = relay->received->len; i > 0; i--) {
    NostrEvent *event = nostr_event_new();
    g_assert_cmpint(nostr_event_deserialize_signed(event, g_ptr_array_index(relay->received, i - 1),
                                                   NULL), ==, NOSTR_EVENT_VALIDATION_OK);
    if (nostr_event_get_kind(event) == kind)
      return event;
    nostr_event_free(event);
  }
  return NULL;
}


#ifdef GH_TEST_BUZZ
#include <nostr/nip98/nip98.h>
#include <jansson.h>

static void
buzz_relay_json(SoupServerMessage *msg, guint status, const gchar *body)
{
  soup_server_message_set_status(msg, status, NULL);
  soup_server_message_set_response(msg, "application/json", SOUP_MEMORY_COPY, body, strlen(body));
}

static void
buzz_relay_invites_http(SoupServer *server, SoupServerMessage *msg, const char *path,
                       GHashTable *query, gpointer data)
{
  (void)server;
  (void)query;
  Nip29Relay *relay = data;
  g_assert_true(relay->buzz_community);
  const gchar *method = soup_server_message_get_method(msg);
  gboolean get = g_str_equal(method, "GET");
  g_assert_true(get || g_str_equal(method, "POST"));
  g_assert_true(g_str_equal(path, "/api/invites") || (!get && g_str_equal(path, "/api/invites/revoke")));
  SoupMessageHeaders *headers = soup_server_message_get_request_headers(msg);
  g_assert_null(soup_message_headers_get_one(headers, "Cookie"));
  g_assert_null(soup_message_headers_get_one(headers, "Referer"));
  SoupMessageBody *request = soup_server_message_get_request_body(msg);
  g_autofree gchar *url = g_uri_to_string(soup_server_message_get_uri(msg));
  g_autofree gchar *hash = get ? NULL : g_compute_checksum_for_data(G_CHECKSUM_SHA256,
    (const guchar *)request->data, request->length);
  NostrNip98ValidateOptions verify = { .expected_payload_hash = hash };
  NostrEvent *event = NULL;
  g_assert_cmpint(nostr_nip98_parse_auth_header(soup_message_headers_get_one(headers, "Authorization"),
    &event), ==, NOSTR_NIP98_OK);
  g_assert_cmpint(nostr_nip98_validate_auth_event(event, url, method, &verify), ==, NOSTR_NIP98_OK);
  g_assert_true(g_hash_table_add(relay->buzz_claim_ids, g_strdup(nip29_event_id(event))));
  nostr_event_free(event);
  if (get) {
    relay->buzz_invites_gets++;
    g_free(relay->buzz_invites_query);
    relay->buzz_invites_query = g_strdup(g_uri_get_query(soup_server_message_get_uri(msg)));
  } else {
    relay->buzz_invites_posts++;
    g_free(relay->buzz_invites_body);
    relay->buzz_invites_body = g_strndup(request->data, request->length);
  }
  buzz_relay_json(msg, relay->buzz_invites_status ?: 200,
    relay->buzz_invites_response ?: "{\"invites\":[],\"next_before\":null}");
  if (relay->buzz_invites_hold) {
    soup_server_message_pause(msg);
    relay->buzz_invites_pending = g_object_ref(msg);
  }
}

static void
buzz_relay_read_http(SoupServer *server, SoupServerMessage *msg, const char *path,
                    GHashTable *query, gpointer data)
{
  (void)server;
  Nip29Relay *relay = data;
  g_assert_true(relay->buzz_read_v1);
  gboolean get = g_str_has_suffix(path, "/sidebar");
  const gchar *method = get ? "GET" : "POST";
  g_assert_cmpstr(soup_server_message_get_method(msg), ==, method);
  SoupMessageHeaders *headers = soup_server_message_get_request_headers(msg);
  g_assert_null(soup_message_headers_get_one(headers, "Cookie"));
  g_assert_null(soup_message_headers_get_one(headers, "Referer"));
  SoupMessageBody *request = soup_server_message_get_request_body(msg);
  g_autofree gchar *url = g_uri_to_string(soup_server_message_get_uri(msg));
  g_autofree gchar *hash = get ? NULL : g_compute_checksum_for_data(G_CHECKSUM_SHA256,
    (const guchar *)request->data, request->length);
  NostrNip98ValidateOptions verify = { .expected_payload_hash = hash };
  NostrEvent *event = NULL;
  g_assert_cmpint(nostr_nip98_parse_auth_header(soup_message_headers_get_one(headers, "Authorization"),
    &event), ==, NOSTR_NIP98_OK);
  g_assert_cmpint(nostr_nip98_validate_auth_event(event, url, method, &verify), ==, NOSTR_NIP98_OK);
  g_assert_true(g_hash_table_add(relay->buzz_claim_ids, g_strdup(nip29_event_id(event))));
  nostr_event_free(event);
  const gchar *body;
  if (get) {
    relay->buzz_read_gets++;
    g_free(relay->buzz_read_query);
    relay->buzz_read_query = g_strdup(g_uri_get_query(soup_server_message_get_uri(msg)));
    body = relay->buzz_read_first_page && query && g_hash_table_contains(query, "limit") &&
      !g_hash_table_contains(query, "cursor") ? relay->buzz_read_first_page : relay->buzz_read_sidebar;
  } else {
    relay->buzz_read_posts++;
    g_free(relay->buzz_read_body);
    relay->buzz_read_body = g_strndup(request->data, request->length);
    body = relay->buzz_read_outcomes;
  }
  guint status = relay->buzz_read_status ? relay->buzz_read_status : 200;
  if (relay->buzz_read_retry)
    soup_message_headers_replace(soup_server_message_get_response_headers(msg), "Retry-After",
                                 relay->buzz_read_retry);
  buzz_relay_json(msg, status, body ? body : "{\"channels\":[],\"next_cursor\":null}");
  if (relay->buzz_hold_read) {
    g_assert_null(relay->buzz_pending_read);
    soup_server_message_pause(msg);
    relay->buzz_pending_read = g_object_ref(msg);
  }
}

static void
buzz_relay_http(SoupServer *server, SoupServerMessage *msg, const char *path,
               GHashTable *query, gpointer data)
{
  (void)server; (void)query;
  Nip29Relay *relay = data;
  const gchar *auth = soup_message_headers_get_one(soup_server_message_get_request_headers(msg),
                                                    "Authorization");
  if (g_str_equal(path, "/api/join-policy")) {
    g_assert_cmpstr(soup_server_message_get_method(msg), ==, "GET");
    g_assert_null(auth);
    buzz_relay_json(msg, 200, relay->buzz_policy ? relay->buzz_policy : "{}");
    return;
  }
  g_assert_cmpstr(soup_server_message_get_method(msg), ==, "POST");
  SoupMessageBody *request = soup_server_message_get_request_body(msg);
  json_auto_t *body = json_loadb(request->data, request->length, JSON_REJECT_DUPLICATES, NULL);
  g_assert_nonnull(body);
  if (g_str_equal(path, "/api/invites/accept-policy")) {
    g_assert_null(auth);
    g_assert_cmpstr(json_string_value(json_object_get(body, "policy_version")), ==, "w3");
    g_assert_true(json_is_true(json_object_get(body, "age_confirmed")));
    relay->buzz_accepts++;
    buzz_relay_json(msg, 200, "{\"receipt\":\"fixture-receipt\"}");
    return;
  }
  g_autofree gchar *url = g_uri_to_string(soup_server_message_get_uri(msg));
  g_autofree gchar *hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
    (const guchar *)request->data, request->length);
  NostrNip98ValidateOptions verify = {.expected_payload_hash = hash};
  NostrEvent *event = NULL;
  g_assert_cmpint(nostr_nip98_parse_auth_header(auth, &event), ==, NOSTR_NIP98_OK);
  g_assert_cmpint(nostr_nip98_validate_auth_event(event, url, "POST", &verify), ==, NOSTR_NIP98_OK);
  g_assert_true(g_hash_table_add(relay->buzz_claim_ids, g_strdup(nip29_event_id(event))));
  nostr_event_free(event);
  if (g_str_equal(path, "/query")) {
    g_assert_true(json_is_array(body));
    g_assert_cmpuint(json_array_size(body), ==, 1);
    json_t *filter = json_array_get(body, 0);
    if (relay->buzz_edits && json_object_get(filter, "effective_edit")) {
      g_assert_cmpuint(json_object_size(filter), ==, 5);
      g_assert_cmpint(json_integer_value(json_object_get(filter, "effective_edit")), ==, 1);
      g_assert_cmpstr(json_string_value(json_object_get(filter, "consistency")), ==, "strong");
      json_t *kinds = json_object_get(filter, "kinds");
      const gint expected[] = {9, 40002, 40008, 45001, 45003};
      g_assert_cmpuint(json_array_size(kinds), ==, G_N_ELEMENTS(expected));
      for (guint i = 0; i < G_N_ELEMENTS(expected); i++)
        g_assert_cmpint(json_integer_value(json_array_get(kinds, i)), ==, expected[i]);
      json_t *ids = json_object_get(filter, "ids"), *channels = json_object_get(filter, "#h");
      g_assert_cmpuint(json_array_size(ids), ==, 1);
      g_assert_cmpuint(json_array_size(channels), ==, 1);
      g_assert_true(g_uuid_string_is_valid(json_string_value(json_array_get(channels, 0))));
      g_assert_cmpuint(strlen(json_string_value(json_array_get(ids, 0))), ==, 64);
      relay->buzz_edit_queries++;
      buzz_relay_json(msg, relay->buzz_edit_status ? relay->buzz_edit_status : 200,
        relay->buzz_edit_head_json ? relay->buzz_edit_head_json : "[]");
      if (relay->buzz_hold_edit_head) {
        soup_server_message_pause(msg);
        relay->buzz_pending_edit_head = g_object_ref(msg);
      }
      return;
    }
    g_assert_cmpint(json_integer_value(json_array_get(json_object_get(filter, "kinds"), 0)), ==, 40902);
    json_t *authors = json_object_get(filter, "authors");
    g_assert_true(json_is_array(authors));
    g_assert_cmpuint(json_array_size(authors), >, 0);
    g_assert_cmpuint(json_array_size(authors), <=, 64);
    g_assert_cmpint(json_integer_value(json_object_get(filter, "limit")), ==, json_array_size(authors));
    for (guint i = 0; i < json_array_size(authors); i++)
      g_assert_cmpuint(strlen(json_string_value(json_array_get(authors, i))), ==, 64);
    relay->buzz_presence_queries++;
    buzz_relay_json(msg, relay->buzz_presence_status ? relay->buzz_presence_status : 200,
                    relay->buzz_presence_json ? relay->buzz_presence_json : "[]");
    if (relay->buzz_hold_presence) {
      soup_server_message_pause(msg);
      relay->buzz_pending_presence = g_object_ref(msg);
    }
    return;
  }
  g_assert_cmpstr(path, ==, "/api/invites/claim");
  relay->buzz_claims++;
  if (relay->buzz_require_receipt)
    g_assert_cmpstr(json_string_value(json_object_get(body, "policy_receipt")), ==, "fixture-receipt");
  if (g_strcmp0(json_string_value(json_object_get(body, "code")), "v2.fixture") != 0) {
    buzz_relay_json(msg, 403, "{\"error\":\"invite_expired\"}");
    return;
  }
  relay->buzz_member = TRUE;
  buzz_relay_json(msg, 200, "{\"status\":\"joined\"}");
  if (relay->buzz_hold_claim) {
    soup_server_message_pause(msg);
    relay->buzz_pending_claim = g_object_ref(msg);
  }
}

static void
buzz_relay_init(Nip29Relay *relay)
{
  nip29_relay_init(relay);
  relay->buzz = relay->require_auth = TRUE;
  *strrchr(relay->url, '/') = 0;
  soup_server_add_early_handler(relay->server, "/", nip29_on_early, relay, NULL);
  soup_server_add_websocket_handler(relay->server, "/", NULL, NULL, nip29_on_websocket, relay, NULL);
  /* The root NIP-11 handler must not intercept API paths. */
  const gchar *paths[] = {"/api/join-policy", "/api/invites/accept-policy", "/api/invites/claim", "/query"};
  for (guint i = 0; i < G_N_ELEMENTS(paths); i++)
    soup_server_add_handler(relay->server, paths[i], buzz_relay_http, relay, NULL);
  soup_server_add_handler(relay->server, "/api/invites", buzz_relay_invites_http, relay, NULL);
  soup_server_add_handler(relay->server, "/api/invites/revoke", buzz_relay_invites_http, relay, NULL);
  soup_server_add_handler(relay->server, "/buzz/v1/me/sidebar", buzz_relay_read_http, relay, NULL);
  soup_server_add_handler(relay->server, "/buzz/v1/me/read-state", buzz_relay_read_http, relay, NULL);
  relay->buzz_claim_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}
#endif /* GH_TEST_BUZZ */

#endif
