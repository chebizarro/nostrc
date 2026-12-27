#include "gh-store.h"

/* Schema v1: privacy charter §3.3, with these deliberate differences:
 *
 * - schema_migrations records every applied migration next to
 *   PRAGMA user_version (the version that is checked on open).
 * - messages.outbox_id is ON DELETE SET NULL, so pruning a settled outbox row
 *   never fails a foreign-key check; indexes back the foreign keys that cascade
 *   or are nulled (messages.outbox_id, outbox.conversation_id).
 * - The optional messages_fts table is not created: Ubuntu 24.04's SQLCipher
 *   (4.5.6) is built without FTS5. Search adds it (or FTS4) in a later
 *   migration once it is designed.
 *
 * Column meanings are documented in the charter; the integer encodings are
 * the GhStore* enums in gh-store.h. Migrations are append-only: never edit a
 * released step, add the next version instead. */
static const gchar schema_v1[] =
  "CREATE TABLE schema_migrations ("
  "  version     INTEGER PRIMARY KEY,"
  "  applied_at  INTEGER NOT NULL,"
  "  description TEXT NOT NULL);"

  "CREATE TABLE meta (key TEXT PRIMARY KEY, value BLOB NOT NULL) WITHOUT ROWID;"

  "CREATE TABLE conversations ("
  "  id               INTEGER PRIMARY KEY,"
  "  backend          INTEGER NOT NULL CHECK (backend IN (1,2,3)),"
  "  backend_key      TEXT NOT NULL,"
  "  title            TEXT,"
  "  created_at       INTEGER NOT NULL,"
  "  last_activity    INTEGER NOT NULL,"
  "  unread_count     INTEGER NOT NULL DEFAULT 0,"
  "  last_read_msg    INTEGER,"
  "  pinned_rank      INTEGER,"
  "  muted_until      INTEGER NOT NULL DEFAULT 0,"
  "  disappearing_s   INTEGER NOT NULL DEFAULT 0,"
  "  request_state    INTEGER NOT NULL DEFAULT 0,"
  "  draft            TEXT,"
  "  forgotten_before INTEGER NOT NULL DEFAULT 0,"
  "  UNIQUE (backend, backend_key));"

  "CREATE TABLE participants ("
  "  conversation_id INTEGER NOT NULL REFERENCES conversations(id) ON DELETE CASCADE,"
  "  pubkey TEXT NOT NULL,"
  "  role   TEXT,"
  "  PRIMARY KEY (conversation_id, pubkey)) WITHOUT ROWID;"

  "CREATE TABLE messages ("
  "  id              INTEGER PRIMARY KEY,"
  "  conversation_id INTEGER NOT NULL REFERENCES conversations(id) ON DELETE CASCADE,"
  "  backend_msg_id  TEXT NOT NULL,"
  "  sender_pubkey   TEXT NOT NULL,"
  "  kind            INTEGER NOT NULL,"
  "  created_at      INTEGER NOT NULL,"
  "  received_at     INTEGER NOT NULL,"
  "  direction       INTEGER NOT NULL,"
  "  body            TEXT,"
  "  raw_json        TEXT NOT NULL,"
  "  reply_to        TEXT,"
  "  expires_at      INTEGER,"
  "  outbox_id       INTEGER REFERENCES outbox(id) ON DELETE SET NULL,"
  "  UNIQUE (conversation_id, backend_msg_id));"
  "CREATE INDEX messages_by_time ON messages (conversation_id, created_at, backend_msg_id);"
  "CREATE INDEX messages_by_expiry ON messages (expires_at) WHERE expires_at IS NOT NULL;"
  "CREATE INDEX messages_by_outbox ON messages (outbox_id) WHERE outbox_id IS NOT NULL;"

  "CREATE TABLE seen ("
  "  ns         INTEGER NOT NULL,"
  "  id         TEXT NOT NULL,"
  "  first_seen INTEGER NOT NULL,"
  "  PRIMARY KEY (ns, id)) WITHOUT ROWID;"

  "CREATE TABLE outbox ("
  "  id              INTEGER PRIMARY KEY,"
  "  conversation_id INTEGER NOT NULL REFERENCES conversations(id) ON DELETE CASCADE,"
  "  op_id           TEXT NOT NULL UNIQUE,"
  "  backend         INTEGER NOT NULL,"
  "  state           INTEGER NOT NULL,"
  "  rumor_json      TEXT,"
  "  created_at      INTEGER NOT NULL,"
  "  next_attempt_at INTEGER,"
  "  attempts        INTEGER NOT NULL DEFAULT 0,"
  "  last_error      TEXT);"
  "CREATE INDEX outbox_by_conversation ON outbox (conversation_id);"

  "CREATE TABLE outbox_events ("
  "  id            INTEGER PRIMARY KEY,"
  "  outbox_id     INTEGER NOT NULL REFERENCES outbox(id) ON DELETE CASCADE,"
  "  role          INTEGER NOT NULL,"
  "  target_pubkey TEXT,"
  "  event_id      TEXT NOT NULL,"
  "  event_json    TEXT,"
  "  not_before    INTEGER NOT NULL DEFAULT 0,"
  "  UNIQUE (outbox_id, role, target_pubkey));"

  "CREATE TABLE outbox_targets ("
  "  outbox_event_id INTEGER NOT NULL REFERENCES outbox_events(id) ON DELETE CASCADE,"
  "  relay_url       TEXT NOT NULL,"
  "  outcome         INTEGER NOT NULL DEFAULT 0,"
  "  ok_prefix       INTEGER,"
  "  ok_message      TEXT,"
  "  attempts        INTEGER NOT NULL DEFAULT 0,"
  "  last_attempt_at INTEGER,"
  "  PRIMARY KEY (outbox_event_id, relay_url)) WITHOUT ROWID;"

  "CREATE TABLE directory ("
  "  pubkey     TEXT NOT NULL,"
  "  kind       INTEGER NOT NULL,"
  "  event_id   TEXT NOT NULL,"
  "  created_at INTEGER NOT NULL,"
  "  event_json TEXT NOT NULL,"
  "  fetched_at INTEGER NOT NULL,"
  "  PRIMARY KEY (pubkey, kind)) WITHOUT ROWID;"

  "CREATE TABLE contacts ("
  "  pubkey      TEXT PRIMARY KEY,"
  "  petname     TEXT,"
  "  accepted_at INTEGER,"
  "  blocked     INTEGER NOT NULL DEFAULT 0) WITHOUT ROWID;"

  "CREATE TABLE cursors ("
  "  scope     TEXT NOT NULL,"
  "  relay_url TEXT NOT NULL,"
  "  since     INTEGER NOT NULL,"
  "  PRIMARY KEY (scope, relay_url)) WITHOUT ROWID;"

  "CREATE TABLE nip29_groups ("
  "  conversation_id INTEGER PRIMARY KEY REFERENCES conversations(id) ON DELETE CASCADE,"
  "  relay_url     TEXT NOT NULL,"
  "  group_id      TEXT NOT NULL,"
  "  relay_pubkey  TEXT NOT NULL,"
  "  snapshot_json TEXT);"

  /* Decrypted attachment / preview cache, LRU-capped at 200 MiB (G21). */
  "CREATE TABLE media ("
  "  sha256    TEXT PRIMARY KEY,"
  "  mime      TEXT,"
  "  bytes     BLOB NOT NULL,"
  "  last_used INTEGER NOT NULL) WITHOUT ROWID;"

  /* MLS state for GhStoreMarmot (D5 = MarmotStorage vtable, G23). */
  "CREATE TABLE mls_groups ("
  "  conversation_id INTEGER PRIMARY KEY REFERENCES conversations(id) ON DELETE CASCADE,"
  "  mls_group_id   BLOB NOT NULL UNIQUE,"
  "  nostr_group_id BLOB,"
  "  epoch          INTEGER,"
  "  state          INTEGER NOT NULL);"
  "CREATE TABLE mls_kv ("
  "  label TEXT NOT NULL,"
  "  key   BLOB NOT NULL,"
  "  value BLOB NOT NULL,"
  "  PRIMARY KEY (label, key)) WITHOUT ROWID;"
  "CREATE TABLE mls_snapshots ("
  "  group_id   BLOB NOT NULL,"
  "  name       TEXT NOT NULL,"
  "  created_at INTEGER NOT NULL,"
  "  data       BLOB NOT NULL,"
  "  PRIMARY KEY (group_id, name)) WITHOUT ROWID;";

