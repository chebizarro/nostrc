/* GhMlsService KeyPackage transport lifecycle (nostrc-0bdg; Marmot
 * foundation/key-packages.md, transports/nostr.md "KeyPackage publication"),
 * on the mls-world.h accounts and local relays. Unless a case says
 * otherwise, every account's kind 10002 splits its relays: W marked "write",
 * H unmarked, R marked "read" (world_split_lists).
 *
 *  - write-relays-only: the KeyPackage goes to the write-capable set, W
 *    ("write") and H (unmarked), never R ("read"), the 10050 inbox X, the
 *    group relay G or the discovery relay, in the strict shape of the
 *    producer's profile.
 *  - lookup-privacy: an invitation asks the discovery relay for the 10002
 *    only and the invitee's write-capable set for the KeyPackage -- but not
 *    H, the new group's relay -- never R, never another group relay.
 *  - rotation-ack-tied: a rotation reuses the `d` slot; a replacement no
 *    relay accepted keeps the old private init key; the first OK of a newer
 *    one deletes it.
 *  - delayed-welcome: a Welcome to the old last-resort KeyPackage joins
 *    while its replacement is unconfirmed; once a relay accepted the
 *    replacement, a Welcome delayed in transit fails -- an adopted one as it
 *    arrives, never listed; an MDK 0.8 one when accepted -- and that failure
 *    rotates nothing.
 *  - pending-invitations-defer-rotation: a join's
 *    replacement is held while other received invitations are pending (made
 *    with the same last-resort KeyPackage), across a restart; the last one
 *    joins, then the replacement retires the old key.
 *  - rotation-held-for-pending-invitation, lifetime-rotation-held (review
 *    H1): the user's rotate and the lifetime rotation are held the same way.
 *  - hold-cap-expires (review H1/M1): the hold ends at its cap, by its timer.
 *  - failed-welcome-preserves (an MDK 0.8 group): a Welcome refused at strict
 *    preview keeps the key and rotates nothing; the inviter's next Welcome
 *    to the same KeyPackage joins.
 *  - fresh-accounts-invite-each-other, relay-list-never-replaced (review H2):
 *    two accounts with no lists at all set them up as onboarding does (the
 *    consented kind 10002 included) and invite each other; an existing 10002
 *    is never offered for replacement nor replaced.
 *
 *  - upgrade-companion-held (review M1, nostrc-cyxb): an MDK 0.8 KeyPackage
 *    owed with an adopted one goes out alongside it, overriding the hold
 *    (the old keys stay in libmarmot's store for the pending invitation).
 *  - legacy-switched-off (review L1): the MDK 0.8 format switched off is
 *    withdrawn, its keys retired only after a relay accepted the request,
 *    which covers its newest version by date and by id (re-review M4).
 *  - legacy-withdraw-unreadable-slot (re-review L3): a slot that can't be
 *    read keeps the keys and is retried, never taken as never published.
 *  - formats-own-lifecycle (both formats, nostrc-lf62): each format has its
 *    own `d` slot; a join through one format's KeyPackage replaces that
 *    format only, and its OK retires only that format's old key; an adopted
 *    replacement brings an MDK 0.8 one along, which stays the newest.
 *
 * Built twice: with the MDK 0.8 producer only (a build without libmarmot's
 * adopted producer), and as shipped (GH_MLS_ADOPTED_KEY_PACKAGES=1: both
 * formats; libmarmot's ungated internal producer stands in when libmarmot's
 * own gate is off). Every case follows one format, kp_format: the adopted
 * one in the shipped build -- Groundhog accounts make adopted groups with
 * each other there, so the Welcome cases spend adopted KeyPackages -- and
 * the MDK 0.8 one otherwise; a case about MDK 0.8 groups sets it so. */
#include "mls-world.h"

#include <nostr-keys.h>
#if GH_MLS_ADOPTED_KEY_PACKAGES
#include "kp_profile.h"   /* libmarmot's ungated adopted producer */
#endif

#define VERIFIED_ONLY "only-join-verified-mls-groups"

/* The KeyPackage format the running case follows (see above). */
#define KP_FORMAT_DEFAULT (GH_MLS_ADOPTED_KEY_PACKAGES ? GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED \
                                                      : GH_MLS_KEY_PACKAGE_FORMAT_LEGACY)
static GhMlsKeyPackageFormat kp_format = KP_FORMAT_DEFAULT;

/* ---- helpers ------------------------------------------------------------------- */

typedef struct {
  WireRelay *relay;
  guint key;
  guint count;
} CountWait;

static guint n_key_packages(WireRelay *relay, guint key);

static G_GNUC_UNUSED gboolean
relay_rejected(gpointer data)
{
  CountWait *wait = data;
  return wait->relay->refused_events >= wait->count;
}

static G_GNUC_UNUSED gboolean
legacy_repair_recorded(gpointer data)
{
  App *app = data;
  gint64 needed = 0;
  return gh_store_get_cursor(app->store, "mls/key-package-repair", "legacy", &needed, NULL) &&
         needed == 1;
}

static gboolean
key_packages_reached(gpointer data)
{
  CountWait *wait = data;
  return n_key_packages(wait->relay, wait->key) >= wait->count;
}

static const gchar *
tag_value(NostrEvent *event, const gchar *key)
{
  NostrTags *tags = nostr_event_get_tags(event);
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (nostr_tag_size(tag) >= 2 && g_strcmp0(nostr_tag_get(tag, 0), key) == 0)
      return nostr_tag_get(tag, 1);
  }
  return NULL;
}

static guint
tag_count(NostrEvent *event, const gchar *key)
{
  NostrTags *tags = nostr_event_get_tags(event);
  guint n = 0;
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++)
    if (g_strcmp0(nostr_tag_get(nostr_tags_get(tags, i), 0), key) == 0)
      n++;
  return n;
}

/* `key`'s kind-30443 events of a format the relay kept, oldest first
 * (borrowed). */
static GPtrArray *
stored_key_packages_of(WireRelay *relay, guint key, GhMlsKeyPackageFormat format)
{
  GPtrArray *out = g_ptr_array_new();
  for (guint i = 0; i < relay->stored->len; i++) {
    WireStored *stored = g_ptr_array_index(relay->stored, i);
    if (nostr_event_get_kind(stored->event) == 30443 &&
        g_strcmp0(nostr_event_get_pubkey(stored->event), hex[key]) == 0 &&
        key_package_format(stored->event) == format)
      g_ptr_array_add(out, stored);
  }
  return out;
}

/* ...of the format the case follows. */
static GPtrArray *
stored_key_packages(WireRelay *relay, guint key)
{
  return stored_key_packages_of(relay, key, kp_format);
}

static guint
n_key_packages(WireRelay *relay, guint key)
{
  g_autoptr(GPtrArray) all = stored_key_packages(relay, key);
  return all->len;
}

/* The newest kept KeyPackage of `key` of a format on the relay: its `i`
 * (ref) and `d`. */
static void
newest_key_package_of(WireRelay *relay, guint key, GhMlsKeyPackageFormat format, gchar **ref,
                      gchar **d, gchar **json)
{
  g_autoptr(GPtrArray) all = stored_key_packages_of(relay, key, format);
  g_assert_cmpuint(all->len, >, 0);
  WireStored *newest = g_ptr_array_index(all, all->len - 1);
  if (ref)
    *ref = g_strdup(tag_value(newest->event, "i"));
  if (d)
    *d = g_strdup(tag_value(newest->event, "d"));
  if (json)
    *json = g_strdup(newest->json);
}

/* ...of the format the case follows. */
static void
newest_key_package(WireRelay *relay, guint key, gchar **ref, gchar **d, gchar **json)
{
  newest_key_package_of(relay, key, kp_format, ref, d, json);
}

/* Whether `text` names the kind `kind`: as a JSON number (a filter's
 * "kinds", an event's "kind") or a string starting with it (an "a"/"k" tag,
 * "30443:<pubkey>:<d>"). A bare substring search also matches inside random
 * hex and base64 -- an AUTH event's id or sig, a challenge's pointer -- once
 * in a few thousand runs, so the digits must not touch other alphanumerics. */
static gboolean
mentions_kind(const gchar *text, const gchar *kind)
{
  gsize len = strlen(kind);
  for (const gchar *at = strstr(text, kind); at; at = strstr(at + 1, kind))
    if ((at == text || !g_ascii_isalnum(at[-1])) && !g_ascii_isalnum(at[len]))
      return TRUE;
  return FALSE;
}

/* Whether any frame a client sent the relay mentions the kind. */
static gboolean
inbound_mentions(WireRelay *relay, const gchar *kind)
{
  for (guint i = 0; i < relay->frames->len; i++) {
    WireFrame *frame = g_ptr_array_index(relay->frames, i);
    if (frame->inbound && mentions_kind(frame->text, kind))
      return TRUE;
  }
  return FALSE;
}

/* REQs the relay got for `key`'s KeyPackages. */
static guint
key_package_reqs(WireRelay *relay, guint key)
{
  guint n = 0;
  for (guint i = 0; i < relay->frames->len; i++) {
    WireFrame *frame = g_ptr_array_index(relay->frames, i);
    if (frame->inbound && g_str_has_prefix(frame->text, "[\"REQ\"") &&
        mentions_kind(frame->text, "30443") && strstr(frame->text, hex[key]))
      n++;
  }
  return n;
}

typedef struct {
  App *app;
  GhMlsKeyPackageState state;
} StateWait;

static gboolean
state_is(gpointer data)
{
  StateWait *wait = data;
  return gh_mls_service_get_key_package_state(wait->app->service) == wait->state;
}

#define wait_state(app_, state_) \
  G_STMT_START { StateWait sw_ = { (app_), (state_) }; \
    spin_until(state_is, &sw_, "the KeyPackage state " #state_); } G_STMT_END

typedef struct {
  App *app;
  const gchar *old_id;
} RotatedWait;

/* The followed format's KeyPackage id (the last one a relay accepted). */
static const gchar *
kp_id(App *app)
{
  return gh_mls_service_get_key_package_id_for_format(app->service, kp_format);
}

static G_GNUC_UNUSED gboolean
rotated(gpointer data)
{
  RotatedWait *wait = data;
  const gchar *id = kp_id(wait->app);
  return id && g_strcmp0(id, wait->old_id) != 0 &&
         gh_mls_service_get_key_package_state(wait->app->service) ==
           GH_MLS_KEY_PACKAGE_PUBLISHED;
}

static void
rotate(App *app)
{
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_mls_service_rotate_key_package(app->service, &error));
  g_assert_no_error(error);
}

/* The account's KeyPackage is published and kept on W. */
static void
wait_published(App *app)
{
  spin_until(key_package_published, app, "a published KeyPackage");
}

static gboolean
has_init_key(App *app, const gchar *ref)
{
  return gh_mls_service_test_has_init_key(app->service, ref);
}

/* When the service last recorded the followed format's KeyPackage published
 * (store cursor "mls/key-package", key "" for the MDK 0.8 format and
 * "adopted" for the adopted one); a rotation request sets it to 0 at once. */
static G_GNUC_UNUSED gint64
key_package_cursor(App *app)
{
  gint64 at = -1;
  g_assert_true(gh_store_get_cursor(app->store, "mls/key-package",
                                    kp_format == GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED ? "adopted"
                                                                                   : "",
                                    &at, NULL));
  return at;
}

/* Starts a group creation of `app` on `relay` with `invitees`; waits for the
 * end. */
static GhMlsGroup *
create_attempt_on(App *app, const gchar *relay, const gchar *name, const guint *invitees,
                  guint n, GError **error)
{
  g_autoptr(GPtrArray) people = g_ptr_array_new();
  for (guint i = 0; i < n; i++)
    g_ptr_array_add(people, hex[invitees[i]]);
  g_ptr_array_add(people, NULL);
  const gchar *relays[] = { relay, NULL };
  OpWait wait = { 0 };
  gh_mls_service_create_group_async(app->service, name, "a test group", relays,
                                    (const gchar *const *)people->pdata, NULL, on_created,
                                    &wait);
  spin_until(op_done, &wait, "the group creation");
  if (wait.error)
    g_propagate_error(error, wait.error);
  if (wait.result)
    g_object_unref(wait.result);   /* the service keeps it */
  return wait.result;
}

/* The same on the group relay G. */
static G_GNUC_UNUSED GhMlsGroup *
create_attempt(App *app, const gchar *name, const guint *invitees, guint n, GError **error)
{
  return create_attempt_on(app, app->world->g.url, name, invitees, n, error);
}

typedef struct {
  App *app;
  guint n;
} InvitesWait;

static G_GNUC_UNUSED gboolean
invites_at_least(gpointer data)
{
  InvitesWait *wait = data;
  return wait->app->invites >= wait->n;
}

/* The account's pending invitation from `inviter` (asserted), its wrapper. */
static G_GNUC_UNUSED gchar *
invite_from(App *app, guint inviter)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) invites = gh_mls_service_list_invites(app->service, &error);
  g_assert_no_error(error);
  for (guint i = 0; i < invites->len; i++) {
    GhMlsInvite *invite = g_ptr_array_index(invites, i);
    if (g_strcmp0(invite->inviter, hex[inviter]) == 0)
      return g_strdup(invite->wrapper_id);
  }
  g_assert_not_reached();
  return NULL;
}

/* The account's KeyPackage replacement settled: a new one (not old_id)
 * published, no rotation pending or in flight (the publication time is
 * recorded only then), and it is the newest on W. A retry timer armed by an
 * earlier refused publish can add a rotation of its own: this waits it out. */
typedef struct {
  App *app;
  const gchar *old_id;
} SettledWait;

static gboolean
settled(gpointer data)
{
  SettledWait *wait = data;
  App *app = wait->app;
  const gchar *id = kp_id(app);
  if (!id || g_strcmp0(id, wait->old_id) == 0 ||
      gh_mls_service_get_key_package_state(app->service) != GH_MLS_KEY_PACKAGE_PUBLISHED ||
      key_package_cursor(app) <= 0)
    return FALSE;
  g_autoptr(GPtrArray) all = stored_key_packages(&app->world->w, app->key);
  return all->len > 0 &&
         g_str_equal(((WireStored *)g_ptr_array_index(all, all->len - 1))->id, id);
}

#define wait_settled(app_, old_id_) \
  G_STMT_START { SettledWait stw_ = { (app_), (old_id_) }; \
    spin_until(settled, &stw_, "the KeyPackage replacement settled"); } G_STMT_END

/* A due replacement held back: still the first KeyPackage, published and
 * kept, and nothing new on W. */
static G_GNUC_UNUSED void
assert_held(World *w, App *app, const gchar *ref, const gchar *id)
{
  g_assert_true(gh_mls_service_get_key_package_held(app->service));
  g_assert_cmpint(gh_mls_service_get_key_package_state(app->service), ==,
                  GH_MLS_KEY_PACKAGE_PUBLISHED);
  /* The id is known again after a restart only once one is accepted. */
  const gchar *now_id = kp_id(app);
  g_assert_true(now_id == NULL || g_str_equal(now_id, id));
  g_assert_true(has_init_key(app, ref));
  drain();
  g_assert_cmpuint(n_key_packages(&w->w, app->key), ==, 1);
}

typedef struct {
  App *app;
  gint64 age;
} AgedWait;

/* The account's last recorded publication is at least `age` seconds old. */
static G_GNUC_UNUSED gboolean
key_package_aged(gpointer data)
{
  AgedWait *wait = data;
  gint64 at = key_package_cursor(wait->app);
  return at > 0 && g_get_real_time() / G_USEC_PER_SEC - at >= wait->age;
}

typedef struct {
  WireRelay *relay;
  guint key;
  GhMlsKeyPackageFormat format;
  guint count;
} FormatCountWait;

