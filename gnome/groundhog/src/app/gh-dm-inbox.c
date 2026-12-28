#include "gh-agent-activity-dm.h"
#include "gh-dm-inbox.h"
#include "gh-nip17-envelope.h"
#include "gh-auth-policy.h"
#include "gh-identity.h"
#include "gh-nip17-inbox.h"
#include "gh-signer.h"
#ifdef GH_DM_INBOX_NIP11
#include "gh-nip11.h"
#endif

#include <errno.h>
#include <glib/gstdio.h>
#include <nostr-event.h>
#include <nostr-filter.h>
#include <string.h>

#define KIND_GIFT_WRAP 1059
/* A settled checkpoint is saved through the storage grant at most this often;
 * the in-memory value (used by a same-process reopen) advances every time. */
#define CHECKPOINT_WRITE_INTERVAL 60
#define MAX_SCOPE_URLS 16

enum { ENDPOINT_PENDING, ENDPOINT_EOSE, ENDPOINT_FAILED };
/* Whether everything the relay holds in [since, now] has been fetched. */
enum { BACKFILL_UNKNOWN, BACKFILL_PAGING, BACKFILL_COMPLETE, BACKFILL_INCOMPLETE };

typedef struct {
  GhDmInbox *inbox;       /* owner; an endpoint dies with its session */
  gchar *url;
  guint limit;            /* this endpoint's effective REQ limit */
  gboolean advertised_limit;
  /* The live REQ {since, limit} on its own scope, so that what it delivers
   * is this relay's alone (a shared scope dedups across relays). */
  GhRelayScope *live;
  guint status;           /* ENDPOINT_* of the live REQ */
  gboolean authenticated;  /* confirmed AUTH on the live connection only */
  gboolean eose_ready;
  guint64 eose_epoch;     /* incremented for each live catch-up boundary */
  gboolean answered;      /* sent EOSE or a backfill event */
  gchar *detail;          /* the relay's reason once FAILED */
  gboolean auth_required; /* FAILED with "auth-required:" */
  guint exclusion;        /* FAILED for good: GH_DM_INBOX_EXCLUSION_REFUSED or
                           * _SKIPPED (a declined sign-in is the policy's) */
  guint live_events;      /* distinct events the live REQ delivered */
  guint round_events;     /* its backfill events on the current connection */
  gint64 round_oldest;    /* their oldest created_at */
  gboolean check_pending; /* EOSE seen, completeness not judged yet */
  guint backfill;         /* BACKFILL_* */
  gboolean rerun;         /* judged again while paging: page again after */
  gint64 rerun_until;
  /* The older-page REQ {since, until, limit} in flight, a second REQ on the
   * live REQ's connection (nostrc-qp24.4.11): no new connection or AUTH. */
  GhRelayPage *page;
  gint64 page_until;
  guint page_events;
  gint64 page_oldest;
  gboolean page_ended;    /* EOSE or failure seen; settled by the idle */
  gboolean page_failed;
  guint run_pages;        /* pages of the current paging run */
  gboolean run_skipped;   /* the run stepped over an unpageable second */
  guint run_max;          /* most wraps one answer of the run brought: a lower
                           * bound on the relay's cap (review B2) */
  GSource *settle;        /* deferred EOSE judgment on the main context */
} Endpoint;

typedef struct {
  gchar *wrap_json;
  gchar *wrap_id;
  gchar *relay_url;
  guint64 eose_epoch;     /* 0 for backfill and carried jobs */
  guint64 checked_generation;
} Job;

typedef struct {
  GWeakRef inbox;
  guint64 session;
  guint64 store_generation;
  Job *job;
} UnwrapCall;

struct _GhDmInbox {
  GObject parent_instance;
  GhAccountController *accounts; /* NULL once disposed */
  GhAccountRelays *relays;
  GhConversationStore *store;
  gchar *state_dir;
  GhRelayTransport transport;
  GhRelayAuthTransport auth_transport;
  GhRelaySubTransport sub_transport;
  gpointer transport_data;
  gboolean custom_transport;
  gboolean custom_auth;
  gboolean custom_sub;
  guint max_in_flight;
  guint req_limit;
#ifdef GH_DM_INBOX_NIP11
  GhNetHttp *nip11_http;
#endif
  guint max_pages;
  /* Storage mode (gh_dm_inbox_new_with_storage): no files of its own; runs
   * only with a grant for the current generation. */
  gboolean storage_mode;
  gboolean storage_granted;
  guint64 storage_epoch;
  gboolean checkpoint_saving;
  GhDmInboxStorage storage;
  gpointer storage_data;

  /* Account binding: one per account generation. */
  guint64 generation;
  gchar *pubkey_hex;
  gint64 checkpoint;         /* 0: none */
  gint64 checkpoint_written; /* last value written this generation */
  gchar *error;
  GhDmInboxCounters counters;
  /* The process's AUTH policy (the accounts' one): own inbox reads sign in
   * as the account through its per-generation signer (R6). */
  GhAuthPolicy *policy;

  /* Session: one live REQ per relay of one relay set. Bumped on teardown. */
  guint64 session;
  GStrv urls;
  gint64 since;
  guint limit;               /* the REQ limit of this session */
  GHashTable *endpoints;     /* url -> Endpoint */
  GCancellable *cancellable;
  GQueue queue;              /* Job, oldest first */
  GQueue checked;            /* unseen durable wraps waiting for the signer */
  GQueue checking;           /* borrowed UnwrapCall: seen lookups in flight */
  GHashTable *pending_ids;   /* wrap ids queued or in flight */
  GHashTable *deferred_ids;  /* wrap id -> Job a signer error deferred this session */
  /* Wraps addressed to carry_pubkey that a session ended with still queued
   * or deferred. They are verified wrap events, not secrets; the next
   * session of the same account (whichever signer backend it uses) queues
   * them again, so a switch from Grotto to a remote signer for one npub
   * decrypts them with the new signer. Another account drops them. */
  GQueue carry;
  gchar *carry_pubkey;
  gboolean hold_checkpoint;

  GhDmInboxState state;

  /* Marmot Welcomes go here instead of the store (qp24.13); borrowed. */
  GhDmInboxWelcomeFunc welcome_func;
  GhDmInboxSubmit welcome_submit;
  gpointer welcome_data;

  /* NIP-25 reactions go here instead of the store (W26 slice B); borrowed. */
  GhDmInboxReactionFunc reaction_func;
  GhDmInboxSubmit reaction_submit;
  gpointer reaction_data;
};

enum { PROP_0, PROP_STATE, N_PROPS };
static GParamSpec *props[N_PROPS];
enum { SIGNAL_CHANGED, N_SIGNALS };
static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(GhDmInbox, gh_dm_inbox, G_TYPE_OBJECT)

GType
gh_dm_inbox_state_get_type(void)
{
  static gsize type = 0;
  if (g_once_init_enter(&type)) {
    static const GEnumValue values[] = {
      { GH_DM_INBOX_INACTIVE, "GH_DM_INBOX_INACTIVE", "inactive" },
      { GH_DM_INBOX_NO_INBOX_RELAYS, "GH_DM_INBOX_NO_INBOX_RELAYS", "no-inbox-relays" },
      { GH_DM_INBOX_CONNECTING, "GH_DM_INBOX_CONNECTING", "connecting" },
      { GH_DM_INBOX_BACKFILLING, "GH_DM_INBOX_BACKFILLING", "backfilling" },
      { GH_DM_INBOX_LIVE, "GH_DM_INBOX_LIVE", "live" },
      { GH_DM_INBOX_ERROR, "GH_DM_INBOX_ERROR", "error" },
      { GH_DM_INBOX_NO_STORAGE, "GH_DM_INBOX_NO_STORAGE", "no-storage" },
      { 0, NULL, NULL }
    };
    g_once_init_leave(&type, g_enum_register_static(
      g_intern_static_string("GhDmInboxState"), values));
  }
  return type;
}

static void
job_free(gpointer data)
{
  Job *job = data;
  if (!job)
    return;
  g_free(job->wrap_json);
  g_free(job->wrap_id);
  g_free(job->relay_url);
  g_free(job);
}

static void
unwrap_call_free(UnwrapCall *call)
{
  g_weak_ref_clear(&call->inbox);
  job_free(call->job);
  g_free(call);
}

static gint64
now_seconds(void)
{
  return g_get_real_time() / G_USEC_PER_SEC;
}

static void
emit_changed(GhDmInbox *self)
{
  g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

static gboolean
current(GhDmInbox *self)
{
  return self->accounts && gh_account_controller_is_current(self->accounts, self->generation);
}

/* ---- state ----------------------------------------------------------------- */

static GhDmInboxState
compute_state(GhDmInbox *self)
{
  if (!self->generation)
    return GH_DM_INBOX_INACTIVE;
  if (self->error)
    return GH_DM_INBOX_ERROR;
  if (self->storage_mode && !self->storage_granted)
    return GH_DM_INBOX_NO_STORAGE;
  if (!self->urls)
    return GH_DM_INBOX_NO_INBOX_RELAYS;
  gboolean pending = FALSE, answered = FALSE, eose = FALSE;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, self->endpoints);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Endpoint *endpoint = value;
    pending |= endpoint->status == ENDPOINT_PENDING || endpoint->check_pending ||
               endpoint->backfill == BACKFILL_PAGING;
    eose |= endpoint->status == ENDPOINT_EOSE;
    answered |= endpoint->answered;
  }
  if (pending)
    return answered ? GH_DM_INBOX_BACKFILLING : GH_DM_INBOX_CONNECTING;
  return eose ? GH_DM_INBOX_LIVE : GH_DM_INBOX_ERROR;
}

static void
update_state(GhDmInbox *self)
{
  GhDmInboxState state = compute_state(self);
  if (state == self->state)
    return;
  self->state = state;
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE]);
}

/* ---- checkpoint ------------------------------------------------------------ */

typedef struct {
  GWeakRef inbox;
  guint64 storage_epoch;
  gint64 since;
} CheckpointSave;

static void checkpoint_write(GhDmInbox *self, gboolean withdrawing);

static void
checkpoint_saved(const GError *error, gpointer data)
{
  CheckpointSave *save = data;
  g_autoptr(GhDmInbox) self = g_weak_ref_get(&save->inbox);
  if (self && self->storage_granted && self->storage_epoch == save->storage_epoch) {
    self->checkpoint_saving = FALSE;
    if (!error) {
      self->checkpoint_written = save->since;
      if (self->checkpoint - self->checkpoint_written >= CHECKPOINT_WRITE_INTERVAL)
        checkpoint_write(self, FALSE);
    } else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
      g_message("Groundhog could not record the DM inbox checkpoint: %s", error->message);
    }
  }
  g_weak_ref_clear(&save->inbox);
  g_free(save);
}