/* Schema v2 (G23, charter §3.9, D5 = vtable): the rest of libmarmot's
 * MarmotStorage, beside v1's mls_kv (mls_store/load/delete) and mls_snapshots
 * (one header row per snapshot). gh-store-marmot.c is the only writer; value
 * encodings are documented in gh-store-marmot.h. v1's mls_groups remains the
 * caller's conversation link and is not written by GhStoreMarmot.
 *
 * - Natural keys are the libmarmot ids (MLS group id, event ids, KeyPackageRef).
 *   Tables whose rows can be large (text, JSON, relay lists) keep a rowid.
 * - admin_pubkeys columns hold n x 32 bytes; relay lists in welcomes and key
 *   packages are length-prefixed blobs, so any URL round-trips exactly.
 * - mls_snapshot_rows holds a snapshot's exact row copies (tbl says which
 *   table). c0..c12 are declared without a type (BLOB affinity), so SQLite
 *   stores every copied value unchanged: storage class and bytes. Deleting the
 *   header in mls_snapshots deletes its rows. */
static const gchar schema_v2[] =
  "CREATE TABLE mls_group_info ("
  "  mls_group_id              BLOB NOT NULL PRIMARY KEY,"
  "  nostr_group_id            BLOB NOT NULL,"
  "  name                      TEXT,"
  "  description               TEXT,"
  "  image_hash                BLOB,"
  "  image_key                 BLOB,"
  "  image_nonce               BLOB,"
  "  admin_pubkeys             BLOB,"
  "  last_message_id           TEXT,"
  "  last_message_at           INTEGER NOT NULL,"
  "  last_message_processed_at INTEGER NOT NULL,"
  "  epoch                     INTEGER NOT NULL,"
  "  state                     INTEGER NOT NULL);"
  "CREATE INDEX mls_group_info_by_nostr_id ON mls_group_info (nostr_group_id);"

  "CREATE TABLE mls_group_relays ("
  "  mls_group_id BLOB NOT NULL,"
  "  relay_url    TEXT NOT NULL,"
  "  position     INTEGER NOT NULL,"
  "  PRIMARY KEY (mls_group_id, relay_url)) WITHOUT ROWID;"

  "CREATE TABLE mls_exporter_secrets ("
  "  mls_group_id BLOB NOT NULL,"
  "  epoch        INTEGER NOT NULL,"
  "  secret       BLOB NOT NULL,"
  "  PRIMARY KEY (mls_group_id, epoch)) WITHOUT ROWID;"

  "CREATE TABLE mls_messages ("
  "  id               BLOB NOT NULL UNIQUE,"
  "  mls_group_id     BLOB NOT NULL,"
  "  pubkey           BLOB NOT NULL,"
  "  kind             INTEGER NOT NULL,"
  "  created_at       INTEGER NOT NULL,"
  "  processed_at     INTEGER NOT NULL,"
  "  content          TEXT,"
  "  tags_json        TEXT,"
  "  event_json       TEXT,"
  "  wrapper_event_id BLOB NOT NULL,"
  "  epoch            INTEGER NOT NULL,"
  "  state            INTEGER NOT NULL);"
  "CREATE INDEX mls_messages_by_created ON mls_messages "
  "  (mls_group_id, created_at, processed_at, id);"
  "CREATE INDEX mls_messages_by_processed ON mls_messages "
  "  (mls_group_id, processed_at, created_at, id);"

  "CREATE TABLE mls_processed_messages ("
  "  wrapper_event_id BLOB NOT NULL PRIMARY KEY,"
  "  message_event_id BLOB,"
  "  processed_at     INTEGER NOT NULL,"
  "  epoch            INTEGER NOT NULL,"
  "  mls_group_id     BLOB,"
  "  state            INTEGER NOT NULL,"
  "  failure_reason   TEXT) WITHOUT ROWID;"

  "CREATE TABLE mls_welcomes ("
  "  id                  BLOB NOT NULL UNIQUE,"
  "  wrapper_event_id    BLOB NOT NULL UNIQUE,"
  "  event_json          TEXT,"
  "  mls_group_id        BLOB,"
  "  nostr_group_id      BLOB NOT NULL,"
  "  group_name          TEXT,"
  "  group_description   TEXT,"
  "  group_image_hash    BLOB,"
  "  group_admin_pubkeys BLOB,"
  "  group_relays        BLOB,"
  "  welcomer            BLOB NOT NULL,"
  "  member_count        INTEGER NOT NULL,"
  "  state               INTEGER NOT NULL);"
  "CREATE INDEX mls_welcomes_by_state ON mls_welcomes (state);"

  "CREATE TABLE mls_processed_welcomes ("
  "  wrapper_event_id BLOB NOT NULL PRIMARY KEY,"
  "  welcome_event_id BLOB,"
  "  processed_at     INTEGER NOT NULL,"
  "  state            INTEGER NOT NULL,"
  "  failure_reason   TEXT) WITHOUT ROWID;"

  "CREATE TABLE mls_key_packages ("
  "  ref          BLOB NOT NULL PRIMARY KEY,"
  "  owner_pubkey BLOB NOT NULL,"
  "  relay_urls   BLOB,"
  "  created_at   INTEGER NOT NULL,"
  "  active       INTEGER NOT NULL);"
  "CREATE INDEX mls_key_packages_by_owner ON mls_key_packages (owner_pubkey);"

  "CREATE TABLE mls_snapshot_rows ("
  "  group_id BLOB NOT NULL,"
  "  name     TEXT NOT NULL,"
  "  tbl      INTEGER NOT NULL,"
  "  c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11, c12,"
  "  FOREIGN KEY (group_id, name) REFERENCES mls_snapshots (group_id, name) "
  "    ON DELETE CASCADE);"
  "CREATE INDEX mls_snapshot_rows_by_snapshot ON mls_snapshot_rows (group_id, name, tbl);";

