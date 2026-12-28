#ifndef GH_STORE_CONVERSATIONS_H
#define GH_STORE_CONVERSATIONS_H

#include "gh-conversation-store.h"
#include "gh-conversation-window.h"
#include "gh-store.h"

G_BEGIN_DECLS

/* GhStoreConversations: the encrypted store's persistence delegate for
 * GhConversationStore (privacy charter §3.3, §3.5, §8.2 G05). NIP-17 rooms,
 * their messages, the seen set, read markers, message-request state and
 * drafts live in the account's GhStore (SQLCipher); nothing is written
 * anywhere else. GTK-free; used on the store's thread (the main context).
 *
 * Admission is one transaction (T-admit). For every admitted message the
 * delegate runs, inside one gh_store_begin()/gh_store_commit():
 *   - gh_store_admit(): the wrap id and rumor id into `seen`, and unless the
 *     rumor was seen before, the message and its room (created as a request
 *     for someone else's message, accepted for an own one), participants,
 *     title and last activity;
 *   - the read state: an own message moves the read marker to itself (not
 *     while its room has unread history that is not listed, keep_read in
 *     GhConversationCommit, nostrc-xn4b) and
 *     accepts a message request (it never lifts a block: only T-enqueue and
 *     New Message do, see gh_store_conversations_set_blocked()); unread_count
 *     is recomputed as the messages from others after the marker.
 * A crash anywhere before the commit leaves neither the message nor its seen
 * keys; after it, both (ST-6). A rumor seen before is never stored again, so
 * a second wrap of it only adds its wrap id (ST-7), and purged, forgotten or
 * expired messages do not return from backfill (EX-6). A message already
 * expired on arrival (its expires_at, from gh_message_get_expires_at(), is not
 * in the future by the store's GhClock) and one older than a forgotten room's
 * tombstone are recorded in `seen` only and reported hidden: the model never
 * shows them (charter §3.7, EX-4, ST-9). In a blocked room someone else's
 * message is recorded as seen only, and an own self-copy is stored but
 * reported hidden, so it shows once the room is unblocked.
 * The rejected-wrap namespace is `seen` ns GH_STORE_SEEN_REJECTED_WRAP.
 *
 * Read state. conversations.last_read_msg is the last read message and
 * unread_count the messages from others after it, kept equal by every write
 * here. If the marker's row is gone (purged), the marker is taken to lie just
 * before the newest unread_count messages.
 *
 * Restore. gh_store_conversations_attach() binds a GhConversationStore to the
 * store's account with this delegate and lists every NIP-17 room that has a
 * stored message and is not blocked: its newest page of messages (each rumor verified again
 * from the stored JSON; expired ones skipped), request state, read marker,
 * unread count (including older, unloaded messages) and stored name, in store
 * order. Older messages load on request, a page at a time.
 *
 * Lifetime. The store is borrowed: call gh_store_conversations_close() before
 * gh_store_close(). After close every delegate call fails or answers "not
 * seen", admissions fail (GH_CONVERSATION_ADD_FAILED, so nothing is marked
 * seen anywhere) and the other functions fail with GH_STORE_ERROR_STATE.
 * The GhConversationStore holds a reference while this is its delegate.
 *
 * Errors are GH_STORE_ERROR (a full disk stays GH_STORE_ERROR_FULL). */

#define GH_TYPE_STORE_CONVERSATIONS (gh_store_conversations_get_type())
G_DECLARE_FINAL_TYPE(GhStoreConversations, gh_store_conversations, GH,
                     STORE_CONVERSATIONS, GObject)

/* Newest messages listed per room by gh_store_conversations_attach() when
 * page_size is 0, and the largest page any call loads. */
#define GH_STORE_CONVERSATIONS_PAGE_SIZE     GH_CONVERSATION_WINDOW_OPEN
#define GH_STORE_CONVERSATIONS_MAX_PAGE_SIZE 1000
/* The largest legacy seen file imported (an oversized one is refused). */
#define GH_STORE_CONVERSATIONS_MAX_SEEN_FILE (32 * 1024 * 1024)

/* A delegate over @store, which must stay open until
 * gh_store_conversations_close(). An ephemeral store ("Continue Without
 * Saving Messages") works the same and keeps nothing after closing. */
GhStoreConversations *gh_store_conversations_new(GhStore *store);

/* Binds @model to the store's account with this delegate (replacing any
 * other; another account's rooms are dropped first) and restores the stored
 * rooms, each with its newest @page_size messages (0: the default). On a
 * read error the rooms restored so far stay listed and the delegate stays
 * bound. */
