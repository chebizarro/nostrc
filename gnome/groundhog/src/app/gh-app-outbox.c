#include "gh-app-outbox.h"

#include "gh-contact-directory.h"
#include "gh-dm-send.h"
#include "gh-outbox.h"

#ifndef GROUNDHOG_HAVE_NIP29
#define GROUNDHOG_HAVE_NIP29 0
#endif
#if GROUNDHOG_HAVE_NIP29
#include "gh-nip29-group-list.h"
#include "gh-nip29-service.h"
#include "gh-buzz-service.h"
#endif
#ifndef GROUNDHOG_HAVE_MLS
#define GROUNDHOG_HAVE_MLS 0
#endif
#if GROUNDHOG_HAVE_MLS
#include "gh-mls-service.h"
#endif
#include "gh-dm-inbox.h"
#include "gh-nip17-inbox.h"
#include "gh-reaction.h"
#include "gh-reaction-store.h"
#include "gh-store-reactions.h"
#include "gh-store-conversations.h"
#include <nostr-event.h>
#include <nostr-tag.h>
#include <string.h>

struct _GhAppOutbox {
  GObject *buzz;
  GhAccountController *accounts;
  GhSocialLists *social_lists; /* borrowed */
  GhAccountRelays *account_relays;
  GhInboxResolver *inboxes;
  GhContactDirectory *directory; /* when inboxes is the one made here */
  GObject *bound_outbox;         /* the outbox whose store the directory has (weak) */
  GhDmSender *sender;
  GhRelayPublishTransport transport;
  gboolean custom_transport;
  gpointer transport_data;
  /* G20a: the open store's NIP-29 groups, made and disposed with its outbox
   * (so always before that store closes). */
  GhConversationStore *conversations; /* borrowed: the app's model */
  GSettings *settings;                /* network-mode for the NIP-11 fetches; nullable */
  GObject *nip29;                     /* GhNip29Service, or NULL */
  GObject *nip29_outbox;              /* the outbox it was made beside (weak) */
  GObject *nip29_list;                /* its GhNip29GroupList (kind 10009), or NULL */
  /* qp24.13: the open store's encrypted groups, likewise. */
  gboolean encrypted_groups;
  GObject *inbox;                     /* GhDmInbox for Welcomes; borrowed */
  GObject *mls;                       /* GhMlsService, or NULL */
  GObject *mls_outbox;                /* the outbox it was made beside (weak) */
  /* W26 slice B: reactions across all backends. */
  GhReactionStore *reactions;             /* in-memory model, or NULL */
  GhStoreReactions *store_reactions;      /* persistence delegate, or NULL */
  GhStore *reaction_store;                /* borrowed until unbind_reactions */
  GhStoreConversations *stored;            /* bound NIP-17 deletion projection */
  GObject *reactions_outbox;              /* the outbox it was made beside (weak) */
  GhAppOutboxDeleteFunc delete_func;      /* received NIP-09 requests for messages */
  gpointer delete_data;
};

void
gh_app_outbox_set_social_lists(GhAppOutbox *self, GhSocialLists *lists)
{
  self->social_lists = lists;
}

GhAppOutbox *
gh_app_outbox_new(const GhAppOutboxConfig *config)
{
  g_return_val_if_fail(config != NULL, NULL);
  g_return_val_if_fail(GH_IS_ACCOUNT_CONTROLLER(config->accounts), NULL);
  g_return_val_if_fail(GH_IS_ACCOUNT_RELAYS(config->account_relays), NULL);
  g_return_val_if_fail(config->inboxes || G_IS_SETTINGS(config->settings), NULL);
  GhAppOutbox *self = g_new0(GhAppOutbox, 1);
  self->accounts = g_object_ref(config->accounts);
  self->account_relays = g_object_ref(config->account_relays);
  if (config->inboxes) {
    self->inboxes = g_object_ref(config->inboxes);
  } else {
    /* The cached contact directory (G10) answers recipient lookups: no
     * send-time REQ for a known contact (charter §4.5 S2). */
    GhContactDirectoryConfig directory = {
      .accounts = config->accounts,
      .account_relays = config->account_relays,
      .settings = config->settings,
      .own_profile = TRUE, /* own names/pictures for sidebar and account switcher */
    };
    self->directory = gh_contact_directory_new(&directory);
    self->inboxes = GH_INBOX_RESOLVER(g_object_ref(self->directory));
    gh_contact_directory_set_conversations(self->directory, config->conversations);
  }
  self->conversations = config->conversations;
  self->encrypted_groups = config->encrypted_groups;
  self->settings = config->settings ? g_object_ref(config->settings) : NULL;
  if (config->transport) {
    self->transport = *config->transport;
    self->custom_transport = TRUE;
    self->transport_data = config->transport_data;
  }
  self->sender = gh_dm_sender_new(config->accounts, config->account_relays, self->inboxes);
  return self;
}