/* Saves the checkpoint through the storage grant. Memory-only, it is never
 * saved: the messages it covers are gone after a restart, so the next
 * process must fetch them again (W13 review B1). */
static void
checkpoint_write(GhDmInbox *self, gboolean withdrawing)
{
  if (!self->storage_mode) {
    self->checkpoint_written = self->checkpoint;
    return;
  }
  g_autoptr(GError) error = NULL;
  if (!self->storage_granted)
    return;
  if (self->storage.save_async) {
    if (withdrawing) {
      self->storage.save_async(self->storage_data, self->checkpoint, NULL, NULL);
    } else if (!self->checkpoint_saving) {
      CheckpointSave *save = g_new0(CheckpointSave, 1);
      g_weak_ref_init(&save->inbox, self);
      save->storage_epoch = self->storage_epoch;
      save->since = self->checkpoint;
      self->checkpoint_saving = TRUE;
      self->storage.save_async(self->storage_data, save->since, checkpoint_saved, save);
    }
    return;
  }
  if (!self->storage.save_checkpoint(self->storage_data, self->checkpoint, &error)) {
    g_message("Groundhog could not record the DM inbox checkpoint: %s", error->message);
    return;
  }
  self->checkpoint_written = self->checkpoint;
}

/* A CLOSED reason that waiting will not change (NIP-01 machine-readable
 * prefixes). "rate-limited:", "error:", "auth-required:" and any other or no
 * reason may pass, so such a relay keeps holding the checkpoint. */
static gboolean
closed_is_final(const gchar *reason)
{
  static const gchar *const prefixes[] = {
    "blocked:", "restricted:", "invalid:", "unsupported:", "pow:"
  };
  for (guint i = 0; reason && i < G_N_ELEMENTS(prefixes); i++)
    if (g_str_has_prefix(reason, prefixes[i]))
      return TRUE;
  return FALSE;
}

/* Whether a failed relay refuses for good, so the checkpoint no longer waits
 * for it (nostrc-qp24.10.18). A sign-in refusal counts only once the user has
 * declined it; failing to sign in otherwise may pass. */
static GhDmInboxExclusion
endpoint_exclusion(GhDmInbox *self, const Endpoint *endpoint)
{
  if (endpoint->status != ENDPOINT_FAILED)
    return GH_DM_INBOX_EXCLUSION_NONE;
  if (endpoint->auth_required)
    return self->policy &&
           gh_auth_policy_get_account_state(self->policy, endpoint->url) ==
             GH_AUTH_ACCOUNT_STATE_DECLINED
      ? GH_DM_INBOX_EXCLUSION_AUTH_DECLINED : GH_DM_INBOX_EXCLUSION_NONE;
  return endpoint->exclusion;
}

/* Advances the checkpoint only once everything any inbox relay holds has
 * been fetched and settled: every endpoint at EOSE and fully paged, nothing
 * queued or in flight, and no wrap deferred during this session. An excluded
 * relay is not waited for; LIVE means at least one relay reached EOSE. */
static void
maybe_advance_checkpoint(GhDmInbox *self)
{
  if (self->state != GH_DM_INBOX_LIVE || self->hold_checkpoint ||
      self->counters.pending != 0)
    return;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, self->endpoints);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Endpoint *endpoint = value;
    if (endpoint_exclusion(self, endpoint) != GH_DM_INBOX_EXCLUSION_NONE)
      continue;
    if (endpoint->status != ENDPOINT_EOSE || endpoint->check_pending ||
        endpoint->backfill != BACKFILL_COMPLETE)
      return;
  }
  gint64 now = now_seconds();
  if (now <= self->checkpoint)
    return;
  self->checkpoint = now;
  if (self->checkpoint - self->checkpoint_written >= CHECKPOINT_WRITE_INTERVAL)
    checkpoint_write(self, FALSE);
}

static void
refresh(GhDmInbox *self)
{
  update_state(self);
  maybe_advance_checkpoint(self);
  emit_changed(self);
}

/* ---- unwrap queue ---------------------------------------------------------- */

static void unwrap_done(GObject *source, GAsyncResult *result, gpointer data);
static void pump(GhDmInbox *self);

static void
start_unwrap(GhDmInbox *self, UnwrapCall *call)
{
  self->counters.in_flight++;
  GhNip17UnwrapFlags flags = GH_NIP17_UNWRAP_AGENT_DURABLE;
  if (self->welcome_func)
    flags |= GH_NIP17_UNWRAP_WELCOMES;
  if (self->reaction_func)
    flags |= GH_NIP17_UNWRAP_REACTIONS;
  gh_nip17_unwrap_full_async(self->accounts, call->job->wrap_json, flags,
                             self->cancellable, unwrap_done, call);
}

static void
seen_checked(gboolean seen, const GError *error, gpointer data)
{
  UnwrapCall *call = data;
  g_autoptr(GhDmInbox) self = g_weak_ref_get(&call->inbox);
  if (!self || !self->accounts || call->session != self->session) {
    unwrap_call_free(call);
    return;
  }
  g_queue_remove(&self->checking, call);
  if (error || call->store_generation !=
      gh_agent_activity_model_generation(gh_conversation_store_get_activity(self->store))) {
    self->counters.pending--;
    g_hash_table_remove(self->pending_ids, call->job->wrap_id);
    self->counters.deferred++;
    self->hold_checkpoint = TRUE;
    if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_message("Groundhog could not check whether a NIP-17 wrap was seen: %s", error->message);
    Job *job = g_steal_pointer(&call->job);
    g_hash_table_replace(self->deferred_ids, g_strdup(job->wrap_id), job);
    unwrap_call_free(call);
  } else if (seen) {
    self->counters.pending--;
    g_hash_table_remove(self->pending_ids, call->job->wrap_id);
    self->counters.skipped++;
    unwrap_call_free(call);
  } else {
    call->job->checked_generation = call->store_generation;
    g_queue_push_tail(&self->checked, g_steal_pointer(&call->job));
    unwrap_call_free(call);
  }
  pump(self);
  maybe_advance_checkpoint(self);
  emit_changed(self);
}

static guint
effective_in_flight(GhDmInbox *self)
{
  if (self->accounts &&
      gh_account_controller_get_active_backend(self->accounts) == GH_SIGNER_BACKEND_NIP46)
    return MAX(self->max_in_flight, GH_DM_INBOX_REMOTE_IN_FLIGHT);
  return self->max_in_flight;
}

static void
pump(GhDmInbox *self)
{
  if (!self->accounts)
    return;
  gboolean signer_ready = gh_account_controller_can_call_signer(self->accounts);
  guint limit = effective_in_flight(self);
  /* Check durable duplicates even while the signer is unavailable. Only
   * unseen wraps wait for the accounts' changed signal to start unwrap. */
  while (self->counters.in_flight + self->checking.length < limit) {
    gboolean checked = signer_ready && !g_queue_is_empty(&self->checked);
    if (!checked && !signer_ready && !self->storage.check_seen)
      break;
    Job *job = g_queue_pop_head(checked ? &self->checked : &self->queue);
    if (!job)
      break;
    UnwrapCall *call = g_new0(UnwrapCall, 1);
    g_weak_ref_init(&call->inbox, self);
    call->session = self->session;
    call->store_generation = gh_agent_activity_model_generation(gh_conversation_store_get_activity(self->store));
    call->job = job;
    if (self->storage.check_seen && (!checked || job->checked_generation != call->store_generation)) {
      g_queue_push_tail(&self->checking, call);
      self->storage.check_seen(self->storage_data, job->wrap_id, self->cancellable,
                               seen_checked, call);
    } else {
      start_unwrap(self, call);
    }
  }
}

/* The memory-only persistence delegate (gh_dm_inbox_new): the messages live
 * in the store's memory only, and so do their seen keys, which must never
 * outlive them (the GhNip17Seen contract: record a message only once it is
 * durably stored). A restart therefore unwraps again whatever the inbox
 * relays still hold (W13 review B1). Only the rejected namespace is kept on
 * disk, in the account's pseudonymous GhNip17Seen file ("x" lines only): a
 * rejected wrap is never a message, and keeping it spares the user a signer
 * approval per restart. The encrypted store's delegate
 * (gh-store-conversations.h) is the durable alternative. */
typedef struct {
  GHashTable *wraps;     /* wrap ids of this process's admissions */
  GHashTable *rumors;    /* their rumor ids */
  GHashTable *retained;  /* hidden content kept for this memory-only session */
  GhNip17Seen *rejected; /* <state_dir>/<acct>.seen; only "x" is ever written */
} MemorySeen;

static void
memory_seen_free(gpointer data)
{
  MemorySeen *seen = data;
  g_hash_table_unref(seen->wraps);
  g_hash_table_unref(seen->rumors);
  g_clear_pointer(&seen->retained, g_hash_table_unref);
  gh_nip17_seen_free(seen->rejected);
  g_free(seen);
}

static gboolean
memory_has_wrap(gpointer data, const gchar *wrap_id)
{
  return g_hash_table_contains(((MemorySeen *)data)->wraps, wrap_id);
}

static gboolean
memory_has_rumor(gpointer data, const gchar *rumor_id)
{
  return g_hash_table_contains(((MemorySeen *)data)->rumors, rumor_id);
}

static gboolean
memory_has_rejected(gpointer data, const gchar *wrap_id)
{
  return gh_nip17_seen_has_rejected(((MemorySeen *)data)->rejected, wrap_id);
}

/* On an I/O error the id stays rejected for this process only. */
static gboolean
memory_add_rejected(gpointer data, const gchar *wrap_id, GError **error)
{
  return gh_nip17_seen_record_rejected(((MemorySeen *)data)->rejected, wrap_id, error);
}