/* The relay keeps at least `count` of `key`'s KeyPackages of `format`. */
static gboolean
format_count_reached(gpointer data)
{
  FormatCountWait *wait = data;
  g_autoptr(GPtrArray) all = stored_key_packages_of(wait->relay, wait->key, wait->format);
  return all->len >= wait->count;
}

/* ---- the producer's shape -------------------------------------------------------- */

/* The published KeyPackage in its format's strict form; an MDK 0.8 one's
 * `relays` tag names only the write-capable relays. */
static void
assert_strict_shape(World *w, const gchar *json)
{
  NostrEvent *event = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_compact(event, json, NULL), ==, 1);
  g_assert_cmpuint(tag_count(event, "d"), ==, 1);
  g_assert_cmpuint(tag_count(event, "i"), ==, 1);
  g_assert_cmpuint(tag_count(event, "mls_protocol_version"), ==, 1);
  g_assert_cmpuint(tag_count(event, "mls_ciphersuite"), ==, 1);
  if (key_package_format(event) == GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED) {
    g_assert_cmpint(marmot_validate_key_package_event_json(json,
                                                           MARMOT_KEY_PACKAGE_PROFILE_ADOPTED, 0,
                                                           NULL, NULL), ==, MARMOT_OK);
    /* ...and not under the other format's rules. */
    g_assert_cmpint(marmot_validate_key_package_event_json(json,
                                                           MARMOT_KEY_PACKAGE_PROFILE_MDK_0_8, 0,
                                                           NULL, NULL), !=, MARMOT_OK);
    g_assert_cmpuint(tag_count(event, "encoding"), ==, 0);
    g_assert_cmpuint(tag_count(event, "relays"), ==, 0);
    g_assert_cmpuint(tag_count(event, "app_components"), ==, 1);
    nostr_event_free(event);
    return;
  }
  g_assert_cmpint(marmot_validate_key_package_event_json(json, MARMOT_KEY_PACKAGE_PROFILE_MDK_0_8,
                                                         0, NULL, NULL), ==, MARMOT_OK);
  g_assert_cmpint(marmot_validate_key_package_event_json(json, MARMOT_KEY_PACKAGE_PROFILE_ADOPTED,
                                                         0, NULL, NULL), !=, MARMOT_OK);
  NostrTags *tags = nostr_event_get_tags(event);
  for (size_t i = 0; i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (g_strcmp0(nostr_tag_get(tag, 0), "relays") != 0)
      continue;
    g_assert_cmpuint(nostr_tag_size(tag), ==, 3);
    for (guint j = 1; j < nostr_tag_size(tag); j++)
      g_assert_true(g_str_equal(nostr_tag_get(tag, j), w->w.url) ||
                    g_str_equal(nostr_tag_get(tag, j), w->h.url));
  }
  nostr_event_free(event);
}

/* ---- tests ------------------------------------------------------------------------ */

/* Publishing: the account's write-capable set only, each format (both, as
 * shipped: nostrc-lf62) in its strict shape and its own `d` slot. */
static void
test_write_relays_only(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_published(alice);
  const guint formats = GH_MLS_ADOPTED_KEY_PACKAGES ? 2 : 1;
  g_autofree gchar *legacy_d = NULL, *legacy_json = NULL;
  g_autoptr(GPtrArray) legacy = stored_key_packages_of(&w.w, ALICE,
                                                       GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
  g_assert_cmpuint(legacy->len, ==, 1);
  newest_key_package_of(&w.w, ALICE, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, NULL, &legacy_d,
                        &legacy_json);
  assert_strict_shape(&w, legacy_json);
#if GH_MLS_ADOPTED_KEY_PACKAGES
  g_autofree gchar *adopted_d = NULL, *adopted_json = NULL;
  g_autoptr(GPtrArray) adopted = stored_key_packages_of(&w.w, ALICE,
                                                        GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED);
  g_assert_cmpuint(adopted->len, ==, 1);
  newest_key_package_of(&w.w, ALICE, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED, NULL, &adopted_d,
                        &adopted_json);
  assert_strict_shape(&w, adopted_json);
  g_assert_cmpstr(adopted_d, !=, legacy_d);
  /* The MDK 0.8 one is the newer (a slot-blind legacy reader takes it). */
  g_assert_cmpint(newest_key_package_format(&w.w, ALICE), ==, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
#endif
  /* Each format on the unmarked relay H too (its OK may come after W's). */
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (f == GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED && formats == 1)
      continue;
    FormatCountWait unmarked = { &w.h, ALICE, f, 1 };
    spin_until(format_count_reached, &unmarked, "each KeyPackage on the unmarked relay");
    g_autoptr(GPtrArray) on_h = stored_key_packages_of(&w.h, ALICE, f);
    g_assert_cmpuint(on_h->len, ==, 1);
  }
  WireRelay *never[] = { &w.r, &w.x, &w.g, &w.e };
  for (guint i = 0; i < G_N_ELEMENTS(never); i++) {
    g_assert_cmpuint(n_key_packages(never[i], ALICE), ==, 0);
    g_assert_false(inbound_mentions(never[i], "30443"));
    g_assert_false(inbound_mentions(never[i], "10051"));
  }
  world_down(&w);
}

/* Discovery: the 10002 from the discovery relay, the KeyPackage from the
 * invitee's write relay only; never the read relay, never the group relay. */
static void
test_lookup_privacy(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_published(alice);
  wait_published(&w.apps[BOB]);
  accept_contact(alice, BOB);
  /* Bob's unmarked relay H is the new group's relay too. */
  CountWait on_h = { &w.h, BOB, 1 };
  spin_until(key_packages_reached, &on_h, "Bob's KeyPackage on H");
  g_autoptr(GError) error = NULL;
  GhMlsGroup *group = create_attempt_on(alice, w.h.url, "Private", (const guint[]){ BOB }, 1,
                                        &error);
  g_assert_no_error(error);
  g_assert_nonnull(group);
  /* Bob's adopted KeyPackage made it an adopted group (nostrc-lf62). */
  g_assert_cmpint(gh_mls_group_get_adopted(group), ==, GH_MLS_ADOPTED_KEY_PACKAGES);
  g_assert_cmpuint(key_package_reqs(&w.w, BOB), >=, 1);
  g_assert_true(client_frames_mention(&w.e, hex[BOB]));   /* the 10002 */
  g_assert_cmpuint(key_package_reqs(&w.e, BOB), ==, 0);
  g_assert_cmpuint(key_package_reqs(&w.h, BOB), ==, 0);
  WireRelay *never[] = { &w.r, &w.g, &w.x };
  for (guint i = 0; i < G_N_ELEMENTS(never); i++) {
    g_assert_cmpuint(key_package_reqs(never[i], BOB), ==, 0);
    g_assert_false(inbound_mentions(never[i], "30443"));
  }
  g_assert_false(inbound_mentions(&w.e, "10051"));
  world_down(&w);
}

/* Rotation keeps the slot; a replacement no relay accepted keeps the old
 * init key; the first OK of a newer one deletes it. */
static void
test_rotation_ack_tied(void)
{
  World w;
  world_split_lists = TRUE;
  world_fake_clock = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_published(alice);
  g_autofree gchar *ref1 = NULL, *d1 = NULL;
  newest_key_package(&w.w, ALICE, &ref1, &d1, NULL);
  g_assert_true(has_init_key(alice, ref1));
  g_autofree gchar *id1 = g_strdup(kp_id(alice));

  /* The relay rejects the replacement: nothing confirmed, nothing retired. */
  w.w.refuse_events = w.h.refuse_events = TRUE;
  rotate(alice);
  wait_state(alice, GH_MLS_KEY_PACKAGE_FAILED);
  g_assert_cmpuint(w.w.refused_events, >=, 1);
  g_assert_cmpuint(n_key_packages(&w.w, ALICE), ==, 1);
  g_assert_true(has_init_key(alice, ref1));

  g_autoptr(GPtrArray) attempts = published(&w.w, 30443);
  gchar *pending = NULL;
  for (guint i = 0; i < attempts->len; i++) {
    NostrEvent *event = g_ptr_array_index(attempts, i);
    if (key_package_format(event) == kp_format) {
      free(pending);
      pending = nostr_event_serialize_compact(event);
    }
  }
  g_assert_nonnull(pending);
  /* Backoff retries the exact signed event, not a newly dated replacement. */
  w.w.refuse_events = w.h.refuse_events = FALSE;
  gh_clock_fake_advance(alice->clock, 23 * G_USEC_PER_SEC);
  wait_settled(alice, id1);
  g_autofree gchar *ref2 = NULL, *d2 = NULL, *json = NULL;
  newest_key_package(&w.w, ALICE, &ref2, &d2, &json);
  g_assert_cmpstr(pending, ==, json);
  free(pending);
  g_assert_cmpstr(d1, ==, d2);
  g_assert_cmpstr(ref1, !=, ref2);
  g_assert_false(has_init_key(alice, ref1));
  g_assert_true(has_init_key(alice, ref2));
  assert_strict_shape(&w, json);

  /* A restart keeps the current one and retires nothing more. */
  app_restart(alice);
  wait_published(alice);
  g_assert_true(has_init_key(alice, ref2));
  world_down(&w);
}

/* The ids of the relay's withheld events (wire_relay_withhold()). */
static GPtrArray *
withheld_ids(WireRelay *relay)
{
  GPtrArray *ids = g_ptr_array_new_with_free_func(g_free);
  GHashTableIter iter;
  gpointer id;
  g_hash_table_iter_init(&iter, relay->withheld);
  while (g_hash_table_iter_next(&iter, &id, NULL))
    g_ptr_array_add(ids, g_strdup(id));
  return ids;
}

typedef struct {
  App *app;
  const gchar *wrap_id;
} WrapWait;

static gboolean
wrap_processed(gpointer data)
{
  WrapWait *wait = data;
  return processed_welcome(wait->app, wait->wrap_id, NULL, NULL);
}

/* The relay's withheld events (wire_relay_withhold()), all released. */
static void
release_withheld(WireRelay *relay)
{
  g_autoptr(GPtrArray) ids = withheld_ids(relay);
  for (guint i = 0; i < ids->len; i++)
    wire_relay_release(relay, g_ptr_array_index(ids, i));
}

static gboolean
withheld_some(gpointer data)
{
  WireRelay *relay = data;
  return relay->withheld && g_hash_table_size(relay->withheld) > 0;
}

static guint refused_signals;

static void
on_refused(GhMlsService *service, const gchar *wrapper_id, gpointer data)
{
  (void)service; (void)wrapper_id; (void)data;
  refused_signals++;
}

static void
assert_refused_invite(App *app, const gchar *wrapper_id, guint inviter)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) refused = gh_mls_service_list_refused_invites(app->service, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(refused->len, ==, 1);
  GhMlsRefusedInvite *invite = g_ptr_array_index(refused, 0);
  g_assert_cmpstr(invite->wrapper_id, ==, wrapper_id);
  g_assert_cmpstr(invite->inviter, ==, hex[inviter]);
  g_assert_true(invite->key_missing);
}