static void unbind_directory(gpointer data, GObject *outbox);
static void unbind_nip29(gpointer data, GObject *outbox);
static void unbind_mls(gpointer data, GObject *outbox);
static void unbind_reactions(gpointer data, GObject *outbox);

static void
reconcile_reactions(GhConversationStore *conversations, GhMessage *message, gpointer data)
{
  (void)conversations;
  GhAppOutbox *self = data;
  if (!self->store_reactions || !self->reactions)
    return;
  g_autoptr(GError) error = NULL;
  if (!gh_store_reactions_reconcile(self->store_reactions, self->reactions,
                                   gh_message_get_room_id(message),
                                   gh_message_get_rumor_id(message), &error))
    g_warning("Could not reconcile deferred reactions: %s", error->message);
}

void
gh_app_outbox_free(GhAppOutbox *self)
{
  if (!self)
    return;
  if (self->reactions_outbox) {
    g_object_weak_unref(self->reactions_outbox, unbind_reactions, self);
    unbind_reactions(self, self->reactions_outbox);
  }
  if (self->mls_outbox) {
    g_object_weak_unref(self->mls_outbox, unbind_mls, self);
    unbind_mls(self, self->mls_outbox);
  }
  if (self->nip29_outbox) {
    g_object_weak_unref(self->nip29_outbox, unbind_nip29, self);
    unbind_nip29(self, self->nip29_outbox);
  }
  if (self->bound_outbox) {
    g_object_weak_unref(self->bound_outbox, unbind_directory, self);
    unbind_directory(self, self->bound_outbox);
  }
  g_object_run_dispose(G_OBJECT(self->sender));
  g_clear_object(&self->sender);
  g_object_run_dispose(G_OBJECT(self->inboxes));
  g_clear_object(&self->inboxes);
  g_clear_object(&self->directory);
  g_clear_object(&self->account_relays);
  g_clear_object(&self->accounts);
  g_clear_object(&self->settings);
  g_clear_object(&self->stored);
  g_free(self);
}

/* G20a: the store's NIP-29 service beside its outbox; the account store
 * disposes the outbox (and so the service) before it closes the store. */
static void
bind_nip29(GhAppOutbox *self, GhStore *store, GObject *outbox)
{
#if GROUNDHOG_HAVE_NIP29
  if (self->nip29_outbox) {
    g_object_weak_unref(self->nip29_outbox, unbind_nip29, self);
    unbind_nip29(self, self->nip29_outbox);
  }
  if (!self->conversations ||
      g_strcmp0(gh_conversation_store_get_account(self->conversations),
                gh_store_get_account_pubkey(store)) != 0)
    return;
  GhNip29ServiceConfig config = {
    .store = store,
    .accounts = self->accounts,
    .conversations = self->conversations,
    .settings = self->settings,
    .reactions = self->reactions,
  };
  g_autoptr(GError) error = NULL;
  GhNip29Service *service = gh_nip29_service_new(&config, &error);
  if (!service) {
    g_message("Groundhog runs without its NIP-29 groups: %s", error->message);
    return;
  }
  self->nip29 = G_OBJECT(service);
  g_autoptr(GhNetHttp) http = gh_net_http_new(self->settings);
  self->buzz = G_OBJECT(gh_buzz_service_new(store, self->accounts, service, http, &error));
  if (!self->buzz)
    g_message("Groundhog runs without Workspaces: %s", error->message);
  self->nip29_outbox = outbox;
  g_object_weak_ref(outbox, unbind_nip29, self);
  /* nostrc-90jof: the account's group list, read and kept in step with the
   * groups of this store (gh-nip29-group-list.h). */
  if (self->settings) {
    GhNip29GroupListConfig list = {
      .accounts = self->accounts,
      .account_relays = self->account_relays,
      .settings = self->settings,
      .service = service,
      .social_lists = self->social_lists,
    };
    self->nip29_list = G_OBJECT(gh_nip29_group_list_new(&list));
  }
#else
  (void)self;
  (void)store;
  (void)outbox;
#endif
}