static gboolean
memory_admit(gpointer data, GhMessage *message, const gchar *wrap_id,
             GhMessageDisposition disposition, const GhMessagePolicyClassifier *classifier,
             GhConversationCommit *commit, GError **error)
{
  (void)classifier;
  MemorySeen *seen = data;
  (void)error;
  /* Messages live in memory only here: one already expired on arrival is
   * recorded as seen and never shown (charter §3.7, EX-4). */
  gint64 expires_at = gh_message_get_expires_at(message);
  gboolean expired = expires_at > 0 && expires_at <= now_seconds();
  commit->hidden = expired || disposition != GH_MESSAGE_INCLUDE;
  if (!expired && disposition == GH_MESSAGE_HIDE_RETAIN) {
    if (!seen->retained)
      seen->retained = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
    g_hash_table_replace(seen->retained, g_strdup(gh_message_get_rumor_id(message)), g_object_ref(message));
  }
  if (!wrap_id)
    return TRUE; /* a local echo; its self-copy wrap is recorded on arrival */
  g_hash_table_add(seen->wraps, g_strdup(wrap_id));
  g_hash_table_add(seen->rumors, g_strdup(gh_message_get_rumor_id(message)));
  return TRUE;
}

static const GhConversationDelegate memory_delegate = {
  .has_wrap = memory_has_wrap,
  .has_rumor = memory_has_rumor,
  .admit = memory_admit,
  .has_rejected = memory_has_rejected,
  .add_rejected = memory_add_rejected,
};

/* A final verdict reached after a signer call: no later session asks the
 * signer about this wrap again (the delegate's rejected namespace). Failure
 * logs carry no wrap or rumor id (PD-10). */
static void
rejected_saved(const GError *error, gpointer data)
{
  UnwrapCall *call = data;
  g_autoptr(GhDmInbox) self = g_weak_ref_get(&call->inbox);
  if (self && self->accounts && self->session == call->session) {
    self->counters.pending--;
    g_hash_table_remove(self->pending_ids, call->job->wrap_id);
    if (error) {
      g_message("Groundhog could not record a rejected NIP-17 wrap: %s", error->message);
      self->hold_checkpoint = TRUE;
      self->counters.deferred++;
      Job *job = g_steal_pointer(&call->job);
      g_hash_table_replace(self->deferred_ids, g_strdup(job->wrap_id), job);
    }
    maybe_advance_checkpoint(self);
    emit_changed(self);
  }
  unwrap_call_free(call);
}

static void
record_rejected(GhDmInbox *self, UnwrapCall *call)
{
  const gchar *wrap_id = call->job->wrap_id;
  if (self->storage.reject_async) {
    UnwrapCall *pending = g_new0(UnwrapCall, 1);
    g_weak_ref_init(&pending->inbox, self);
    pending->session = call->session;
    pending->job = g_steal_pointer(&call->job);
    self->counters.pending++;
    g_hash_table_add(self->pending_ids, g_strdup(wrap_id));
    self->storage.reject_async(self->storage_data, wrap_id, rejected_saved, pending);
    return;
  }
  g_autoptr(GError) error = NULL;
  if (!gh_conversation_store_record_rejected(self->store, wrap_id, &error))
    g_warning("Groundhog could not record a rejected NIP-17 wrap: %s",
              error ? error->message : "unknown error");
}

/* Keep the wrap pending until durability is known. An EOSE or another
 * unwrap completing in the meantime cannot advance past it. */
static void
admitted(GhMessage *message, const gchar *wrap_id, GhConversationAddResult result,
         const GError *error, gpointer data)
{
  (void)message;
  UnwrapCall *call = data;
  g_autoptr(GhDmInbox) self = g_weak_ref_get(&call->inbox);
  if (!self || !self->accounts || self->session != call->session)
    return;
  self->counters.pending--;
  g_hash_table_remove(self->pending_ids, call->job->wrap_id);
  switch (result) {
  case GH_CONVERSATION_ADD_NEW:
    self->counters.admitted++;
    break;
  case GH_CONVERSATION_ADD_DUPLICATE:
  case GH_CONVERSATION_ADD_HIDDEN:
    /* Another relay copy or a re-wrap; or recorded as seen only (expired on
     * arrival, forgotten room) and never shown. */
    self->counters.duplicates++;
    break;
  case GH_CONVERSATION_ADD_FAILED:
    /* Do not checkpoint without a current admission verdict. Replay retries
     * an uncommitted wrap and skips an already durable one. */
    g_message("Groundhog could not store a NIP-17 message: %s",
              error ? error->message : "the account binding changed");
    self->counters.deferred++;
    self->hold_checkpoint = TRUE;
    g_hash_table_replace(self->deferred_ids, g_strdup(wrap_id), g_steal_pointer(&call->job));
    break;
  case GH_CONVERSATION_ADD_REJECTED:
  default:
    /* The unwrap already validated it; this only guards the invariant. The
     * verdict still followed signer calls, so it is recorded like one. */
    g_warning("Groundhog refused a NIP-17 message: %s",
              error ? error->message : "unknown error");
    self->counters.rejected++;
    record_rejected(self, call);
    break;
  }
  pump(self);
  maybe_advance_checkpoint(self);
  emit_changed(self);
}

static void
admit(GhDmInbox *self, const GhNip17Message *message, UnwrapCall *call)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GhMessage) parsed =
    gh_message_new_from_rumor(self->pubkey_hex, message->rumor_json, &error);
  if (!parsed) {
    admitted(NULL, message->wrap_id, GH_CONVERSATION_ADD_REJECTED, error, call);
    unwrap_call_free(call);
    return;
  }
  gh_message_add_relay(parsed, call->job->relay_url);
  /* The seal's or the wrap's expiration when the rumor has none (§3.7). */
  gh_message_set_expires_at(parsed, message->expires_at);
  gh_conversation_store_admit_inbound(self->store, parsed, message->wrap_id, NULL, NULL, admitted, call,
                                      (GDestroyNotify)unwrap_call_free);
}

/* A verified Marmot Welcome: the sink stores it with its wrap id seen. */
static void
welcome(GhDmInbox *self, const GhNip17Message *message, Job *job)
{
  g_autoptr(GError) error = NULL;
  if (self->welcome_func &&
      self->welcome_func(self->welcome_data, message, job->relay_url, &error)) {
    job_free(job);
    self->counters.admitted++;
    return;
  }
  /* Not stored, so not seen: a later session offers it again. */
  g_message("Groundhog could not store an encrypted-group invitation: %s",
            error ? error->message : "nothing takes invitations now");
  self->counters.deferred++;
  self->hold_checkpoint = TRUE;
  g_hash_table_replace(self->deferred_ids, g_strdup(message->wrap_id), job);
}

void
gh_dm_inbox_set_welcome_sink(GhDmInbox *self, GhDmInboxWelcomeFunc func, gpointer data)
{
  g_return_if_fail(GH_IS_DM_INBOX(self));
  self->welcome_func = func;
  self->welcome_data = func ? data : NULL;
  self->welcome_submit = NULL;
}

void
gh_dm_inbox_set_welcome_submit(GhDmInbox *self, GhDmInboxSubmit submit)
{
  g_return_if_fail(GH_IS_DM_INBOX(self));
  g_return_if_fail(!submit || self->welcome_func);
  self->welcome_submit = submit;
}

void
gh_dm_inbox_set_reaction_sink(GhDmInbox *self, GhDmInboxReactionFunc func, gpointer data)
{
  g_return_if_fail(GH_IS_DM_INBOX(self));
  self->reaction_func = func;
  self->reaction_data = func ? data : NULL;
  self->reaction_submit = NULL;
}

void
gh_dm_inbox_set_reaction_submit(GhDmInbox *self, GhDmInboxSubmit submit)
{
  g_return_if_fail(GH_IS_DM_INBOX(self));
  g_return_if_fail(!submit || self->reaction_func);
  self->reaction_submit = submit;
}

static gboolean
special_can_publish(gpointer data)
{
  UnwrapCall *call = data;
  g_autoptr(GhDmInbox) self = g_weak_ref_get(&call->inbox);
  /* A relay-set replacement alone does not revoke a committed reaction.
   * A model rebind does, even if the old worker is still open. */
  return self && self->accounts && call->store_generation == gh_agent_activity_model_generation(
    gh_conversation_store_get_activity(self->store));
}

static void
special_written(const GError *error, gpointer data)
{
  UnwrapCall *call = data;
  g_autoptr(GhDmInbox) self = g_weak_ref_get(&call->inbox);
  if (self && self->accounts && call->session == self->session) {
    self->counters.pending--;
    g_hash_table_remove(self->pending_ids, call->job->wrap_id);
    if (!error && call->store_generation == gh_agent_activity_model_generation(
        gh_conversation_store_get_activity(self->store))) {
      self->counters.admitted++;
    } else {
      if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_message("Groundhog could not store a private inbox event: %s", error->message);
      self->counters.deferred++;
      self->hold_checkpoint = TRUE;
      Job *job = g_steal_pointer(&call->job);
      g_hash_table_replace(self->deferred_ids, g_strdup(job->wrap_id), job);
    }
    maybe_advance_checkpoint(self);
    emit_changed(self);
  }
  unwrap_call_free(call);
}

typedef struct {
  UnwrapCall *call;
  GhAgentActivityEvent *event;
} ActivityAdmission;

static void
activity_written(gboolean changed, gboolean inserted, const GError *error, gpointer data)
{
  ActivityAdmission *admission = data;
  UnwrapCall *call = admission->call;
  g_autoptr(GhDmInbox) self = g_weak_ref_get(&call->inbox);
  if (self && self->accounts && self->session != call->session && !error && admission->event) {
    /* A same-account relay change retires live provenance, not a commit
     * already in this model's durable binding. Replay will deduplicate it. */
    GhAgentActivityModel *activity = gh_conversation_store_get_activity(self->store);
    if (call->store_generation == gh_agent_activity_model_generation(activity))
      gh_agent_activity_model_committed(activity, admission->event, NULL, changed, inserted);
  } else if (self && self->accounts && self->session == call->session) {
    self->counters.pending--;
    g_hash_table_remove(self->pending_ids, call->job->wrap_id);
    GhAgentActivityModel *activity = gh_conversation_store_get_activity(self->store);
    if (!admission->event) {
      /* An invalid private activity is not a rejected-wrap verdict. */
      self->counters.skipped++;
    } else if (!error && call->store_generation == gh_agent_activity_model_generation(activity)) {
      Endpoint *endpoint = g_hash_table_lookup(self->endpoints, call->job->relay_url);
      const gchar *post_eose = endpoint && endpoint->eose_ready && call->job->eose_epoch &&
        call->job->eose_epoch == endpoint->eose_epoch ? endpoint->url : NULL;
      self->counters.admitted++;
      gh_agent_activity_model_committed(activity, admission->event, post_eose, changed, inserted);
    } else {
      self->counters.deferred++;
      self->hold_checkpoint = TRUE;
      Job *job = g_steal_pointer(&call->job);
      g_hash_table_replace(self->deferred_ids, g_strdup(job->wrap_id), job);
    }
    pump(self);
    maybe_advance_checkpoint(self);
    emit_changed(self);
  }
  gh_agent_activity_event_free(admission->event);
  unwrap_call_free(call);
  g_free(admission);
}