/* The delayed-Welcome trade-off, both sides. */
static void
test_delayed_welcome(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE, BOB, CAROL };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_published(alice);
  wait_published(bob);
  wait_published(carol);
  g_autofree gchar *ref1 = NULL;
  newest_key_package(&w.w, BOB, &ref1, NULL, NULL);
  accept_contact(alice, BOB);
  accept_contact(carol, BOB);

  /* No relay accepts Bob's KeyPackages for now. */
  w.w.refuse_events = w.h.refuse_events = TRUE;

  /* Alice invites Bob with KeyPackage 1. */
  g_autoptr(GError) error = NULL;
  g_assert_nonnull(create_attempt(alice, "First", (const guint[]){ BOB }, 1, &error));
  g_assert_no_error(error);
  InvitesWait one = { bob, 1 };
  spin_until(invites_at_least, &one, "Alice's invitation");
  /* Carol invites Bob with KeyPackage 1 too; her Welcome is delayed in
   * transit (the inbox relay withholds it). */
  w.x.withhold_new = TRUE;
  g_assert_nonnull(create_attempt(carol, "Delayed", (const guint[]){ BOB }, 1, &error));
  g_assert_no_error(error);
  spin_until(withheld_some, &w.x, "Carol's Welcome on the inbox relay");
  w.x.withhold_new = FALSE;

  /* Bob joins Alice's group; the join's replacement is refused: within its
   * window the old last-resort key stays. */
  g_autofree gchar *first = invite_from(bob, ALICE);
  GhMlsGroup *joined = gh_mls_service_accept_invite(bob->service, first, &error);
  g_assert_no_error(error);
  g_assert_nonnull(joined);
  wait_state(bob, GH_MLS_KEY_PACKAGE_FAILED);
  g_assert_true(has_init_key(bob, ref1));

  /* A relay accepts a replacement: the old key goes. */
  w.w.refuse_events = w.h.refuse_events = FALSE;
  g_autofree gchar *id_before = g_strdup(kp_id(bob));
  rotate(bob);
  wait_settled(bob, id_before);
  g_assert_false(has_init_key(bob, ref1));
  g_autofree gchar *ref_now = NULL;
  newest_key_package(&w.w, BOB, &ref_now, NULL, NULL);
  g_assert_true(has_init_key(bob, ref_now));

  /* Carol's Welcome to KeyPackage 1 arrives now: it fails, and rotates
   * nothing (the spec's deliberate trade-off; Carol retries with the
   * current KeyPackage). */
  g_autofree gchar *id_now = g_strdup(kp_id(bob));
  gint64 cursor_now = key_package_cursor(bob);
  g_assert_cmpint(cursor_now, >, 0);
  guint published_before = n_key_packages(&w.w, BOB);
  bob->invites = 0;
  refused_signals = 0;
  g_signal_connect(bob->service, "invite-refused", G_CALLBACK(on_refused), NULL);
  g_autoptr(GPtrArray) wraps = withheld_ids(&w.x);
  g_assert_cmpuint(wraps->len, ==, 1);
  release_withheld(&w.x);
  if (kp_format == GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED) {
    /* libmarmot opens an adopted Welcome as it arrives (nostrc-qp24.5.1):
     * one to a retired KeyPackage is refused right there, for good, and is
     * never listed as an invitation. */
    WrapWait processed = { bob, g_ptr_array_index(wraps, 0) };
    spin_until(wrap_processed, &processed, "Bob's verdict on Carol's delayed Welcome");
    gint state = -1;
    g_autofree gchar *reason = NULL;
    g_assert_true(processed_welcome(bob, g_ptr_array_index(wraps, 0), &state, &reason));
    g_assert_cmpint(state, ==, MARMOT_WELCOME_STATE_FAILED);
    g_assert_cmpuint(refused_signals, ==, 1);
    g_assert_cmpstr(reason, ==, "matching KeyPackage private key not found");
    g_assert_cmpuint(bob->invites, ==, 0);
    /* Not listed, but not silent either (relogin-signer-groups): it is kept
     * as an invitation that could not be opened, said with its cause, and
     * survives a restart until dismissed. */
    assert_refused_invite(bob, g_ptr_array_index(wraps, 0), CAROL);
  } else {
    spin_until(invites_at_least, &one, "Carol's delayed invitation");
    g_autofree gchar *delayed = invite_from(bob, CAROL);
    GhMlsGroup *late = gh_mls_service_accept_invite(bob->service, delayed, &error);
    g_assert_null(late);
    g_assert_nonnull(error);
    g_clear_error(&error);
  }
  g_assert_cmpint(gh_mls_service_get_key_package_state(bob->service), ==,
                  GH_MLS_KEY_PACKAGE_PUBLISHED);
  g_assert_cmpstr(kp_id(bob), ==, id_now);
  g_assert_cmpint(key_package_cursor(bob), ==, cursor_now);   /* no rotation asked */
  g_assert_true(has_init_key(bob, ref_now));
  drain();
  g_assert_cmpuint(n_key_packages(&w.w, BOB), ==, published_before);
  if (kp_format == GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED) {
    app_restart(bob);
    assert_refused_invite(bob, g_ptr_array_index(wraps, 0), CAROL);
    g_assert_true(gh_mls_service_dismiss_refused_invite(bob->service,
                                                        g_ptr_array_index(wraps, 0), &error));
    g_assert_no_error(error);
    g_autoptr(GPtrArray) after = gh_mls_service_list_refused_invites(bob->service, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(after->len, ==, 0);
    /* A dismissal sticks across a restart. */
    app_restart(bob);
    g_autoptr(GPtrArray) dismissed = gh_mls_service_list_refused_invites(bob->service, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(dismissed->len, ==, 0);
    /* mls-groups-bunker: a store whose Welcome was refused before refusals
     * were listed (the owner's 19:13 "matching key not found") holds only
     * libmarmot's failed record, and the wrap is seen, so it never comes
     * again. The next start lists it, inviter unknown, once. */
    forget_refusal_list(bob);
    app_restart(bob);
    g_autoptr(GPtrArray) earlier = gh_mls_service_list_refused_invites(bob->service, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(earlier->len, ==, 1);
    GhMlsRefusedInvite *invite = g_ptr_array_index(earlier, 0);
    g_assert_cmpstr(invite->wrapper_id, ==, g_ptr_array_index(wraps, 0));
    g_assert_null(invite->inviter);
    g_assert_true(invite->key_missing);
    g_assert_cmpint(invite->created_at, >, 0);
    g_assert_true(gh_mls_service_dismiss_refused_invite(bob->service,
                                                        g_ptr_array_index(wraps, 0), &error));
    g_assert_no_error(error);
    app_restart(bob);
    g_autoptr(GPtrArray) once = gh_mls_service_list_refused_invites(bob->service, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(once->len, ==, 0);
  }
  (void)carol;
  world_down(&w);
}

/* Invitations already received were made with the same last-resort
 * KeyPackage: the join's replacement is held while one is pending, so each
 * of them still joins; then the replacement retires the old key. */
static void
test_pending_invitations_defer_rotation(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE, BOB, CAROL };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB], *carol = &w.apps[CAROL];
  wait_published(alice);
  wait_published(bob);
  wait_published(carol);
  g_autofree gchar *ref1 = NULL;
  newest_key_package(&w.w, BOB, &ref1, NULL, NULL);
  g_autofree gchar *id1 = g_strdup(kp_id(bob));
  accept_contact(alice, BOB);
  accept_contact(carol, BOB);
  g_autoptr(GError) error = NULL;
  g_assert_nonnull(create_attempt(alice, "One", (const guint[]){ BOB }, 1, &error));
  g_assert_no_error(error);
  g_assert_nonnull(create_attempt(carol, "Two", (const guint[]){ BOB }, 1, &error));
  g_assert_no_error(error);
  InvitesWait both = { bob, 2 };
  spin_until(invites_at_least, &both, "both invitations");

  g_autofree gchar *one = invite_from(bob, ALICE);
  g_assert_nonnull(gh_mls_service_accept_invite(bob->service, one, &error));
  g_assert_no_error(error);
  /* Carol's invitation is pending: the replacement is held. */
  assert_held(&w, bob, ref1, id1);

  /* A restart keeps it held. */
  app_restart(bob);
  wait_published(bob);
  assert_held(&w, bob, ref1, id1);

  g_autofree gchar *two = invite_from(bob, CAROL);
  g_assert_nonnull(gh_mls_service_accept_invite(bob->service, two, &error));
  g_assert_no_error(error);
  /* None pending: the replacement now, and its OK retires KeyPackage 1. */
  wait_settled(bob, id1);
  g_assert_false(gh_mls_service_get_key_package_held(bob->service));
  g_assert_false(has_init_key(bob, ref1));
  world_down(&w);
}

/* Review H1, the reviewer's probe: a rotation the user asks for while an
 * invitation is pending is held; the invitation still joins; then the
 * replacement is published and retires the old key. */
static void
test_rotation_held_for_pending_invitation(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_published(alice);
  wait_published(bob);
  g_autofree gchar *ref1 = NULL;
  newest_key_package(&w.w, BOB, &ref1, NULL, NULL);
  g_autofree gchar *id1 = g_strdup(kp_id(bob));
  accept_contact(alice, BOB);
  g_autoptr(GError) error = NULL;
  g_assert_nonnull(create_attempt(alice, "One", (const guint[]){ BOB }, 1, &error));
  g_assert_no_error(error);
  InvitesWait one_wait = { bob, 1 };
  spin_until(invites_at_least, &one_wait, "the invitation");
  g_assert_true(gh_mls_service_rotate_key_package(bob->service, &error));
  g_assert_no_error(error);
  assert_held(&w, bob, ref1, id1);
  g_autofree gchar *one = invite_from(bob, ALICE);
  GhMlsGroup *joined = gh_mls_service_accept_invite(bob->service, one, &error);
  g_assert_no_error(error);
  g_assert_nonnull(joined);
  wait_settled(bob, id1);
  g_assert_false(has_init_key(bob, ref1));
  world_down(&w);
}

/* Review H1, the lifetime path: a KeyPackage older than the rotation age,
 * looked at again (here at a restart) while an invitation is pending, is
 * not replaced; the invitation joins. */
static void
test_lifetime_rotation_held(void)
{
  World w;
  world_split_lists = TRUE;
  world_key_package_lifetime = 2;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_published(alice);
  wait_published(bob);
  accept_contact(alice, BOB);
  g_autoptr(GError) error = NULL;
  g_assert_nonnull(create_attempt(alice, "One", (const guint[]){ BOB }, 1, &error));
  g_assert_no_error(error);
  InvitesWait one_wait = { bob, 1 };
  spin_until(invites_at_least, &one_wait, "the invitation");
  /* The KeyPackage Alice used (a short rotation age: read it now). */
  g_autofree gchar *ref1 = NULL;
  newest_key_package(&w.w, BOB, &ref1, NULL, NULL);
  g_autofree gchar *id1 = g_strdup(kp_id(bob));
  /* Past the rotation age; the restart's check finds it due. */
  AgedWait aged = { bob, 3 };
  spin_until(key_package_aged, &aged, "Bob's KeyPackage past its rotation age");
  app_restart(bob);
  StateWait published = { bob, GH_MLS_KEY_PACKAGE_PUBLISHED };
  spin_until(state_is, &published, "the KeyPackage state after a restart");
  assert_held(&w, bob, ref1, id1);
  g_autofree gchar *one = invite_from(bob, ALICE);
  g_assert_nonnull(gh_mls_service_accept_invite(bob->service, one, &error));
  g_assert_no_error(error);
  wait_settled(bob, id1);
  g_assert_false(has_init_key(bob, ref1));
  world_down(&w);
}

/* Review H1/M1, the cap: a replacement is held at most
 * key_package_max_hold; then it is published (its timer, no other
 * trigger) and the still-pending invitation can no longer join -- the
 * spec's bound wins over the wait. */
static void
test_hold_cap_expires(void)
{
  World w;
  world_split_lists = TRUE;
  world_key_package_max_hold = 2;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_published(alice);
  wait_published(bob);
  g_autofree gchar *ref1 = NULL;
  newest_key_package(&w.w, BOB, &ref1, NULL, NULL);
  g_autofree gchar *id1 = g_strdup(kp_id(bob));
  accept_contact(alice, BOB);
  g_autoptr(GError) error = NULL;
  g_assert_nonnull(create_attempt(alice, "One", (const guint[]){ BOB }, 1, &error));
  g_assert_no_error(error);
  InvitesWait one_wait = { bob, 1 };
  spin_until(invites_at_least, &one_wait, "the invitation");
  g_assert_true(gh_mls_service_rotate_key_package(bob->service, &error));
  g_assert_no_error(error);
  assert_held(&w, bob, ref1, id1);
  wait_settled(bob, id1);
  g_assert_false(gh_mls_service_get_key_package_held(bob->service));
  g_assert_false(has_init_key(bob, ref1));
  g_autofree gchar *one = invite_from(bob, ALICE);
  g_assert_null(gh_mls_service_accept_invite(bob->service, one, &error));
  g_assert_nonnull(error);
  world_down(&w);
}

typedef struct {
  App *app;
  const gchar *old_id;
} HeldOrNew;

static gboolean
held_or_new(gpointer data)
{
  HeldOrNew *wait = data;
  const gchar *id = kp_id(wait->app);
  return gh_mls_service_get_key_package_held(wait->app->service) ||
         (id && g_strcmp0(id, wait->old_id) != 0);
}

/* Re-review A3 (review L1): an invitation list that cannot be read counts
 * as pending, never as "none": the rotation is held; once it can be read
 * again (and none is pending) the replacement goes out. */
static void
test_invitation_listing_error_holds(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_published(alice);
  g_autofree gchar *ref1 = NULL;
  newest_key_package(&w.w, ALICE, &ref1, NULL, NULL);
  g_autofree gchar *id1 = g_strdup(kp_id(alice));
  gh_mls_service_test_fail_invitation_listing(TRUE);
  rotate(alice);
  /* The first publish may still be in flight (its other relay): the
   * rotation is looked at when it ends. */
  HeldOrNew outcome = { alice, id1 };
  spin_until(held_or_new, &outcome, "the rotation held or published");
  assert_held(&w, alice, ref1, id1);
  gh_mls_service_test_fail_invitation_listing(FALSE);
  rotate(alice);   /* looked at again */
  wait_settled(alice, id1);
  g_assert_false(gh_mls_service_get_key_package_held(alice->service));
  world_down(&w);
}

/* `key` runs an older client: a KeyPackage without the account proof on W. */
static void
inject_unproven_key_package(World *w, guint key)
{
  MarmotConfig config = marmot_config_default();
  config.allow_unproven_self = true;
  Marmot *legacy = marmot_new_with_config(marmot_storage_memory_new(), &config);
  guint8 pubkey[32];
  g_assert_true(nostr_hex2bin(pubkey, hex[key], sizeof pubkey));
  const char *relays[] = { w->w.url };
  MarmotKeyPackageResult made;
  memset(&made, 0, sizeof made);
  g_assert_cmpint(marmot_create_key_package_unsigned(legacy, pubkey, relays, 1, &made), ==,
                  MARMOT_OK);
  NostrEvent *event = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_compact(event, made.event_json, NULL), ==, 1);
  g_assert_cmpint(nostr_event_sign(event, gh_test_secret[key]), ==, 0);
  char *signed_json = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  wire_relay_inject(&w->w, signed_json);
  free(signed_json);
  marmot_key_package_result_free(&made);
  marmot_free(legacy);
}

static gboolean
invite_verdict_seen(gpointer data)
{
  App *app = data;
  return refused_signals > 0 || app->invites > 0;
}

/* A Welcome refused at strict preview keeps the key and rotates nothing; the
 * inviter's next Welcome to the same KeyPackage joins. Carol's older app has
 * only an MDK 0.8 KeyPackage, so Alice's groups with her are MDK 0.8 groups
 * and Bob's MDK 0.8 KeyPackage is the one at stake (as shipped, his adopted
 * one stays untouched throughout: nostrc-lf62). */
static void
test_failed_welcome_preserves(void)
{
  World w;
  world_split_lists = TRUE;
  kp_format = GH_MLS_KEY_PACKAGE_FORMAT_LEGACY;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_published(alice);
  wait_published(bob);
  g_autofree gchar *ref1 = NULL;
  newest_key_package(&w.w, BOB, &ref1, NULL, NULL);
  g_autofree gchar *id1 = g_strdup(kp_id(bob));
  gint64 cursor1 = key_package_cursor(bob);
  g_assert_cmpint(cursor1, >, 0);
#if GH_MLS_ADOPTED_KEY_PACKAGES
  g_autofree gchar *adopted_ref = NULL;
  newest_key_package_of(&w.w, BOB, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED, &adopted_ref, NULL, NULL);
  g_autofree gchar *adopted_id = g_strdup(
    gh_mls_service_get_key_package_id_for_format(bob->service, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED));
#endif
  inject_unproven_key_package(&w, CAROL);
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);

  /* Bob only joins groups whose members all prove their account: Alice's
   * group with Carol's older app is refused before it can be accepted. */
  g_settings_set_boolean(bob->settings, VERIFIED_ONLY, TRUE);
  refused_signals = 0;
  g_signal_connect(bob->service, "invite-refused", G_CALLBACK(on_refused), NULL);
  g_autoptr(GError) error = NULL;
  GhMlsGroup *mixed_group = create_attempt(alice, "Mixed", (const guint[]){ BOB, CAROL }, 2,
                                           &error);
  g_assert_no_error(error);
  g_assert_nonnull(mixed_group);
  g_assert_false(gh_mls_group_get_adopted(mixed_group));
  spin_until(invite_verdict_seen, bob, "Bob's verdict on the first Welcome");
  g_assert_cmpuint(refused_signals, ==, 1);
  g_assert_cmpuint(bob->invites, ==, 0);
  g_autoptr(GPtrArray) invites = gh_mls_service_list_invites(bob->service, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(invites->len, ==, 0);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(bob->service)), ==, 0);
  g_autoptr(GPtrArray) refused = gh_mls_service_list_refused_invites(bob->service, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(refused->len, ==, 1);
  GhMlsRefusedInvite *mixed = g_ptr_array_index(refused, 0);
  g_assert_cmpstr(mixed->inviter, ==, hex[ALICE]);
  g_assert_false(mixed->key_missing);
  gint state = -1;
  g_autofree gchar *reason = NULL;
  g_assert_true(processed_welcome(bob, mixed->wrapper_id, &state, &reason));
  g_assert_cmpint(state, ==, MARMOT_WELCOME_STATE_FAILED);
  g_assert_cmpstr(reason, ==, "member leaf without a valid account-identity proof");
  g_assert_true(has_init_key(bob, ref1));
  g_assert_cmpint(gh_mls_service_get_key_package_state(bob->service), ==,
                  GH_MLS_KEY_PACKAGE_PUBLISHED);
  g_assert_cmpstr(kp_id(bob), ==, id1);
  g_assert_cmpint(key_package_cursor(bob), ==, cursor1);   /* no rotation asked */
  drain();
  g_assert_cmpuint(n_key_packages(&w.w, BOB), ==, 1);

  /* Alice retries with the same KeyPackage (Bob no longer requires proofs):
   * Bob joins. */
  g_settings_set_boolean(bob->settings, VERIFIED_ONLY, FALSE);
  g_assert_nonnull(create_attempt(alice, "Again", (const guint[]){ BOB, CAROL }, 2, &error));
  g_assert_no_error(error);
  InvitesWait one = { bob, 1 };
  spin_until(invites_at_least, &one, "the second invitation");
  g_autofree gchar *again = invite_from(bob, ALICE);
  GhMlsGroup *joined = gh_mls_service_accept_invite(bob->service, again, &error);
  g_assert_no_error(error);
  g_assert_nonnull(joined);
  /* The successful join rotates; the replacement's OK retires KeyPackage 1. */
  RotatedWait done = { bob, id1 };
  spin_until(rotated, &done, "Bob's replacement after the join");
  g_assert_false(has_init_key(bob, ref1));
#if GH_MLS_ADOPTED_KEY_PACKAGES
  /* Only the MDK 0.8 format was spent: the adopted KeyPackage, its slot and
   * its key are as they were. */
  g_assert_true(has_init_key(bob, adopted_ref));
  g_assert_cmpstr(gh_mls_service_get_key_package_id_for_format(bob->service,
                                                               GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED),
                  ==, adopted_id);
  g_autoptr(GPtrArray) adopted = stored_key_packages_of(&w.w, BOB,
                                                        GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED);
  g_assert_cmpuint(adopted->len, ==, 1);
#endif
  world_down(&w);
  kp_format = KP_FORMAT_DEFAULT;
}