/* The outbox the NIP-29 service was made beside is being disposed. */
static void
unbind_nip29(gpointer data, GObject *outbox)
{
  GhAppOutbox *self = data;
  if (self->nip29_outbox != outbox)
    return;
  self->nip29_outbox = NULL;
  if (self->nip29_list) {
    g_object_run_dispose(self->nip29_list);
    g_clear_object(&self->nip29_list);
  }
  if (self->buzz) {
    g_object_run_dispose(self->buzz);
    g_clear_object(&self->buzz);
  }
  if (self->nip29) {
    g_object_run_dispose(self->nip29);
    g_clear_object(&self->nip29);
  }
}

/* qp24.13: the store's encrypted groups beside its outbox, like NIP-29's;
 * only while GH_FEATURE_ENCRYPTED_GROUPS is on (part 2 ships the UI). */
static void
bind_mls(GhAppOutbox *self, GhStore *store, GObject *outbox)
{
#if GROUNDHOG_HAVE_MLS
  if (self->mls_outbox) {
    g_object_weak_unref(self->mls_outbox, unbind_mls, self);
    unbind_mls(self, self->mls_outbox);
  }
  if (!self->encrypted_groups || !self->conversations || gh_store_is_ephemeral(store) ||
      g_strcmp0(gh_conversation_store_get_account(self->conversations),
                gh_store_get_account_pubkey(store)) != 0)
    return;
  GhMlsServiceConfig config = {
    .store = store,
    .accounts = self->accounts,
    .conversations = self->conversations,
    .account_relays = self->account_relays,
    .inboxes = self->inboxes,
    .settings = self->settings,
    .inbox = self->inbox ? GH_DM_INBOX(self->inbox) : NULL,
    .reactions = self->reactions,
  };
  g_autoptr(GError) error = NULL;
  GhMlsService *service = gh_mls_service_new(&config, &error);
  if (!service) {
    g_message("Groundhog runs without its encrypted groups: %s", error->message);
    return;
  }
  self->mls = G_OBJECT(service);
  self->mls_outbox = outbox;
  g_object_weak_ref(outbox, unbind_mls, self);
#else
  (void)self;
  (void)store;
  (void)outbox;
#endif
}

static void
unbind_mls(gpointer data, GObject *outbox)
{
  GhAppOutbox *self = data;
  if (self->mls_outbox != outbox)
    return;
  self->mls_outbox = NULL;
  if (self->mls) {
    g_object_run_dispose(self->mls);
    g_clear_object(&self->mls);
  }
}

GObject *
gh_app_outbox_get_mls_service(GhAppOutbox *self)
{
  g_return_val_if_fail(self != NULL, NULL);
  return self->mls;
}

/* ---- W26 slice B: reactions (nostrc-191r) -------------------------------- */

/* NIP-17 reaction sink: called by the DM inbox for kind 7/5 rumors. */
static gchar *
nip17_reaction_room(const GhNip17Message *message)
{
  /* A NIP-17 room contains the rumor author and its p-tag recipients. The
   * recipient account alone misses the author on an incoming reaction. */
  GPtrArray *members = g_ptr_array_new_with_free_func(g_free);
  g_ptr_array_add(members, g_strdup(message->sender_pubkey));
  if (message->recipients) {
    for (guint i = 0; message->recipients[i]; i++) {
      gchar *lower = g_ascii_strdown(message->recipients[i], -1);
      if (g_strcmp0(lower, message->sender_pubkey) != 0)
        g_ptr_array_add(members, lower);
      else
        g_free(lower);
    }
  }
  g_ptr_array_sort_values(members, (GCompareFunc)g_strcmp0);
  g_ptr_array_add(members, NULL);
  gchar *room_id = g_strjoinv(",", (gchar **)members->pdata);
  g_ptr_array_unref(members);
  return room_id;
}

static GhReaction *
nip17_new_reaction(NostrEvent *inner, const GhNip17Message *message, const gchar *room_id,
                   GError **error)
{
  const NostrTags *tags = nostr_event_get_tags(inner);
  for (size_t ti = 0; tags && ti < nostr_tags_size(tags); ti++) {
    NostrTag *tag = nostr_tags_get(tags, ti);
    if (tag && g_strcmp0(nostr_tag_get_key(tag), "e") == 0 && nostr_tag_get_value(tag)) {
      const gchar *emoji = nostr_event_get_content(inner);
      return gh_reaction_new(nostr_tag_get_value(tag), message->rumor_id, message->sender_pubkey,
                             emoji && *emoji ? emoji : "+", message->created_at, room_id);
    }
  }
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Reaction missing e-tag");
  return NULL;
}