/* Schema v3 (G19, charter §3.3 `contacts`, P8): when the account marked a
 * contact's key verified after comparing it out of band (unix seconds; 0 =
 * not marked). Local only: never published, never shared. gh-store-contacts.c
 * is the only writer. */
static const gchar schema_v3[] =
  "ALTER TABLE contacts ADD COLUMN verified_at INTEGER NOT NULL DEFAULT 0;";

/* Schema v4 (W18; local only, never published, P8):
 *
 * - Read state by admission (nostrc-qp24.75). messages.seq is the message's
 *   place in its room's arrival order, from the room's own counter
 *   conversations.admit_seq, which never goes back, so a sequence is never
 *   reused (unlike a rowid after its row is deleted). The trigger numbers
 *   every insert, whichever write stores it. conversations.read_seq is how
 *   far that order the read marker (last_read_msg) was set: a message is read
 *   when it sorts at or before the marker AND arrived by then, so one that
 *   arrives later (a same-second rumor with a lower id, a clock-skewed or
 *   delayed one) is unread wherever it sorts. reply_read_at/_id is the
 *   newest own message another device wrote (a relay-delivered self-copy):
 *   everything sorting at or before it is read, as "replying implies having
 *   read what came before" holds there. Existing rows keep seq 0 and
 *   read_seq 0, which reads exactly as before.
 * - A read marker never dangles: before a message row is deleted (purge,
 *   cancel, moderation, forget), a marker on it moves back to the newest
 *   remaining message of its room at or before it.
 * - conversations.timer_changed_at: when the disappearing timer last changed
 *   (unix seconds; 0 = never), for the local timeline row (nostrc-qp24.83).
 * - outbox_events.no_inbox: the recipient had no usable kind-10050 when last
 *   looked up, so a targetless wrap stays "hasn't set up private messaging"
 *   across restarts (nostrc-9cho). */
