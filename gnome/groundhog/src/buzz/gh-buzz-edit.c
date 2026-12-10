#include "gh-buzz-edit.h"
#include "gh-buzz-workflow.h"
#include "gh-store-nip29.h"
#include "gh-nip29-template.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC(NostrEvent, nostr_event_free)

static NostrEvent *
signed_event(const gchar *wire)
{
  g_autoptr(NostrEvent) event = nostr_event_new();
  if (!wire || nostr_event_deserialize_signed(event, wire, NULL) != NOSTR_EVENT_VALIDATION_OK)
    return NULL;
  return g_steal_pointer(&event);
}

gboolean
gh_buzz_edit_governs(gint kind)
{
  return kind == 9 || kind == GH_BUZZ_KIND_RICH || kind == GH_BUZZ_KIND_DIFF ||
         kind == GH_BUZZ_KIND_FORUM_POST || kind == GH_BUZZ_KIND_FORUM_COMMENT;
}

gboolean
gh_buzz_edit_channel_matches(const NostrEvent *event, const gchar *channel, gboolean allow_tagless)
{
  gboolean seen = FALSE;
  const NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    if (g_strcmp0(nostr_tag_get_key(tag), "h") == 0) {
      if (nostr_tag_size(tag) < 2 || g_strcmp0(nostr_tag_get(tag, 1), channel) != 0)
        return FALSE;
      seen = TRUE;
    }
  }
  return seen || allow_tagless;
}

static gboolean
names_target(const NostrEvent *event, const gchar *target)
{
  const NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    const gchar *value = nostr_tag_get_value(tag);
    if (value && g_strcmp0(nostr_tag_get_key(tag), "e") == 0 &&
        g_ascii_strcasecmp(value, target) == 0)
      return TRUE;
  }
  return FALSE;
}

static gboolean
pending_deletion_matches(const GhStoreBuzzEvidence *e, const gchar *channel, const gchar *id,
                         const gchar *author)
{
  if (e->kind != GH_STORE_BUZZ_TOMBSTONE)
    return FALSE;
  g_autoptr(NostrEvent) deletion = signed_event(e->event_json);
  return deletion && nostr_event_get_kind(deletion) == 5 && names_target(deletion, id) &&
    gh_buzz_edit_channel_matches(deletion, channel, FALSE) &&
    g_strcmp0(nostr_event_get_pubkey(deletion), author) == 0;
}

gboolean
gh_buzz_edit_pending_deletion(GhStore *store, gint64 room, const gchar *channel,
                            const gchar *id, const gchar *author, gboolean *deleted, GError **error)
{
  g_autoptr(GPtrArray) pending = gh_store_buzz_list_pending_evidence(store, room, id, error);
  if (!pending)
    return FALSE;
  for (guint i = 0; i < pending->len; i++) {
    if (pending_deletion_matches(g_ptr_array_index(pending, i), channel, id, author)) {
      *deleted = TRUE;
      break;
    }
  }
  return TRUE;
}

static gboolean
promote_deletions(GhStore *store, gint64 room, const gchar *channel, const gchar *id,
                  const gchar *author, GError **error)
{
  g_autoptr(GPtrArray) pending = gh_store_buzz_list_pending_evidence(store, room, id, error);
  if (!pending)
    return FALSE;
  for (guint i = 0; i < pending->len; i++) {
    GhStoreBuzzEvidence *e = g_ptr_array_index(pending, i);
    if (!pending_deletion_matches(e, channel, id, author))
      continue;
    GhStoreBuzzEvidence admitted = *e;
    admitted.pending = FALSE;
    if (!gh_store_buzz_put_evidence(store, room, &admitted, NULL, error))
      return FALSE;
  }
  return TRUE;
}