static gboolean
nip17_reaction_sink(gpointer data, const GhNip17Message *message,
                    const gchar *relay_url, GError **error)
{
  (void)relay_url;
  GhAppOutbox *self = data;
  if (!self->reactions)
    return TRUE;
  NostrEvent *inner = nostr_event_new();
  if (nostr_event_deserialize_unsigned(inner, message->rumor_json, NULL) !=
      NOSTR_EVENT_VALIDATION_OK) {
    nostr_event_free(inner);
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Reaction rumor JSON invalid");
    return FALSE;
  }
  g_autofree gchar *room_id = nip17_reaction_room(message);
  int kind = nostr_event_get_kind(inner);
  if (kind == 7) {
    g_autoptr(GError) local = NULL;
    g_autoptr(GhReaction) reaction = nip17_new_reaction(inner, message, room_id, &local);
    if (reaction)
      gh_reaction_store_admit(self->reactions, reaction, &local);
    if (local) {
      g_propagate_error(error, g_steal_pointer(&local));
      nostr_event_free(inner);
      return FALSE;
    }
  } else if (kind == 5) {
    /* Deletion: each e-tag names a reaction to remove.
     * W26 slice B review fix (F3): only the reaction's author may delete
     * it (NIP-09). The sender_pubkey comes from the NIP-17 seal. */
    NostrTags *tags = (NostrTags *)nostr_event_get_tags(inner);
    if (tags && message->sender_pubkey) {
      for (size_t ti = 0; ti < nostr_tags_size(tags); ti++) {
        NostrTag *tag = nostr_tags_get(tags, ti);
        if (tag && g_strcmp0(nostr_tag_get_key(tag), "e") == 0 &&
            nostr_tag_get_value(tag)) {
          const gchar *rid = nostr_tag_get_value(tag);
          gh_reaction_store_delete_event(self->reactions, rid,
                                         message->sender_pubkey, room_id, NULL);
          /* Or a message: deleted only if its author asked, in its room. */
          if (self->delete_func)
            self->delete_func(room_id, rid, message->sender_pubkey, self->delete_data);
        }
      }
    }
  }
  nostr_event_free(inner);
  /* Only after durable admission (including a pending or duplicate reaction).
   * If recording the verdict fails, retrying is safe and must remain possible.
   * Deletion callbacks have no failure result, so they cannot yet acknowledge
   * a wrap this way. */
  return kind != 7 || gh_store_seen_add(self->reaction_store, GH_STORE_SEEN_WRAP,
                                       message->wrap_id, error);
}

typedef struct {
  GWeakRef model;
  GhReaction *reaction;
  gchar *wrap_id;
  gboolean (*can_publish)(gpointer);
  GhDmInboxWriteDone done;
  gpointer data;
  gboolean publish, originally_publishable;
} ReactionWrite;

static gboolean
write_reaction(GhStore *store, gpointer data, GError **error)
{
  ReactionWrite *write = data;
  if (!write->reaction)
    return gh_store_seen_add(store, GH_STORE_SEEN_WRAP, write->wrap_id, error);
  gboolean ok = gh_store_reactions_write_wrap(store, write->reaction, write->wrap_id,
                                                &write->publish, error);
  write->originally_publishable = ok && write->publish;
  return ok;
}

static gboolean
check_reaction(GhStore *store, gpointer data, GError **error)
{
  ReactionWrite *write = data;
  if (!write->originally_publishable)
    return TRUE;
  g_autoptr(GError) local = NULL;
  write->publish = gh_store_reactions_publishable(store, write->reaction, &local);
  if (local) {
    g_propagate_error(error, g_steal_pointer(&local));
    return FALSE;
  }
  return TRUE;
}

static void
reaction_write_done(gpointer data, const GError *error)
{
  ReactionWrite *write = data;
  g_autoptr(GhReactionStore) model = g_weak_ref_get(&write->model);
  if (!error && model && write->publish && write->can_publish(write->data))
    gh_reaction_store_publish_committed(model, write->reaction);
  write->done(error, write->data);
}

static void
reaction_write_free(gpointer data)
{
  ReactionWrite *write = data;
  g_weak_ref_clear(&write->model);
  g_clear_object(&write->reaction);
  g_free(write->wrap_id);
  g_free(write);
}

typedef struct {
  GWeakRef outbox, reactions;
  GhStoreConversations *stored;
  gchar *room, *sender, *wrap_id;
  GPtrArray *ids, *deleted;
  gboolean (*can_publish)(gpointer);
  GhDmInboxWriteDone done;
  gpointer data;
} DeletionWrite;