static const gchar schema_v4[] =
  "ALTER TABLE messages ADD COLUMN seq INTEGER NOT NULL DEFAULT 0;"
  "ALTER TABLE conversations ADD COLUMN admit_seq INTEGER NOT NULL DEFAULT 0;"
  "ALTER TABLE conversations ADD COLUMN read_seq INTEGER NOT NULL DEFAULT 0;"
  "ALTER TABLE conversations ADD COLUMN reply_read_at INTEGER;"
  "ALTER TABLE conversations ADD COLUMN reply_read_id TEXT;"
  "ALTER TABLE conversations ADD COLUMN timer_changed_at INTEGER NOT NULL DEFAULT 0;"
  "ALTER TABLE outbox_events ADD COLUMN no_inbox INTEGER NOT NULL DEFAULT 0;"

  "CREATE TRIGGER messages_admit_seq AFTER INSERT ON messages BEGIN "
  "  UPDATE conversations SET admit_seq = admit_seq + 1 WHERE id = NEW.conversation_id; "
  "  UPDATE messages SET seq = (SELECT admit_seq FROM conversations "
  "    WHERE id = NEW.conversation_id) WHERE id = NEW.id; "
  "END;"

  "CREATE TRIGGER messages_keep_read_marker BEFORE DELETE ON messages BEGIN "
  "  UPDATE conversations SET last_read_msg = (SELECT k.id FROM messages k "
  "    WHERE k.conversation_id = OLD.conversation_id AND k.id <> OLD.id AND "
  "    (k.created_at < OLD.created_at OR (k.created_at = OLD.created_at AND "
  "    k.backend_msg_id < OLD.backend_msg_id)) "
  "    ORDER BY k.created_at DESC, k.backend_msg_id DESC LIMIT 1) "
  "  WHERE id = OLD.conversation_id AND last_read_msg = OLD.id; "
  "END;";

/* Encrypted group attachments and the group picture (W25, nostrc-q3a6,
 * nostrc-m6tp):
 *  - messages.mls_epoch: the source epoch libmarmot authenticated for an MLS
 *    inner event (never a sender-chosen tag, never the current epoch), which
 *    opening its MIP-04 attachments needs. NULL on every other backend and on
 *    MLS rows stored before this version (their files cannot be opened).
 *  - message_media: the media-cache identities (gh_store_mls_media_file_id())
 *    of an MLS message's attachments. A decrypted copy in `media` exists only
 *    while a stored message names it here (as gh_media_file_id() binds a
 *    kind-15 file), and goes with its last message (MEDIA_FORGET).
 *  - group_images: the decrypted 0x8002 picture of an encrypted group, under
 *    the identity of the component state that named it; forgetting the
 *    conversation deletes it. */
static const gchar schema_v5[] =
  "ALTER TABLE messages ADD COLUMN mls_epoch INTEGER;"
  "CREATE TABLE message_media ("
  "  message_id INTEGER NOT NULL REFERENCES messages(id) ON DELETE CASCADE,"
  "  file_id    TEXT NOT NULL,"
  "  PRIMARY KEY (message_id, file_id)) WITHOUT ROWID;"
  "CREATE INDEX message_media_by_file ON message_media (file_id);"
  "CREATE TABLE group_images ("
  "  conversation_id INTEGER PRIMARY KEY REFERENCES conversations(id) ON DELETE CASCADE,"
  "  image_id   TEXT NOT NULL,"
  "  mime       TEXT,"
  "  bytes      BLOB NOT NULL,"
  "  fetched_at INTEGER NOT NULL);";

/* Schema v6 (W25 slice N re-review, nostrc-w1m0):
 *
 * - N2: libmarmot's message rows keep no plaintext (gh-store-marmot.h,
 *   "Messages keep no plaintext"): rows stored before keep only the inner
 *   event's id in place of their content, lose their tags and kind 445, and
 *   their author. An inner event without an id loses its content (it is
 *   only Groundhog's key for withdrawing the message).
 * - A reorg reads one group's messages by epoch range (libmarmot
 *   messages_in_epochs): an index on (mls_group_id, epoch). */