#if GH_MLS_ADOPTED_KEY_PACKAGES
typedef struct {
  App *app;
  GhMlsKeyPackageFormat format;
  const gchar *old_id;
} FormatWait;

static gboolean
format_replaced(gpointer data)
{
  FormatWait *wait = data;
  const gchar *id = gh_mls_service_get_key_package_id_for_format(wait->app->service,
                                                                 wait->format);
  return id && g_strcmp0(id, wait->old_id) != 0 &&
         gh_mls_service_get_key_package_state(wait->app->service) ==
           GH_MLS_KEY_PACKAGE_PUBLISHED;
}

/* nostrc-lf62: the two formats' lifecycles are independent. Bob publishes
 * one KeyPackage of each, in its own `d` slot. Joining an MDK 0.8 group
 * (Carol's older app has only that format) spends and replaces his MDK 0.8
 * KeyPackage only: its OK retires the old MDK 0.8 key, never the adopted
 * one, whose event stays the one published. Joining an adopted group spends
 * the adopted one: its replacement retires the old adopted key, and an MDK
 * 0.8 replacement comes along, so the MDK 0.8 event stays the account's
 * newest (a slot-blind legacy reader still finds one it can use). The slots
 * never change. */
static void
test_formats_own_lifecycle(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_published(alice);
  wait_published(bob);
  const GhMlsKeyPackageFormat A = GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED;
  const GhMlsKeyPackageFormat L = GH_MLS_KEY_PACKAGE_FORMAT_LEGACY;
  g_autofree gchar *a_ref1 = NULL, *a_d = NULL, *l_ref1 = NULL, *l_d = NULL;
  newest_key_package_of(&w.w, BOB, A, &a_ref1, &a_d, NULL);
  newest_key_package_of(&w.w, BOB, L, &l_ref1, &l_d, NULL);
  g_assert_cmpstr(a_d, !=, l_d);
  g_assert_cmpint(newest_key_package_format(&w.w, BOB), ==, L);
  g_autofree gchar *a_id1 = g_strdup(gh_mls_service_get_key_package_id_for_format(bob->service, A));
  g_autofree gchar *l_id1 = g_strdup(gh_mls_service_get_key_package_id_for_format(bob->service, L));
  inject_unproven_key_package(&w, CAROL);
  accept_contact(alice, BOB);
  accept_contact(alice, CAROL);

  /* An MDK 0.8 group: Bob's MDK 0.8 KeyPackage is spent and replaced. */
  g_autoptr(GError) error = NULL;
  GhMlsGroup *older = create_attempt(alice, "Older", (const guint[]){ BOB, CAROL }, 2, &error);
  g_assert_no_error(error);
  g_assert_false(gh_mls_group_get_adopted(older));
  InvitesWait one = { bob, 1 };
  spin_until(invites_at_least, &one, "the MDK 0.8 group's invitation");
  g_autofree gchar *first = invite_from(bob, ALICE);
  g_assert_nonnull(gh_mls_service_accept_invite(bob->service, first, &error));
  g_assert_no_error(error);
  FormatWait legacy_done = { bob, L, l_id1 };
  spin_until(format_replaced, &legacy_done, "Bob's MDK 0.8 replacement");
  wait_published(bob);   /* the first OK may be H's: W keeps it too */
  g_assert_false(has_init_key(bob, l_ref1));
  g_assert_true(has_init_key(bob, a_ref1));
  g_assert_cmpstr(gh_mls_service_get_key_package_id_for_format(bob->service, A), ==, a_id1);
  drain();
  g_autoptr(GPtrArray) adopted_now = stored_key_packages_of(&w.w, BOB, A);
  g_assert_cmpuint(adopted_now->len, ==, 1);
  g_autofree gchar *l_ref2 = NULL, *l_d2 = NULL;
  newest_key_package_of(&w.w, BOB, L, &l_ref2, &l_d2, NULL);
  g_assert_cmpstr(l_d2, ==, l_d);
  g_assert_true(has_init_key(bob, l_ref2));

  /* An adopted group: the adopted KeyPackage is spent; both formats are
   * replaced, each in its slot, the MDK 0.8 one the newer again. */
  bob->invites = 0;
  g_autofree gchar *l_id2 = g_strdup(gh_mls_service_get_key_package_id_for_format(bob->service, L));
  GhMlsGroup *newer = create_attempt(alice, "Newer", (const guint[]){ BOB }, 1, &error);
  g_assert_no_error(error);
  g_assert_true(gh_mls_group_get_adopted(newer));
  spin_until(invites_at_least, &one, "the adopted group's invitation");
  g_autofree gchar *second = invite_from(bob, ALICE);
  g_assert_nonnull(gh_mls_service_accept_invite(bob->service, second, &error));
  g_assert_no_error(error);
  FormatWait adopted_done = { bob, A, a_id1 };
  spin_until(format_replaced, &adopted_done, "Bob's adopted replacement");
  FormatWait legacy_along = { bob, L, l_id2 };
  spin_until(format_replaced, &legacy_along, "the MDK 0.8 replacement along with it");
  wait_published(bob);
  g_assert_false(has_init_key(bob, a_ref1));
  g_assert_false(has_init_key(bob, l_ref2));
  g_autofree gchar *a_ref2 = NULL, *a_d2 = NULL, *l_ref3 = NULL, *l_d3 = NULL;
  newest_key_package_of(&w.w, BOB, A, &a_ref2, &a_d2, NULL);
  newest_key_package_of(&w.w, BOB, L, &l_ref3, &l_d3, NULL);
  g_assert_cmpstr(a_d2, ==, a_d);
  g_assert_cmpstr(l_d3, ==, l_d);
  g_assert_true(has_init_key(bob, a_ref2));
  g_assert_true(has_init_key(bob, l_ref3));
  g_assert_cmpint(newest_key_package_format(&w.w, BOB), ==, L);
  world_down(&w);
}

typedef struct {
  App *app;
  GhMlsKeyPackageFormat format;
} FormatPublishedWait;

static gboolean
format_confirmed(gpointer data)
{
  FormatPublishedWait *wait = data;
  return gh_mls_service_get_key_package_id_for_format(wait->app->service, wait->format) != NULL;
}

/* Review M1, updated for nostrc-cyxb: Bob upgrades with an invitation
 * pending. His first adopted KeyPackage has nothing to protect (no adopted
 * KP was published before) and goes out. nostrc-cyxb: MDK 0.8 and 0.9 are
 * slot-blind and would pick the adopted event as the newest kind 30443. So
 * the MDK 0.8 companion is forced out alongside the adopted one even though
 * the pending invitation creates a hold: key_package_publish creates new
 * keys and the old ones remain in libmarmot's store, so the pending
 * invitation still opens when its Welcome arrives. */