static void
admit_activity(GhDmInbox *self, const GhNip17Message *message, UnwrapCall *call)
{
  ActivityAdmission *admission = g_new0(ActivityAdmission, 1);
  admission->call = call;
  admission->event = gh_agent_activity_dm_parse(message->rumor_json, message->sender_pubkey,
                                                message->account_pubkey, NULL);
  if (!admission->event) {
    activity_written(FALSE, FALSE, NULL, admission);
    return;
  }
  if (message->expires_at > 0)
    admission->event->expires_at = (GhAgentActivityOptionalInt){ TRUE, message->expires_at };
  gh_agent_activity_model_write(gh_conversation_store_get_activity(self->store), admission->event,
                                 message->wrap_id, activity_written, admission);
}

static void
unwrap_done(GObject *source, GAsyncResult *result, gpointer data)
{
  UnwrapCall *call = data;
  (void)source;
  g_autoptr(GError) error = NULL;
  GhNip17Message *message = gh_nip17_unwrap_finish(result, &error);
  GhDmInbox *self = g_weak_ref_get(&call->inbox);
  /* The session this unwrap belonged to is gone (switch, relay change or
   * dispose): its in-flight slot and verdict died with it. */
  if (!self || !self->accounts || call->session != self->session) {
    gh_nip17_message_free(message);
    unwrap_call_free(call);
    g_clear_object(&self);
    return;
  }
  self->counters.in_flight--;
  gboolean store_current = call->store_generation ==
    gh_agent_activity_model_generation(gh_conversation_store_get_activity(self->store));
  if (store_current && !message && g_error_matches(error, GH_SIGNER_ERROR, GH_SIGNER_ERROR_UNAVAILABLE) &&
      !gh_account_controller_can_call_signer(self->accounts)) {
    /* The signer went away (or was never ready) before this call: the wrap
     * stays pending, first in line, for when it can take calls again. */
    GQueue *waiting = self->storage.check_seen ? &self->checked : &self->queue;
    g_queue_push_head(waiting, g_steal_pointer(&call->job));
    unwrap_call_free(call);
    emit_changed(self);
    g_object_unref(self);
    return;
  }
  if (store_current && message && (message->kind == 1201 || message->kind == 1009)) {
    admit_activity(self, message, call);
    gh_nip17_message_free(message);
    pump(self);
    g_object_unref(self);
    return;
  }
  if (store_current && message &&
      message->kind != GH_NIP17_WELCOME_KIND &&
      !((message->kind == 7 || message->kind == 5) && self->reaction_func)) {
    admit(self, message, call);
    gh_nip17_message_free(message);
    pump(self);
    g_object_unref(self);
    return;
  }
  GhDmInboxSubmit submit = NULL;
  gpointer sink = NULL;
  if (store_current && message) {
    if (message->kind == GH_NIP17_WELCOME_KIND) {
      submit = self->welcome_submit;
      sink = self->welcome_data;
    } else if (message->kind == 7 || message->kind == 5) {
      submit = self->reaction_submit;
      sink = self->reaction_data;
    }
  }
  if (submit && submit(sink, message, special_can_publish, special_written, call)) {
    gh_nip17_message_free(message);
    pump(self);
    g_object_unref(self);
    return;
  }
  self->counters.pending--;
  g_hash_table_remove(self->pending_ids, call->job->wrap_id);
  if (!store_current) {
    self->hold_checkpoint = TRUE;
  } else if (message && message->kind == GH_NIP17_WELCOME_KIND) {
    welcome(self, message, g_steal_pointer(&call->job));
  } else if (message && (message->kind == 7 || message->kind == 5) && self->reaction_func) {
    /* W26 slice B: NIP-25 reaction or deletion. */
    g_autoptr(GError) rxn_error = NULL;
    if (self->reaction_func(self->reaction_data, message, call->job->relay_url, &rxn_error))
      self->counters.admitted++;
    else {
      g_message("Groundhog could not store a NIP-17 reaction: %s",
                rxn_error ? rxn_error->message : "unknown error");
      self->counters.deferred++;
      self->hold_checkpoint = TRUE;
    }
  } else if (error->domain == GH_NIP17_INBOX_ERROR && gh_nip17_unwrap_is_agent_durable(result)) {
    self->counters.skipped++;
  } else if (error->domain == GH_NIP17_INBOX_ERROR ||
             g_error_matches(error, GH_SIGNER_ERROR, GH_SIGNER_ERROR_DECRYPT_FAILED)) {
    self->counters.rejected++;
    /* Rejected before any signer call, it costs nothing to reject again; a
     * verdict that cost an approval is recorded (the id is the verified
     * hash of the wrap the unwrap checked). */
    if (gh_nip17_unwrap_get_signer_calls(result) > 0)
      record_rejected(self, call);
  } else {
    /* Signer denial or failure: not recorded, so a later session offers it
     * again from a checkpoint held before it. Not asked again this session,
     * whichever relay or page delivers it next. */
    g_debug("Groundhog deferred a NIP-17 wrap after signer failure");
    self->counters.deferred++;
    self->hold_checkpoint = TRUE;
    Job *job = g_steal_pointer(&call->job);
    g_hash_table_replace(self->deferred_ids, g_strdup(job->wrap_id), job);
  }
  gh_nip17_message_free(message);
  unwrap_call_free(call);
  pump(self);
  maybe_advance_checkpoint(self);
  emit_changed(self);
  g_object_unref(self);
}

static void
handle_wrap(GhDmInbox *self, const GhRelayUpdate *update, guint64 eose_epoch)
{
  self->counters.received++;
  /* The id is the scope's verified one. Skip before any signer call. */
  if ((!self->storage.check_seen &&
       (gh_conversation_store_has_wrap(self->store, update->event_id) ||
        gh_conversation_store_has_rejected(self->store, update->event_id))) ||
      g_hash_table_contains(self->pending_ids, update->event_id) ||
      g_hash_table_contains(self->deferred_ids, update->event_id)) {
    self->counters.skipped++;
    return;
  }
  if (self->counters.pending >= GH_DM_INBOX_QUEUE_LIMIT) {
    self->counters.deferred++;
    self->hold_checkpoint = TRUE;
    return;
  }
  Job *job = g_new0(Job, 1);
  job->wrap_json = g_strdup(update->event_json);
  job->wrap_id = g_strdup(update->event_id);
  job->relay_url = g_strdup(update->url);
  job->eose_epoch = eose_epoch;
  g_hash_table_add(self->pending_ids, g_strdup(job->wrap_id));
  g_queue_push_tail(&self->queue, job);
  self->counters.pending++;
  pump(self);
}

/* ---- relay scopes ---------------------------------------------------------- */

static NostrFilters *
inbox_filters(const gchar *pubkey_hex, gint64 since, gint64 until, guint limit)
{
  NostrFilters *filters = nostr_filters_new();
  NostrFilter *filter = nostr_filter_new();
  if (!filters || !filter) {
    if (filters)
      nostr_filters_free(filters);
    if (filter)
      nostr_filter_free(filter);
    return NULL;
  }
  const int kinds[] = { KIND_GIFT_WRAP };
  nostr_filter_set_kinds(filter, kinds, G_N_ELEMENTS(kinds));
  nostr_filter_tags_append(filter, "p", pubkey_hex, NULL);
  nostr_filter_set_since_i64(filter, since);
  if (until)
    nostr_filter_set_until_i64(filter, until);
  nostr_filter_set_limit(filter, (int)limit);
  gboolean added = nostr_filters_add(filters, filter);
  nostr_filter_free(filter); /* contents moved into the vector */
  if (!added) {
    nostr_filters_free(filters);
    return NULL;
  }
  return filters;
}

/* A scope for exactly endpoint's URL, not started. It authenticates, on
 * challenge, with the identity GhAuthPolicy gives an own inbox read (the
 * account, charter §4.3) and only on that URL. */
static GhRelayScope *
new_scope(GhDmInbox *self, Endpoint *endpoint, GhRelayScopeFunc callback)
{
  NostrFilters *filters = inbox_filters(self->pubkey_hex, self->since, 0, endpoint->limit);
  if (!filters)
    return NULL;
  GhRelayScope *scope = self->custom_transport
    ? gh_relay_scope_new_with_transport(self->generation, filters, &self->transport,
                                        self->transport_data, callback, endpoint)
    : gh_relay_scope_new(self->generation, filters, callback, endpoint);
  g_autofree gchar *account_hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256,
                                                                  self->pubkey_hex, -1);
  g_autofree gchar *isolation = g_strconcat(account_hash, "/inbox", NULL);
  gh_relay_scope_set_isolation(scope, isolation);
  if (self->custom_transport && self->custom_auth)
    gh_relay_scope_set_auth_transport(scope, &self->auth_transport);
  if (self->custom_transport)
    gh_relay_scope_set_sub_transport(scope, self->custom_sub ? &self->sub_transport : NULL);
  g_autoptr(GError) error = NULL;
  if (!gh_relay_scope_add_url(scope, endpoint->url, &error)) {
    g_message("Groundhog ignores DM inbox relay \"%s\": %s", endpoint->url, error->message);
    gh_relay_scope_unref(scope);
    return NULL;
  }
  if (!gh_auth_policy_apply_scope(self->policy, scope, GH_AUTH_PURPOSE_OWN_INBOX_READ,
                                  endpoint->url, &error))
    g_message("Groundhog will not sign in to DM inbox relay \"%s\": %s", endpoint->url,
              error->message);
  return scope;
}

static void
scope_close(GhRelayScope **scope)
{
  if (!*scope)
    return;
  gh_relay_scope_cancel(*scope);
  g_clear_pointer(scope, gh_relay_scope_unref);
}

static gint64
event_created_at(const gchar *event_json)
{
  NostrEvent *event = nostr_event_new();
  gint64 created_at = G_MAXINT64;
  if (event && nostr_event_deserialize_compact(event, event_json, NULL) == 1)
    created_at = nostr_event_get_created_at(event);
  if (event)
    nostr_event_free(event);
  return created_at;
}

static gboolean settle_now(gpointer data);

/* EOSEs are judged from an idle, outside the transport callback. The
 * transport delivers a subscription's EVENTs before its EOSE
 * (nostrc-qp24.10.6), so the page's stored events have all been counted. */