static const gchar schema_v6[] =
  "UPDATE mls_messages SET "
  "  content = CASE WHEN json_valid(content) AND json_type(content, '$.id') = 'text' "
  "    AND length(json_extract(content, '$.id')) = 64 "
  "    THEN lower(json_extract(content, '$.id')) ELSE NULL END, "
  "  tags_json = NULL, event_json = NULL, pubkey = zeroblob(32) "
  "  WHERE content IS NOT NULL OR tags_json IS NOT NULL OR event_json IS NOT NULL;"
  "CREATE INDEX mls_messages_by_epoch ON mls_messages (mls_group_id, epoch);";

/* Schema v7 (W26 slice B, nostrc-191r): NIP-25 reactions.
 *
 * Reactions (kind 7) on messages across all three backends (MLS, NIP-17,
 * NIP-29). Each row is one reaction by one sender on one message.
 * Deletions (kind 5) remove the row. The conversation_id foreign key ties
 * reactions to the conversation they belong to; ON DELETE CASCADE cleans up
 * when a conversation is forgotten. */
static const gchar schema_v7[] =
  "CREATE TABLE reactions ("
  "  id              INTEGER PRIMARY KEY,"
  "  conversation_id INTEGER NOT NULL REFERENCES conversations(id) ON DELETE CASCADE,"
  "  target_msg_id   TEXT NOT NULL,"
  "  reaction_msg_id TEXT NOT NULL UNIQUE,"
  "  sender_pubkey   TEXT NOT NULL,"
  "  emoji           TEXT NOT NULL,"
  "  created_at      INTEGER NOT NULL,"
  "  room_id         TEXT NOT NULL);"
  "CREATE INDEX reactions_by_target ON reactions (conversation_id, target_msg_id);"
  "CREATE INDEX reactions_by_sender ON reactions (conversation_id, sender_pubkey, target_msg_id);";

/* Receipt time bounds deferred entries; the local sequence orders receipts
 * within the same second. The target message can arrive after the reaction. */
static const gchar schema_v8[] =
  "CREATE INDEX conversations_by_backend_key ON conversations(backend_key);"
  "CREATE TABLE pending_reactions ("
  "  arrival_seq INTEGER PRIMARY KEY AUTOINCREMENT,"
  "  reaction_msg_id TEXT NOT NULL UNIQUE,"
  "  room_id TEXT NOT NULL, target_msg_id TEXT NOT NULL,"
  "  sender_pubkey TEXT NOT NULL, emoji TEXT NOT NULL,"
  "  created_at INTEGER NOT NULL, received_at INTEGER NOT NULL);"
  "CREATE INDEX pending_reactions_target ON pending_reactions(room_id, target_msg_id);"
  "CREATE INDEX pending_reactions_age ON pending_reactions(received_at);"
  "CREATE TABLE reaction_tombstones ("
  "  arrival_seq INTEGER PRIMARY KEY AUTOINCREMENT,"
  "  reaction_msg_id TEXT NOT NULL, room_id TEXT NOT NULL,"
  "  sender_pubkey TEXT NOT NULL, received_at INTEGER NOT NULL,"
  "  UNIQUE(reaction_msg_id, room_id, sender_pubkey));"
  "CREATE INDEX reaction_tombstones_age ON reaction_tombstones(received_at);";

/* Schema v9 (W32, owner decision): when the account allowed a contact's
 * profile picture to be loaded (unix seconds; 0 = not allowed). Local only,
 * P8; gh-store-contacts.c is the only writer. */
static const gchar schema_v9[] =
  "ALTER TABLE contacts ADD COLUMN picture_allowed_at INTEGER NOT NULL DEFAULT 0;";

/* Verified public events fetched only after an explicit reference lookup.
 * Bound per account so an old relay answer cannot grow the encrypted store
 * without limit; callers recheck signatures on restore. */
static const gchar schema_v10[] =
  "CREATE TABLE public_notes ("
  "  id TEXT PRIMARY KEY,"
  "  pubkey TEXT NOT NULL,"
  "  kind INTEGER NOT NULL,"
  "  dtag TEXT,"
  "  created_at INTEGER NOT NULL,"
  "  event_json TEXT NOT NULL,"
  "  stored_at INTEGER NOT NULL) WITHOUT ROWID;"
  "CREATE INDEX public_notes_address ON public_notes(kind, pubkey, dtag, created_at DESC, id);"
  "CREATE INDEX public_notes_age ON public_notes(stored_at);";