static void
test_upgrade_companion_held(void)
{
  World w;
  world_split_lists = TRUE;
  world_legacy_only = TRUE;   /* before the upgrade */
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_published(alice);
  wait_published(bob);
  accept_contact(alice, BOB);
  g_autoptr(GError) error = NULL;
  GhMlsGroup *older = create_attempt(alice, "One", (const guint[]){ BOB }, 1, &error);
  g_assert_no_error(error);
  g_assert_false(gh_mls_group_get_adopted(older));
  InvitesWait one = { bob, 1 };
  spin_until(invites_at_least, &one, "the invitation");
  g_autofree gchar *wrapper = invite_from(bob, ALICE);

  world_legacy_only = FALSE;  /* the upgrade */
  app_restart(bob);
  /* nostrc-cyxb: both formats go out; the MDK 0.8 one stays the newest. */
  FormatCountWait legacy = { &w.w, BOB, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, 2 };
  spin_until(format_count_reached, &legacy, "the MDK 0.8 KeyPackage forced alongside adopted");
  FormatCountWait legacy_h = { &w.h, BOB, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, 2 };
  spin_until(format_count_reached, &legacy_h, "the companion KeyPackage on the other relay");
  FormatCountWait adopted_h = { &w.h, BOB, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED, 1 };
  spin_until(format_count_reached, &adopted_h, "the adopted KeyPackage on the other relay");
  FormatPublishedWait confirmed = { bob, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED };
  spin_until(format_confirmed, &confirmed, "Bob's adopted KeyPackage confirmed");
  wait_published(bob);
  g_assert_false(gh_mls_service_get_key_package_held(bob->service));
  g_assert_cmpint(newest_key_package_format(&w.w, BOB), ==, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
  g_assert_cmpint(newest_key_package_format(&w.h, BOB), ==, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);

  /* The pending invitation still opens: the old legacy keys are in the store. */
  g_assert_nonnull(gh_mls_service_accept_invite(bob->service, wrapper, &error));
  g_assert_no_error(error);
  world_down(&w);
}

/* Review finding 2: after any adopted publish the legacy one must end up
 * newer on *every* write relay, even when one relay rejects the companion
 * legacy the first time.  The retry publishes a newer legacy that covers
 * every relay. */
static void
test_upgrade_companion_partial_relay_failure(void)
{
  World w;
  world_split_lists = TRUE;
  world_legacy_only = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_published(alice);
  wait_published(bob);
  accept_contact(alice, BOB);
  g_autoptr(GError) error = NULL;
  g_assert_nonnull(create_attempt(alice, "Pending", (const guint[]){ BOB }, 1, &error));
  g_assert_no_error(error);
  InvitesWait one = { bob, 1 };
  spin_until(invites_at_least, &one, "the pending invitation");
  g_autofree gchar *old_ref = NULL;
  newest_key_package_of(&w.w, BOB, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, &old_ref, NULL, NULL);

  /* H accepts adopted but rejects legacy; W accepts both. The first legacy
   * OK is not enough to declare the pair repaired on H. */
  world_legacy_only = FALSE;
  w.h.refuse_legacy_key_packages = TRUE;
  app_restart(bob);
  FormatCountWait adopted_h = { &w.h, BOB, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED, 1 };
  spin_until(format_count_reached, &adopted_h, "adopted KP on H");
  FormatCountWait legacy_w = { &w.w, BOB, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, 2 };
  spin_until(format_count_reached, &legacy_w, "legacy KP on W");
  CountWait rejected_h = { &w.h, BOB, 1 };
  spin_until(relay_rejected, &rejected_h, "legacy rejection on H");
  g_assert_cmpint(newest_key_package_format(&w.h, BOB), ==,
                  GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED);
  spin_until(legacy_repair_recorded, bob, "the per-relay repair recorded");
  w.h.refuse_legacy_key_packages = FALSE;
  app_restart(bob); /* repair must survive the invitation hold and a restart */
  FormatCountWait legacy_h = { &w.h, BOB, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, 2 };
  spin_until(format_count_reached, &legacy_h, "legacy repair on H");
  wait_published(bob);
  g_assert_cmpint(newest_key_package_format(&w.w, BOB), ==, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
  g_assert_cmpint(newest_key_package_format(&w.h, BOB), ==, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
  g_assert_true(has_init_key(bob, old_ref));
  world_down(&w);
}

static gint
held_key_package_index(GhTestSigner *signer, GhMlsKeyPackageFormat format)
{
  for (guint i = 0; i < signer->held->len; i++) {
    GDBusMethodInvocation *invocation = g_ptr_array_index(signer->held, i);
    if (g_strcmp0(g_dbus_method_invocation_get_method_name(invocation), "SignEvent") != 0)
      continue;
    const gchar *input, *peer, *npub;
    g_variant_get(g_dbus_method_invocation_get_parameters(invocation), "(&s&s&s)",
                  &input, &peer, &npub);
    (void)peer;
    (void)npub;
    NostrEvent *event = nostr_event_new();
    gboolean match = nostr_event_deserialize_compact(event, input, NULL) == 1 &&
                     nostr_event_get_kind(event) == 30443 &&
                     key_package_format(event) == format;
    nostr_event_free(event);
    if (match)
      return (gint)i;
  }
  return -1;
}

static gboolean
both_key_packages_held(gpointer data)
{
  GhTestSigner *signer = data;
  return held_key_package_index(signer, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED) >= 0 &&
         held_key_package_index(signer, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY) >= 0;
}

static void
answer_held_signer(GhTestSigner *signer, guint index, gboolean deny)
{
  GDBusMethodInvocation *invocation = g_ptr_array_steal_index(signer->held, index);
  gboolean before = signer->deny;
  signer->deny = deny;
  gh_test_signer_answer(signer, invocation);
  signer->deny = before;
  g_object_unref(invocation);
}

static gboolean kept_on(WireRelay *relay, const gchar *id);

typedef struct {
  App *app;
  const gchar *previous_id;
} LegacyOnBothWait;

static gboolean
legacy_on_both(gpointer data)
{
  LegacyOnBothWait *wait = data;
  const gchar *id = gh_mls_service_get_key_package_id_for_format(
    wait->app->service, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
  return id && g_strcmp0(id, wait->previous_id) != 0 &&
         kept_on(&wait->app->world->w, id) && kept_on(&wait->app->world->h, id);
}

static void
check_companion_signer_failure(gboolean adopted_first)
{
  World w;
  world_split_lists = TRUE;
  world_legacy_only = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *bob = &w.apps[BOB];
  wait_published(bob);
  /* Restart cancels outstanding publishes; W alone does not establish H's baseline. */
  LegacyOnBothWait legacy = { bob, NULL };
  spin_until(legacy_on_both, &legacy, "initial legacy KeyPackage on W and H");
  g_autofree gchar *initial_id = g_strdup(gh_mls_service_get_key_package_id_for_format(
    bob->service, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY));

  w.signer.hold_key_packages = TRUE;
  world_legacy_only = FALSE;
  app_restart(bob);
  spin_until(both_key_packages_held, &w.signer, "both KeyPackage signatures");
  if (adopted_first) {
    answer_held_signer(&w.signer,
                       held_key_package_index(&w.signer, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED),
                       FALSE);
    FormatPublishedWait adopted = { bob, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED };
    spin_until(format_confirmed, &adopted, "adopted confirmed before legacy denial");
    answer_held_signer(&w.signer,
                       held_key_package_index(&w.signer, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY), TRUE);
  } else {
    answer_held_signer(&w.signer,
                       held_key_package_index(&w.signer, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY), TRUE);
    answer_held_signer(&w.signer,
                       held_key_package_index(&w.signer, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED),
                       FALSE);
  }
  w.signer.hold_key_packages = FALSE;
  legacy.previous_id = initial_id;
  spin_until(legacy_on_both, &legacy, "legacy repair on W and H after signer denial");
  wait_published(bob);
  g_assert_cmpint(newest_key_package_format(&w.w, BOB), ==, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
  g_assert_cmpint(newest_key_package_format(&w.h, BOB), ==, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
  world_down(&w);
}

static void
test_companion_signer_fails_before_adopted(void)
{
  check_companion_signer_failure(FALSE);
}

static void
test_companion_signer_fails_after_adopted(void)
{
  check_companion_signer_failure(TRUE);
}

/* Review finding 3: a forced companion that fails (signer refused or every
 * relay rejected) must not suppress retirement on a later ordinary publish.
 * keep_old_keys is cleared on every failure path. */
static void
test_forced_companion_failure_clears_keep_old_keys(void)
{
  World w;
  world_split_lists = TRUE;
  world_legacy_only = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_published(alice);
  wait_published(bob);

  accept_contact(alice, BOB);
  g_autoptr(GError) error = NULL;
  create_attempt(alice, "Pending", (const guint[]){ BOB }, 1, &error);
  g_assert_no_error(error);
  InvitesWait one = { bob, 1 };
  spin_until(invites_at_least, &one, "the pending invitation");
  g_autofree gchar *wrapper = invite_from(bob, ALICE);

  g_autofree gchar *old_legacy_ref = NULL;
  newest_key_package_of(&w.w, BOB, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, &old_legacy_ref, NULL, NULL);
  g_assert_true(has_init_key(bob, old_legacy_ref));

  /* The adopted event is accepted, but both relays refuse the forced
   * legacy companion. Declining ends the hold before the ordinary retry. */
  world_legacy_only = FALSE;
  w.w.refuse_legacy_key_packages = w.h.refuse_legacy_key_packages = TRUE;
  app_restart(bob);
  FormatPublishedWait adopted_ok = { bob, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED };
  spin_until(format_confirmed, &adopted_ok, "adopted confirmed");
  wait_state(bob, GH_MLS_KEY_PACKAGE_FAILED);
  g_assert_true(has_init_key(bob, old_legacy_ref));
  g_assert_true(gh_mls_service_decline_invite(bob->service, wrapper, &error));
  g_assert_no_error(error);
  w.w.refuse_legacy_key_packages = w.h.refuse_legacy_key_packages = FALSE;
  FormatCountWait repaired = { &w.w, BOB, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, 2 };
  spin_until(format_count_reached, &repaired, "ordinary legacy retry");
  wait_published(bob);

  /* The normal retry's confirm retires the old legacy key: keep_old_keys
   * was cleared by the failure path, so the confirm is not suppressed. */
  g_autofree gchar *new_legacy_ref = NULL;
  newest_key_package_of(&w.w, BOB, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, &new_legacy_ref, NULL, NULL);
  g_assert_cmpstr(old_legacy_ref, !=, new_legacy_ref);
  g_assert_false(has_init_key(bob, old_legacy_ref));
  world_down(&w);
}

/* Review finding 4: after a forced companion confirmed with keep_old_keys,
 * the old init keys must be retired when the invitation hold ends (decline
 * or cap expiry).  They must not linger until the next 28-day rotation. */
static void
test_upgrade_companion_deferred_retirement(void)
{
  World w;
  world_split_lists = TRUE;
  world_legacy_only = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_published(alice);
  wait_published(bob);
  accept_contact(alice, BOB);
  g_autoptr(GError) error = NULL;
  create_attempt(alice, "One", (const guint[]){ BOB }, 1, &error);
  g_assert_no_error(error);
  InvitesWait one = { bob, 1 };
  spin_until(invites_at_least, &one, "the invitation");
  g_autofree gchar *wrapper = invite_from(bob, ALICE);

  /* Record the old legacy ref before upgrade. */
  g_autofree gchar *old_legacy_ref = NULL;
  newest_key_package_of(&w.w, BOB, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, &old_legacy_ref, NULL, NULL);
  g_assert_true(has_init_key(bob, old_legacy_ref));

  /* Upgrade Bob: both formats go out with keep_old_keys for legacy. */
  world_legacy_only = FALSE;
  app_restart(bob);
  FormatCountWait legacy = { &w.w, BOB, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, 2 };
  spin_until(format_count_reached, &legacy, "the forced companion");
  FormatPublishedWait confirmed = { bob, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED };
  spin_until(format_confirmed, &confirmed, "adopted confirmed");
  wait_published(bob);

  /* The old legacy key is still alive (kept for the pending invitation),
   * including across a service/store restart. */
  g_assert_true(has_init_key(bob, old_legacy_ref));
  app_restart(bob);
  wait_published(bob);
  g_assert_true(has_init_key(bob, old_legacy_ref));

  /* Decline the invitation: the hold ends. */
  g_assert_true(gh_mls_service_decline_invite(bob->service, wrapper, &error));
  g_assert_no_error(error);

  /* After decline, key_package_maybe_publish runs the deferred retirement:
   * the old legacy init key must now be gone. */
  g_assert_false(has_init_key(bob, old_legacy_ref));
  world_down(&w);
}

typedef struct {
  App *app;
  const gchar *ref;
} KeyRetiredWait;

static gboolean
key_retired(gpointer data)
{
  KeyRetiredWait *wait = data;
  return !has_init_key(wait->app, wait->ref);
}

static void
test_upgrade_companion_hold_cap_retires(void)
{
  World w;
  world_split_lists = TRUE;
  world_legacy_only = TRUE;
  world_key_package_max_hold = 2;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  wait_published(alice);
  wait_published(bob);
  accept_contact(alice, BOB);
  g_autoptr(GError) error = NULL;
  g_assert_nonnull(create_attempt(alice, "Pending", (const guint[]){ BOB }, 1, &error));
  g_assert_no_error(error);
  InvitesWait one = { bob, 1 };
  spin_until(invites_at_least, &one, "the pending invitation");
  g_autofree gchar *old_ref = NULL;
  newest_key_package_of(&w.w, BOB, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, &old_ref, NULL, NULL);

  world_legacy_only = FALSE;
  app_restart(bob);
  FormatCountWait companion = { &w.w, BOB, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, 2 };
  spin_until(format_count_reached, &companion, "the forced companion");
  wait_published(bob);
  g_assert_true(has_init_key(bob, old_ref));
  KeyRetiredWait retired = { bob, old_ref };
  spin_until(key_retired, &retired, "old legacy key retired at hold cap");
  world_down(&w);
}

/* `key`'s deletion requests (kind 5) any client sent the relay. */
static GPtrArray *
deletions_on(WireRelay *relay, guint key)
{
  GPtrArray *all = published(relay, 5);
  for (guint i = all->len; i > 0; i--)
    if (g_strcmp0(nostr_event_get_pubkey(g_ptr_array_index(all, i - 1)), hex[key]) != 0)
      g_ptr_array_remove_index(all, i - 1);
  return all;
}

typedef struct {
  WireRelay *relay;
  guint key;
  guint count;
} DeletionWait;

static gboolean
deletions_reached(gpointer data)
{
  DeletionWait *wait = data;
  g_autoptr(GPtrArray) all = deletions_on(wait->relay, wait->key);
  return all->len >= wait->count;
}

/* The id of a kept event's JSON (transfer full). */
static gchar *
event_id_of_json(const gchar *json)
{
  NostrEvent *event = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_compact(event, json, NULL), ==, 1);
  gchar *id = event_id_dup(event);
  nostr_event_free(event);
  return id;
}

/* The kind-30443 events of `key` in `format` any client sent the relay:
 * the newest's created_at (0: none). */
static gint64
newest_sent_created_at(WireRelay *relay, guint key, GhMlsKeyPackageFormat format)
{
  g_autoptr(GPtrArray) sent = published(relay, 30443);
  gint64 newest = 0;
  for (guint i = 0; i < sent->len; i++) {
    NostrEvent *event = g_ptr_array_index(sent, i);
    if (g_strcmp0(nostr_event_get_pubkey(event), hex[key]) == 0 &&
        key_package_format(event) == format)
      newest = MAX(newest, nostr_event_get_created_at(event));
  }
  return newest;
}

typedef struct {
  App *app;
  const gchar *ref;
  WireRelay *relays[2];
} KeyGoneOnDeletion;

/* The keys gone; checked the moment they go: by then a relay that honours
 * NIP-09 has applied the request (it answers OK only after). */
static gboolean
init_key_gone_after_deletion(gpointer data)
{
  KeyGoneOnDeletion *wait = data;
  if (has_init_key(wait->app, wait->ref))
    return FALSE;
  guint emptied = 0;
  for (guint i = 0; i < G_N_ELEMENTS(wait->relays); i++) {
    g_autoptr(GPtrArray) left = stored_key_packages_of(wait->relays[i], wait->app->key,
                                                      GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
    emptied += left->len == 0;
  }
  g_assert_cmpuint(emptied, >=, 1);
  return TRUE;
}

typedef struct {
  WireRelay *relays[2];
  guint key;
} NoLegacyWait;

static gboolean
no_legacy_left(gpointer data)
{
  NoLegacyWait *wait = data;
  for (guint i = 0; i < G_N_ELEMENTS(wait->relays); i++) {
    g_autoptr(GPtrArray) left = stored_key_packages_of(wait->relays[i], wait->key,
                                                      GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
    if (left->len > 0)
      return FALSE;
  }
  return TRUE;
}

#define LEGACY_KEY_PACKAGES "mls-legacy-key-packages"

/* Whether the relay keeps the event id. */
static gboolean
kept_on(WireRelay *relay, const gchar *id)
{
  for (guint i = 0; i < relay->stored->len; i++)
    if (g_strcmp0(((WireStored *)g_ptr_array_index(relay->stored, i))->id, id) == 0)
      return TRUE;
  return FALSE;
}

/* Each format's current KeyPackage is kept on both write relays, W and H.
 * wait_published() waits for W only; the service still publishes to H
 * after W answered, so a test that changes how the relays answer must wait
 * for both first, or H answers the changed way. */
static gboolean
current_key_packages_on_both(gpointer data)
{
  App *app = data;
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    const gchar *id = gh_mls_service_get_key_package_id_for_format(app->service, f);
    if (id && (!kept_on(&app->world->w, id) || !kept_on(&app->world->h, id)))
      return FALSE;
  }
  return TRUE;
}

typedef struct {
  World *world;
  guint formats;
} MigratedWait;

static gboolean
migration_format_enabled(guint format)
{
  return format == GH_MLS_KEY_PACKAGE_FORMAT_LEGACY || GH_MLS_ADOPTED_KEY_PACKAGES;
}

static gboolean
migrated_on_new_relay(gpointer data)
{
  MigratedWait *wait = data;
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!migration_format_enabled(f)) continue;
    FormatCountWait on_new = { &wait->world->x, ALICE, f, 1 };
    if (!format_count_reached(&on_new)) return FALSE;
  }
  return TRUE;
}

static gboolean
old_key_packages_deleted(gpointer data)
{
  MigratedWait *wait = data;
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!migration_format_enabled(f)) continue;
    g_autoptr(GPtrArray) w = stored_key_packages_of(&wait->world->w, ALICE, f);
    g_autoptr(GPtrArray) h = stored_key_packages_of(&wait->world->h, ALICE, f);
    if (w->len || h->len) return FALSE;
  }
  return TRUE;
}

/* A changed 10002 moves both existing slots, not their MLS keys. An OK from
 * every new relay for both formats precedes NIP-09 on the retired relays. */
static void
test_write_relay_migration(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_published(alice);
  spin_until(current_key_packages_on_both, alice, "both existing slots on old write relays");
  drain();
  /* Emulate a store written before reconciliation existed. Its legacy
   * KeyPackage info, not the new snapshot, must recover the old relay set. */
  g_autoptr(GError) store_error = NULL;
  MarmotStorage *storage = gh_store_marmot_new(alice->store, &store_error);
  g_assert_no_error(store_error);
  g_assert_nonnull(storage);
  guint8 owner[32];
  g_assert_true(nostr_hex2bin(owner, hex[ALICE], sizeof owner));
  MarmotError deleted = storage->mls_delete(storage->ctx, "gh/key-package-write-relays", owner,
                                             sizeof owner);
  g_assert_true(deleted == MARMOT_OK || deleted == MARMOT_ERR_STORAGE_NOT_FOUND);
  marmot_storage_free(storage);
  app_restart(alice);
  wait_published(alice);
  const guint formats = GH_MLS_ADOPTED_KEY_PACKAGES ? 2 : 1;
  gchar *refs[GH_MLS_KEY_PACKAGE_N_FORMATS] = { NULL };
  gchar *slots[GH_MLS_KEY_PACKAGE_N_FORMATS] = { NULL };
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!migration_format_enabled(f)) continue;
    newest_key_package_of(&w.w, ALICE, f, &refs[f], &slots[f], NULL);
    g_assert_true(has_init_key(alice, refs[f]));
  }
  w.w.nip09 = w.h.nip09 = TRUE;
  w.x.hold_oks = TRUE;
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("r", w.x.url, "write", NULL));
  nostr_tags_append(tags, nostr_tag_new("r", w.r.url, "read", NULL));
  g_autofree gchar *list = sign_event(ALICE, 10002, real_now(), "", tags);
  wire_relay_inject(&w.e, list);
  MigratedWait migrated = { &w, formats };
  spin_until(migrated_on_new_relay, &migrated, "both unchanged slots on the new relay");
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!migration_format_enabled(f)) continue;
    g_autofree gchar *ref = NULL, *d = NULL, *json = NULL;
    newest_key_package_of(&w.x, ALICE, f, &ref, &d, &json);
    g_assert_cmpstr(ref, ==, refs[f]);
    g_assert_cmpstr(d, ==, slots[f]);
    g_assert_true(has_init_key(alice, refs[f]));
    g_assert_cmpint(marmot_validate_key_package_event_json(json,
                                                           f == GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED
                                                             ? MARMOT_KEY_PACKAGE_PROFILE_ADOPTED
                                                             : MARMOT_KEY_PACKAGE_PROFILE_MDK_0_8, 0,
                                                           NULL, NULL), ==, MARMOT_OK);
  }
  drain();
  g_assert_cmpuint(w.w.deleted + w.h.deleted, ==, 0);
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!migration_format_enabled(f)) continue;
    g_autoptr(GPtrArray) old = stored_key_packages_of(&w.w, ALICE, f);
    g_assert_cmpuint(old->len, ==, 1);
  }
  wire_relay_release_oks(&w.x);
  spin_until(old_key_packages_deleted, &migrated, "NIP-09 retired both old relay slots");
  g_assert_cmpuint(w.w.deleted, ==, formats);
  g_assert_cmpuint(w.h.deleted, ==, formats);
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!migration_format_enabled(f)) continue;
    g_assert_true(has_init_key(alice, refs[f]));
    g_free(refs[f]);
    g_free(slots[f]);
  }
  world_down(&w);
}

typedef struct {
  World *world;
  guint sent;
  gint64 created_at;
  gint kind;
} ListUpdateStream;

static gboolean
send_next_unchanged_list_update(gpointer data)
{
  ListUpdateStream *stream = data;
  NostrTags *tags = nostr_tags_new(0);
  if (stream->kind == 10050)
    nostr_tags_append(tags, nostr_tag_new("relay", stream->world->x.url, NULL));
  else
    nostr_tags_append(tags, nostr_tag_new("r", stream->world->x.url, "write", NULL));
  g_autofree gchar *json = sign_event(ALICE, stream->kind, stream->created_at + stream->sent,
                                      "", tags);
  wire_relay_inject(&stream->world->e, json);
  stream->sent++;
  return stream->sent < 40 ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

/* Inbox-list activity and no-op 10002 republishes must not postpone a
 * pending write-list migration. The final update arrives around 800 ms;
 * both slots must be on X while the signed stream is still arriving. */
static void
test_write_relay_migration_unchanged_list_stream(gint kind)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_published(alice);
  spin_until(current_key_packages_on_both, alice, "both slots before inbox update stream");
  gchar *refs[GH_MLS_KEY_PACKAGE_N_FORMATS] = { NULL };
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++)
    if (migration_format_enabled(f))
      newest_key_package_of(&w.w, ALICE, f, &refs[f], NULL, NULL);
  w.w.nip09 = w.h.nip09 = TRUE;
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("r", w.x.url, "write", NULL));
  g_autofree gchar *list = sign_event(ALICE, 10002, real_now(), "", tags);
  wire_relay_inject(&w.e, list);

  ListUpdateStream stream = { &w, 0, kind == 10050 ? real_now() - 1000 : real_now() + 1,
                              kind };
  MigratedWait migrated = { &w, 2 };
  gint64 started_us = g_get_monotonic_time();
  gint64 first_published_us = 0;
  gboolean expired = FALSE;
  guint updates = g_timeout_add(20, send_next_unchanged_list_update, &stream);
  guint deadline = g_timeout_add_seconds(5, gh_test_deadline_hit, &expired);
  guint tick = g_timeout_add(10, gh_test_tick, NULL);
  while (stream.sent < 40 && !expired) {
    g_main_context_iteration(NULL, TRUE);
    if (!first_published_us && migrated_on_new_relay(&migrated))
      first_published_us = g_get_monotonic_time();
  }
  g_source_remove(tick);
  if (stream.sent < 40)
    g_source_remove(updates);
  if (!expired)
    g_source_remove(deadline);
  g_assert_cmpuint(stream.sent, ==, 40);
  g_assert_cmpint(first_published_us, >, 0);
  g_assert_cmpint(first_published_us - started_us, <, 700 * 1000);
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!migration_format_enabled(f)) continue;
    g_autofree gchar *ref = NULL;
    newest_key_package_of(&w.x, ALICE, f, &ref, NULL, NULL);
    g_assert_cmpstr(ref, ==, refs[f]);
    g_autoptr(GPtrArray) on_new = stored_key_packages_of(&w.x, ALICE, f);
    g_assert_cmpuint(on_new->len, ==, 1); /* no republish storm */
    g_free(refs[f]);
  }
  world_down(&w);
}