static void
schedule_settle(Endpoint *endpoint)
{
  if (endpoint->settle)
    return;
  endpoint->settle = g_idle_source_new();
  /* EOSE is a state transition, not best-effort background work. An idle at
   * G_PRIORITY_DEFAULT_IDLE can be starved by a busy GTK/main-context source,
   * leaving the inbox banner in BACKFILLING after the relay finished. */
  g_source_set_priority(endpoint->settle, G_PRIORITY_DEFAULT);
  g_source_set_callback(endpoint->settle, settle_now, endpoint, NULL);
  g_source_attach(endpoint->settle, g_main_context_get_thread_default());
}

static void
set_failed(Endpoint *endpoint, const gchar *detail, gboolean auth_required,
           GhDmInboxExclusion exclusion)
{
  endpoint->status = ENDPOINT_FAILED;
  g_free(endpoint->detail);
  endpoint->detail = g_strdup(detail);
  endpoint->auth_required = auth_required;
  endpoint->exclusion = exclusion;
}

static void start_page(GhDmInbox *self, Endpoint *endpoint, gint64 until);

static void
start_run(GhDmInbox *self, Endpoint *endpoint, gint64 until)
{
  endpoint->backfill = BACKFILL_PAGING;
  endpoint->rerun = FALSE;
  endpoint->run_pages = 0;
  endpoint->run_skipped = FALSE;
  endpoint->run_max = endpoint->round_events;   /* the live answer's */
  start_page(self, endpoint, until);
}

static void
end_run(GhDmInbox *self, Endpoint *endpoint, gboolean complete)
{
  if (endpoint->rerun) {
    start_run(self, endpoint, endpoint->rerun_until);
    return;
  }
  complete = complete && !endpoint->run_skipped;
  endpoint->backfill = complete ? BACKFILL_COMPLETE : BACKFILL_INCOMPLETE;
  if (!complete) {
    self->counters.backfill_incomplete++;
    g_message("Groundhog could not fetch every older DM from %s; the inbox checkpoint "
              "stays where it was", endpoint->url);
  }
}

static void on_page_update(GhRelayPage *page, const GhRelayUpdate *update, gpointer data);

/* The next older page, on the connection that just answered the live REQ.
 * If it cannot be sent there (the connection dropped meanwhile), the run is
 * incomplete; the next connection's EOSE judges and pages again. */
static void
start_page(GhDmInbox *self, Endpoint *endpoint, gint64 until)
{
  if (endpoint->run_pages >= self->max_pages || !endpoint->live) {
    end_run(self, endpoint, FALSE);
    return;
  }
  NostrFilters *filters = inbox_filters(self->pubkey_hex, self->since, until, endpoint->limit);
  g_autoptr(GError) error = NULL;
  endpoint->page_until = until;
  endpoint->page_events = 0;
  endpoint->page_oldest = G_MAXINT64;
  endpoint->page_ended = FALSE;
  endpoint->page_failed = FALSE;
  endpoint->page = filters
    ? gh_relay_scope_open_page(endpoint->live, endpoint->url, filters, on_page_update,
                               endpoint, &error)
    : NULL;
  if (!endpoint->page) {
    g_message("Groundhog could not ask %s for older DMs: %s", endpoint->url,
              error ? error->message : "no filter");
    end_run(self, endpoint, FALSE);
    return;
  }
  endpoint->run_pages++;
  self->counters.pages++;
}

static void
finish_page(GhDmInbox *self, Endpoint *endpoint)
{
  gboolean failed = endpoint->page_failed;
  guint events = endpoint->page_events;
  gint64 oldest = endpoint->page_oldest;
  gint64 until = endpoint->page_until;
  g_clear_pointer(&endpoint->page, gh_relay_page_close);
  if (failed) {
    end_run(self, endpoint, FALSE);
    return;
  }
  /* Short against the relay's own cap too, which may be far below the REQ
   * limit (strfry's 500 against 1000; nostrc-cpwf). A page that got no older
   * than its until is also short when smaller than the largest answer of
   * this run: the relay's cap is at least that, so it held all it had in
   * that second (review B2). Only then (final review N2): an answer may
   * exceed the relay's real cap (live wraps before EOSE, caps by time), and
   * a page that made progress but is smaller than that may still be cut. */
  guint most = endpoint->run_max;
  endpoint->run_max = MIN(MAX(most, events), endpoint->limit);
  gboolean stuck = oldest >= until;
  guint threshold = endpoint->advertised_limit ? endpoint->limit
                                               : gh_relay_page_threshold(endpoint->limit);
  if (events < threshold || (!endpoint->advertised_limit && stuck && events < most)) {
    end_run(self, endpoint, TRUE); /* nothing older remains */
    return;
  }
  /* A full page: older wraps may remain. until is inclusive, so the next page
   * repeats the boundary second and its repeats are skipped by id. A full
   * page that got no older holds more than a page in that one second: step
   * over it, and the relay stays incomplete. */
  gint64 next = oldest;
  if (oldest >= until) {
    endpoint->run_skipped = TRUE;
    next = until - 1;
  }
  if (next < self->since) {
    end_run(self, endpoint, TRUE);
    return;
  }
  start_page(self, endpoint, next);
}

/* The live REQ reached EOSE: the relay answered with its newest wraps in
 * [since, now], at most the REQ limit or its own smaller cap. If it has
 * delivered fewer distinct wraps than gh_relay_page_threshold() during this
 * whole session, it holds fewer, and its window is complete. Otherwise older
 * ones may be cut off; every backfill event of this connection is among the
 * newest, so paging from the oldest of them misses nothing. */
static void
judge_live(GhDmInbox *self, Endpoint *endpoint)
{
  guint threshold = endpoint->advertised_limit ? endpoint->limit
                                               : gh_relay_page_threshold(endpoint->limit);
  if (endpoint->live_events < threshold) {
    endpoint->backfill = BACKFILL_COMPLETE;
    return;
  }
  gint64 until = endpoint->round_events ? endpoint->round_oldest : now_seconds();
  if (endpoint->backfill == BACKFILL_PAGING) {
    endpoint->rerun = TRUE;
    endpoint->rerun_until = until;
    return;
  }
  start_run(self, endpoint, until);
}

static gboolean
settle_now(gpointer data)
{
  Endpoint *endpoint = data;
  GhDmInbox *self = endpoint->inbox;
  g_clear_pointer(&endpoint->settle, g_source_unref);
  if (!current(self))
    return G_SOURCE_REMOVE;
  if (endpoint->page && endpoint->page_ended)
    finish_page(self, endpoint);
  if (endpoint->check_pending && endpoint->status == ENDPOINT_EOSE) {
    endpoint->check_pending = FALSE;
    judge_live(self, endpoint);
  }
  refresh(self);
  return G_SOURCE_REMOVE;
}

static void
end_eose(Endpoint *endpoint)
{
  if (!endpoint->eose_ready)
    return;
  endpoint->eose_ready = FALSE;
  gh_agent_activity_model_end_eose(
    gh_conversation_store_get_activity(endpoint->inbox->store), endpoint->url);
}

static void
on_live_update(GhRelayScope *scope, const GhRelayUpdate *update, gpointer data)
{
  Endpoint *endpoint = data;
  GhDmInbox *self = endpoint->inbox;
  /* The controller revokes a generation before its "changed" reaches us;
   * anything delivered in that window belongs to the previous account. */
  if (scope != endpoint->live || !current(self))
    return;
  switch (update->notice) {
  case GH_RELAY_NOTICE_EVENT:
    endpoint->authenticated = update->authenticated;
    endpoint->live_events++;
    if (update->backfill) {
      end_eose(endpoint);
      endpoint->answered = TRUE;
      endpoint->round_events++;
      endpoint->round_oldest = MIN(endpoint->round_oldest, event_created_at(update->event_json));
    }
    handle_wrap(self, update, endpoint->eose_ready && !update->backfill &&
      !update->stored ? endpoint->eose_epoch : 0);
    break;
  case GH_RELAY_NOTICE_EOSE:
    endpoint->authenticated = update->authenticated;
    endpoint->status = ENDPOINT_EOSE;
    end_eose(endpoint);
    endpoint->eose_epoch++;
    endpoint->eose_ready = TRUE;
    endpoint->answered = TRUE;
    g_clear_pointer(&endpoint->detail, g_free);
    endpoint->auth_required = FALSE;
    endpoint->check_pending = TRUE;
    schedule_settle(endpoint);
    break;
  case GH_RELAY_NOTICE_ERROR:
    endpoint->authenticated = FALSE;
    end_eose(endpoint);
    /* A relay that already answered stays answered while it redials. */
    if (endpoint->status == ENDPOINT_PENDING)
      set_failed(endpoint, update->detail, FALSE,
                 update->refused ? GH_DM_INBOX_EXCLUSION_SKIPPED : GH_DM_INBOX_EXCLUSION_NONE);
    break;
  case GH_RELAY_NOTICE_CLOSED: {
    endpoint->authenticated = FALSE;
    end_eose(endpoint);
    /* With AUTH, the scope reports an "auth-required:" CLOSED only once
     * signing in was refused, failed, or the relay refused the retry. */
    gboolean auth_required = gh_relay_auth_is_required(update->detail);
    set_failed(endpoint, update->detail, auth_required,
               !auth_required && closed_is_final(update->detail)
                 ? GH_DM_INBOX_EXCLUSION_REFUSED : GH_DM_INBOX_EXCLUSION_NONE);
    break;
  }
  case GH_RELAY_NOTICE_AUTH_REFUSED:
    endpoint->authenticated = FALSE;
    end_eose(endpoint);
    break;
  case GH_RELAY_NOTICE_DISCONNECTED:
    endpoint->authenticated = FALSE;
    end_eose(endpoint);
    /* The REQ is re-issued on reconnect and must reach EOSE again. */
    endpoint->status = ENDPOINT_PENDING;
    endpoint->answered = FALSE;
    g_clear_pointer(&endpoint->detail, g_free);
    endpoint->auth_required = FALSE;
    endpoint->round_events = 0;
    endpoint->round_oldest = G_MAXINT64;
    endpoint->check_pending = FALSE;
    break;
  default:
    return;
  }
  refresh(self);
}