static gboolean
write_deletion(GhStore *store, gpointer data, GError **error)
{
  DeletionWrite *write = data;
  for (guint i = 0; i < write->ids->len; i++) {
    const gchar *id = write->ids->pdata[i];
    gboolean deleted = FALSE;
    if (!gh_store_reactions_persist_deletion(store, id, write->sender, write->room, error) ||
        !gh_store_delete_message(store, GH_STORE_BACKEND_NIP17, write->room, id,
                                 write->sender, &deleted, error))
      return FALSE;
    if (deleted)
      g_ptr_array_add(write->deleted, (gpointer)id);
  }
  return (!write->deleted->len || gh_store_conversations_retitle_after_deletions(store, write->room, error)) &&
    gh_store_seen_add(store, GH_STORE_SEEN_WRAP, write->wrap_id, error);
}

static void
deletion_write_done(gpointer data, const GError *error)
{
  DeletionWrite *write = data;
  if (!error && write->can_publish(write->data)) {
    g_autoptr(GhReactionStore) reactions = g_weak_ref_get(&write->reactions);
    for (guint i = 0; reactions && i < write->ids->len && write->can_publish(write->data); i++)
      gh_reaction_store_publish_deletion(reactions, write->ids->pdata[i], write->sender, write->room);
    if (write->deleted->len && write->can_publish(write->data)) {
      gh_store_conversations_publish_deletions(write->stored, write->room, write->deleted);
      g_autoptr(GObject) outbox = g_weak_ref_get(&write->outbox);
      if (outbox && write->can_publish(write->data))
        gh_outbox_drop_deleted(GH_OUTBOX(outbox), (const gchar *const *)write->deleted->pdata,
                               write->deleted->len);
    }
  }
  write->done(error, write->data);
}

static void
deletion_write_free(gpointer data)
{
  DeletionWrite *write = data;
  g_weak_ref_clear(&write->outbox);
  g_weak_ref_clear(&write->reactions);
  g_object_unref(write->stored);
  g_free(write->room);
  g_free(write->sender);
  g_free(write->wrap_id);
  g_ptr_array_unref(write->ids);
  g_ptr_array_unref(write->deleted);
  g_free(write);
}

static void
submit_deletion(GhAppOutbox *self, const GhNip17Message *message, NostrEvent *event,
                gboolean (*can_publish)(gpointer), GhDmInboxWriteDone done, gpointer data)
{
  DeletionWrite *write = g_new0(DeletionWrite, 1);
  g_weak_ref_init(&write->outbox, self->reactions_outbox);
  g_weak_ref_init(&write->reactions, self->reactions);
  write->stored = g_object_ref(self->stored);
  write->room = nip17_reaction_room(message);
  write->sender = g_strdup(message->sender_pubkey);
  write->wrap_id = g_strdup(message->wrap_id);
  write->ids = g_ptr_array_new_with_free_func(g_free);
  write->deleted = g_ptr_array_new();
  write->can_publish = can_publish;
  write->done = done;
  write->data = data;
  const NostrTags *tags = nostr_event_get_tags(event);
  g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    const gchar *id = tag && !g_strcmp0(nostr_tag_get_key(tag), "e") ? nostr_tag_get_value(tag) : NULL;
    if (id && strlen(id) == 64 && strspn(id, "0123456789abcdef") == 64 &&
        !g_hash_table_contains(seen, id)) {
      g_hash_table_add(seen, (gpointer)id);
      g_ptr_array_add(write->ids, g_strdup(id));
    }
  }
  gh_store_submit_metadata(self->reaction_store, write_deletion, deletion_write_done,
                           write, deletion_write_free);
}