static void
test_write_relay_migration_inbox_stream(void)
{
  test_write_relay_migration_unchanged_list_stream(10050);
}

static void
test_write_relay_migration_noop_write_stream(void)
{
  test_write_relay_migration_unchanged_list_stream(10002);
}

static gboolean
retired_migration_relays_deleted(gpointer data)
{
  World *w = data;
  WireRelay *retired[] = { &w->w, &w->h, &w->x };
  for (guint i = 0; i < G_N_ELEMENTS(retired); i++)
    for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
      if (!migration_format_enabled(f)) continue;
      g_autoptr(GPtrArray) left = stored_key_packages_of(retired[i], ALICE, f);
      if (left->len) return FALSE;
    }
  return TRUE;
}

static void
release_one_held_ok(WireRelay *relay)
{
  g_assert_cmpuint(relay->held_oks->len, >, 0);
  WireHeldOk *held = g_ptr_array_index(relay->held_oks, 0);
  g_assert_cmpint(soup_websocket_connection_get_state(held->connection), ==,
                  SOUP_WEBSOCKET_STATE_OPEN);
  wire_send_ok(held->connection, held->id, TRUE, held->message);
  g_ptr_array_remove_index(relay->held_oks, 0);
}

/* A partial B acknowledgement must not make B disappear from the durable
 * coverage set. After a restart, C's OKs retire both A and B. */
static void
test_write_relay_migration_rapid(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_published(alice);
  spin_until(current_key_packages_on_both, alice, "both slots on initial relays");
  gchar *refs[GH_MLS_KEY_PACKAGE_N_FORMATS] = { NULL };
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++)
    if (migration_format_enabled(f))
      newest_key_package_of(&w.w, ALICE, f, &refs[f], NULL, NULL);
  w.w.nip09 = w.h.nip09 = w.x.nip09 = TRUE;
  w.x.hold_oks = TRUE;
  NostrTags *b_tags = nostr_tags_new(0);
  nostr_tags_append(b_tags, nostr_tag_new("r", w.x.url, "write", NULL));
  g_autofree gchar *b = sign_event(ALICE, 10002, real_now(), "", b_tags);
  wire_relay_inject(&w.e, b);
  MigratedWait migrated = { &w, 2 };
  spin_until(migrated_on_new_relay, &migrated, "both slots on intermediate relay");
  release_one_held_ok(&w.x); /* the other format remains unacknowledged */
  drain();
  w.r.hold_oks = TRUE;
  NostrTags *c_tags = nostr_tags_new(0);
  nostr_tags_append(c_tags, nostr_tag_new("r", w.r.url, "write", NULL));
  g_autofree gchar *c = sign_event(ALICE, 10002, real_now() + 1, "", c_tags);
  wire_relay_inject(&w.e, c);
  app_restart(alice); /* B's candidate record, not in-memory state, must survive */
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!migration_format_enabled(f)) continue;
    FormatCountWait on_c = { &w.r, ALICE, f, 1 };
    spin_until(format_count_reached, &on_c, "unchanged slot on final relay");
    g_autofree gchar *ref = NULL;
    newest_key_package_of(&w.r, ALICE, f, &ref, NULL, NULL);
    g_assert_cmpstr(ref, ==, refs[f]);
    g_assert_true(has_init_key(alice, refs[f]));
  }
  g_assert_cmpuint(w.w.deleted + w.h.deleted + w.x.deleted, ==, 0);
  wire_relay_release_oks(&w.r);
  spin_until(retired_migration_relays_deleted, &w, "NIP-09 removed A and B after C ACK");
  g_assert_cmpuint(w.w.deleted, ==, 2);
  g_assert_cmpuint(w.h.deleted, ==, 2);
  g_assert_cmpuint(w.x.deleted, ==, 2);
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!migration_format_enabled(f)) continue;
    g_assert_true(has_init_key(alice, refs[f]));
    g_free(refs[f]);
  }
  world_down(&w);
}

/* A signed 10002 with no write entries is a withdrawal, unlike discovery
 * that has not yet returned a list. It requires no replacement relay ACK. */
static void
test_write_relay_migration_empty(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_published(alice);
  spin_until(current_key_packages_on_both, alice, "both slots before empty write list");
  gchar *refs[GH_MLS_KEY_PACKAGE_N_FORMATS] = { NULL };
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++)
    if (migration_format_enabled(f))
      newest_key_package_of(&w.w, ALICE, f, &refs[f], NULL, NULL);
  w.w.nip09 = w.h.nip09 = TRUE;
  w.w.hold_oks = w.h.hold_oks = TRUE;
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("r", w.r.url, "read", NULL));
  g_autofree gchar *empty = sign_event(ALICE, 10002, real_now(), "", tags);
  wire_relay_inject(&w.e, empty);
  MigratedWait migrated = { &w, 2 };
  spin_until(old_key_packages_deleted, &migrated, "empty write set removed old slots");
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!migration_format_enabled(f)) continue;
    g_assert_true(has_init_key(alice, refs[f]));
    g_autoptr(GPtrArray) read_only = stored_key_packages_of(&w.r, ALICE, f);
    g_assert_cmpuint(read_only->len, ==, 0);
  }
  wire_relay_release_oks(&w.w);
  wire_relay_release_oks(&w.h);
  drain();
  app_restart(alice);
  drain();
  g_assert_true(old_key_packages_deleted(&migrated));
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!migration_format_enabled(f)) continue;
    g_assert_true(has_init_key(alice, refs[f]));
    g_free(refs[f]);
  }
  world_down(&w);
}

typedef struct {
  WireRelay *relays;
  guint count;
} CandidateCleanupWait;

typedef struct {
  MarmotStorage *storage;
  guint8 owner[32];
} CandidateRecordWait;

static gboolean
candidate_record_cleared(gpointer data)
{
  CandidateRecordWait *wait = data;
  guint8 *remaining = NULL;
  size_t len = 0;
  MarmotError err = wait->storage->mls_load(wait->storage->ctx,
                                            "gh/key-package-candidate-relays", wait->owner,
                                            sizeof wait->owner, &remaining, &len);
  free(remaining);
  return err == MARMOT_ERR_STORAGE_NOT_FOUND;
}

static gboolean
candidate_deletions_reached(gpointer data)
{
  CandidateCleanupWait *wait = data;
  for (guint i = 0; i < wait->count; i++)
    if (wait->relays[i].events == 0)
      return FALSE;
  return TRUE;
}

static gint
compare_candidate_urls(gconstpointer a, gconstpointer b)
{
  return g_strcmp0(*(gchar *const *)a, *(gchar *const *)b);
}

/* The publish helper accepts at most 16 URLs. A larger durable candidate
 * union needs multiple ACK-checked NIP-09 batches before it can be cleared. */
static void
test_write_relay_migration_cleanup_batches(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_published(alice);
  spin_until(current_key_packages_on_both, alice, "both slots before candidate cleanup");
  drain();
  WireRelay candidates[17] = {0};
  g_autoptr(GPtrArray) urls = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; i < G_N_ELEMENTS(candidates); i++) {
    candidates[i].serve = TRUE;
    relay_init(&candidates[i]);
    g_ptr_array_add(urls, g_strdup(candidates[i].url));
  }
  g_ptr_array_sort(urls, compare_candidate_urls);
  g_ptr_array_add(urls, NULL);
  g_autofree gchar *joined = g_strjoinv("\n", (gchar **)urls->pdata);
  g_autoptr(GError) store_error = NULL;
  MarmotStorage *storage = gh_store_marmot_new(alice->store, &store_error);
  g_assert_no_error(store_error);
  g_assert_nonnull(storage);
  guint8 owner[32];
  g_assert_true(nostr_hex2bin(owner, hex[ALICE], sizeof owner));
  g_assert_cmpint(storage->mls_store(storage->ctx, "gh/key-package-candidate-relays", owner,
                                     sizeof owner, (const guint8 *)joined, strlen(joined)),
                  ==, MARMOT_OK);
  marmot_storage_free(storage);
  app_restart(alice);
  CandidateCleanupWait wait = { candidates, G_N_ELEMENTS(candidates) };
  spin_until(candidate_deletions_reached, &wait, "all candidate relay deletion batches");
  storage = gh_store_marmot_new(alice->store, &store_error);
  g_assert_no_error(store_error);
  CandidateRecordWait record = { storage, {0} };
  memcpy(record.owner, owner, sizeof owner);
  spin_until(candidate_record_cleared, &record, "candidate record cleared after every ACK");
  marmot_storage_free(storage);
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!migration_format_enabled(f)) continue;
    g_autoptr(GPtrArray) old = stored_key_packages_of(&w.w, ALICE, f);
    g_assert_cmpuint(old->len, ==, 1);
  }
  for (guint i = 0; i < G_N_ELEMENTS(candidates); i++)
    relay_clear(&candidates[i]);
  world_down(&w);
}

typedef struct {
  GhClock *clock;
  gint64 previous_deadline;
} RetryWait;

static gint64
next_deadline_or_max(GhClock *clock)
{
  gint64 deadline = gh_clock_fake_get_next_deadline(clock);
  return deadline < 0 ? G_MAXINT64 : deadline;
}

/* In this group-free fixture the withdrawal retry is due before any
 * existing timer (the KeyPackage expiry sweep). A relay logging an EVENT
 * does not imply the client has processed its OK false. */
static gboolean
retry_armed(gpointer data)
{
  RetryWait *wait = data;
  return next_deadline_or_max(wait->clock) < wait->previous_deadline;
}

static void
advance_to_retry(RetryWait *wait)
{
  gint64 deadline = gh_clock_fake_get_next_deadline(wait->clock);
  g_assert_cmpint(deadline, <, wait->previous_deadline);
  gh_clock_fake_advance(wait->clock, deadline - gh_clock_get_monotonic_time(wait->clock));
  wait->previous_deadline = next_deadline_or_max(wait->clock);
}

/* Review L1 and M4: "Let people using older Marmot apps invite me" switched
 * off. The MDK 0.8 KeyPackage is withdrawn -- a NIP-09 deletion request to
 * the write relays naming its slot's address, dated no earlier than its
 * newest version (libmarmot dates KeyPackages ahead of the clock after
 * quick rotations), and every event of the slot known by id -- and its
 * private keys go only once a relay accepted, and so applied, the request
 * (refused, they stay: a delayed Welcome still opens). The relays here honour
 * NIP-09: afterwards no MDK 0.8 KeyPackage of the account is left on them.
 * The adopted one is untouched; rotations publish it alone. Switched back
 * on, a new MDK 0.8 KeyPackage goes out in the same slot, dated after the
 * request. */
static void
test_legacy_switched_off(void)
{
  World w;
  world_split_lists = TRUE;
  world_fake_clock = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  w.w.nip09 = w.h.nip09 = TRUE;
  App *alice = &w.apps[ALICE];
  wait_published(alice);
  const GhMlsKeyPackageFormat A = GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED;
  const GhMlsKeyPackageFormat L = GH_MLS_KEY_PACKAGE_FORMAT_LEGACY;
  /* Three rotations without advancing the producer's clock: each pair
   * advances created_at, making the newest KeyPackage future-dated. */
  for (guint i = 0; i < 3; i++) {
    g_autofree gchar *before = g_strdup(kp_id(alice));
    rotate(alice);
    wait_settled(alice, before);
    wait_published(alice);
  }
  /* Both write relays have them before they are told to refuse. */
  spin_until(current_key_packages_on_both, alice, "the KeyPackages on W and H");
  g_autofree gchar *l_ref = NULL, *l_d = NULL, *a_ref = NULL, *l_json = NULL;
  newest_key_package_of(&w.w, ALICE, L, &l_ref, &l_d, &l_json);
  newest_key_package_of(&w.w, ALICE, A, &a_ref, NULL, NULL);
  g_autofree gchar *l_id = event_id_of_json(l_json);
  gint64 newest_legacy = newest_sent_created_at(&w.w, ALICE, L);
  g_assert_cmpint(newest_legacy, >, gh_clock_get_unix(alice->clock));   /* ahead of the clock */

  /* No relay accepts the request: nothing is retired. */
  w.w.refuse_events = w.h.refuse_events = TRUE;
  RetryWait retry = { alice->clock, next_deadline_or_max(alice->clock) };
  g_settings_set_boolean(alice->settings, LEGACY_KEY_PACKAGES, FALSE);
  DeletionWait asked = { &w.w, ALICE, 1 };
  spin_until(deletions_reached, &asked, "the withdrawal sent");
  /* ...and refused by H too (a relay answers as it receives): lifting the
   * refusal before H had it would let H accept this request, retiring the
   * keys while W, which refused, still serves the KeyPackage. */
  DeletionWait asked_h = { &w.h, ALICE, 1 };
  spin_until(deletions_reached, &asked_h, "the withdrawal refused by H");
  g_autoptr(GPtrArray) sent = deletions_on(&w.w, ALICE);
  NostrEvent *request = g_ptr_array_index(sent, 0);
  g_autofree gchar *address = g_strdup_printf("30443:%s:%s", hex[ALICE], l_d);
  g_assert_cmpstr(tag_value(request, "a"), ==, address);
  g_assert_cmpstr(tag_value(request, "k"), ==, "30443");
  g_assert_cmpuint(tag_count(request, "a"), ==, 1);
  /* It covers the newest version, by date and by id (review M4). */
  g_assert_cmpint(nostr_event_get_created_at(request), >=, newest_legacy);
  gboolean names_newest = FALSE;
  NostrTags *tags = nostr_event_get_tags(request);
  for (size_t i = 0; i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    names_newest |= g_strcmp0(nostr_tag_get(tag, 0), "e") == 0 &&
                    g_strcmp0(nostr_tag_get(tag, 1), l_id) == 0;
  }
  g_assert_true(names_newest);
  spin_until(retry_armed, &retry, "the retry armed after both refusals");
  g_assert_true(has_init_key(alice, l_ref));
  g_assert_cmpuint(w.w.deleted + w.h.deleted, ==, 0);

  /* Only W accepts the first retry. H still has the legacy slot, but the
   * first OK is enough to retire the private key. */
  w.w.refuse_events = FALSE;
  advance_to_retry(&retry);
  KeyGoneOnDeletion gone = { alice, l_ref, { &w.w, &w.h } };
  spin_until(init_key_gone_after_deletion, &gone, "the MDK 0.8 keys retired");
  asked_h.count = 2;
  spin_until(deletions_reached, &asked_h, "the withdrawal refused again by H");
  g_assert_cmpuint(w.h.deleted, ==, 0);
  spin_until(retry_armed, &retry, "the retry armed for H alone");

  /* H alone is retried, with exactly the same signed deletion. */
  w.h.refuse_events = FALSE;
  advance_to_retry(&retry);
  NoLegacyWait none = { { &w.w, &w.h }, ALICE };
  spin_until(no_legacy_left, &none, "no MDK 0.8 KeyPackage left on the relays");
  g_autoptr(GPtrArray) w_attempts = deletions_on(&w.w, ALICE);
  g_autoptr(GPtrArray) h_attempts = deletions_on(&w.h, ALICE);
  g_assert_cmpuint(w_attempts->len, ==, 2);
  g_assert_cmpuint(h_attempts->len, ==, 3);
  g_autofree gchar *request_id = event_id_dup(request);
  g_autofree gchar *retry_id = event_id_dup(g_ptr_array_index(h_attempts, 2));
  g_assert_cmpstr(retry_id, ==, request_id);
  g_assert_true(has_init_key(alice, a_ref));
  g_assert_null(gh_mls_service_get_key_package_id_for_format(alice->service, L));
  wait_state(alice, GH_MLS_KEY_PACKAGE_PUBLISHED);
  g_autoptr(GPtrArray) accepted = deletions_on(&w.w, ALICE);
  gint64 deleted_up_to = nostr_event_get_created_at(g_ptr_array_index(accepted,
                                                                      accepted->len - 1));

  /* A rotation publishes the adopted format alone. */
  g_autofree gchar *a_id = g_strdup(kp_id(alice));
  rotate(alice);
  wait_settled(alice, a_id);
  drain();
  g_autoptr(GPtrArray) legacy_after = stored_key_packages_of(&w.w, ALICE, L);
  g_assert_cmpuint(legacy_after->len, ==, 0);

  /* Switched back on: a new MDK 0.8 KeyPackage, in the same slot, dated
   * after the request (a relay that honoured it accepts it). */
  g_settings_set_boolean(alice->settings, LEGACY_KEY_PACKAGES, TRUE);
  FormatCountWait back = { &w.w, ALICE, L, 1 };
  spin_until(format_count_reached, &back, "a new MDK 0.8 KeyPackage");
  g_autofree gchar *l_ref2 = NULL, *l_d2 = NULL, *l_json2 = NULL;
  newest_key_package_of(&w.w, ALICE, L, &l_ref2, &l_d2, &l_json2);
  g_assert_cmpstr(l_d2, ==, l_d);
  g_assert_true(has_init_key(alice, l_ref2));
  NostrEvent *again = nostr_event_new();
  g_assert_cmpint(nostr_event_deserialize_compact(again, l_json2, NULL), ==, 1);
  g_assert_cmpint(nostr_event_get_created_at(again), >, deleted_up_to);
  nostr_event_free(again);
  world_down(&w);
}