static void
on_page_update(GhRelayPage *page, const GhRelayUpdate *update, gpointer data)
{
  Endpoint *endpoint = data;
  GhDmInbox *self = endpoint->inbox;
  if (page != endpoint->page || endpoint->page_failed || !current(self))
    return;
  switch (update->notice) {
  case GH_RELAY_NOTICE_EVENT:
    /* Counted even after EOSE: the idle has not settled the page yet. */
    endpoint->page_events++;
    endpoint->page_oldest = MIN(endpoint->page_oldest, event_created_at(update->event_json));
    handle_wrap(self, update, 0);
    break;
  case GH_RELAY_NOTICE_EOSE:
    endpoint->page_ended = TRUE;
    schedule_settle(endpoint);
    break;
  case GH_RELAY_NOTICE_ERROR:
  case GH_RELAY_NOTICE_CLOSED:
  case GH_RELAY_NOTICE_DISCONNECTED:
    if (endpoint->page_ended)
      return;
    g_message("Groundhog could not fetch older DMs from %s: %s", endpoint->url,
              update->detail ? update->detail : "connection lost");
    endpoint->page_ended = TRUE;
    endpoint->page_failed = TRUE;
    schedule_settle(endpoint);
    break;
  default:
    return;
  }
  refresh(self);
}

static Endpoint *
endpoint_new(GhDmInbox *self, const gchar *url)
{
  Endpoint *endpoint = g_new0(Endpoint, 1);
  endpoint->inbox = self;
  endpoint->url = g_strdup(url);
  endpoint->limit = self->limit;
  endpoint->round_oldest = G_MAXINT64;
  return endpoint;
}

static void
endpoint_free(gpointer data)
{
  Endpoint *endpoint = data;
  if (endpoint->settle) {
    g_source_destroy(endpoint->settle);
    g_clear_pointer(&endpoint->settle, g_source_unref);
  }
  g_clear_pointer(&endpoint->page, gh_relay_page_close);
  scope_close(&endpoint->live);
  g_free(endpoint->detail);
  g_free(endpoint->url);
  g_free(endpoint);
}

static gint64
session_since(GhDmInbox *self)
{
  gint64 now = now_seconds();
  if (self->checkpoint > 0)
    return MIN(self->checkpoint, now) - GH_DM_INBOX_WRAP_SKEW;
  return now - GH_DM_INBOX_INITIAL_BACKFILL;
}

static void
drop_carry(GhDmInbox *self)
{
  g_queue_clear_full(&self->carry, job_free);
  g_clear_pointer(&self->carry_pubkey, g_free);
}

static void
carry_job(GhDmInbox *self, Job *job)
{
  if (self->carry.length < GH_DM_INBOX_QUEUE_LIMIT)
    g_queue_push_tail(&self->carry, job);
  else
    job_free(job);
}

/* Preserve pre-signer work on a same-account session change, including
 * outstanding storage lookups. Unwraps already sent to the signer are
 * cancelled by teardown and can be replayed by their relays. */
static void
carry_jobs(GhDmInbox *self)
{
  if (!self->pubkey_hex)
    return;
  if (g_strcmp0(self->carry_pubkey, self->pubkey_hex) != 0) {
    drop_carry(self);
    self->carry_pubkey = g_strdup(self->pubkey_hex);
  }
  Job *job;
  while ((job = g_queue_pop_head(&self->checked)))
    carry_job(self, job);
  for (GList *link = self->checking.head; link; link = link->next) {
    UnwrapCall *call = link->data;
    carry_job(self, g_steal_pointer(&call->job));
  }
  while ((job = g_queue_pop_head(&self->queue)))
    carry_job(self, job);
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init(&iter, self->deferred_ids);
  while (g_hash_table_iter_next(&iter, &key, &value)) {
    if (value && self->carry.length < GH_DM_INBOX_QUEUE_LIMIT) {
      g_queue_push_tail(&self->carry, value);
      /* Stealing skips both destroy functions: the job moves to the carry,
       * the duplicated id key is still ours to free. */
      g_hash_table_iter_steal(&iter);
      g_free(key);
    }
  }
}

/* The carried wraps of this account go first in the new session's queue,
 * for whichever signer the account now uses. */
static void
requeue_carry(GhDmInbox *self)
{
  if (!self->pubkey_hex || g_strcmp0(self->carry_pubkey, self->pubkey_hex) != 0) {
    drop_carry(self);
    return;
  }
  Job *job;
  while ((job = g_queue_pop_head(&self->carry))) {
    if (g_hash_table_contains(self->pending_ids, job->wrap_id) ||
        (!self->storage.check_seen &&
         (gh_conversation_store_has_wrap(self->store, job->wrap_id) ||
          gh_conversation_store_has_rejected(self->store, job->wrap_id))) ||
        self->counters.pending >= GH_DM_INBOX_QUEUE_LIMIT) {
      job_free(job);
      continue;
    }
    g_hash_table_add(self->pending_ids, g_strdup(job->wrap_id));
    job->eose_epoch = 0;
    g_queue_push_tail(&self->queue, job);
    self->counters.pending++;
  }
  g_clear_pointer(&self->carry_pubkey, g_free);
}

/* Cancel first: the scopes revoke their generation and close every
 * transport, and the cancellable revokes pending signer approvals, before
 * anything for the next session exists. Late unwrap callbacks see a newer
 * session. */
static void
teardown_session(GhDmInbox *self)
{
  self->session++;
  carry_jobs(self);
  g_queue_clear(&self->checking);
  gh_agent_activity_model_end_eose(gh_conversation_store_get_activity(self->store), NULL);
  g_hash_table_remove_all(self->endpoints);
  if (self->cancellable) {
    g_cancellable_cancel(self->cancellable);
    g_clear_object(&self->cancellable);
  }
  g_queue_clear_full(&self->queue, job_free);
  g_queue_clear_full(&self->checked, job_free);
  g_hash_table_remove_all(self->pending_ids);
  g_hash_table_remove_all(self->deferred_ids);
  self->counters.pending = 0;
  self->counters.in_flight = 0;
  self->hold_checkpoint = FALSE;
  self->since = 0;
  g_clear_pointer(&self->urls, g_strfreev);
}

static void
start_live(GhDmInbox *self, Endpoint *endpoint)
{
  endpoint->live = new_scope(self, endpoint, on_live_update);
  if (endpoint->live)
    gh_relay_scope_start(endpoint->live);
  else
    set_failed(endpoint, "Could not open the inbox subscription", FALSE,
               GH_DM_INBOX_EXCLUSION_SKIPPED);
}

#ifdef GH_DM_INBOX_NIP11
typedef struct {
  GWeakRef inbox;
  guint64 session;
  gchar *url;
} LimitProbe;

static void
limit_probed(GObject *source G_GNUC_UNUSED, GAsyncResult *result, gpointer data)
{
  LimitProbe *probe = data;
  g_autoptr(GhNip11Document) doc = gh_nip11_fetch_document_finish(result, NULL);
  g_autoptr(GhDmInbox) self = g_weak_ref_get(&probe->inbox);
  if (self && self->session == probe->session) {
    Endpoint *endpoint = g_hash_table_lookup(self->endpoints, probe->url);
    if (endpoint) {
      guint limit = doc ? gh_nip11_document_get_max_limit(doc) : 0;
      if (limit > 0) {
        endpoint->limit = MIN(endpoint->limit, limit);
        endpoint->advertised_limit = TRUE;
      }
      start_live(self, endpoint);
      refresh(self);
    }
  }
  g_weak_ref_clear(&probe->inbox);
  g_free(probe->url);
  g_free(probe);
}

void
gh_dm_inbox_set_nip11_http(GhDmInbox *self, GhNetHttp *http)
{
  g_return_if_fail(GH_IS_DM_INBOX(self));
  g_return_if_fail(GH_IS_NET_HTTP(http));
  g_return_if_fail(!self->urls);
  g_set_object(&self->nip11_http, http);
}
#endif

static void
start_session(GhDmInbox *self, GStrv urls)
{
  self->urls = urls;
  self->since = session_since(self);
  self->limit = self->req_limit;
  self->cancellable = g_cancellable_new();
  requeue_carry(self);
  /* Establish the complete endpoint set before any synchronous open
   * failure or asynchronously reported limit can affect the inbox state. */
  for (guint i = 0; urls[i]; i++) {
    Endpoint *endpoint = endpoint_new(self, urls[i]);
    g_hash_table_insert(self->endpoints, endpoint->url, endpoint);
  }
  for (guint i = 0; urls[i]; i++) {
    Endpoint *endpoint = g_hash_table_lookup(self->endpoints, urls[i]);
#ifdef GH_DM_INBOX_NIP11
    if (self->nip11_http) {
      LimitProbe *probe = g_new0(LimitProbe, 1);
      g_weak_ref_init(&probe->inbox, self);
      probe->session = self->session;
      probe->url = g_strdup(endpoint->url);
      gh_nip11_fetch_document_async(self->nip11_http, endpoint->url, self->cancellable,
                                    limit_probed, probe);
      continue;
    }
#endif
    start_live(self, endpoint);
  }
  pump(self);
}

static gint
compare_urls(gconstpointer a, gconstpointer b)
{
  return strcmp(*(const gchar *const *)a, *(const gchar *const *)b);
}

/* The account's own kind-10050 relays for this generation: valid ws(s) URLs,
 * unique and sorted (so a reordered list is not a change); NULL if none. */
static GStrv
wanted_urls(GhDmInbox *self)
{
  if (gh_account_relays_get_generation(self->relays) != self->generation)
    return NULL;
  const gchar *const *inbox = gh_account_relays_get_inbox_relays(self->relays);
  g_autoptr(GPtrArray) urls = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; inbox && inbox[i]; i++) {
    g_autoptr(GError) error = NULL;
    gboolean duplicate = FALSE;
    for (guint j = 0; j < urls->len && !duplicate; j++)
      duplicate = g_str_equal(g_ptr_array_index(urls, j), inbox[i]);
    if (duplicate)
      continue;
    if (!gh_relay_url_validate(inbox[i], &error)) {
      g_message("Groundhog ignores DM inbox relay \"%s\": %s", inbox[i], error->message);
      continue;
    }
    if (urls->len == MAX_SCOPE_URLS) {
      g_message("Groundhog uses only the first %d DM inbox relays", MAX_SCOPE_URLS);
      break;
    }
    g_ptr_array_add(urls, g_strdup(inbox[i]));
  }
  if (urls->len == 0)
    return NULL;
  g_ptr_array_sort(urls, compare_urls);
  g_ptr_array_add(urls, NULL);
  return (GStrv)g_ptr_array_free(g_steal_pointer(&urls), FALSE);
}

/* ---- account binding ------------------------------------------------------- */