static gboolean
nip17_reaction_submit(gpointer data, const GhNip17Message *message,
                     gboolean (*can_publish)(gpointer),
                     GhDmInboxWriteDone done, gpointer done_data)
{
  GhAppOutbox *self = data;
  if (!self->reactions || !gh_store_has_worker(self->reaction_store) ||
      (message->kind != 7 && !(message->kind == 5 && self->stored && message->sender_pubkey)))
    return FALSE;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhReaction) reaction = NULL;
  NostrEvent *inner = nostr_event_new();
  if (nostr_event_deserialize_unsigned(inner, message->rumor_json, NULL) != NOSTR_EVENT_VALIDATION_OK) {
    g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Reaction rumor JSON invalid");
  } else if (message->kind == 5) {
    submit_deletion(self, message, inner, can_publish, done, done_data);
    nostr_event_free(inner);
    return TRUE;
  } else {
    g_autofree gchar *room_id = nip17_reaction_room(message);
    reaction = nip17_new_reaction(inner, message, room_id, &error);
  }
  nostr_event_free(inner);
  if (error) {
    done(error, done_data);
    return TRUE;
  }
  ReactionWrite *write = g_new0(ReactionWrite, 1);
  g_weak_ref_init(&write->model, self->reactions);
  write->reaction = g_steal_pointer(&reaction);
  write->wrap_id = g_strdup(message->wrap_id);
  write->can_publish = can_publish;
  write->done = done;
  write->data = done_data;
  gh_store_submit_checked(self->reaction_store, write_reaction, check_reaction,
                          reaction_write_done, write, reaction_write_free);
  return TRUE;
}

static void
bind_reactions(GhAppOutbox *self, GhStore *store, GObject *outbox)
{
  if (self->reactions_outbox) {
    g_object_weak_unref(self->reactions_outbox, unbind_reactions, self);
    unbind_reactions(self, self->reactions_outbox);
  }

  /* One reaction store per open account store. */
  self->reactions = gh_reaction_store_new();
  self->store_reactions = gh_store_reactions_new(store);
  self->reaction_store = store;

  g_autoptr(GError) error = NULL;
  if (!gh_store_reactions_attach(self->store_reactions, self->reactions, &error))
    g_message("Groundhog runs reactions in memory only: %s", error->message);
  if (self->conversations)
    g_signal_connect(self->conversations, "message-committed",
                     G_CALLBACK(reconcile_reactions), self);

  self->reactions_outbox = outbox;
  g_object_weak_ref(outbox, unbind_reactions, self);

  /* Wire the NIP-17 reaction sink. */
  if (self->inbox) {
    gh_dm_inbox_set_reaction_sink(GH_DM_INBOX(self->inbox), nip17_reaction_sink, self);
    gh_dm_inbox_set_reaction_submit(GH_DM_INBOX(self->inbox), nip17_reaction_submit);
  }
}

static void
unbind_reactions(gpointer data, GObject *outbox)
{
  GhAppOutbox *self = data;
  if (self->reactions_outbox != outbox)
    return;
  self->reactions_outbox = NULL;
  if (self->conversations)
    g_signal_handlers_disconnect_by_func(self->conversations,
                                         G_CALLBACK(reconcile_reactions), self);
  /* Clear the NIP-17 reaction sink before disposing the store. */
  if (self->inbox)
    gh_dm_inbox_set_reaction_sink(GH_DM_INBOX(self->inbox), NULL, NULL);
  if (self->store_reactions) {
    gh_store_reactions_close(self->store_reactions);
    g_clear_object(&self->store_reactions);
  }
  g_clear_object(&self->reactions);
  g_clear_object(&self->stored);
  self->reaction_store = NULL;
}

GhReactionStore *
gh_app_outbox_get_reactions(GhAppOutbox *self)
{
  g_return_val_if_fail(self != NULL, NULL);
  return self->reactions;
}

gboolean
gh_app_outbox_delete_message(GhStoreConversations *stored, GObject *outbox,
                             GhConversation *conversation, GhMessage *message,
                             gboolean for_everyone, GError **error)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(conversation) && GH_IS_MESSAGE(message), FALSE);
  if (!GH_IS_STORE_CONVERSATIONS(stored) || !GH_IS_OUTBOX(outbox) ||
      gh_conversation_get_backend(conversation) != GH_CONVERSATION_BACKEND_NIP17) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                        "Messages can't be deleted here now");
    return FALSE;
  }
  /* The message (and an emptied room) may leave the model below. */
  g_autofree gchar *room_id = g_strdup(gh_conversation_get_room_id(conversation));
  g_autofree gchar *rumor_id = g_strdup(gh_message_get_rumor_id(message));
  if (for_everyone) {
    if (!gh_message_is_self(message)) {
      g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                          "Only your own messages can be deleted for everyone");
      return FALSE;
    }
    g_autofree gchar *request =
      gh_outbox_send_deletion_room(GH_OUTBOX(outbox), gh_conversation_get_peers(conversation),
                                   rumor_id, error);
    if (!request)
      return FALSE;
  }
  if (!gh_store_conversations_delete_message(stored, room_id, rumor_id, NULL, NULL, error))
    return FALSE;
  gh_outbox_drop_deleted(GH_OUTBOX(outbox), (const gchar *const[]){ rumor_id }, 1);
  return TRUE;
}