gboolean gh_store_conversations_attach(GhStoreConversations *self,
                                       GhConversationStore *model, guint page_size,
                                       GError **error);
/* Account startup: binds the model and restores on the store worker.
 * FALSE means there is no worker; otherwise callback receives a boolean GTask. */
gboolean gh_store_conversations_try_attach_worker(GhStoreConversations *, GhConversationStore *,
                                                    GAsyncReadyCallback, gpointer);
/* Lists up to @limit (1 to GH_STORE_CONVERSATIONS_MAX_PAGE_SIZE) older
 * messages of a room of the attached model; *out_loaded (nullable) is how
 * many were listed. Nothing to do (no older messages) is success with 0. */
gboolean gh_store_conversations_load_older(GhStoreConversations *self,
                                           GhConversation *conversation, guint limit,
                                           guint *out_loaded, GError **error);
/* Adjacent stored messages after the visible window, oldest first. */
/* FALSE means no worker route; otherwise callback is delivered exactly once. */
gboolean gh_store_conversations_try_load_older_worker(GhStoreConversations *, GhConversation *,
                                                       guint limit, GCancellable *,
                                                       GAsyncReadyCallback, gpointer);
gboolean gh_store_conversations_load_older_finish(GhStoreConversations *, GAsyncResult *, GError **);
/* The same contract as the older worker route. Latest replaces the window. */
gboolean gh_store_conversations_try_navigate_worker(GhStoreConversations *, GhConversation *,
                                                     gboolean latest, guint limit, GCancellable *,
                                                     GAsyncReadyCallback, gpointer);
gboolean gh_store_conversations_navigate_finish(GhStoreConversations *, GAsyncResult *, GError **);
gboolean gh_store_conversations_load_newer(GhStoreConversations *self,
                                           GhConversation *conversation, guint limit,
                                           guint *out_loaded, GError **error);
gboolean gh_store_conversations_reset_latest(GhStoreConversations *self,
                                             GhConversation *conversation, GError **error);

/* The composer draft of an account-local NIP-17 or NIP-29 room (NULL: none).
 * Setting a nonempty draft can create an accepted NIP-17 room; a relay group
 * must already exist and its draft never syncs. NULL or "" clears. */
gboolean gh_store_conversations_get_draft(GhStoreConversations *self, const gchar *room_id,
                                          gchar **out_draft, GError **error);
typedef struct {
  gchar *draft;
  gint64 timer; /* -1: no stored NIP-17 timer */
} GhStoreComposerState;
void gh_store_composer_state_free(GhStoreComposerState *);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GhStoreComposerState, gh_store_composer_state_free)
gboolean gh_store_conversations_try_read_composer_worker(GhStoreConversations *, const gchar *room_id,
                                                         GCancellable *, GAsyncReadyCallback,
                                                         gpointer);
GhStoreComposerState *gh_store_conversations_read_composer_finish(GhStoreConversations *,
                                                                  GAsyncResult *, GError **);
gboolean gh_store_conversations_set_draft(GhStoreConversations *self, const gchar *room_id,
                                          const gchar *draft, GError **error);

/* Forget conversation (charter §3.8, ST-9): gh_store_forget_conversation()
 * (messages, participants, outbox and draft deleted; a tombstone refuses
 * older backfill) and the room is unlisted from the attached model. A later
 * message starts it again with only that message. NOT_FOUND when the room
 * is not stored. */
gboolean gh_store_conversations_forget(GhStoreConversations *self, const gchar *room_id,
                                       GError **error);

/* Block a message request and forget it (charter §7.9 Message Requests,
 * PD-8, G18): in one transaction the room's request_state becomes BLOCKED
 * and the room is forgotten as above (its tombstone keeps the block).
 * A one-to-one block also sets contacts.blocked for the peer. Then the room
 * is unlisted from the attached model. Unlike
 * gh_store_conversations_set_blocked() no history is kept: unblocking it
 * (New Message to them) starts it empty. Local only:
 * nothing is published and the other people are not told. The block itself
 * behaves as described there. NOT_FOUND when the room is not stored. */
gboolean gh_store_conversations_block_and_forget(GhStoreConversations *self,
                                                 const gchar *room_id, GError **error);
/* Whether a stored room is blocked (FALSE when it is not stored). */
gboolean gh_store_conversations_is_blocked(GhStoreConversations *self, const gchar *room_id,
                                           gboolean *out_blocked, GError **error);