static void
on_auth_changed(GhDmInbox *self, const gchar *url)
{
  /* A relay state (waiting for approval, declined); a decline may also
   * release the checkpoint from that relay. */
  if (g_hash_table_contains(self->endpoints, url))
    refresh(self);
}

/* Saves the latest checkpoint through the grant, tears the session down and
 * drops the grant (storage mode). */
static void
withdraw_storage(GhDmInbox *self)
{
  if (!self->storage_granted)
    return;
  if (self->checkpoint > self->checkpoint_written)
    checkpoint_write(self, TRUE);
  teardown_session(self);
  self->storage_granted = FALSE;
  self->storage_epoch++;
  self->checkpoint_saving = FALSE;
  self->storage = (GhDmInboxStorage){0};
  self->storage_data = NULL;
  self->checkpoint = 0;
  self->checkpoint_written = 0;
}

static void
teardown_account(GhDmInbox *self)
{
  withdraw_storage(self);
  teardown_session(self);
  g_clear_pointer(&self->pubkey_hex, g_free);
  g_clear_pointer(&self->error, g_free);
  self->checkpoint = 0;
  self->checkpoint_written = 0;
  self->generation = 0;
  memset(&self->counters, 0, sizeof self->counters);
}

/* Removes a state file of an older build; a failure is only logged (without
 * the path, which names the account). */
static void
remove_legacy_file(const gchar *path)
{
  if (g_unlink(path) != 0 && errno != ENOENT)
    g_message("Groundhog could not delete an old DM inbox state file: %s", g_strerror(errno));
}

/* Memory-only mode: the account's rejected-wrap set <state_dir>/<acct>.seen
 * (pseudonymous, charter §3.2), after moving in the rejected ids of the
 * files Groundhog 0.6.0 named by the pubkey and deleting them: their "w"/"r" keys
 * and checkpoint covered messages that were only ever in memory (W13 review
 * B1), so they are dropped. NULL with self->error set: fail closed, since
 * without a trustworthy rejected set every replayed rejected wrap would be a
 * fresh signer prompt. */
static GhNip17Seen *
open_rejected(GhDmInbox *self)
{
  g_autoptr(GError) error = NULL;
  if (!self->pubkey_hex) {
    self->error = g_strdup("The active account has no usable public key");
    return NULL;
  }
  if (g_mkdir_with_parents(self->state_dir, 0700) != 0) {
    self->error = g_strdup_printf("Could not create the DM inbox state directory: %s",
                                  g_strerror(errno));
    return NULL;
  }
  g_autofree gchar *name = gh_nip17_seen_file_name(self->pubkey_hex);
  g_autofree gchar *path = g_build_filename(self->state_dir, name, NULL);
  GhNip17Seen *rejected = gh_nip17_seen_open(path, self->pubkey_hex, GH_DM_INBOX_SEEN_CAPACITY,
                                             &error);
  if (!rejected) {
    self->error = g_strdup("The DM rejected-wrap set is unusable");
    g_message("Groundhog: %s: %s", self->error, error->message);
    return NULL;
  }
  g_autofree gchar *legacy_seen_name = g_strconcat(self->pubkey_hex, ".seen", NULL);
  g_autofree gchar *legacy_seen = g_build_filename(self->state_dir, legacy_seen_name, NULL);
  /* A foreign, malformed or unreadable file stays; it is never read as a
   * seen-set. Read and parse errors name the path, so they are not logged. */
  if (!gh_nip17_seen_import_rejected(rejected, legacy_seen, NULL, &error))
    g_message("Groundhog did not import an old DM seen file: %s",
              error->domain == G_IO_ERROR && error->code != G_IO_ERROR_INVALID_DATA
                ? error->message : "it is not a readable seen-set of this account");
  g_autofree gchar *legacy_checkpoint_name = g_strconcat(self->pubkey_hex, ".checkpoint", NULL);
  g_autofree gchar *legacy_checkpoint = g_build_filename(self->state_dir,
                                                         legacy_checkpoint_name, NULL);
  remove_legacy_file(legacy_checkpoint);
  return rejected;
}

static void
bind_account(GhDmInbox *self, guint64 generation, const gchar *npub)
{
  self->generation = generation;
  self->pubkey_hex = gh_identity_pubkey_hex(npub);
  if (self->storage_mode) {
    /* Nothing is opened or bound here: the account store grants storage
     * once the account's store is open (gh_dm_inbox_set_storage). */
    if (!self->pubkey_hex) {
      self->error = g_strdup("The active account has no usable public key");
      return;
    }
    return;
  }
  GhNip17Seen *rejected = open_rejected(self);
  /* The store drops the previous account's rooms before this one's appear
   * and owns the delegate data from here on; the inbox reaches the seen keys
   * (including the rejected namespace) through the store. */
  if (rejected) {
    MemorySeen *seen = g_new0(MemorySeen, 1);
    seen->wraps = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    seen->rumors = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    seen->rejected = rejected;
    gh_conversation_store_set_account(self->store, self->pubkey_hex, &memory_delegate,
                                      seen, memory_seen_free);
  } else {
    gh_conversation_store_set_account(self->store, self->pubkey_hex, NULL, NULL, NULL);
    return;
  }
  /* No checkpoint survives a restart (see checkpoint_write): the first
   * session of each process asks for the initial backfill window. */
  self->checkpoint = 0;
  self->checkpoint_written = 0;
}

static gboolean
strv_equal0(const gchar *const *a, const gchar *const *b)
{
  if (!a || !b)
    return a == b;
  return g_strv_equal(a, b);
}

/* Reconciles with the account controller and the relay lists. Both emit
 * "changed" on the main context in either order during a switch; the account
 * generation is compared first so no relay list of another account is used. */
static void
sync_binding(GhDmInbox *self)
{
  if (!self->accounts)
    return;
  guint64 generation = 0;
  const gchar *npub = NULL;
  if (gh_account_controller_get_state(self->accounts) == GH_ACCOUNT_STATE_ACTIVE) {
    generation = gh_account_controller_get_generation(self->accounts);
    npub = gh_account_controller_get_active_npub(self->accounts);
  }
  gboolean account_changed = generation != self->generation;
  if (account_changed) {
    teardown_account(self);
    if (generation)
      bind_account(self, generation, npub);
    else if (!self->storage_mode)
      gh_conversation_store_set_account(self->store, NULL, NULL, NULL, NULL);
  }
  if (self->generation && !self->error &&
      (!self->storage_mode || self->storage_granted)) {
    g_auto(GStrv) urls = wanted_urls(self);
    if (!strv_equal0((const gchar *const *)urls, (const gchar *const *)self->urls)) {
      teardown_session(self);
      if (urls)
        start_session(self, g_steal_pointer(&urls));
      account_changed = TRUE; /* the session changed: always report it */
    }
  }
  if (self->pubkey_hex && self->carry_pubkey &&
      g_strcmp0(self->carry_pubkey, self->pubkey_hex) != 0)
    drop_carry(self);
  /* The signer may have become able to take calls (a remote signer that is
   * now ready): the waiting queue drains through it. */
  if (self->cancellable)
    pump(self);
  GhDmInboxState before = self->state;
  update_state(self);
  maybe_advance_checkpoint(self);
  if (account_changed || before != self->state)
    emit_changed(self);
}

/* ---- public ---------------------------------------------------------------- */

static GhDmInbox *
inbox_new(GhAccountController *accounts, GhAccountRelays *relays,
          GhConversationStore *store, gboolean storage_mode, const gchar *state_dir,
          const GhRelayTransport *transport, const GhRelayAuthTransport *auth_transport,
          gpointer transport_data)
{
  g_return_val_if_fail(GH_IS_ACCOUNT_CONTROLLER(accounts), NULL);
  g_return_val_if_fail(GH_IS_ACCOUNT_RELAYS(relays), NULL);
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(store), NULL);
  g_return_val_if_fail(!transport || (transport->open && transport->close), NULL);
  g_return_val_if_fail(!auth_transport || (transport && auth_transport->send_auth &&
                                           auth_transport->resubscribe), NULL);
  GhDmInbox *self = g_object_new(GH_TYPE_DM_INBOX, NULL);
  self->accounts = g_object_ref(accounts);
  self->relays = g_object_ref(relays);
  self->store = g_object_ref(store);
  self->storage_mode = storage_mode;
  if (!storage_mode)
    self->state_dir = state_dir ? g_strdup(state_dir)
                                : g_build_filename(g_get_user_state_dir(), "groundhog",
                                                   "nip17", NULL);
  if (transport) {
    self->transport = *transport;
    self->transport_data = transport_data;
    self->custom_transport = TRUE;
  }
  if (auth_transport) {
    self->auth_transport = *auth_transport;
    self->custom_auth = TRUE;
  }
  /* Own inbox relays may ask for AUTH as the account (charter §4.3); their
   * approval states (waiting, declined) are relay states of the inbox. */
  self->policy = g_object_ref(gh_auth_policy_get_for_accounts(accounts));
  g_signal_connect_object(self->policy, "account-state-changed", G_CALLBACK(on_auth_changed),
                          self, G_CONNECT_SWAPPED);
  g_signal_connect_object(accounts, "changed", G_CALLBACK(sync_binding), self,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(relays, "changed", G_CALLBACK(sync_binding), self,
                          G_CONNECT_SWAPPED);
  sync_binding(self);
  return self;
}

GhDmInbox *
gh_dm_inbox_new(GhAccountController *accounts, GhAccountRelays *relays,
                GhConversationStore *store, const gchar *state_dir,
                const GhRelayTransport *transport, const GhRelayAuthTransport *auth_transport,
                gpointer transport_data)
{
  return inbox_new(accounts, relays, store, FALSE, state_dir, transport, auth_transport,
                   transport_data);
}

GhDmInbox *
gh_dm_inbox_new_with_storage(GhAccountController *accounts, GhAccountRelays *relays,
                             GhConversationStore *store, const GhRelayTransport *transport,
                             const GhRelayAuthTransport *auth_transport,
                             gpointer transport_data)
{
  return inbox_new(accounts, relays, store, TRUE, NULL, transport, auth_transport,
                   transport_data);
}