gboolean
gh_app_outbox_delete_group_message(GhAppOutbox *self, GhConversation *conversation,
                                   GhMessage *message, gboolean for_everyone, GError **error)
{
  g_return_val_if_fail(self != NULL, FALSE);
  g_return_val_if_fail(GH_IS_CONVERSATION(conversation) && GH_IS_MESSAGE(message), FALSE);
  if (for_everyone && !gh_message_is_self(message)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                        "Only your own messages can be deleted for everyone");
    return FALSE;
  }
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  const gchar *message_id = gh_message_get_rumor_id(message);
  (void)room_id; /* unused in a build without groups */
  (void)message_id;
  switch (gh_conversation_get_backend(conversation)) {
#if GROUNDHOG_HAVE_MLS
  case GH_CONVERSATION_BACKEND_MLS:
    if (GH_IS_MLS_SERVICE(self->mls)) {
      GhMlsGroup *group = gh_mls_service_lookup(GH_MLS_SERVICE(self->mls), room_id);
      if (group)
        return gh_mls_service_delete_message(GH_MLS_SERVICE(self->mls), group, message_id,
                                             for_everyone, error);
    }
    break;
#endif
#if GROUNDHOG_HAVE_NIP29
  case GH_CONVERSATION_BACKEND_NIP29:
    if (GH_IS_NIP29_SERVICE(self->nip29)) {
      g_autoptr(GhNip29Room) room = gh_nip29_service_lookup_room(GH_NIP29_SERVICE(self->nip29), room_id);
      if (room)
        return gh_nip29_service_delete_message(GH_NIP29_SERVICE(self->nip29), room, message_id,
                                               for_everyone, error);
    }
    break;
#endif
  default:
    break;
  }
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                      "Messages can't be deleted here now");
  return FALSE;
}

gboolean
gh_app_outbox_remove_reaction(GhAppOutbox *self, GhConversation *conversation,
                               const gchar *target_id, const gchar *emoji, GError **error)
{
  g_return_val_if_fail(self != NULL && GH_IS_CONVERSATION(conversation), FALSE);
  GhReactionSummary *summary = self->reactions
    ? gh_reaction_store_lookup(self->reactions, target_id) : NULL;
  g_autofree gchar *reaction_id = summary
    ? g_strdup(gh_reaction_summary_own_reaction_id(summary, emoji)) : NULL;
  if (!reaction_id)
    return FALSE;

  const gchar *room_id = gh_conversation_get_room_id(conversation);
  (void)room_id;
  switch (gh_conversation_get_backend(conversation)) {
  case GH_CONVERSATION_BACKEND_NIP17: {
    const gchar *const *recipients = gh_conversation_get_peers(conversation);
    if (!GH_IS_OUTBOX(self->reactions_outbox) || !recipients)
      goto unavailable;
    g_autofree gchar *request = gh_outbox_send_deletion_room(
      GH_OUTBOX(self->reactions_outbox), recipients, reaction_id, error);
    if (!request)
      return FALSE;
    break;
  }
#if GROUNDHOG_HAVE_NIP29
  case GH_CONVERSATION_BACKEND_NIP29: {
    GhNip29Room *room = GH_IS_NIP29_SERVICE(self->nip29)
      ? gh_nip29_service_lookup_room(GH_NIP29_SERVICE(self->nip29), room_id) : NULL;
    if (!room)
      goto unavailable;
    g_autoptr(GhNip29Op) op = gh_nip29_service_send_deletion(
      GH_NIP29_SERVICE(self->nip29), room, reaction_id, error);
    if (!op)
      return FALSE;
    break;
  }
#endif
#if GROUNDHOG_HAVE_MLS
  case GH_CONVERSATION_BACKEND_MLS: {
    GhMlsGroup *group = GH_IS_MLS_SERVICE(self->mls)
      ? gh_mls_service_lookup(GH_MLS_SERVICE(self->mls), room_id) : NULL;
    if (!group)
      goto unavailable;
    if (!gh_mls_service_send_deletion(GH_MLS_SERVICE(self->mls), group, reaction_id, error))
      return FALSE;
    break;
  }
#endif
  default:
    goto unavailable;
  }
  return gh_reaction_store_remove(self->reactions, reaction_id, error);

unavailable:
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                      "Reactions can't be removed here now");
  return FALSE;
}