/* Account-local social state. Index keys containing a NUL use BLOBs. */
static const gchar schema_v11[] =
  "CREATE TABLE social_preferences (id INTEGER PRIMARY KEY CHECK(id=1),"
  " sync_enabled INTEGER NOT NULL DEFAULT 0 CHECK(sync_enabled IN (0,1)),"
  " blossom_imported INTEGER NOT NULL DEFAULT 0, visibility_revision TEXT NOT NULL DEFAULT '');"
  "INSERT INTO social_preferences(id) VALUES(1);"
  "CREATE TABLE social_documents (kind INTEGER NOT NULL, identifier TEXT NOT NULL DEFAULT '',"
  " event_id TEXT, created_at INTEGER NOT NULL DEFAULT 0, event_json TEXT, decoded_json TEXT,"
  " private_state INTEGER NOT NULL DEFAULT 0, local_revision INTEGER NOT NULL DEFAULT 0,"
  " dirty INTEGER NOT NULL DEFAULT 0, PRIMARY KEY(kind,identifier)) WITHOUT ROWID;"
  "CREATE TABLE social_edits (sequence INTEGER PRIMARY KEY, kind INTEGER NOT NULL,"
  " identifier TEXT NOT NULL DEFAULT '', base_event_id TEXT, operation_json TEXT NOT NULL);"
  "CREATE INDEX social_edits_document ON social_edits(kind,identifier,sequence);"
  "CREATE TABLE social_removals (kind INTEGER NOT NULL, identifier TEXT NOT NULL DEFAULT '',"
  " entry_key BLOB NOT NULL, removed_at INTEGER NOT NULL, local_revision INTEGER NOT NULL,"
  " PRIMARY KEY(kind,identifier,entry_key)) WITHOUT ROWID;"
  "CREATE TABLE social_publications (id INTEGER PRIMARY KEY, kind INTEGER NOT NULL,"
  " identifier TEXT NOT NULL DEFAULT '', local_revision INTEGER NOT NULL, event_json TEXT NOT NULL,"
  " targets_json TEXT NOT NULL, outcomes_json TEXT NOT NULL, state INTEGER NOT NULL DEFAULT 0,"
  " next_attempt_at INTEGER NOT NULL DEFAULT 0);"
  "CREATE TABLE social_follows (pubkey TEXT PRIMARY KEY, relay_hint TEXT, petname TEXT,"
  " position INTEGER NOT NULL) WITHOUT ROWID;"
  "CREATE TABLE social_mutes (entry_key BLOB PRIMARY KEY, tag_name TEXT NOT NULL, value TEXT NOT NULL,"
  " position INTEGER NOT NULL, is_private INTEGER NOT NULL) WITHOUT ROWID;"
  "CREATE TABLE social_servers (url TEXT PRIMARY KEY, position INTEGER NOT NULL) WITHOUT ROWID;";

/* Separate the content-derived bit from the author bit so removing a p entry
 * can use the sender index without rescanning retained plaintext. */
static const gchar schema_v12[] =
  "ALTER TABLE messages ADD COLUMN social_hidden INTEGER NOT NULL DEFAULT 0;"
  "ALTER TABLE messages ADD COLUMN social_content_hidden INTEGER NOT NULL DEFAULT 0;"
  "ALTER TABLE messages ADD COLUMN social_subject TEXT;"
  "UPDATE messages SET social_subject=(SELECT json_extract(t.value,'$[1]') "
  "FROM json_each(messages.raw_json,'$.tags') t WHERE json_extract(t.value,'$[0]')='subject' LIMIT 1) "
  "WHERE json_valid(raw_json) AND conversation_id IN (SELECT id FROM conversations WHERE backend=1);"
  "CREATE INDEX messages_visible_page ON messages(conversation_id, social_hidden, created_at, backend_msg_id);"
  "CREATE INDEX messages_sender ON messages(sender_pubkey);"
  "CREATE TABLE social_visibility_work(epoch INTEGER NOT NULL, message_id INTEGER NOT NULL,"
  " hidden INTEGER NOT NULL, PRIMARY KEY(epoch,message_id)) WITHOUT ROWID;";

/* NIP-37 draft synchronization (plan §3.4 schema v13, nostrc-9lwl7.8):
 * conversations.draft stays the local draft. draft_sync_state is one row per
 * NIP-17 room: the room's opaque random identifier (and any other identifier
 * learned from a concurrent first creation), the local revision counter and
 * dirty flag the publisher clears only when a relay accepts that exact
 * revision, the newest known remote revision (NIP-01 ordering), the local
 * clear tombstone and the published expiration. draft_publications holds a
 * queued blank (state 0, no event yet) or a signed event (state 1) per
 * identifier until a relay accepts it, so a restart resends without a new
 * signature. draft_conflicts keeps the text a remote revision displaced, or
 * the local text a newer remote revision superseded at enable time. */
static const gchar schema_v13[] =
  "CREATE TABLE draft_sync_state (room_key TEXT PRIMARY KEY, draft_d TEXT, aliases_json TEXT,"
  " local_revision INTEGER NOT NULL DEFAULT 0, dirty INTEGER NOT NULL DEFAULT 0,"
  " last_event_id TEXT, last_created_at INTEGER NOT NULL DEFAULT 0,"
  " cleared_at INTEGER NOT NULL DEFAULT 0, expires_at INTEGER NOT NULL DEFAULT 0) WITHOUT ROWID;"
  "CREATE INDEX draft_sync_state_dirty ON draft_sync_state(dirty);"
  "CREATE TABLE draft_publications (room_key TEXT NOT NULL, d TEXT NOT NULL,"
  " local_revision INTEGER NOT NULL, event_json TEXT NOT NULL DEFAULT '',"
  " targets_json TEXT NOT NULL DEFAULT '[]', outcomes_json TEXT NOT NULL DEFAULT '{}',"
  " state INTEGER NOT NULL DEFAULT 0, PRIMARY KEY(room_key,d)) WITHOUT ROWID;"
  "CREATE TABLE draft_conflicts (id INTEGER PRIMARY KEY, room_key TEXT NOT NULL, text TEXT NOT NULL,"
  " source_event_id TEXT, saved_at INTEGER NOT NULL);"
  "CREATE INDEX draft_conflicts_room ON draft_conflicts(room_key, saved_at);";