/* T-purge with the attached model kept in step (charter §3.7, G07):
 * gh_store_purge_full() deletes what expired (and, with @retention_cutoff >
 * 0, what was received before it). Then each NIP-17 room it touched gets
 * its stored name back from the newest remaining subject, and in the
 * attached model every purged message leaves its room: a room with nothing
 * stored any more is unlisted, any other takes its durable read marker,
 * unread count and name again (loading its newest remaining page if every
 * listed message went). *out_purged (nullable, NULL-terminated) receives the
 * purged NIP-17 rumor ids, so what showed them (notifications) can be
 * withdrawn. Fails only if the purge itself did; a later failure to update
 * names or rooms is logged, and the model still drops every purged
 * message. A read-only store (STORE_CORRUPT) deletes nothing: expired
 * messages only leave the model (reported as n_expired and in *out_purged),
 * and retention waits for a writable store. */
gboolean gh_store_conversations_purge(GhStoreConversations *self, gint64 retention_cutoff,
                                      GhStorePurgeStats *out_stats, GStrv *out_purged,
                                      GError **error);

/* Delete for Me (groundhog/bubble-menu): gh_store_delete_message() of the
 * NIP-17 message @rumor_id in @room_id (with @sender_pubkey, only if that
 * key wrote it), then, as after a purge, the room's stored name is taken
 * again from the newest remaining subject and the message leaves the
 * attached model (a room left empty is unlisted). Seen keys stay: it never
 * comes back from a relay. *out_deleted is FALSE when there was no such
 * message (not an error). A read-only store refuses (STORE error). */
gboolean gh_store_conversations_delete_message(GhStoreConversations *self,
                                               const gchar *room_id, const gchar *rumor_id,
                                               const gchar *sender_pubkey,
                                               gboolean *out_deleted, GError **error);

/* Worker-side title update in the same transaction as NIP-09 deletions. */
gboolean gh_store_conversations_retitle_after_deletions(GhStore *store, const gchar *room_id,
                                                         GError **error);
/* Reconcile already-committed deletions with the owner-context model. */
void gh_store_conversations_publish_deletions(GhStoreConversations *self, const gchar *room_id,
                                              GPtrArray *deleted);

/* ---- Pins and timer changes (charter §7.4, §7.5, §3.7; W18) -------------------
 * Local only: kept in the conversations row (PD-11), never published (P8). */

/* Pins (TRUE) or unpins a room (nostrc-qp24.86): conversations.pinned_rank,
 * a new pin after the others (a pinned room keeps its place). A room that is
 * not stored yet is created, as accepted (pinning is the account's own
 * choice); unpinning one is success with nothing to do. The attached model
 * lists it at its new place (pinned rooms first). */
gboolean gh_store_conversations_set_pinned(GhStoreConversations *self, const gchar *room_id,
                                           gboolean pinned, GError **error);
/* Brings the attached model's room in line with its stored timer change
 * (gh_store_get_timer_change(); gh_conversation_get_timer_change()), after
 * the timer was set (GhExpiry does, nostrc-qp24.83). */
gboolean gh_store_conversations_sync_timer(GhStoreConversations *self, const gchar *room_id,
                                           GError **error);

/* ---- Notification state (charter §5.2 N8, §8.2 G16; NO-7) ---------------------
 * A room's mute lives in its conversations row (muted_until), inside the
 * encrypted store and never in GSettings, which is plaintext dconf: the unix
 * time until which the notifier stays quiet for it, 0 when it is not muted,
 * GH_STORE_CONVERSATIONS_MUTED_ALWAYS until unmuted. Forget keeps it, as it
 * keeps a block (request_state BLOCKED), which is never notified at all. */
#define GH_STORE_CONVERSATIONS_MUTED_ALWAYS G_MAXINT64

typedef struct {
  gint64 muted_until;  /* unix seconds; 0 = not muted */
  gboolean blocked;    /* request_state BLOCKED */
} GhStoreNotifyState;

/* A room that is not stored is neither muted nor blocked. */
gboolean gh_store_conversations_get_notify_state(GhStoreConversations *self,
                                                 const gchar *room_id,
                                                 GhStoreNotifyState *out_state,
                                                 GError **error);
/* Mutes a stored room until @muted_until (unix seconds, or
 * GH_STORE_CONVERSATIONS_MUTED_ALWAYS); 0 unmutes. NOT_FOUND when the room is
 * not stored; INVALID for a negative time. */
gboolean gh_store_conversations_set_muted_until(GhStoreConversations *self,
                                                const gchar *room_id, gint64 muted_until,
                                                GError **error);
