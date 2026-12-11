#include "gh-buzz-workflow.h"

const gchar *
gh_buzz_workflow_output_owner(const NostrEvent *event, const gchar *relay_pin)
{
  if (!relay_pin || nostr_event_get_kind(event) != 9 ||
      g_strcmp0(nostr_event_get_pubkey(event), relay_pin) != 0)
    return NULL;

  const gchar *owner = NULL;
  gboolean marked = FALSE;
  NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    const gchar *key = nostr_tag_get_key(tag);
    if (g_strcmp0(key, "buzz:workflow") == 0) {
      if (marked || nostr_tag_size(tag) != 2 ||
          g_strcmp0(nostr_tag_get(tag, 1), "true") != 0)
        return NULL;
      marked = TRUE;
    } else if (g_strcmp0(key, "buzz:workflow-owner") == 0) {
      if (owner || nostr_tag_size(tag) != 2)
        return NULL;
      owner = nostr_tag_get(tag, 1);
      if (!owner || strlen(owner) != 64 || strspn(owner, "0123456789abcdef") != 64)
        return NULL;
    }
  }
  return marked ? owner : NULL;
}