/* Explicitly approved NIP-56 publications and the shared social event cache. */
static const gchar schema_v14[] =
  "CREATE TABLE report_publications(id INTEGER PRIMARY KEY, unsigned_json TEXT NOT NULL,"
  " signed_json TEXT, targets_json TEXT NOT NULL, outcomes_json TEXT NOT NULL, state TEXT NOT NULL,"
  " created_at INTEGER NOT NULL, next_attempt_at INTEGER NOT NULL DEFAULT 0);"
  "CREATE TABLE social_event_cache(event_id TEXT PRIMARY KEY, kind INTEGER NOT NULL,"
  " author TEXT NOT NULL, identifier TEXT NOT NULL DEFAULT '', event_json TEXT NOT NULL,"
  " stored_at INTEGER NOT NULL) WITHOUT ROWID;";

/* MIP-01 v1 carries a raw image key; v2 carries a derivation seed. Existing
 * records/snapshots did not preserve that distinction: keep it unknown (0),
 * never guess which cryptographic interpretation their bytes had. */
static const gchar schema_v15[] =
  "ALTER TABLE mls_group_info ADD COLUMN group_data_version INTEGER NOT NULL DEFAULT 0 "
  "CHECK(group_data_version BETWEEN 0 AND 65535);"
  "ALTER TABLE mls_snapshot_rows ADD COLUMN c13;"
  "UPDATE mls_snapshot_rows SET c13 = 0 WHERE tbl = 1;";

/* Pending receipt time is local, not the sender's timestamp. NULL means
 * admitted/reviewed; only pending evidence participates in Workspace eviction. */
static const gchar schema_v16[] =
  "CREATE TABLE buzz_workspaces (relay_url TEXT PRIMARY KEY, created_at INTEGER NOT NULL,"
  " display_name TEXT, relay_pubkey TEXT, claim_pending INTEGER NOT NULL DEFAULT 0 CHECK(claim_pending IN (0,1)),"
  " share_presence INTEGER NOT NULL CHECK(share_presence IN (0,1)),"
  " share_typing INTEGER NOT NULL CHECK(share_typing IN (0,1)),"
  " sync_read_state INTEGER NOT NULL DEFAULT 1 CHECK(sync_read_state IN (0,1))) WITHOUT ROWID;"
  "CREATE TABLE buzz_edits (conversation_id INTEGER NOT NULL REFERENCES conversations(id) ON DELETE CASCADE,"
  " event_id TEXT NOT NULL, target_id TEXT NOT NULL, created_at INTEGER NOT NULL, event_json TEXT NOT NULL,"
  " pending_received_at INTEGER, PRIMARY KEY(conversation_id,event_id)) WITHOUT ROWID;"
  "CREATE INDEX buzz_edits_target ON buzz_edits(conversation_id,target_id,created_at DESC,event_id DESC);"
  "CREATE TABLE buzz_event_tombstones (conversation_id INTEGER NOT NULL REFERENCES conversations(id) ON DELETE CASCADE,"
  " target_id TEXT NOT NULL, deletion_id TEXT NOT NULL, event_json TEXT NOT NULL, pending_received_at INTEGER,"
  " PRIMARY KEY(conversation_id,target_id,deletion_id)) WITHOUT ROWID;"
  "CREATE INDEX buzz_edits_pending ON buzz_edits(conversation_id,pending_received_at) WHERE pending_received_at IS NOT NULL;"
  "CREATE INDEX buzz_tombstones_pending ON buzz_event_tombstones(conversation_id,pending_received_at) WHERE pending_received_at IS NOT NULL;"
  "CREATE TABLE buzz_read_intents (relay_url TEXT NOT NULL REFERENCES buzz_workspaces(relay_url) ON DELETE CASCADE,"
  " channel_id TEXT NOT NULL, root_id TEXT NOT NULL DEFAULT '', message_id TEXT NOT NULL, queued_at INTEGER NOT NULL,"
  " PRIMARY KEY(relay_url,channel_id,root_id)) WITHOUT ROWID;"
  "CREATE INDEX buzz_read_intents_queue ON buzz_read_intents(relay_url,queued_at,channel_id,root_id);"
  "CREATE TABLE buzz_read_rows (conversation_id INTEGER NOT NULL REFERENCES conversations(id) ON DELETE CASCADE,"
  " root_id TEXT NOT NULL DEFAULT '', unread INTEGER NOT NULL CHECK(unread >= 0),"
  " mentions INTEGER NOT NULL CHECK(mentions >= 0), read_through_id TEXT, latest_id TEXT,"
  " PRIMARY KEY(conversation_id,root_id)) WITHOUT ROWID;"
  "CREATE TABLE buzz_votes (conversation_id INTEGER NOT NULL REFERENCES conversations(id) ON DELETE CASCADE,"
  " target_id TEXT NOT NULL, voter_pubkey TEXT NOT NULL, vote_id TEXT NOT NULL,"
  " direction INTEGER NOT NULL CHECK(direction IN (-1,1)), created_at INTEGER NOT NULL,"
  " PRIMARY KEY(conversation_id,target_id,voter_pubkey)) WITHOUT ROWID;"
  "ALTER TABLE messages ADD COLUMN buzz_thread_parent TEXT;"
  "CREATE INDEX messages_buzz_parent ON messages(conversation_id,buzz_thread_parent) WHERE buzz_thread_parent IS NOT NULL;"
  /* Shared by purge, cancel, moderation and local deletion. Deletion evidence
   * remains until forget; it must still block replay after retention. */
  "CREATE TRIGGER messages_buzz_cleanup AFTER DELETE ON messages BEGIN "
  " DELETE FROM buzz_edits WHERE conversation_id=OLD.conversation_id AND target_id=OLD.backend_msg_id;"
  " DELETE FROM buzz_votes WHERE conversation_id=OLD.conversation_id AND target_id=OLD.backend_msg_id;"
  "END;";