gboolean
gh_app_outbox_honour_deletion(GhStoreConversations *stored, GObject *outbox,
                              const gchar *room_id, const gchar *rumor_id,
                              const gchar *author_pubkey, gboolean *out_deleted,
                              GError **error)
{
  g_return_val_if_fail(GH_IS_STORE_CONVERSATIONS(stored), FALSE);
  g_return_val_if_fail(author_pubkey != NULL, FALSE);
  gboolean deleted = FALSE;
  if (out_deleted)
    *out_deleted = FALSE;
  if (!gh_store_conversations_delete_message(stored, room_id, rumor_id, author_pubkey, &deleted,
                                             error))
    return FALSE;
  if (deleted && GH_IS_OUTBOX(outbox))
    gh_outbox_drop_deleted(GH_OUTBOX(outbox), (const gchar *const[]){ rumor_id }, 1);
  if (out_deleted)
    *out_deleted = deleted;
  return TRUE;
}

void
gh_app_outbox_set_stored_conversations(GhAppOutbox *self, GhStoreConversations *stored)
{
  g_return_if_fail(self != NULL);
  g_set_object(&self->stored, stored);
}

void
gh_app_outbox_set_delete_func(GhAppOutbox *self, GhAppOutboxDeleteFunc func, gpointer user_data)
{
  g_return_if_fail(self != NULL);
  self->delete_func = func;
  self->delete_data = func ? user_data : NULL;
}

void
gh_app_outbox_set_inbox(GhAppOutbox *self, GObject *inbox)
{
  g_return_if_fail(self != NULL);
  self->inbox = inbox;
}

GObject *
gh_app_outbox_create(GhStore *store, gpointer user_data, GError **error)
{
  GhAppOutbox *self = user_data;
  g_return_val_if_fail(store != NULL && self != NULL, NULL);
  GhOutboxConfig config = {
    .store = store,
    .accounts = self->accounts,
    .account_relays = self->account_relays,
    .inboxes = self->inboxes,
    .sender = self->sender,
    .transport = self->custom_transport ? &self->transport : NULL,
    .transport_data = self->transport_data,
  };
  GObject *outbox = G_OBJECT(gh_outbox_new(&config, error));
  if (outbox && self->directory) {
    /* The directory caches in this store while the outbox runs over it; the
     * account store disposes the outbox before it closes the store. */
    g_autoptr(GError) bind_error = NULL;
    if (self->bound_outbox) {
      g_object_weak_unref(self->bound_outbox, unbind_directory, self);
      unbind_directory(self, self->bound_outbox);
    }
    if (gh_contact_directory_set_store(self->directory, store, &bind_error)) {
      self->bound_outbox = outbox;
      g_object_weak_ref(outbox, unbind_directory, self);
    } else {
      g_message("Groundhog keeps its contact directory in memory only: %s", bind_error->message);
    }
  }
  if (outbox) {
    bind_reactions(self, store, outbox);
    bind_nip29(self, store, outbox);
    bind_mls(self, store, outbox);
  }
  return outbox;
}

/* The bound outbox is being disposed (its store closes next). */
static void
unbind_directory(gpointer data, GObject *outbox)
{
  GhAppOutbox *self = data;
  if (self->bound_outbox != outbox)
    return;
  self->bound_outbox = NULL;
  gh_contact_directory_set_store(self->directory, NULL, NULL);
}

void
gh_app_outbox_set_conversations(GhAppOutbox *self, GhConversationStore *conversations)
{
  g_return_if_fail(self != NULL);
  self->conversations = conversations;
  if (self->directory)
    gh_contact_directory_set_conversations(self->directory, conversations);
}

GhContactDirectory *
gh_app_outbox_get_directory(GhAppOutbox *self)
{
  g_return_val_if_fail(self != NULL, NULL);
  return self->directory;
}

GObject *
gh_app_outbox_get_buzz_service(GhAppOutbox *self)
{
  return self->buzz;
}

GObject *
gh_app_outbox_get_nip29_service(GhAppOutbox *self)
{
  g_return_val_if_fail(self != NULL, NULL);
  return self->nip29;
}

GObject *
gh_app_outbox_get_nip29_group_list(GhAppOutbox *self)
{
  g_return_val_if_fail(self != NULL, NULL);
  return self->nip29_list;
}

void
gh_app_outbox_drop_deleted(GObject *outbox, const gchar *const *ids)
{
  g_return_if_fail(!outbox || GH_IS_OUTBOX(outbox));
  if (outbox && ids)
    gh_outbox_drop_deleted(GH_OUTBOX(outbox), ids, g_strv_length((gchar **)ids));
}