/* Blocks a stored room (charter §7.9 "Block", NO-2; G19): request_state
 * BLOCKED, and the room leaves the attached model. It stays out of every
 * later restore; its history is kept so the block can be undone. From then
 * on a message from someone else in the room is recorded as seen only and
 * reported hidden: never listed, stored or notified (backfill included), so
 * it does not come back on unblocking. A one-to-one block also suppresses
 * incoming NIP-17 messages from this sender in other rooms. Preferences
 * Unblock and a confirmed New Message into the blocked room lift both
 * blocks, and so does sending in it (T-enqueue, gh_store_enqueue()): writing
 * to them again is choosing to hear from them. A self-copy a relay delivers
 * never does,
 * whether replayed, older than the read marker or written on another device:
 * a block belongs to this device (P8). Unblocking (FALSE) lists its newest
 * page again, as a message request unless the account has written in it:
 * unblocking is not accepting (PT-8). Nothing is published: the other side
 * is not told (P8). Mute, timer and draft are kept. NOT_FOUND when the room
 * is not stored, except when explicitly lifting a sender-only block. */
gboolean gh_store_conversations_set_blocked(GhStoreConversations *self,
                                            const gchar *room_id, gboolean blocked,
                                            GError **error);

/* A blocked room (gh_store_conversations_list_blocked()). */
typedef struct {
  gchar *room_id;        /* the NIP-17 room id: its participants, sorted, ","-joined */
  gint64 last_activity;  /* unix seconds: its newest message, or when it was
                          * forgotten if that is later (a forgotten room has
                          * no messages) */
  gboolean has_messages; /* its history is kept (Block); FALSE after Block on a
                          * message request, which forgot it */
  gboolean sender_blocked; /* a 1:1 sender block, also enforced in other rooms */
} GhStoreBlockedRoom;

void gh_store_blocked_room_free(GhStoreBlockedRoom *room);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GhStoreBlockedRoom, gh_store_blocked_room_free)

/* The account's blocked NIP-17 rooms and one-to-one sender blocks, latest
 * last_activity first, for Preferences' Blocked Conversations (nostrc-qp24.72);
 * unblock one with gh_store_conversations_set_blocked(). Blocks live only in
 * this store. Array of GhStoreBlockedRoom. */
GPtrArray *gh_store_conversations_list_blocked(GhStoreConversations *self, GError **error);

/* ---- Legacy seen file (charter §3.2, ST-12) -----------------------------------
 * Before the encrypted store, GhDmInbox kept the account's seen keys in a
 * 0600 flat file: <state_dir>/<account>.seen (Groundhog 0.6.0) or, in a build
 * without the store, <state_dir>/<acct>.seen (gh_nip17_seen_file_name()). A
 * header line "groundhog-nip17-seen 1 <account>", then one "w <wrap id>",
 * "r <rumor id>" or "x <rejected wrap id>" line each. */
typedef struct {
  guint rejected;  /* "x" ids newly added to GH_STORE_SEEN_REJECTED_WRAP */
  guint dropped;   /* "w" and "r" lines, never imported (see below) */
} GhStoreSeenImport;

/* <state_dir>/<account_pubkey>.seen; NULL state_dir means GhDmInbox's
 * default, $XDG_STATE_HOME/groundhog/nip17. */
gchar *gh_store_conversations_legacy_seen_path(const gchar *state_dir,
                                               const gchar *account_pubkey);
/* Imports the rejected-wrap ids ("x") of the legacy file at @path into
 * `seen` in one transaction, then deletes the file. Its "w" and "r" keys are
 * dropped: the inbox that wrote them kept the messages in memory only, so
 * importing them would record as seen messages that no store holds and hide
 * them for good although the relays still have them (W13 review B1). Left
 * out, those wraps are fetched, unwrapped and stored again by the first
 * encrypted-store session (whatever the relays still hold); a rejected id
 * never hides a message and spares a signer approval. Idempotent: keys
 * already present are kept, and a crash between the commit and the unlink
 * imports nothing new next time. A missing file is success with nothing
 * imported. A symlink, a file of another user or not a regular file
 * (PERMISSIONS), another account's file (FOREIGN), and a malformed or
 * oversized one (INVALID) are refused and left in place; a torn final line
 * is ignored, as GhDmInbox did. If only the deletion fails, the keys stay
 * imported, *out_stats counts them and the error (GH_STORE_ERROR_FAILED)
 * says so; calling again deletes the file. */
gboolean gh_store_conversations_import_seen_file(GhStoreConversations *self,
                                                 const gchar *path,
                                                 GhStoreSeenImport *out_stats,
                                                 GError **error);

/* Detaches from the store; see "Lifetime" above. Idempotent. */
void gh_store_conversations_close(GhStoreConversations *self);

/* The policy installed atomically with the durable delegate; borrowed. */
GhMessagePolicy *gh_store_conversations_get_policy(GhStoreConversations *self);

G_END_DECLS
#endif