gboolean
gh_buzz_edit_restore(GhStore *store, gint64 room, GhMessage *message, GError **error)
{
  if (!gh_buzz_edit_governs(gh_message_get_kind(message)))
    return TRUE;
  g_autoptr(GError) lookup_error = NULL;
  const gchar *target = gh_message_get_rumor_id(message);
  g_autofree gchar *wire = gh_store_buzz_lookup_edit(store, room, target, &lookup_error);
  if (lookup_error) {
    g_propagate_error(error, g_steal_pointer(&lookup_error));
    return FALSE;
  }
  GhBuzzEdit edit = {0};
  g_autofree gchar *channel = NULL;
  g_autoptr(NostrEvent) event = signed_event(wire);
  gchar id[65];
  if (event && nostr_event_compute_id(event, id) == NOSTR_EVENT_VALIDATION_OK && gh_buzz_wire_edit(event, &edit) && g_strcmp0(edit.target, target) == 0 &&
      gh_message_nip29_room_split(gh_message_get_room_id(message), NULL, &channel) &&
      g_strcmp0(edit.channel, channel) == 0 &&
      (!gh_message_get_buzz_workflow_owner(message) ||
       g_strcmp0(nostr_event_get_pubkey(event), gh_message_get_sender(message)) == 0))
    gh_message_set_buzz_edit(message, id, wire, edit.body);
  else
    gh_message_set_buzz_edit(message, NULL, NULL, NULL);
  return TRUE;
}

gboolean
gh_buzz_edit_prepare_original(GhStore *store, gint64 room, GhMessage *message,
                              gboolean *deleted, GError **error)
{
  *deleted = FALSE;
  if (!gh_message_is_signed(message) || !gh_buzz_edit_governs(gh_message_get_kind(message)))
    return TRUE;
  g_autofree gchar *channel = NULL;
  if (!gh_message_nip29_room_split(gh_message_get_room_id(message), NULL, &channel))
    return TRUE;
  const gchar *id = gh_message_get_rumor_id(message);
  const gchar *author = gh_message_get_sender(message);
  g_autoptr(NostrEvent) original = signed_event(gh_message_get_rumor_json(message));
  if (!original || !gh_buzz_edit_channel_matches(original, channel, FALSE))
    return TRUE;
  if (!promote_deletions(store, room, channel, id, author, error) ||
      !gh_store_buzz_has_tombstone(store, room, id, deleted, error))
    return FALSE;
  if (*deleted)
    return TRUE;
  gboolean expired = FALSE;
  if (!gh_store_buzz_expire_target(store, room, id, &expired, error))
    return FALSE;
  g_autoptr(GPtrArray) pending = gh_store_buzz_list_pending_evidence(store, room, id, error);
  if (!pending)
    return FALSE;
  for (guint i = 0; i < pending->len; i++) {
    GhStoreBuzzEvidence *e = g_ptr_array_index(pending, i);
    if (e->kind != GH_STORE_BUZZ_EDIT)
      continue;
    GhBuzzEdit edit;
    g_autoptr(NostrEvent) event = signed_event(e->event_json);
    if (!event || !gh_buzz_wire_edit(event, &edit) || g_strcmp0(edit.channel, channel) ||
        g_strcmp0(edit.target, id) || g_strcmp0(nostr_event_get_pubkey(event), author))
      continue;
    GhStoreBuzzEvidence admitted = *e;
    admitted.pending = FALSE;
    if (!promote_deletions(store, room, channel, e->event_id, author, error) ||
        !gh_store_buzz_put_evidence(store, room, &admitted, NULL, error))
      return FALSE;
  }
  if (!gh_buzz_edit_restore(store, room, message, error))
    return FALSE;
  if (expired)
    gh_message_set_buzz_edit_unavailable(message, TRUE);
  return TRUE;
}