/* Authenticated sidecar evidence; no conversation row is needed. */
static const gchar schema_v17[] =
  "CREATE TABLE agent_activity_events ("
  " backend INTEGER NOT NULL CHECK(backend IN (1,3)), room_key TEXT NOT NULL, event_id TEXT NOT NULL,"
  " root_id TEXT NOT NULL, author TEXT NOT NULL, turn_id TEXT NOT NULL, item_id TEXT NOT NULL,"
  " item_type TEXT NOT NULL CHECK(item_type <> 'reasoning'), request_id TEXT,"
  " version INTEGER NOT NULL CHECK(version > 0), wire_seq INTEGER NOT NULL CHECK(wire_seq >= 0),"
  " created_at INTEGER NOT NULL CHECK(created_at > 0), expires_at INTEGER, mls_epoch INTEGER,"
  " raw_json TEXT NOT NULL, received_at INTEGER NOT NULL,"
  " PRIMARY KEY (backend, room_key, event_id)) WITHOUT ROWID;"
  "CREATE INDEX agent_activity_chain ON agent_activity_events(backend,room_key,author,root_id);"
  "CREATE INDEX agent_activity_window ON agent_activity_events(backend,room_key,created_at,event_id);"
  "CREATE INDEX agent_activity_turn ON agent_activity_events(backend,room_key,author,request_id,turn_id);"
  "CREATE INDEX agent_activity_expiry ON agent_activity_events(expires_at) WHERE expires_at IS NOT NULL;";

/* Local MLS events are separate from messages and from libmarmot's
 * disposable message and group-secret rows. */
static const gchar schema_v18[] =
  "CREATE TABLE mls_departures ("
  " conversation_id INTEGER NOT NULL REFERENCES conversations(id) ON DELETE CASCADE,"
  " epoch INTEGER NOT NULL,"
  " pubkey TEXT NOT NULL,"
  " created_at INTEGER NOT NULL,"
  " PRIMARY KEY (conversation_id, epoch, pubkey)"
  ") WITHOUT ROWID;";

static const gchar schema_v19[] =
  "CREATE INDEX mls_departures_window ON mls_departures(conversation_id, created_at, epoch, pubkey);";

static const GhStoreMigration migrations[] = {
  { 1, "Groundhog store schema v1 (privacy charter §3.3)", schema_v1 },
  { 2, "MLS state for libmarmot's MarmotStorage (charter §3.9, G23)", schema_v2 },
  { 3, "Local verification marks on contacts (charter §3.3, G19)", schema_v3 },
  { 4, "Read state by arrival, timer changes, recipients without an inbox (W18)", schema_v4 },
  { 5, "Encrypted group attachments and pictures (W25)", schema_v5 },
  { 6, "No plaintext in libmarmot's message rows; messages by epoch (W25)", schema_v6 },
  { 7, "NIP-25 reactions on messages (W26 slice B, nostrc-191r)", schema_v7 },
  { 8, "Bounded pending reactions and deletion tombstones (W28, nostrc-r41l)", schema_v8 },
  { 9, "Profile-picture consent per contact (W32)", schema_v9 },
  { 10, "Verified public-note cache for explicit repost and quote references (B2)", schema_v10 },
  { 11, "Account-local social lists and preferences", schema_v11 },
  { 12, "Retained hidden history and visibility projection", schema_v12 },
  { 13, "NIP-37 draft synchronization state, publications and conflicts (nostrc-9lwl7.8)", schema_v13 },
  { 14, "Explicit public reports and social event cache", schema_v14 },
  { 15, "Preserve MIP-01 image-key version in groups and snapshots (nostrc-x215)", schema_v15 },
  { 16, "Buzz Workspace state and thread relations (nostrc-dsdu3.3)", schema_v16 },
  { 17, "Durable agent activity sidecar", schema_v17 },
  { 18, "Local MLS departure history", schema_v18 },
  { 19, "MLS departure window index", schema_v19 },
};

G_STATIC_ASSERT(G_N_ELEMENTS(migrations) == GH_STORE_SCHEMA_VERSION);

const GhStoreMigration *
gh_store_schema_get_migrations(gsize *n_migrations)
{
  if (n_migrations)
    *n_migrations = G_N_ELEMENTS(migrations);
  return migrations;
}