static gboolean
slot_read_failed(gpointer data)
{
  (void)data;
  return gh_mls_service_test_key_package_slot_failures() > 0;
}

/* Re-review L3: only a definitive not-found of the MDK 0.8 slot means it
 * was never published. A slot that can't be read (a storage error) keeps
 * the keys and sends nothing; the retry withdraws it once it can be read. */
static void
test_legacy_withdraw_unreadable_slot(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  w.w.nip09 = w.h.nip09 = TRUE;
  App *alice = &w.apps[ALICE];
  wait_published(alice);
  g_autofree gchar *l_ref = NULL;
  newest_key_package_of(&w.w, ALICE, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY, &l_ref, NULL, NULL);

  gh_mls_service_test_fail_key_package_slot(TRUE);
  g_settings_set_boolean(alice->settings, LEGACY_KEY_PACKAGES, FALSE);
  spin_until(slot_read_failed, NULL, "the slot read failing");
  drain();
  g_assert_true(has_init_key(alice, l_ref));
  g_autoptr(GPtrArray) none = deletions_on(&w.w, ALICE);
  g_assert_cmpuint(none->len, ==, 0);

  gh_mls_service_test_fail_key_package_slot(FALSE);
  KeyGoneOnDeletion gone = { alice, l_ref, { &w.w, &w.h } };
  spin_until(init_key_gone_after_deletion, &gone, "the retried withdrawal");
  world_down(&w);
}
#endif

#if GH_TEST_HAVE_INBOX_SETUP
#include "gh-inbox-setup.h"
#include "gh-relay-list-setup.h"

static gboolean
setup_finished(gpointer data)
{
  GhInboxSetupState state = gh_inbox_setup_get_state(data);
  return state == GH_INBOX_SETUP_DONE || state == GH_INBOX_SETUP_FAILED;
}

/* What onboarding's Publish does (GhOnboardingView): the message relays and,
 * when offered and agreed to, the relay list. The setup (transfer full). */
static GhInboxSetup *
onboard_full(App *app, const gchar *const *chosen, gboolean adopt, gboolean relay_list)
{
  GhInboxSetupConfig config = {
    .accounts = app->accounts,
    .account_relays = app->relays,
    .settings = app->settings,
    .offer_relay_list = TRUE,
  };
  GhInboxSetup *setup = gh_inbox_setup_new(&config);
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_inbox_setup_start_full(setup, chosen, adopt, relay_list, &error));
  g_assert_no_error(error);
  spin_until(setup_finished, setup, "the onboarding publication");
  g_assert_cmpint(gh_inbox_setup_get_state(setup), ==, GH_INBOX_SETUP_DONE);
  return setup;
}

static GhInboxSetup *
onboard_on(App *app, const gchar *const *chosen, gboolean relay_list)
{
  return onboard_full(app, chosen, FALSE, relay_list);
}

static GhInboxSetup *
onboard(App *app, const gchar *relay, gboolean relay_list)
{
  const gchar *chosen[] = { relay, NULL };
  return onboard_on(app, chosen, relay_list);
}

static GhRelayListOffer
offer_of(App *app)
{
  GhInboxSetupConfig config = { .accounts = app->accounts, .account_relays = app->relays,
                                .settings = app->settings, .offer_relay_list = TRUE };
  return gh_relay_list_offer(&config);
}

/* A signed kind 10002 by `key` with the given ["r", url(, marker)] pairs. */
static void
seed_relay_list(WireRelay *relay, guint key, const gchar *url, const gchar *marker)
{
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, marker ? nostr_tag_new("r", url, marker, NULL)
                                 : nostr_tag_new("r", url, NULL));
  nostr_tags_append(tags, nostr_tag_new("client", "another-app", NULL));
  g_autofree gchar *json = sign_event(key, 10002, g_get_real_time() / G_USEC_PER_SEC - 3600,
                                      "kept as it is", tags);
  wire_relay_inject(relay, json);
}

static gboolean
offer_create(gpointer data)
{
  return offer_of(data) == GH_RELAY_LIST_OFFER_CREATE;
}

static gboolean
list_setup_finished(gpointer data)
{
  GhRelayListSetupState state = gh_relay_list_setup_get_state(data);
  return state == GH_RELAY_LIST_SETUP_DONE || state == GH_RELAY_LIST_SETUP_FAILED ||
         state == GH_RELAY_LIST_SETUP_SKIPPED;
}

/* Re-review R2, end to end: a real first run has no discovery relay. The
 * message list is published to the chosen relay, which becomes the
 * discovery relay; once Groundhog looked there and found no relay list, the
 * result page's offer publishes one (after checking the relay); then the
 * two accounts invite each other. */
static void
test_first_run_accounts_invite_each_other(void)
{
  World w;
  world_fresh_lists = TRUE;
  world_no_discovery = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  App *both[] = { alice, bob };
  for (guint i = 0; i < G_N_ELEMENTS(both); i++) {
    const gchar *chosen[] = { w.x.url, NULL };
    g_autoptr(GhInboxSetup) setup = onboard_full(both[i], chosen, TRUE, TRUE);
    /* Nothing was known about a relay list when Publish was pressed. */
    g_assert_cmpint(gh_inbox_setup_get_relay_list_state(setup), ==,
                    GH_INBOX_SETUP_RELAY_LIST_NONE);
    g_assert_true(gh_inbox_setup_get_adopted_discovery(setup));
    g_object_run_dispose(G_OBJECT(setup));
    spin_until(offer_create, both[i], "the relay-list offer after the adopted discovery");
    GhInboxSetupConfig config = { .accounts = both[i]->accounts,
                                  .account_relays = both[i]->relays,
                                  .settings = both[i]->settings, .offer_relay_list = TRUE };
    g_autoptr(GhRelayListSetup) list = gh_relay_list_setup_new(&config);
    g_autoptr(GError) error = NULL;
    g_assert_true(gh_relay_list_setup_start(list, chosen, chosen, &error));
    g_assert_no_error(error);
    spin_until(list_setup_finished, list, "the relay list");
    g_assert_cmpint(gh_relay_list_setup_get_state(list), ==, GH_RELAY_LIST_SETUP_DONE);
    g_object_run_dispose(G_OBJECT(list));
  }
  CountWait alice_kp = { &w.x, ALICE, 1 }, bob_kp = { &w.x, BOB, 1 };
  spin_until(key_packages_reached, &alice_kp, "Alice's KeyPackage on X");
  spin_until(key_packages_reached, &bob_kp, "Bob's KeyPackage on X");
  wait_state(alice, GH_MLS_KEY_PACKAGE_PUBLISHED);
  wait_state(bob, GH_MLS_KEY_PACKAGE_PUBLISHED);
  accept_contact(alice, BOB);
  accept_contact(bob, ALICE);
  g_autoptr(GError) error = NULL;
  g_assert_nonnull(create_attempt(alice, "From Alice", (const guint[]){ BOB }, 1, &error));
  g_assert_no_error(error);
  g_assert_nonnull(join(bob, ALICE));
  g_assert_nonnull(create_attempt(bob, "From Bob", (const guint[]){ ALICE }, 1, &error));
  g_assert_no_error(error);
  g_assert_nonnull(join(alice, BOB));
  world_down(&w);
}

static gboolean has_relay_list(gpointer data);

/* `key`'s kind-10002 events the relay keeps; with want_r, only those whose
 * first `r` entry is want_r. */
static guint
lists_on(WireRelay *relay, guint key, const gchar *want_r)
{
  guint n = 0;
  for (guint i = 0; i < relay->stored->len; i++) {
    WireStored *stored = g_ptr_array_index(relay->stored, i);
    if (nostr_event_get_kind(stored->event) != 10002 ||
        g_strcmp0(nostr_event_get_pubkey(stored->event), hex[key]) != 0)
      continue;
    NostrTag *r = nostr_tags_get(nostr_event_get_tags(stored->event), 0);
    if (!want_r || (r && g_strcmp0(nostr_tag_get(r, 1), want_r) == 0))
      n++;
  }
  return n;
}

/* Final review F2 (probe V2): a target that is connected but does not
 * answer the check in time is "unknown": FAILED, nothing published. */
static void
test_relay_list_silent_target_not_published(void)
{
  World w;
  world_fresh_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  w.x.late_kind = 10002;
  w.x.late_ms = (GH_RELAY_LIST_SETUP_CHECK_S + 10) * 1000;
  g_autoptr(GhInboxSetup) setup = onboard(alice, w.x.url, TRUE);
  g_assert_cmpint(gh_inbox_setup_get_relay_list_state(setup), ==,
                  GH_INBOX_SETUP_RELAY_LIST_FAILED);
  g_object_run_dispose(G_OBJECT(setup));
  g_assert_cmpuint(lists_on(&w.e, ALICE, NULL), ==, 0);
  g_assert_cmpuint(lists_on(&w.x, ALICE, NULL), ==, 0);
  world_down(&w);
}

/* Final review F2 (probe V6): ADD_WRITE extends the list discovery found;
 * a newer list on a target (another client's edit) is the user's: the edit
 * is SKIPPED and that list stays. */
static void
test_relay_list_newer_edit_kept(void)
{
  World w;
  world_fresh_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  seed_relay_list(&w.e, ALICE, w.r.url, "read");   /* the base: an hour old */
  spin_until(has_relay_list, alice, "the read-only list");
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("r", "wss://edited-elsewhere.example", "read", NULL));
  g_autofree gchar *newer = sign_event(ALICE, 10002, g_get_real_time() / G_USEC_PER_SEC - 60,
                                       "", tags);
  wire_relay_inject(&w.x, newer);
  g_assert_cmpint(offer_of(alice), ==, GH_RELAY_LIST_OFFER_ADD_WRITE);
  g_autoptr(GhInboxSetup) setup = onboard(alice, w.x.url, TRUE);
  g_assert_cmpint(gh_inbox_setup_get_relay_list_state(setup), ==,
                  GH_INBOX_SETUP_RELAY_LIST_SKIPPED);
  g_object_run_dispose(G_OBJECT(setup));
  g_assert_cmpuint(lists_on(&w.x, ALICE, NULL), ==, 1);
  g_assert_cmpuint(lists_on(&w.x, ALICE, "wss://edited-elsewhere.example"), ==, 1);
  world_down(&w);
}

static gboolean
relay_list_signing(gpointer data)
{
  GhRelayListSetup *list = gh_inbox_setup_get_relay_list(data);
  return list && gh_relay_list_setup_get_state(list) == GH_RELAY_LIST_SETUP_SIGNING;
}

/* Final review F1 (probe V7): another client publishes the account's first
 * relay list to a target while Groundhog's signer request is open. The
 * check after the signer finds it: SKIPPED, and that list stays. */
static void
test_relay_list_appeared_while_signing_kept(void)
{
  World w;
  world_fresh_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  GhInboxSetupConfig config = { .accounts = alice->accounts, .account_relays = alice->relays,
                                .settings = alice->settings, .offer_relay_list = TRUE };
  g_autoptr(GhInboxSetup) setup = gh_inbox_setup_new(&config);
  const gchar *chosen[] = { w.x.url, NULL };
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_inbox_setup_start_full(setup, chosen, FALSE, TRUE, &error));
  g_assert_no_error(error);
  spin_until(relay_list_signing, setup, "the relay list's signer request");
  /* The signer's answer is only handled once this returns to the loop. */
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("r", "wss://other-client.example", NULL));
  g_autofree gchar *json = sign_event(ALICE, 10002, g_get_real_time() / G_USEC_PER_SEC - 5, "",
                                      tags);
  wire_relay_inject(&w.x, json);
  spin_until(setup_finished, setup, "the setup");
  g_assert_cmpint(gh_inbox_setup_get_relay_list_state(setup), ==,
                  GH_INBOX_SETUP_RELAY_LIST_SKIPPED);
  g_object_run_dispose(G_OBJECT(setup));
  g_assert_cmpuint(lists_on(&w.x, ALICE, NULL), ==, 1);
  g_assert_cmpuint(lists_on(&w.x, ALICE, "wss://other-client.example"), ==, 1);
  g_assert_cmpuint(lists_on(&w.e, ALICE, NULL), ==, 0);
  world_down(&w);
}

/* Review R1, the re-review's probe P3: the user's real 10002 is only on the
 * chosen message relay X, not on the discovery relay E. Discovery finds
 * none, but the check of every target finds it there: nothing is
 * published over it. */
static void
test_relay_list_on_a_message_relay_kept(void)
{
  World w;
  world_fresh_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  seed_relay_list(&w.x, ALICE, "wss://my-real-outbox.example", NULL);
  g_assert_cmpint(offer_of(alice), ==, GH_RELAY_LIST_OFFER_CREATE);   /* E has none */
  g_autoptr(GhInboxSetup) setup = onboard(alice, w.x.url, TRUE);
  g_assert_cmpint(gh_inbox_setup_get_relay_list_state(setup), ==,
                  GH_INBOX_SETUP_RELAY_LIST_SKIPPED);
  g_object_run_dispose(G_OBJECT(setup));
  WireRelay *relays[] = { &w.e, &w.x, &w.w, &w.h, &w.r, &w.g };
  for (guint i = 0; i < G_N_ELEMENTS(relays); i++) {
    g_autoptr(GPtrArray) lists = published(relays[i], 10002);
    g_assert_cmpuint(lists->len, ==, 0);   /* no client published one */
  }
  world_down(&w);
}