gboolean
gh_buzz_edit_receive(GhStore *store, gint64 room, const gchar *channel, const gchar *account,
                    const gchar *relay, const gchar *workflow_pin, const NostrEvent *event, const gchar *wire,
                    gboolean strong, GhMessage **original, gboolean *accepted, gboolean *evicted, GError **error)
{
  GhBuzzEdit edit;
  gboolean deleted = FALSE;
  if (!gh_buzz_wire_edit(event, &edit) || g_strcmp0(edit.channel, channel))
    return TRUE;
  if (!gh_store_buzz_has_tombstone(store, room, edit.target, &deleted, error))
    return FALSE;
  if (deleted)
    return TRUE;
  g_autoptr(GError) lookup_error = NULL;
  g_autoptr(GhStoreNip29BuzzMessage) row =
    gh_store_nip29_get_buzz_message(store, room, edit.target, &lookup_error);
  if (lookup_error) {
    g_propagate_error(error, g_steal_pointer(&lookup_error));
    return FALSE;
  }
  const gchar *author = nostr_event_get_pubkey(event);
  if (row) {
    g_autoptr(NostrEvent) target = signed_event(row->raw_json);
    if (target) {
      if (!gh_buzz_edit_governs(nostr_event_get_kind(target)) ||
          ((!strong || gh_buzz_workflow_output_owner(target, workflow_pin)) &&
           g_strcmp0(nostr_event_get_pubkey(target), author) != 0) ||
          !gh_buzz_edit_channel_matches(target, channel, FALSE))
        return TRUE;
      *original = gh_message_new_from_managed_buzz_event(account, relay, row->raw_json, workflow_pin, error);
      if (!*original)
        return FALSE;
      gh_message_set_seq(*original, MAX(row->seq, 0));
    }
    /* An unsigned local echo does not authenticate the original yet. */
  }
  gchar id[65];
  if (nostr_event_compute_id(event, id) != NOSTR_EVENT_VALIDATION_OK)
    return TRUE;
  GhStoreBuzzEvidence e = { GH_STORE_BUZZ_EDIT, id, edit.target, wire,
                           nostr_event_get_created_at(event), !*original };
  guint pruned = 0;
  if ((!*original || promote_deletions(store, room, channel, e.event_id, author, error)) &&
      gh_store_buzz_put_evidence(store, room, &e, &pruned, error) &&
      (!*original || gh_buzz_edit_restore(store, room, *original, error))) {
    if (*original && !row->body &&
        (!strong || g_strcmp0(gh_message_get_buzz_edit_id(*original), id) != 0))
      gh_message_set_buzz_edit_unavailable(*original, TRUE);
    *accepted = TRUE;
    *evicted |= pruned > 0;
    return TRUE;
  }
  return FALSE;
}

gboolean
gh_buzz_edit_delete(GhStore *store, gint64 room, const gchar *channel, const NostrEvent *event,
                   const gchar *wire, const gchar *id, const gchar *target, gboolean moderator, gchar **original_id,
                   gboolean *deleted, gboolean *evicted, gboolean *was_winner, GError **error)
{
  g_autoptr(GError) lookup_error = NULL;
  g_autoptr(GhStoreNip29BuzzMessage) row =
    gh_store_nip29_get_buzz_message(store, room, target, &lookup_error);
  g_autofree gchar *edit_wire = !row && !lookup_error
    ? gh_store_buzz_lookup_edit_event(store, room, target, &lookup_error) : NULL;
  if (lookup_error) {
    g_propagate_error(error, g_steal_pointer(&lookup_error));
    return FALSE;
  }
  g_autofree gchar *pending_wire = !row && !edit_wire
    ? gh_store_buzz_lookup_pending_edit_event(store, room, target, &lookup_error) : NULL;
  if (lookup_error) {
    g_propagate_error(error, g_steal_pointer(&lookup_error));
    return FALSE;
  }
  g_autoptr(NostrEvent) prior = signed_event(row ? row->raw_json : edit_wire ? edit_wire : pending_wire);
  gboolean known = prior != NULL;
  if (!gh_buzz_edit_channel_matches(event, channel, known))
    return TRUE;
  if (known && (!gh_buzz_edit_channel_matches(prior, channel, FALSE) ||
                (!moderator && g_strcmp0(nostr_event_get_pubkey(prior), nostr_event_get_pubkey(event)) != 0)))
    return TRUE;
  GhBuzzEdit edit;
  if (edit_wire && gh_buzz_wire_edit(prior, &edit)) {
    *original_id = g_strdup(edit.target);
    if (was_winner) {
      g_autofree gchar *before = gh_store_buzz_lookup_edit(store, room, edit.target, &lookup_error);
      if (lookup_error) {
        g_propagate_error(error, g_steal_pointer(&lookup_error));
        return FALSE;
      }
      *was_winner = before && g_str_equal(before, edit_wire);
    }
  }
  *deleted = row && (known || moderator);
  GhStoreBuzzEvidence e = { GH_STORE_BUZZ_TOMBSTONE, id, target, wire, 0, !known && !moderator };
  guint pruned = 0;
  if (!gh_store_buzz_put_evidence(store, room, &e, &pruned, error))
    return FALSE;
  *evicted |= pruned > 0;
  return TRUE;
}