gboolean
gh_dm_inbox_set_storage(GhDmInbox *self, guint64 generation, const GhDmInboxStorage *storage,
                        gpointer data)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), FALSE);
  g_return_val_if_fail(storage && storage->load_checkpoint && storage->save_checkpoint, FALSE);
  if (!self->storage_mode || !self->accounts || generation == 0)
    return FALSE;
  /* Bind to the controller's generation first, whichever "changed" handler
   * ran first during a switch. */
  sync_binding(self);
  if (self->generation != generation || !current(self) || !self->pubkey_hex)
    return FALSE;
  if (self->storage_granted && self->storage_data != data)
    withdraw_storage(self);
  self->storage = *storage;
  self->storage_data = data;
  if (!self->storage_granted) {
    gint64 saved = storage->load_checkpoint(data);
    self->checkpoint = saved > 0 ? saved : 0;
    self->checkpoint_written = self->checkpoint;
    self->storage_granted = TRUE;
  }
  sync_binding(self);
  emit_changed(self);
  return TRUE;
}

void
gh_dm_inbox_clear_storage(GhDmInbox *self)
{
  g_return_if_fail(GH_IS_DM_INBOX(self));
  if (!self->storage_granted)
    return;
  withdraw_storage(self);
  update_state(self);
  emit_changed(self);
}

gboolean
gh_dm_inbox_has_storage(GhDmInbox *self)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), FALSE);
  return self->storage_granted;
}

void
gh_dm_inbox_set_max_in_flight(GhDmInbox *self, guint max_in_flight)
{
  g_return_if_fail(GH_IS_DM_INBOX(self));
  self->max_in_flight = CLAMP(max_in_flight, 1, GH_DM_INBOX_MAX_IN_FLIGHT);
  if (self->accounts)
    pump(self);
}

void
gh_dm_inbox_set_page_transport(GhDmInbox *self, const GhRelaySubTransport *sub)
{
  g_return_if_fail(GH_IS_DM_INBOX(self));
  g_return_if_fail(self->custom_transport);
  g_return_if_fail(!sub || (sub->open_sub && sub->close_sub));
  self->custom_sub = sub != NULL;
  if (sub)
    self->sub_transport = *sub;
}

void
gh_dm_inbox_set_backfill_limits(GhDmInbox *self, guint req_limit, guint max_pages)
{
  g_return_if_fail(GH_IS_DM_INBOX(self));
  self->req_limit = CLAMP(req_limit, 1, GH_DM_INBOX_REQ_LIMIT);
  self->max_pages = CLAMP(max_pages, 1, GH_DM_INBOX_MAX_PAGES);
}

GhDmInboxState
gh_dm_inbox_get_state(GhDmInbox *self)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), GH_DM_INBOX_INACTIVE);
  return self->state;
}

gboolean
gh_dm_inbox_get_relays_failed(GhDmInbox *self)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), FALSE);
  return self->state == GH_DM_INBOX_ERROR && self->error == NULL;
}

const gchar *
gh_dm_inbox_get_error(GhDmInbox *self)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), NULL);
  if (self->state != GH_DM_INBOX_ERROR)
    return NULL;
  if (self->error)
    return self->error;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, self->endpoints);
  while (g_hash_table_iter_next(&iter, NULL, &value))
    if (((Endpoint *)value)->auth_required)
      return "Your inbox relays deliver messages only after you sign in, and signing in "
             "was declined or failed";
  return "No inbox relay accepted the DM subscription";
}

guint64
gh_dm_inbox_get_generation(GhDmInbox *self)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), 0);
  return self->generation;
}

const gchar *const *
gh_dm_inbox_get_relays(GhDmInbox *self)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), NULL);
  return (const gchar *const *)self->urls;
}

gboolean
gh_dm_inbox_relay_is_authenticated(GhDmInbox *self, const gchar *url)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), FALSE);
  Endpoint *endpoint = url && current(self) ? g_hash_table_lookup(self->endpoints, url) : NULL;
  return endpoint && endpoint->authenticated;
}

GhDmInboxExclusion
gh_dm_inbox_get_relay_exclusion(GhDmInbox *self, const gchar *url)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), GH_DM_INBOX_EXCLUSION_NONE);
  Endpoint *endpoint = url ? g_hash_table_lookup(self->endpoints, url) : NULL;
  return endpoint ? endpoint_exclusion(self, endpoint) : GH_DM_INBOX_EXCLUSION_NONE;
}

GhDmInboxRelayState
gh_dm_inbox_get_relay_state(GhDmInbox *self, const gchar *url, const gchar **detail)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), GH_DM_INBOX_RELAY_NONE);
  if (detail)
    *detail = NULL;
  Endpoint *endpoint = url ? g_hash_table_lookup(self->endpoints, url) : NULL;
  if (!endpoint)
    return GH_DM_INBOX_RELAY_NONE;
  GhAuthAccountState auth = self->policy ? gh_auth_policy_get_account_state(self->policy, url)
                                         : GH_AUTH_ACCOUNT_STATE_NONE;
  if (endpoint->status == ENDPOINT_FAILED) {
    if (detail)
      *detail = endpoint->auth_required && auth == GH_AUTH_ACCOUNT_STATE_DECLINED
        ? "This relay delivers your messages only after you sign in, and signing in "
          "was declined for this session"
        : endpoint->detail;
    return endpoint->auth_required ? GH_DM_INBOX_RELAY_AUTH_REQUIRED
                                   : GH_DM_INBOX_RELAY_FAILED;
  }
  if (auth == GH_AUTH_ACCOUNT_STATE_WAITING &&
      (endpoint->status == ENDPOINT_PENDING || endpoint->backfill == BACKFILL_PAGING))
    return GH_DM_INBOX_RELAY_WAITING_FOR_APPROVAL;
  if (endpoint->status == ENDPOINT_PENDING)
    return endpoint->answered ? GH_DM_INBOX_RELAY_BACKFILLING : GH_DM_INBOX_RELAY_CONNECTING;
  if (endpoint->check_pending || endpoint->backfill == BACKFILL_PAGING)
    return GH_DM_INBOX_RELAY_BACKFILLING;
  if (endpoint->backfill == BACKFILL_INCOMPLETE) {
    if (detail)
      *detail = "Some older messages on this relay could not be fetched this session";
    return GH_DM_INBOX_RELAY_INCOMPLETE;
  }
  return GH_DM_INBOX_RELAY_LIVE;
}

gint64
gh_dm_inbox_get_since(GhDmInbox *self)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), 0);
  return self->since;
}

gint64
gh_dm_inbox_get_checkpoint(GhDmInbox *self)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), 0);
  return self->checkpoint;
}

void
gh_dm_inbox_get_counters(GhDmInbox *self, GhDmInboxCounters *counters)
{
  g_return_if_fail(GH_IS_DM_INBOX(self));
  g_return_if_fail(counters != NULL);
  *counters = self->counters;
}

guint
gh_dm_inbox_get_remote_backlog(GhDmInbox *self)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), 0);
  if (!self->accounts || !self->generation ||
      self->generation != gh_account_controller_get_generation(self->accounts) ||
      gh_account_controller_get_active_backend(self->accounts) != GH_SIGNER_BACKEND_NIP46)
    return 0;
  return self->counters.pending;
}

gboolean
gh_dm_inbox_signer_is_grotto(GhDmInbox *self)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), FALSE);
  return self->accounts && self->generation &&
         self->generation == gh_account_controller_get_generation(self->accounts) &&
         gh_account_controller_get_active_backend(self->accounts) == GH_SIGNER_BACKEND_GROTTO;
}

guint
gh_dm_inbox_get_locked(GhDmInbox *self)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), 0);
  return g_hash_table_size(self->deferred_ids);
}

gboolean
gh_dm_inbox_unlock(GhDmInbox *self)
{
  g_return_val_if_fail(GH_IS_DM_INBOX(self), FALSE);
  if (!self->urls || g_hash_table_size(self->deferred_ids) == 0)
    return FALSE;
  /* The checkpoint was held for them, so the same REQs deliver them again;
   * the seen-set skips everything already stored. */
  g_auto(GStrv) urls = g_strdupv(self->urls);
  teardown_session(self);
  start_session(self, g_steal_pointer(&urls));
  update_state(self);
  emit_changed(self);
  return TRUE;
}

static void
gh_dm_inbox_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  GhDmInbox *self = GH_DM_INBOX(object);
  switch (id) {
  case PROP_STATE:
    g_value_set_enum(value, self->state);
    break;
  default:
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
  }
}

static void
gh_dm_inbox_dispose(GObject *object)
{
  GhDmInbox *self = GH_DM_INBOX(object);
  if (self->accounts) {
    g_signal_handlers_disconnect_by_data(self->accounts, self);
    g_signal_handlers_disconnect_by_data(self->relays, self);
    teardown_account(self);
    self->state = GH_DM_INBOX_INACTIVE;
    g_clear_object(&self->accounts);
    g_clear_object(&self->relays);
    g_clear_object(&self->store);
  }
  if (self->policy) {
    g_signal_handlers_disconnect_by_data(self->policy, self);
    g_clear_object(&self->policy);
  }
#ifdef GH_DM_INBOX_NIP11
  g_clear_object(&self->nip11_http);
#endif
  G_OBJECT_CLASS(gh_dm_inbox_parent_class)->dispose(object);
}

static void
gh_dm_inbox_finalize(GObject *object)
{
  GhDmInbox *self = GH_DM_INBOX(object);
  g_hash_table_unref(self->endpoints);
  g_hash_table_unref(self->pending_ids);
  g_hash_table_unref(self->deferred_ids);
  drop_carry(self);
  g_free(self->state_dir);
  G_OBJECT_CLASS(gh_dm_inbox_parent_class)->finalize(object);
}

static void
gh_dm_inbox_class_init(GhDmInboxClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->get_property = gh_dm_inbox_get_property;
  object_class->dispose = gh_dm_inbox_dispose;
  object_class->finalize = gh_dm_inbox_finalize;
  props[PROP_STATE] = g_param_spec_enum("state", NULL, NULL, GH_TYPE_DM_INBOX_STATE,
    GH_DM_INBOX_INACTIVE, G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties(object_class, N_PROPS, props);
  signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass),
                                         G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                                         G_TYPE_NONE, 0);
}

static void
gh_dm_inbox_init(GhDmInbox *self)
{
  self->max_in_flight = 1;
  self->req_limit = GH_DM_INBOX_REQ_LIMIT;
  self->max_pages = GH_DM_INBOX_MAX_PAGES;
  self->state = GH_DM_INBOX_INACTIVE;
  /* Keys are the endpoints' own URLs. */
  self->endpoints = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, endpoint_free);
  self->pending_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->deferred_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, job_free);
  g_queue_init(&self->queue);
  g_queue_init(&self->checked);
  g_queue_init(&self->checking);
  g_queue_init(&self->carry);
}