/* Review R1: a target that does not answer is "unknown", never "none":
 * nothing is published. */
static void
test_relay_list_unconfirmed_not_published(void)
{
  World w;
  world_fresh_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  w.h.close_on_connect = TRUE;   /* a chosen relay that is down */
  const gchar *chosen[] = { w.x.url, w.h.url, NULL };
  g_autoptr(GhInboxSetup) setup = onboard_on(alice, chosen, TRUE);
  g_assert_cmpint(gh_inbox_setup_get_relay_list_state(setup), ==,
                  GH_INBOX_SETUP_RELAY_LIST_FAILED);
  GhRelayListSetup *list = gh_inbox_setup_get_relay_list(setup);
  g_assert_nonnull(list);
  g_assert_nonnull(gh_relay_list_setup_get_error(list));
  g_object_run_dispose(G_OBJECT(setup));
  WireRelay *relays[] = { &w.e, &w.x };
  for (guint i = 0; i < G_N_ELEMENTS(relays); i++) {
    g_autoptr(GPtrArray) lists = published(relays[i], 10002);
    g_assert_cmpuint(lists->len, ==, 0);
  }
  world_down(&w);
}

static gboolean
discovery_settled(gpointer data)
{
  App *app = data;
  GhAccountRelaysState state = gh_account_relays_get_state(app->relays);
  return state == GH_ACCOUNT_RELAYS_COMPLETE || state == GH_ACCOUNT_RELAYS_UNREACHABLE;
}

/* Review R1: discovery that heard "none" from one relay while another
 * failed has not shown there is none: nothing is offered. */
static void
test_relay_list_not_offered_on_partial_discovery(void)
{
  World w;
  world_fresh_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  g_assert_cmpint(offer_of(alice), ==, GH_RELAY_LIST_OFFER_CREATE);
  /* H closes the REQ (it demands a sign-in it then refuses): failed. */
  w.h.require_auth = TRUE;
  w.h.refuse_auth = TRUE;
  const gchar *discovery[] = { w.e.url, w.h.url, NULL };
  g_settings_set_strv(alice->settings, "discovery-relays", discovery);
  spin_until(discovery_settled, alice, "discovery on E and the failing H");
  g_assert_cmpint(gh_account_relays_get_state(alice->relays), ==, GH_ACCOUNT_RELAYS_COMPLETE);
  g_assert_false(gh_account_relays_get_all_answered(alice->relays));
  g_assert_cmpint(offer_of(alice), ==, GH_RELAY_LIST_OFFER_NONE);
  world_down(&w);
}

static gboolean
has_relay_list(gpointer data)
{
  return gh_account_relays_has_relay_list(((App *)data)->relays);
}

/* Review R3: a relay list naming only a read relay leaves the account
 * uninvitable; the offer adds the chosen relay as a write relay and keeps
 * every other tag and the content; then the KeyPackage is published. */
static void
test_relay_list_write_relay_added(void)
{
  World w;
  world_fresh_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  seed_relay_list(&w.e, ALICE, w.r.url, "read");
  spin_until(has_relay_list, alice, "Alice's read-only relay list");
  wait_state(alice, GH_MLS_KEY_PACKAGE_NO_RELAYS);
  g_assert_cmpint(offer_of(alice), ==, GH_RELAY_LIST_OFFER_ADD_WRITE);
  g_autoptr(GhInboxSetup) setup = onboard(alice, w.x.url, TRUE);
  g_assert_cmpint(gh_inbox_setup_get_relay_list_state(setup), ==,
                  GH_INBOX_SETUP_RELAY_LIST_DONE);
  g_object_run_dispose(G_OBJECT(setup));
  g_autoptr(GPtrArray) lists = published(&w.e, 10002);
  g_assert_cmpuint(lists->len, ==, 1);
  NostrEvent *list = g_ptr_array_index(lists, 0);
  g_assert_cmpstr(nostr_event_get_content(list), ==, "kept as it is");
  NostrTags *tags = nostr_event_get_tags(list);
  g_assert_cmpuint(nostr_tags_size(tags), ==, 3);
  NostrTag *read = nostr_tags_get(tags, 0), *client = nostr_tags_get(tags, 1),
           *added = nostr_tags_get(tags, 2);
  g_assert_cmpstr(nostr_tag_get(read, 1), ==, w.r.url);
  g_assert_cmpstr(nostr_tag_get(read, 2), ==, "read");
  g_assert_cmpstr(nostr_tag_get(client, 0), ==, "client");
  g_assert_cmpstr(nostr_tag_get(added, 1), ==, w.x.url);
  g_assert_cmpstr(nostr_tag_get(added, 2), ==, "write");
  /* Invitable now: the KeyPackage goes to X. */
  CountWait on_x = { &w.x, ALICE, 1 };
  spin_until(key_packages_reached, &on_x, "Alice's KeyPackage on X");
  wait_state(alice, GH_MLS_KEY_PACKAGE_PUBLISHED);
  world_down(&w);
}

/* Review H2: two Groundhog users onboarded from nothing (no kind 10002 or
 * 10050 anywhere) can invite each other: onboarding's consented relay list
 * names their message relay as their write relay, their KeyPackages go
 * there, and each finds the other's through it. */
static void
test_fresh_accounts_invite_each_other(void)
{
  World w;
  world_fresh_lists = TRUE;
  const guint keys[] = { ALICE, BOB };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE], *bob = &w.apps[BOB];
  /* Nobody can invite them yet, and the service says so. */
  wait_state(alice, GH_MLS_KEY_PACKAGE_NO_RELAYS);
  wait_state(bob, GH_MLS_KEY_PACKAGE_NO_RELAYS);
  App *both[] = { alice, bob };
  for (guint i = 0; i < G_N_ELEMENTS(both); i++) {
    GhInboxSetupConfig config = { .accounts = both[i]->accounts,
                                  .account_relays = both[i]->relays,
                                  .settings = both[i]->settings, .offer_relay_list = TRUE };
    g_autoptr(GhInboxSetup) probe = gh_inbox_setup_new(&config);
    g_assert_true(gh_inbox_setup_relay_list_needed(probe));
    g_object_run_dispose(G_OBJECT(probe));
    g_autoptr(GhInboxSetup) setup = onboard(both[i], w.x.url, TRUE);
    g_assert_cmpint(gh_inbox_setup_get_relay_list_state(setup), ==,
                    GH_INBOX_SETUP_RELAY_LIST_DONE);
    g_assert_cmpuint(gh_inbox_setup_get_relay_list_n_accepted(setup), >=, 1);
    g_object_run_dispose(G_OBJECT(setup));
  }
  /* The relay list is on the discovery relay: X marked "write". */
  g_autoptr(GPtrArray) lists = published(&w.e, 10002);
  g_assert_cmpuint(lists->len, ==, 2);
  for (guint i = 0; i < lists->len; i++) {
    NostrEvent *list = g_ptr_array_index(lists, i);
    g_assert_cmpuint(tag_count(list, "r"), ==, 1);
    NostrTag *r = nostr_tags_get(nostr_event_get_tags(list), 0);
    g_assert_cmpuint(nostr_tag_size(r), ==, 3);
    g_assert_cmpstr(nostr_tag_get(r, 1), ==, w.x.url);
    g_assert_cmpstr(nostr_tag_get(r, 2), ==, "write");
  }
  /* Each account's KeyPackage goes to its write relay X. */
  CountWait alice_kp = { &w.x, ALICE, 1 }, bob_kp = { &w.x, BOB, 1 };
  spin_until(key_packages_reached, &alice_kp, "Alice's KeyPackage on X");
  spin_until(key_packages_reached, &bob_kp, "Bob's KeyPackage on X");
  wait_state(alice, GH_MLS_KEY_PACKAGE_PUBLISHED);
  wait_state(bob, GH_MLS_KEY_PACKAGE_PUBLISHED);

  /* And they invite each other. */
  accept_contact(alice, BOB);
  accept_contact(bob, ALICE);
  g_autoptr(GError) error = NULL;
  g_assert_nonnull(create_attempt(alice, "From Alice", (const guint[]){ BOB }, 1, &error));
  g_assert_no_error(error);
  GhMlsGroup *gb = join(bob, ALICE);
  g_assert_nonnull(gb);
  g_assert_nonnull(create_attempt(bob, "From Bob", (const guint[]){ ALICE }, 1, &error));
  g_assert_no_error(error);
  GhMlsGroup *ga = join(alice, BOB);
  g_assert_nonnull(ga);
  world_down(&w);
}

/* Review H2: an account that already has a kind 10002 is never offered one,
 * and asking anyway publishes none (it would replace the user's list). */
static void
test_relay_list_never_replaced(void)
{
  World w;
  world_split_lists = TRUE;
  const guint keys[] = { ALICE };
  world_up(&w, keys, G_N_ELEMENTS(keys));
  App *alice = &w.apps[ALICE];
  wait_published(alice);
  GhInboxSetupConfig config = { .accounts = alice->accounts, .account_relays = alice->relays,
                                .settings = alice->settings, .offer_relay_list = TRUE };
  g_autoptr(GhInboxSetup) probe = gh_inbox_setup_new(&config);
  g_assert_false(gh_inbox_setup_relay_list_needed(probe));
  g_object_run_dispose(G_OBJECT(probe));
  g_autoptr(GhInboxSetup) setup = onboard(alice, w.x.url, TRUE);
  g_assert_cmpint(gh_inbox_setup_get_relay_list_state(setup), ==,
                  GH_INBOX_SETUP_RELAY_LIST_NONE);
  g_object_run_dispose(G_OBJECT(setup));
  WireRelay *relays[] = { &w.e, &w.w, &w.x, &w.h, &w.r, &w.g };
  for (guint i = 0; i < G_N_ELEMENTS(relays); i++) {
    g_autoptr(GPtrArray) lists = published(relays[i], 10002);
    g_assert_cmpuint(lists->len, ==, 0);
  }
  world_down(&w);
}
#endif

#if GH_MLS_ADOPTED_KEY_PACKAGES && !GH_TEST_LIBMARMOT_ADOPTED_PRODUCER
/* libmarmot built with its adopted producer off refuses the public ADOPTED
 * producer; its ungated internal producer, signer-only (the enrolled
 * proof), stands in for that one call. As shipped (the gate on) the
 * service's own call runs. */
static MarmotError
adopted_producer(Marmot *marmot, const guint8 account[32], MarmotKeyPackageResult *made)
{
  return marmot_create_key_package_adopted_internal(marmot, account, NULL, NULL, NULL, made);
}
#endif

int
main(int argc, char **argv)
{
  g_test_init(&argc, &argv, NULL);
  mls_world_init();
#if GH_MLS_ADOPTED_KEY_PACKAGES
#if !GH_TEST_LIBMARMOT_ADOPTED_PRODUCER
  gh_mls_service_test_set_adopted_producer(adopted_producer);
#endif
#define KP_TEST(name) "/groundhog/mls-kp-lifecycle-adopted/" name
#else
#define KP_TEST(name) "/groundhog/mls-kp-lifecycle/" name
#endif
  g_test_add_func(KP_TEST("write-relays-only"), test_write_relays_only);
  g_test_add_func(KP_TEST("lookup-privacy"), test_lookup_privacy);
  g_test_add_func(KP_TEST("rotation-ack-tied"), test_rotation_ack_tied);
  g_test_add_func(KP_TEST("delayed-welcome"), test_delayed_welcome);
  g_test_add_func(KP_TEST("pending-invitations-defer-rotation"),
                  test_pending_invitations_defer_rotation);
  g_test_add_func(KP_TEST("rotation-held-for-pending-invitation"),
                  test_rotation_held_for_pending_invitation);
  g_test_add_func(KP_TEST("lifetime-rotation-held"), test_lifetime_rotation_held);
  g_test_add_func(KP_TEST("hold-cap-expires"), test_hold_cap_expires);
  g_test_add_func(KP_TEST("invitation-listing-error-holds"),
                  test_invitation_listing_error_holds);
  g_test_add_func(KP_TEST("failed-welcome-preserves"), test_failed_welcome_preserves);
#if GH_MLS_ADOPTED_KEY_PACKAGES
  g_test_add_func(KP_TEST("write-relay-migration"), test_write_relay_migration);
  g_test_add_func(KP_TEST("write-relay-migration-inbox-stream"),
                  test_write_relay_migration_inbox_stream);
  g_test_add_func(KP_TEST("write-relay-migration-noop-write-stream"),
                  test_write_relay_migration_noop_write_stream);
  g_test_add_func(KP_TEST("write-relay-migration-rapid"), test_write_relay_migration_rapid);
  g_test_add_func(KP_TEST("write-relay-migration-empty"), test_write_relay_migration_empty);
  g_test_add_func(KP_TEST("write-relay-migration-cleanup-batches"),
                  test_write_relay_migration_cleanup_batches);
  g_test_add_func(KP_TEST("formats-own-lifecycle"), test_formats_own_lifecycle);
  g_test_add_func(KP_TEST("upgrade-companion-held"), test_upgrade_companion_held);
  g_test_add_func(KP_TEST("upgrade-companion-partial-relay-failure"),
                  test_upgrade_companion_partial_relay_failure);
  g_test_add_func(KP_TEST("companion-signer-fails-before-adopted"),
                  test_companion_signer_fails_before_adopted);
  g_test_add_func(KP_TEST("companion-signer-fails-after-adopted"),
                  test_companion_signer_fails_after_adopted);
  g_test_add_func(KP_TEST("forced-companion-failure-clears-keep-old-keys"),
                  test_forced_companion_failure_clears_keep_old_keys);
  g_test_add_func(KP_TEST("upgrade-companion-deferred-retirement"),
                  test_upgrade_companion_deferred_retirement);
  g_test_add_func(KP_TEST("upgrade-companion-hold-cap-retires"),
                  test_upgrade_companion_hold_cap_retires);
  g_test_add_func(KP_TEST("legacy-switched-off"), test_legacy_switched_off);
  g_test_add_func(KP_TEST("legacy-withdraw-unreadable-slot"),
                  test_legacy_withdraw_unreadable_slot);
#endif
#if GH_TEST_HAVE_INBOX_SETUP
  g_test_add_func(KP_TEST("fresh-accounts-invite-each-other"),
                  test_fresh_accounts_invite_each_other);
  g_test_add_func(KP_TEST("first-run-accounts-invite-each-other"),
                  test_first_run_accounts_invite_each_other);
  g_test_add_func(KP_TEST("relay-list-never-replaced"), test_relay_list_never_replaced);
  g_test_add_func(KP_TEST("relay-list-on-a-message-relay-kept"),
                  test_relay_list_on_a_message_relay_kept);
  g_test_add_func(KP_TEST("relay-list-unconfirmed-not-published"),
                  test_relay_list_unconfirmed_not_published);
  g_test_add_func(KP_TEST("relay-list-not-offered-on-partial-discovery"),
                  test_relay_list_not_offered_on_partial_discovery);
  g_test_add_func(KP_TEST("relay-list-write-relay-added"), test_relay_list_write_relay_added);
  g_test_add_func(KP_TEST("relay-list-silent-target-not-published"),
                  test_relay_list_silent_target_not_published);
  g_test_add_func(KP_TEST("relay-list-newer-edit-kept"), test_relay_list_newer_edit_kept);
  g_test_add_func(KP_TEST("relay-list-appeared-while-signing-kept"),
                  test_relay_list_appeared_while_signing_kept);
#endif
  gint rc = g_test_run();
  mls_world_finish();
  return rc;
}
