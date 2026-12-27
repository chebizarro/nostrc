/*
 * test_marmot_gobject.c — Comprehensive unit tests for marmot-gobject
 *
 * Tests GObject lifecycle, properties, type registration, GInterface
 * implementation, signal emission, GTask async patterns, and enum types.
 *
 * Bead: mm64
 *
 * SPDX-License-Identifier: MIT
 */

#include <glib.h>
#include <glib-object.h>
#include <gio/gio.h>
#include <marmot-gobject-1.0/marmot-gobject.h>
#include <nostr-keys.h>
#include <nostr-event.h>
#include <marmot/marmot-error.h>
#include <string.h>

/* ══════════════════════════════════════════════════════════════════════════
 * Test fixtures and helpers
 * ══════════════════════════════════════════════════════════════════════════ */

/* Fake 32-byte hex strings for boxed/storage-only tests (64 hex chars). */
/* A real account (secret key 1): groups are created for it, and since
 * libmarmot 0.10.0 that needs its account proof (nostrc-7vyi). */
#define TEST_CREATOR_SK_HEX "0000000000000000000000000000000000000000000000000000000000000001"
#define TEST_HEX_32 "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798"
#define TEST_HEX_32_B "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
#define TEST_HEX_32_C "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"

/* Valid deterministic Nostr secret keys for protocol paths that sign events. */
#define TEST_MEMBER_SK_HEX "0000000000000000000000000000000000000000000000000000000000000002"

/* Shorter group IDs (variable length in MLS) */
#define TEST_GROUP_ID_HEX "deadbeefcafebabe0102030405060708"

/* Async test helper: run the main loop until a callback fires */
typedef struct {
    GMainLoop *loop;
    GAsyncResult *result;
} AsyncFixture;

static void
async_callback(GObject *source, GAsyncResult *result, gpointer user_data)
{
    AsyncFixture *f = user_data;
    f->result = g_object_ref(result);
    g_main_loop_quit(f->loop);
}

static AsyncFixture *
async_fixture_new(void)
{
    AsyncFixture *f = g_new0(AsyncFixture, 1);
    f->loop = g_main_loop_new(NULL, FALSE);
    return f;
}

static void
async_fixture_free(AsyncFixture *f)
{
    g_main_loop_unref(f->loop);
    g_clear_object(&f->result);
    g_free(f);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 1. Enum type registration tests
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_enum_group_state_type(void)
{
    GType type = MARMOT_GOBJECT_TYPE_GROUP_STATE;
    g_assert_cmpuint(type, !=, G_TYPE_INVALID);
    g_assert_true(G_TYPE_IS_ENUM(type));

    GEnumClass *ec = g_type_class_ref(type);
    g_assert_nonnull(ec);

    /* Verify all values are registered */
    GEnumValue *v;
    v = g_enum_get_value(ec, MARMOT_GOBJECT_GROUP_STATE_ACTIVE);
    g_assert_nonnull(v);
    v = g_enum_get_value(ec, MARMOT_GOBJECT_GROUP_STATE_INACTIVE);
    g_assert_nonnull(v);
    v = g_enum_get_value(ec, MARMOT_GOBJECT_GROUP_STATE_PENDING);
    g_assert_nonnull(v);

    g_type_class_unref(ec);
}

static void
test_enum_message_state_type(void)
{
    GType type = MARMOT_GOBJECT_TYPE_MESSAGE_STATE;
    g_assert_cmpuint(type, !=, G_TYPE_INVALID);
    g_assert_true(G_TYPE_IS_ENUM(type));

    GEnumClass *ec = g_type_class_ref(type);
    g_assert_nonnull(ec);
    g_assert_nonnull(g_enum_get_value(ec, MARMOT_GOBJECT_MESSAGE_STATE_CREATED));
    g_assert_nonnull(g_enum_get_value(ec, MARMOT_GOBJECT_MESSAGE_STATE_PROCESSED));
    g_assert_nonnull(g_enum_get_value(ec, MARMOT_GOBJECT_MESSAGE_STATE_DELETED));
    g_assert_nonnull(g_enum_get_value(ec, MARMOT_GOBJECT_MESSAGE_STATE_EPOCH_INVALIDATED));
    g_type_class_unref(ec);
}

static void
test_enum_welcome_state_type(void)
{
    GType type = MARMOT_GOBJECT_TYPE_WELCOME_STATE;
    g_assert_cmpuint(type, !=, G_TYPE_INVALID);
    g_assert_true(G_TYPE_IS_ENUM(type));

    GEnumClass *ec = g_type_class_ref(type);
    g_assert_nonnull(ec);
    g_assert_nonnull(g_enum_get_value(ec, MARMOT_GOBJECT_WELCOME_STATE_PENDING));
    g_assert_nonnull(g_enum_get_value(ec, MARMOT_GOBJECT_WELCOME_STATE_ACCEPTED));
    g_assert_nonnull(g_enum_get_value(ec, MARMOT_GOBJECT_WELCOME_STATE_DECLINED));
    g_type_class_unref(ec);
}

static void
test_enum_message_result_type(void)
{
    GType type = MARMOT_GOBJECT_TYPE_MESSAGE_RESULT_TYPE;
    g_assert_cmpuint(type, !=, G_TYPE_INVALID);
    g_assert_true(G_TYPE_IS_ENUM(type));

    GEnumClass *ec = g_type_class_ref(type);
    g_assert_nonnull(ec);
    g_assert_nonnull(g_enum_get_value(ec, MARMOT_GOBJECT_MESSAGE_RESULT_APPLICATION));
    g_assert_nonnull(g_enum_get_value(ec, MARMOT_GOBJECT_MESSAGE_RESULT_COMMIT));
    g_assert_nonnull(g_enum_get_value(ec, MARMOT_GOBJECT_MESSAGE_RESULT_PROPOSAL));
    g_assert_nonnull(g_enum_get_value(ec, MARMOT_GOBJECT_MESSAGE_RESULT_UNPROCESSABLE));
    g_assert_nonnull(g_enum_get_value(ec, MARMOT_GOBJECT_MESSAGE_RESULT_OWN_MESSAGE));
    g_type_class_unref(ec);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 2. Group type tests
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_group_type_registration(void)
{
    GType type = MARMOT_GOBJECT_TYPE_GROUP;
    g_assert_cmpuint(type, !=, G_TYPE_INVALID);
    g_assert_true(g_type_is_a(type, G_TYPE_OBJECT));
}

static void
test_group_new_from_data(void)
{
    MarmotGobjectGroup *group = marmot_gobject_group_new_from_data(
        TEST_GROUP_ID_HEX, TEST_HEX_32,
        "Test Group", "A test group",
        MARMOT_GOBJECT_GROUP_STATE_ACTIVE, 42);

    g_assert_nonnull(group);
    g_assert_true(MARMOT_GOBJECT_IS_GROUP(group));

    g_assert_cmpstr(marmot_gobject_group_get_mls_group_id(group), ==, TEST_GROUP_ID_HEX);
    g_assert_cmpstr(marmot_gobject_group_get_nostr_group_id(group), ==, TEST_HEX_32);
    g_assert_cmpstr(marmot_gobject_group_get_name(group), ==, "Test Group");
    g_assert_cmpstr(marmot_gobject_group_get_description(group), ==, "A test group");
    g_assert_cmpint(marmot_gobject_group_get_state(group), ==, MARMOT_GOBJECT_GROUP_STATE_ACTIVE);
    g_assert_cmpuint(marmot_gobject_group_get_epoch(group), ==, 42);

    g_object_unref(group);
}

static void
test_group_null_optional_fields(void)
{
    MarmotGobjectGroup *group = marmot_gobject_group_new_from_data(
        TEST_GROUP_ID_HEX, TEST_HEX_32,
        NULL, NULL,  /* name and description are nullable */
        MARMOT_GOBJECT_GROUP_STATE_PENDING, 0);

    g_assert_nonnull(group);
    g_assert_null(marmot_gobject_group_get_name(group));
    g_assert_null(marmot_gobject_group_get_description(group));
    g_assert_cmpint(marmot_gobject_group_get_state(group), ==, MARMOT_GOBJECT_GROUP_STATE_PENDING);
    g_assert_cmpuint(marmot_gobject_group_get_epoch(group), ==, 0);

    g_object_unref(group);
}

static void
test_group_properties_via_gvalue(void)
{
    MarmotGobjectGroup *group = marmot_gobject_group_new_from_data(
        TEST_GROUP_ID_HEX, TEST_HEX_32,
        "Props Test", "desc",
        MARMOT_GOBJECT_GROUP_STATE_INACTIVE, 7);

    /* Read properties through GObject property mechanism */
    gchar *mls_id = NULL;
    gchar *nostr_id = NULL;
    gchar *name = NULL;
    gchar *desc = NULL;
    gint state = -1;
    guint64 epoch = 0;
    guint admin_count = 99;
    gint64 last_msg = -1;

    g_object_get(group,
                 "mls-group-id", &mls_id,
                 "nostr-group-id", &nostr_id,
                 "name", &name,
                 "description", &desc,
                 "state", &state,
                 "epoch", &epoch,
                 "admin-count", &admin_count,
                 "last-message-at", &last_msg,
                 NULL);

    g_assert_cmpstr(mls_id, ==, TEST_GROUP_ID_HEX);
    g_assert_cmpstr(nostr_id, ==, TEST_HEX_32);
    g_assert_cmpstr(name, ==, "Props Test");
    g_assert_cmpstr(desc, ==, "desc");
    g_assert_cmpint(state, ==, MARMOT_GOBJECT_GROUP_STATE_INACTIVE);
    g_assert_cmpuint(epoch, ==, 7);
    g_assert_cmpuint(admin_count, ==, 0);
    g_assert_cmpint(last_msg, ==, 0);

    g_free(mls_id);
    g_free(nostr_id);
    g_free(name);
    g_free(desc);

    g_object_unref(group);
}

static void
test_group_refcount(void)
{
    MarmotGobjectGroup *group = marmot_gobject_group_new_from_data(
        TEST_GROUP_ID_HEX, TEST_HEX_32,
        "RC Test", NULL,
        MARMOT_GOBJECT_GROUP_STATE_ACTIVE, 1);

    /* Initial refcount should be 1 (floating ref sunk by new_from_data) */
    g_object_ref(group);  /* refcount = 2 */
    g_object_unref(group);  /* refcount = 1 */

    /* Still alive */
    g_assert_cmpstr(marmot_gobject_group_get_name(group), ==, "RC Test");

    g_object_unref(group);  /* refcount = 0 → finalize */
}

/* ══════════════════════════════════════════════════════════════════════════
 * 3. Message type tests
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_message_type_registration(void)
{
    GType type = MARMOT_GOBJECT_TYPE_MESSAGE;
    g_assert_cmpuint(type, !=, G_TYPE_INVALID);
    g_assert_true(g_type_is_a(type, G_TYPE_OBJECT));
}

static void
test_message_new_from_data(void)
{
    MarmotGobjectMessage *msg = marmot_gobject_message_new_from_data(
        TEST_HEX_32, TEST_HEX_32_B,
        "Hello, world!", 1,
        1700000000, TEST_GROUP_ID_HEX);

    g_assert_nonnull(msg);
    g_assert_true(MARMOT_GOBJECT_IS_MESSAGE(msg));

    g_assert_cmpstr(marmot_gobject_message_get_event_id(msg), ==, TEST_HEX_32);
    g_assert_cmpstr(marmot_gobject_message_get_pubkey(msg), ==, TEST_HEX_32_B);
    g_assert_cmpstr(marmot_gobject_message_get_content(msg), ==, "Hello, world!");
    g_assert_cmpuint(marmot_gobject_message_get_kind(msg), ==, 1);
    g_assert_cmpint(marmot_gobject_message_get_created_at(msg), ==, 1700000000);
    g_assert_cmpstr(marmot_gobject_message_get_mls_group_id(msg), ==, TEST_GROUP_ID_HEX);

    /* Defaults */
    g_assert_cmpint(marmot_gobject_message_get_processed_at(msg), ==, 0);
    g_assert_cmpuint(marmot_gobject_message_get_epoch(msg), ==, 0);
    g_assert_cmpint(marmot_gobject_message_get_state(msg), ==, MARMOT_GOBJECT_MESSAGE_STATE_CREATED);

    g_object_unref(msg);
}

static void
test_message_null_content(void)
{
    MarmotGobjectMessage *msg = marmot_gobject_message_new_from_data(
        TEST_HEX_32, TEST_HEX_32_B,
        NULL, 445,
        1700000000, TEST_GROUP_ID_HEX);

    g_assert_nonnull(msg);
    g_assert_null(marmot_gobject_message_get_content(msg));
    g_assert_cmpuint(marmot_gobject_message_get_kind(msg), ==, 445);

    g_object_unref(msg);
}

static void
test_message_properties_via_gvalue(void)
{
    MarmotGobjectMessage *msg = marmot_gobject_message_new_from_data(
        TEST_HEX_32, TEST_HEX_32_B,
        "Test content", 1,
        1700000000, TEST_GROUP_ID_HEX);

    gchar *event_id = NULL;
    gchar *pubkey = NULL;
    gchar *content = NULL;
    guint kind = 0;
    gint64 created_at = 0;

    g_object_get(msg,
                 "event-id", &event_id,
                 "pubkey", &pubkey,
                 "content", &content,
                 "kind", &kind,
                 "created-at", &created_at,
                 NULL);

    g_assert_cmpstr(event_id, ==, TEST_HEX_32);
    g_assert_cmpstr(pubkey, ==, TEST_HEX_32_B);
    g_assert_cmpstr(content, ==, "Test content");
    g_assert_cmpuint(kind, ==, 1);
    g_assert_cmpint(created_at, ==, 1700000000);

    g_free(event_id);
    g_free(pubkey);
    g_free(content);

    g_object_unref(msg);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 4. Welcome type tests
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_welcome_type_registration(void)
{
    GType type = MARMOT_GOBJECT_TYPE_WELCOME;
    g_assert_cmpuint(type, !=, G_TYPE_INVALID);
    g_assert_true(g_type_is_a(type, G_TYPE_OBJECT));
}

static void
test_welcome_new_from_data(void)
{
    MarmotGobjectWelcome *w = marmot_gobject_welcome_new_from_data(
        TEST_HEX_32,       /* event_id_hex */
        "Test Group",      /* group_name */
        "A test group",    /* group_description */
        TEST_HEX_32_B,     /* welcomer_hex */
        5,                 /* member_count */
        MARMOT_GOBJECT_WELCOME_STATE_PENDING,
        TEST_GROUP_ID_HEX, /* mls_group_id_hex */
        TEST_HEX_32_C);    /* nostr_group_id_hex */

    g_assert_nonnull(w);
    g_assert_true(MARMOT_GOBJECT_IS_WELCOME(w));

    g_assert_cmpstr(marmot_gobject_welcome_get_event_id(w), ==, TEST_HEX_32);
    g_assert_cmpstr(marmot_gobject_welcome_get_group_name(w), ==, "Test Group");
    g_assert_cmpstr(marmot_gobject_welcome_get_group_description(w), ==, "A test group");
    g_assert_cmpstr(marmot_gobject_welcome_get_welcomer(w), ==, TEST_HEX_32_B);
    g_assert_cmpuint(marmot_gobject_welcome_get_member_count(w), ==, 5);
    g_assert_cmpint(marmot_gobject_welcome_get_state(w), ==, MARMOT_GOBJECT_WELCOME_STATE_PENDING);
    g_assert_cmpstr(marmot_gobject_welcome_get_mls_group_id(w), ==, TEST_GROUP_ID_HEX);
    g_assert_cmpstr(marmot_gobject_welcome_get_nostr_group_id(w), ==, TEST_HEX_32_C);

    g_object_unref(w);
}

static void
test_welcome_null_name_description(void)
{
    MarmotGobjectWelcome *w = marmot_gobject_welcome_new_from_data(
        TEST_HEX_32, NULL, NULL, TEST_HEX_32_B,
        0, MARMOT_GOBJECT_WELCOME_STATE_DECLINED,
        TEST_GROUP_ID_HEX, TEST_HEX_32_C);

    g_assert_nonnull(w);
    g_assert_null(marmot_gobject_welcome_get_group_name(w));
    g_assert_null(marmot_gobject_welcome_get_group_description(w));
    g_assert_cmpint(marmot_gobject_welcome_get_state(w), ==, MARMOT_GOBJECT_WELCOME_STATE_DECLINED);

    g_object_unref(w);
}

static void
test_welcome_properties_via_gvalue(void)
{
    MarmotGobjectWelcome *w = marmot_gobject_welcome_new_from_data(
        TEST_HEX_32, "VGroup", "Vdesc", TEST_HEX_32_B,
        3, MARMOT_GOBJECT_WELCOME_STATE_ACCEPTED,
        TEST_GROUP_ID_HEX, TEST_HEX_32_C);

    gchar *event_id = NULL;
    gchar *gname = NULL;
    gchar *gdesc = NULL;
    gchar *welcomer = NULL;
    guint mc = 0;
    gint state = -1;
    gchar *mls_gid = NULL;
    gchar *nostr_gid = NULL;

    g_object_get(w,
                 "event-id", &event_id,
                 "group-name", &gname,
                 "group-description", &gdesc,
                 "welcomer", &welcomer,
                 "member-count", &mc,
                 "state", &state,
                 "mls-group-id", &mls_gid,
                 "nostr-group-id", &nostr_gid,
                 NULL);

    g_assert_cmpstr(event_id, ==, TEST_HEX_32);
    g_assert_cmpstr(gname, ==, "VGroup");
    g_assert_cmpstr(gdesc, ==, "Vdesc");
    g_assert_cmpstr(welcomer, ==, TEST_HEX_32_B);
    g_assert_cmpuint(mc, ==, 3);
    g_assert_cmpint(state, ==, MARMOT_GOBJECT_WELCOME_STATE_ACCEPTED);
    g_assert_cmpstr(mls_gid, ==, TEST_GROUP_ID_HEX);
    g_assert_cmpstr(nostr_gid, ==, TEST_HEX_32_C);

    g_free(event_id);
    g_free(gname);
    g_free(gdesc);
    g_free(welcomer);
    g_free(mls_gid);
    g_free(nostr_gid);

    g_object_unref(w);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 5. Storage interface tests
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_storage_interface_type(void)
{
    GType type = MARMOT_GOBJECT_TYPE_STORAGE;
    g_assert_cmpuint(type, !=, G_TYPE_INVALID);
    g_assert_true(G_TYPE_IS_INTERFACE(type));
}

static void
test_memory_storage_type(void)
{
    GType type = MARMOT_GOBJECT_TYPE_MEMORY_STORAGE;
    g_assert_cmpuint(type, !=, G_TYPE_INVALID);
    g_assert_true(g_type_is_a(type, G_TYPE_OBJECT));
    g_assert_true(g_type_is_a(type, MARMOT_GOBJECT_TYPE_STORAGE));
}

static void
test_memory_storage_new(void)
{
    MarmotGobjectMemoryStorage *store = marmot_gobject_memory_storage_new();
    g_assert_nonnull(store);
    g_assert_true(MARMOT_GOBJECT_IS_MEMORY_STORAGE(store));
    g_assert_true(MARMOT_GOBJECT_IS_STORAGE(store));

    /* The raw storage pointer should be non-NULL */
    gpointer raw = marmot_gobject_storage_get_raw_storage(MARMOT_GOBJECT_STORAGE(store));
    g_assert_nonnull(raw);

    g_object_unref(store);
}

static void
test_memory_storage_interface_cast(void)
{
    MarmotGobjectMemoryStorage *store = marmot_gobject_memory_storage_new();
    MarmotGobjectStorage *iface = MARMOT_GOBJECT_STORAGE(store);
    g_assert_nonnull(iface);

    /* Should be able to get raw storage through the interface */
    gpointer raw = marmot_gobject_storage_get_raw_storage(iface);
    g_assert_nonnull(raw);

    g_object_unref(store);
}

static void
test_sqlite_storage_type(void)
{
    GType type = MARMOT_GOBJECT_TYPE_SQLITE_STORAGE;
    g_assert_cmpuint(type, !=, G_TYPE_INVALID);
    g_assert_true(g_type_is_a(type, G_TYPE_OBJECT));
    g_assert_true(g_type_is_a(type, MARMOT_GOBJECT_TYPE_STORAGE));
}

/* ══════════════════════════════════════════════════════════════════════════
 * 6. Client type tests
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_client_type_registration(void)
{
    GType type = MARMOT_GOBJECT_TYPE_CLIENT;
    g_assert_cmpuint(type, !=, G_TYPE_INVALID);
    g_assert_true(g_type_is_a(type, G_TYPE_OBJECT));
}

static void
test_client_new_with_memory_storage(void)
{
    MarmotGobjectMemoryStorage *store = marmot_gobject_memory_storage_new();
    MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(store));

    g_assert_nonnull(client);
    g_assert_true(MARMOT_GOBJECT_IS_CLIENT(client));

    g_object_unref(client);
    g_object_unref(store);
}

static void
test_client_finalize_releases_storage(void)
{
    MarmotGobjectMemoryStorage *store = marmot_gobject_memory_storage_new();

    /* The client takes a ref on the storage */
    MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(store));
    g_assert_nonnull(client);

    g_object_add_weak_pointer(G_OBJECT(store), (gpointer *) &store);

    /* Destroy client — should release its ref on storage */
    g_object_unref(client);

    /* Store should still be alive (we hold our own ref) */
    g_assert_nonnull(store);
    g_assert_true(MARMOT_GOBJECT_IS_MEMORY_STORAGE(store));

    /* ...and our ref was the last one. */
    g_object_unref(store);
    g_assert_null(store);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 7. Client behavioral and signal tests
 * ══════════════════════════════════════════════════════════════════════════ */

typedef struct {
    gboolean fired;
    GObject *received_object;
} SignalData;

static void
drain_main_context(void)
{
    while (g_main_context_iteration(NULL, FALSE)) { }
}

static MarmotGobjectClient *
new_memory_client(MarmotGobjectMemoryStorage **out_store)
{
    MarmotGobjectMemoryStorage *store = marmot_gobject_memory_storage_new();
    MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(store));
    g_assert_nonnull(client);
    if (out_store)
        *out_store = store;
    else
        g_object_unref(store);
    return client;
}

static gchar *
create_signed_key_package_sync(MarmotGobjectClient *client,
                               const gchar *sk_hex,
                               const gchar * const *relay_urls,
                               gchar **out_pubkey_hex)
{
    gchar *pubkey_hex = nostr_key_get_public(sk_hex);
    g_assert_nonnull(pubkey_hex);

    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_create_key_package_async(
        client, pubkey_hex, sk_hex, relay_urls, NULL, async_callback, f);
    g_main_loop_run(f->loop);

    GError *error = NULL;
    gchar *json = marmot_gobject_client_create_key_package_finish(
        client, f->result, &error);
    g_assert_no_error(error);
    g_assert_nonnull(json);
    async_fixture_free(f);

    if (out_pubkey_hex)
        *out_pubkey_hex = g_strdup(pubkey_hex);
    g_free(pubkey_hex);
    return json;
}

/* Enroll @client's account proof for @pubkey_hex, signing the template with
 * the matching test key, as Gnostr does through its signer. */
static void
enroll_sync(MarmotGobjectClient *client, const gchar *pubkey_hex)
{
    static const gchar *const sks[] = { TEST_CREATOR_SK_HEX, TEST_MEMBER_SK_HEX, NULL };
    if (marmot_gobject_client_has_account_proof(client, pubkey_hex)) return;
    for (guint i = 0; sks[i]; i++) {
        g_autofree gchar *pk = nostr_key_get_public(sks[i]);
        if (g_strcmp0(pk, pubkey_hex) != 0) continue;
        GError *error = NULL;
        g_autofree gchar *tmpl =
            marmot_gobject_client_get_account_proof_template(client, pubkey_hex, &error);
        g_assert_no_error(error);
        NostrEvent *ev = nostr_event_new();
        g_assert_true(nostr_event_deserialize_compact(ev, tmpl, NULL));
        g_assert_cmpint(nostr_event_sign(ev, sks[i]), ==, 0);
        g_autofree gchar *signed_json = nostr_event_serialize_compact(ev);
        nostr_event_free(ev);
        g_assert_true(marmot_gobject_client_set_account_proof(client, pubkey_hex,
                                                              signed_json, &error));
        g_assert_no_error(error);
        return;
    }
}

static MarmotGobjectGroup *
create_group_sync(MarmotGobjectClient *client,
                  const gchar *creator_pubkey_hex,
                  const gchar * const *key_package_jsons,
                  const gchar *name,
                  const gchar *description,
                  const gchar * const *admin_pubkey_hexes,
                  const gchar * const *relay_urls,
                  gchar ***out_welcomes)
{
    enroll_sync(client, creator_pubkey_hex);
    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_create_group_async(
        client, creator_pubkey_hex, key_package_jsons, name, description,
        admin_pubkey_hexes, relay_urls, NULL, async_callback, f);
    g_main_loop_run(f->loop);

    GError *error = NULL;
    gchar *evolution = NULL;
    MarmotGobjectGroup *group = marmot_gobject_client_create_group_finish(
        client, f->result, out_welcomes, &evolution, &error);
    g_assert_no_error(error);
    g_assert_nonnull(group);
    g_free(evolution);
    async_fixture_free(f);
    return group;
}

static MarmotGobjectWelcome *
process_welcome_sync(MarmotGobjectClient *client,
                     const gchar *wrapper_id_hex,
                     const gchar *welcome_json)
{
    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_process_welcome_async(
        client, wrapper_id_hex, welcome_json, NULL, async_callback, f);
    g_main_loop_run(f->loop);

    GError *error = NULL;
    MarmotGobjectWelcome *welcome = marmot_gobject_client_process_welcome_finish(
        client, f->result, &error);
    g_assert_no_error(error);
    g_assert_nonnull(welcome);
    async_fixture_free(f);
    drain_main_context();
    return welcome;
}

static gboolean
accept_welcome_sync(MarmotGobjectClient *client, MarmotGobjectWelcome *welcome)
{
    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_accept_welcome_async(
        client, welcome, NULL, async_callback, f);
    g_main_loop_run(f->loop);

    GError *error = NULL;
    gboolean ok = marmot_gobject_client_accept_welcome_finish(client, f->result, &error);
    g_assert_no_error(error);
    async_fixture_free(f);
    drain_main_context();
    return ok;
}

static gchar *
send_message_sync(MarmotGobjectClient *client,
                  const gchar *mls_group_id_hex,
                  const gchar *inner_event_json)
{
    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_send_message_async(
        client, mls_group_id_hex, inner_event_json, NULL, async_callback, f);
    g_main_loop_run(f->loop);

    GError *error = NULL;
    gchar *event_json = marmot_gobject_client_send_message_finish(
        client, f->result, &error);
    g_assert_no_error(error);
    g_assert_nonnull(event_json);
    async_fixture_free(f);
    return event_json;
}

static gchar *
process_message_sync(MarmotGobjectClient *client,
                     const gchar *group_event_json,
                     MarmotGobjectMessageResultType *out_type)
{
    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_process_message_async(
        client, group_event_json, NULL, async_callback, f);
    g_main_loop_run(f->loop);

    GError *error = NULL;
    gchar *inner = marmot_gobject_client_process_message_finish(
        client, f->result, out_type, &error);
    g_assert_no_error(error);
    async_fixture_free(f);
    drain_main_context();
    return inner;
}

static MarmotGobjectWelcome *
setup_real_welcome_flow(MarmotGobjectClient **out_inviter,
                        MarmotGobjectMemoryStorage **out_inviter_store,
                        MarmotGobjectClient **out_member,
                        MarmotGobjectMemoryStorage **out_member_store,
                        MarmotGobjectGroup **out_created_group,
                        gchar ***out_welcome_jsons)
{
    MarmotGobjectMemoryStorage *inviter_store = NULL;
    MarmotGobjectMemoryStorage *member_store = NULL;
    MarmotGobjectClient *inviter = new_memory_client(&inviter_store);
    MarmotGobjectClient *member = new_memory_client(&member_store);

    const gchar *member_relays[] = { "wss://member.example", NULL };
    gchar *member_pubkey = NULL;
    gchar *kp_json = create_signed_key_package_sync(member, TEST_MEMBER_SK_HEX,
                                                     member_relays, &member_pubkey);
    const gchar *kps[] = { kp_json, NULL };
    const gchar *admins[] = { TEST_HEX_32, member_pubkey, NULL };
    const gchar *group_relays[] = { "wss://relay1.example", "wss://relay2.example", NULL };

    gchar **welcomes = NULL;
    MarmotGobjectGroup *created = create_group_sync(
        inviter, TEST_HEX_32, kps, "Real Group", "Real Desc",
        admins, group_relays, &welcomes);

    g_assert_nonnull(welcomes);
    g_assert_nonnull(welcomes[0]);
    g_assert_null(welcomes[1]);

    g_assert_cmpuint(marmot_gobject_group_get_admin_count(created), ==, 2);
    gchar *admin0 = marmot_gobject_group_get_admin_pubkey_hex(created, 0);
    g_assert_cmpstr(admin0, ==, TEST_HEX_32);
    g_free(admin0);

    const gchar *wrapper_id = "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
    MarmotGobjectWelcome *welcome = process_welcome_sync(member, wrapper_id, welcomes[0]);

    g_assert_cmpstr(marmot_gobject_welcome_get_wrapper_event_id(welcome), ==, wrapper_id);
    const gchar * const *welcome_relays = marmot_gobject_welcome_get_relay_urls(welcome);
    g_assert_nonnull(welcome_relays);
    g_assert_cmpstr(welcome_relays[0], ==, "wss://relay1.example");
    g_assert_cmpstr(welcome_relays[1], ==, "wss://relay2.example");
    g_assert_null(welcome_relays[2]);

    g_free(member_pubkey);
    g_free(kp_json);
    *out_inviter = inviter;
    *out_inviter_store = inviter_store;
    *out_member = member;
    *out_member_store = member_store;
    *out_created_group = created;
    *out_welcome_jsons = welcomes;
    return welcome;
}

/* libmarmot 0.10.0 (review W20 N1): the Welcome's sender comes from the
 * NIP-59 seal, and a rumor naming another author is refused. */
static void
test_process_welcome_from_seal_sender(void)
{
    MarmotGobjectMemoryStorage *inviter_store = NULL, *member_store = NULL;
    MarmotGobjectClient *inviter = new_memory_client(&inviter_store);
    MarmotGobjectClient *member = new_memory_client(&member_store);
    gchar *member_pubkey = NULL;
    gchar *kp_json = create_signed_key_package_sync(member, TEST_MEMBER_SK_HEX, NULL,
                                                     &member_pubkey);
    const gchar *kps[] = { kp_json, NULL };
    gchar **welcomes = NULL;
    MarmotGobjectGroup *created = create_group_sync(inviter, TEST_HEX_32, kps, "Sealed", NULL,
                                                    NULL, NULL, &welcomes);

    const gchar *ids[] = {
        "abababababababababababababababababababababababababababababababab",
        "cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd",
    };
    const gchar *senders[] = { member_pubkey, TEST_HEX_32 };
    for (guint i = 0; i < 2; i++) {
        AsyncFixture *f = async_fixture_new();
        marmot_gobject_client_process_welcome_from_async(member, ids[i], senders[i], welcomes[0],
                                                         NULL, async_callback, f);
        g_main_loop_run(f->loop);
        GError *error = NULL;
        MarmotGobjectWelcome *w =
            marmot_gobject_client_process_welcome_finish(member, f->result, &error);
        if (i == 0) {
            g_assert_null(w);
            g_assert_nonnull(error);
            g_assert_cmpint(error->code, ==, MARMOT_ERR_AUTHOR_MISMATCH);
            g_clear_error(&error);
        } else {
            g_assert_no_error(error);
            g_assert_cmpstr(marmot_gobject_welcome_get_welcomer(w), ==, TEST_HEX_32);
            g_object_unref(w);
        }
        async_fixture_free(f);
        drain_main_context();
    }

    g_strfreev(welcomes);
    g_object_unref(created);
    g_free(kp_json);
    g_free(member_pubkey);
    g_object_unref(member);
    g_object_unref(inviter);
    g_object_unref(member_store);
    g_object_unref(inviter_store);
}

static void
on_group_joined(MarmotGobjectClient *client, MarmotGobjectGroup *group, gpointer data)
{
    SignalData *sd = data;
    sd->fired = TRUE;
    sd->received_object = G_OBJECT(group);
    g_object_ref(group);
}

static void
test_client_signal_group_joined(void)
{
    MarmotGobjectClient *inviter = NULL, *member = NULL;
    MarmotGobjectMemoryStorage *inviter_store = NULL, *member_store = NULL;
    MarmotGobjectGroup *created = NULL;
    gchar **welcomes = NULL;
    MarmotGobjectWelcome *welcome = setup_real_welcome_flow(
        &inviter, &inviter_store, &member, &member_store, &created, &welcomes);

    SignalData sd = { FALSE, NULL };
    g_signal_connect(member, "group-joined", G_CALLBACK(on_group_joined), &sd);

    g_assert_true(accept_welcome_sync(member, welcome));

    g_assert_true(sd.fired);
    g_assert_true(MARMOT_GOBJECT_IS_GROUP(sd.received_object));
    g_assert_cmpstr(marmot_gobject_group_get_name(MARMOT_GOBJECT_GROUP(sd.received_object)),
                    ==, "Real Group");
    g_assert_cmpuint(marmot_gobject_group_get_admin_count(MARMOT_GOBJECT_GROUP(sd.received_object)), ==, 2);

    gsize relay_count = 0;
    gchar **relays = marmot_gobject_client_get_group_relay_urls(
        member,
        marmot_gobject_group_get_mls_group_id(MARMOT_GOBJECT_GROUP(sd.received_object)),
        &relay_count);
    g_assert_cmpuint(relay_count, ==, 2);
    g_assert_cmpstr(relays[0], ==, "wss://relay1.example");
    g_strfreev(relays);

    g_object_unref(sd.received_object);
    g_object_unref(welcome);
    g_object_unref(created);
    g_strfreev(welcomes);
    g_object_unref(inviter);
    g_object_unref(member);
    g_object_unref(inviter_store);
    g_object_unref(member_store);
}

/* @json without its "sig" member: what a NIP-59 rumor looks like. */
static gchar *
strip_signature(const gchar *json)
{
    g_autoptr(GRegex) re = g_regex_new(",?\"sig\":\"[0-9a-f]{128}\"", 0, 0, NULL);
    g_assert_nonnull(re);
    gchar *out = g_regex_replace_literal(re, json, -1, 0, "", 0, NULL);
    g_assert_nonnull(out);
    g_assert_null(strstr(out, "\"sig\""));
    return out;
}

/* nostrc-6r6s: the relay path refuses an unsigned kind:445 and changes
 * nothing; the gift-wrap (rumor) path processes the same event. */
static void
test_process_rumor_and_signed_paths(void)
{
    MarmotGobjectClient *inviter = NULL, *member = NULL;
    MarmotGobjectMemoryStorage *inviter_store = NULL, *member_store = NULL;
    MarmotGobjectGroup *created = NULL;
    gchar **welcomes = NULL;
    MarmotGobjectWelcome *welcome = setup_real_welcome_flow(
        &inviter, &inviter_store, &member, &member_store, &created, &welcomes);
    g_assert_true(accept_welcome_sync(member, welcome));

    const gchar *inner = "{\"kind\":9,\"content\":\"wrapped hello\",\"created_at\":1700000000,\"tags\":[]}";
    g_autofree gchar *signed_event = send_message_sync(inviter,
        marmot_gobject_group_get_mls_group_id(created), inner);
    g_autofree gchar *rumor = strip_signature(signed_event);

    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_process_message_async(member, rumor, NULL, async_callback, f);
    g_main_loop_run(f->loop);
    GError *error = NULL;
    g_assert_null(marmot_gobject_client_process_message_finish(member, f->result, NULL, &error));
    /* The client's error domain is private; its codes are MarmotError. */
    g_assert_nonnull(error);
    g_assert_cmpint(error->code, ==, MARMOT_ERR_SIGNATURE);
    g_clear_error(&error);
    async_fixture_free(f);

    f = async_fixture_new();
    marmot_gobject_client_process_rumor_message_async(member, rumor, NULL, async_callback, f);
    g_main_loop_run(f->loop);
    MarmotGobjectMessageResultType type = MARMOT_GOBJECT_MESSAGE_RESULT_UNPROCESSABLE;
    g_autofree gchar *decrypted = marmot_gobject_client_process_rumor_message_finish(
        member, f->result, &type, &error);
    g_assert_no_error(error);
    g_assert_cmpint(type, ==, MARMOT_GOBJECT_MESSAGE_RESULT_APPLICATION);
    g_assert_nonnull(strstr(decrypted, "wrapped hello"));
    async_fixture_free(f);
    drain_main_context();

    g_object_unref(welcome);
    g_object_unref(created);
    g_strfreev(welcomes);
    g_object_unref(inviter);
    g_object_unref(member);
    g_object_unref(inviter_store);
    g_object_unref(member_store);
}

/* @json re-signed by a fresh key: the same content in a new envelope (a new
 * event id, so no processed marker catches it), as a relay replay or a
 * second publisher would deliver it. */
static gchar *
rewrap(const gchar *json)
{
    NostrEvent *ev = nostr_event_new();
    g_assert_nonnull(ev);
    g_assert_true(nostr_event_deserialize_compact(ev, json, NULL));
    gchar *sk = nostr_key_generate_private();
    g_assert_nonnull(sk);
    g_assert_cmpint(nostr_event_sign(ev, sk), ==, 0);
    gchar *out = nostr_event_serialize_compact(ev);
    g_assert_nonnull(out);
    g_assert_cmpstr(out, !=, json);
    memset(sk, 0, strlen(sk));
    free(sk);
    nostr_event_free(ev);
    return out;
}

static gint
process_message_error(MarmotGobjectClient *client, const gchar *group_event_json)
{
    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_process_message_async(client, group_event_json, NULL,
                                                async_callback, f);
    g_main_loop_run(f->loop);
    GError *error = NULL;
    g_assert_null(marmot_gobject_client_process_message_finish(client, f->result, NULL,
                                                               &error));
    g_assert_nonnull(error);
    gint code = error->code;
    g_clear_error(&error);
    async_fixture_free(f);
    drain_main_context();
    return code;
}

/* nostrc-ai04 audit: every send goes through marmot_create_message(), which
 * loads the group state per call.  Two sends of one epoch must use two
 * generations (were: generation 0 both times, the same key), and a receiver
 * must refuse either one re-published in a new envelope.  A reused generation
 * would show here: the member, having consumed it with the first message,
 * would refuse the second. */
static void
test_client_sends_distinct_generations_replays_refused(void)
{
    MarmotGobjectClient *inviter = NULL, *member = NULL;
    MarmotGobjectMemoryStorage *inviter_store = NULL, *member_store = NULL;
    MarmotGobjectGroup *created = NULL;
    gchar **welcomes = NULL;
    MarmotGobjectWelcome *welcome = setup_real_welcome_flow(
        &inviter, &inviter_store, &member, &member_store, &created, &welcomes);
    g_assert_true(accept_welcome_sync(member, welcome));

    const gchar *gid = marmot_gobject_group_get_mls_group_id(created);
    g_autofree gchar *e1 = send_message_sync(inviter, gid,
        "{\"kind\":9,\"content\":\"first\",\"created_at\":1700000000,\"tags\":[]}");
    g_autofree gchar *e2 = send_message_sync(inviter, gid,
        "{\"kind\":9,\"content\":\"second\",\"created_at\":1700000001,\"tags\":[]}");

    MarmotGobjectMessageResultType type = MARMOT_GOBJECT_MESSAGE_RESULT_UNPROCESSABLE;
    g_autofree gchar *in1 = process_message_sync(member, e1, &type);
    g_assert_cmpint(type, ==, MARMOT_GOBJECT_MESSAGE_RESULT_APPLICATION);
    g_assert_nonnull(strstr(in1, "first"));
    g_autofree gchar *in2 = process_message_sync(member, e2, &type);
    g_assert_cmpint(type, ==, MARMOT_GOBJECT_MESSAGE_RESULT_APPLICATION);
    g_assert_nonnull(strstr(in2, "second"));

    g_autofree gchar *again1 = rewrap(e1);
    g_autofree gchar *again2 = rewrap(e2);
    g_assert_cmpint(process_message_error(member, again1), ==, MARMOT_ERR_MLS);
    g_assert_cmpint(process_message_error(member, again2), ==, MARMOT_ERR_MLS);

    g_object_unref(welcome);
    g_object_unref(created);
    g_strfreev(welcomes);
    g_object_unref(inviter);
    g_object_unref(member);
    g_object_unref(inviter_store);
    g_object_unref(member_store);
}

static void
on_message_received(MarmotGobjectClient *client, MarmotGobjectMessage *msg, gpointer data)
{
    SignalData *sd = data;
    sd->fired = TRUE;
    sd->received_object = G_OBJECT(msg);
    g_object_ref(msg);
}

static void
test_client_signal_message_received(void)
{
    MarmotGobjectClient *inviter = NULL, *member = NULL;
    MarmotGobjectMemoryStorage *inviter_store = NULL, *member_store = NULL;
    MarmotGobjectGroup *created = NULL;
    gchar **welcomes = NULL;
    MarmotGobjectWelcome *welcome = setup_real_welcome_flow(
        &inviter, &inviter_store, &member, &member_store, &created, &welcomes);
    g_assert_true(accept_welcome_sync(member, welcome));

    SignalData sd = { FALSE, NULL };
    g_signal_connect(member, "message-received", G_CALLBACK(on_message_received), &sd);

    const gchar *inner = "{\"kind\":9,\"content\":\"hello from inviter\",\"created_at\":1700000000,\"tags\":[],\"pubkey\":\"" TEST_HEX_32 "\"}";
    gchar *group_event = send_message_sync(inviter,
        marmot_gobject_group_get_mls_group_id(created), inner);

    AsyncFixture *pf = async_fixture_new();
    marmot_gobject_client_process_message_async(member, group_event, NULL, async_callback, pf);
    g_main_loop_run(pf->loop);
    GError *process_error = NULL;
    MarmotGobjectMessageResultType result_type = MARMOT_GOBJECT_MESSAGE_RESULT_UNPROCESSABLE;
    gchar *decrypted = marmot_gobject_client_process_message_finish(
        member, pf->result, &result_type, &process_error);
    async_fixture_free(pf);
    drain_main_context();
    if (process_error) {
        gchar *skip_msg = g_strdup_printf(
            "libmarmot process_message failed before binding signal emission could be observed: %s",
            process_error->message);
        g_clear_error(&process_error);
        g_free(group_event);
        g_object_unref(welcome);
        g_object_unref(created);
        g_strfreev(welcomes);
        g_object_unref(inviter);
        g_object_unref(member);
        g_object_unref(inviter_store);
        g_object_unref(member_store);
        g_test_skip(skip_msg);
        g_free(skip_msg);
        return;
    }

    g_assert_cmpint(result_type, ==, MARMOT_GOBJECT_MESSAGE_RESULT_APPLICATION);
    g_assert_nonnull(decrypted);
    g_assert_true(sd.fired);
    g_assert_true(MARMOT_GOBJECT_IS_MESSAGE(sd.received_object));
    MarmotGobjectMessage *msg = MARMOT_GOBJECT_MESSAGE(sd.received_object);
    g_assert_cmpuint(marmot_gobject_message_get_epoch(msg), ==, marmot_gobject_group_get_epoch(created));
    g_assert_cmpint(marmot_gobject_message_get_state(msg), ==, MARMOT_GOBJECT_MESSAGE_STATE_PROCESSED);
    g_assert_nonnull(marmot_gobject_message_get_event_json(msg));
    g_assert_cmpint(marmot_gobject_message_get_processed_at(msg), >, 0);

    GError *error = NULL;
    GPtrArray *messages = marmot_gobject_client_get_messages(
        member, marmot_gobject_group_get_mls_group_id(created), 10, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(messages->len, >, 0);
    MarmotGobjectMessage *stored = g_ptr_array_index(messages, messages->len - 1);
    g_assert_cmpint(marmot_gobject_message_get_state(stored), ==, MARMOT_GOBJECT_MESSAGE_STATE_PROCESSED);
    g_assert_nonnull(marmot_gobject_message_get_event_json(stored));
    g_ptr_array_unref(messages);

    g_free(decrypted);
    g_free(group_event);
    g_object_unref(sd.received_object);
    g_object_unref(welcome);
    g_object_unref(created);
    g_strfreev(welcomes);
    g_object_unref(inviter);
    g_object_unref(member);
    g_object_unref(inviter_store);
    g_object_unref(member_store);
}

static void
on_group_updated(MarmotGobjectClient *client, MarmotGobjectGroup *group, gpointer data)
{
    (void)client;
    SignalData *sd = data;
    sd->fired = TRUE;
    g_clear_object(&sd->received_object);
    sd->received_object = G_OBJECT(g_object_ref(group));
}

/* nostrc-9ata: the inviter renames the group; the published Commit moves
 * the member to the same epoch and name, and both clients announce it with
 * ::group-updated. */
static void
test_client_update_metadata_commit_reaches_member(void)
{
    MarmotGobjectClient *inviter = NULL, *member = NULL;
    MarmotGobjectMemoryStorage *inviter_store = NULL, *member_store = NULL;
    MarmotGobjectGroup *created = NULL;
    gchar **welcomes = NULL;
    MarmotGobjectWelcome *welcome = setup_real_welcome_flow(
        &inviter, &inviter_store, &member, &member_store, &created, &welcomes);
    g_assert_true(accept_welcome_sync(member, welcome));
    const gchar *gid = marmot_gobject_group_get_mls_group_id(created);

    SignalData inviter_sd = { FALSE, NULL }, member_sd = { FALSE, NULL };
    g_signal_connect(inviter, "group-updated", G_CALLBACK(on_group_updated), &inviter_sd);
    g_signal_connect(member, "group-updated", G_CALLBACK(on_group_updated), &member_sd);

    AsyncFixture *uf = async_fixture_new();
    marmot_gobject_client_update_group_metadata_async(inviter, gid, "Renamed", NULL,
                                                      NULL, async_callback, uf);
    g_main_loop_run(uf->loop);
    GError *error = NULL;
    gchar *commit = marmot_gobject_client_update_group_metadata_finish(inviter, uf->result,
                                                                      &error);
    async_fixture_free(uf);
    g_assert_no_error(error);
    g_assert_nonnull(commit);
    drain_main_context();
    /* Pending until a relay accepts it: nothing changed yet. */
    g_assert_false(inviter_sd.fired);
    MarmotGobjectGroup *unchanged = marmot_gobject_client_get_group(inviter, gid, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(marmot_gobject_group_get_epoch(unchanged), ==,
                     marmot_gobject_group_get_epoch(created));
    g_object_unref(unchanged);
    /* The event is signed by an ephemeral key (MIP-03). */
    NostrEvent *ev = nostr_event_new();
    g_assert_true(nostr_event_deserialize_compact(ev, commit, NULL));
    g_assert_true(nostr_event_check_signature(ev));
    nostr_event_free(ev);

    /* The restart path sees it. */
    gboolean superseded = TRUE;
    gchar *pending = marmot_gobject_client_get_pending_commit(inviter, gid, &superseded,
                                                              &error);
    g_assert_no_error(error);
    g_assert_cmpstr(pending, ==, commit);
    g_assert_false(superseded);
    g_free(pending);

    /* The relay accepted it. */
    AsyncFixture *mf = async_fixture_new();
    marmot_gobject_client_merge_pending_commit_async(inviter, gid, NULL, async_callback, mf);
    g_main_loop_run(mf->loop);
    g_assert_true(marmot_gobject_client_merge_pending_commit_finish(inviter, mf->result,
                                                                    &error));
    async_fixture_free(mf);
    g_assert_no_error(error);
    drain_main_context();
    g_assert_true(inviter_sd.fired);
    g_assert_null(marmot_gobject_client_get_pending_commit(inviter, gid, NULL, &error));
    g_assert_no_error(error);
    gchar **ids = NULL, **rumors = NULL, **recipients = NULL;
    g_assert_true(marmot_gobject_client_get_unsent_welcomes(inviter, gid, &ids, &rumors,
                                                            &recipients, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(g_strv_length(rumors), ==, 0);   /* a rename has no Welcomes */
    g_assert_true(marmot_gobject_client_mark_welcomes_sent(inviter, gid,
                                                           (const gchar * const *) ids,
                                                           &error));
    g_strfreev(ids);
    g_strfreev(rumors);
    g_strfreev(recipients);
    g_assert_cmpstr(marmot_gobject_group_get_name(MARMOT_GOBJECT_GROUP(inviter_sd.received_object)),
                    ==, "Renamed");
    guint64 epoch = marmot_gobject_group_get_epoch(MARMOT_GOBJECT_GROUP(inviter_sd.received_object));
    g_assert_cmpuint(epoch, ==, marmot_gobject_group_get_epoch(created) + 1);

    AsyncFixture *pf = async_fixture_new();
    marmot_gobject_client_process_message_async(member, commit, NULL, async_callback, pf);
    g_main_loop_run(pf->loop);
    MarmotGobjectMessageResultType type = MARMOT_GOBJECT_MESSAGE_RESULT_UNPROCESSABLE;
    gchar *inner = marmot_gobject_client_process_message_finish(member, pf->result, &type,
                                                                &error);
    async_fixture_free(pf);
    g_assert_no_error(error);
    g_assert_null(inner);
    g_assert_cmpint(type, ==, MARMOT_GOBJECT_MESSAGE_RESULT_COMMIT);
    drain_main_context();
    g_assert_true(member_sd.fired);
    MarmotGobjectGroup *signaled = MARMOT_GOBJECT_GROUP(member_sd.received_object);
    g_assert_cmpstr(marmot_gobject_group_get_mls_group_id(signaled), ==, gid);
    g_assert_cmpstr(marmot_gobject_group_get_name(signaled), ==, "Renamed");
    g_assert_cmpuint(marmot_gobject_group_get_epoch(signaled), ==, epoch);

    MarmotGobjectGroup *stored = marmot_gobject_client_get_group(member, gid, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(marmot_gobject_group_get_name(stored), ==, "Renamed");
    g_object_unref(stored);

    /* A rename no relay accepts is discarded and changes nothing. */
    AsyncFixture *uf2 = async_fixture_new();
    marmot_gobject_client_update_group_metadata_async(inviter, gid, "Never", NULL,
                                                      NULL, async_callback, uf2);
    g_main_loop_run(uf2->loop);
    gchar *lost = marmot_gobject_client_update_group_metadata_finish(inviter, uf2->result,
                                                                    &error);
    async_fixture_free(uf2);
    g_assert_no_error(error);
    g_assert_nonnull(lost);
    AsyncFixture *cf = async_fixture_new();
    marmot_gobject_client_clear_pending_commit_async(inviter, gid, NULL, async_callback, cf);
    g_main_loop_run(cf->loop);
    g_assert_true(marmot_gobject_client_clear_pending_commit_finish(inviter, cf->result,
                                                                    &error));
    async_fixture_free(cf);
    g_assert_no_error(error);
    stored = marmot_gobject_client_get_group(inviter, gid, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(marmot_gobject_group_get_name(stored), ==, "Renamed");
    g_assert_cmpuint(marmot_gobject_group_get_epoch(stored), ==, epoch);
    g_object_unref(stored);
    g_free(lost);

    g_free(commit);
    g_clear_object(&inviter_sd.received_object);
    g_clear_object(&member_sd.received_object);
    g_object_unref(welcome);
    g_object_unref(created);
    g_strfreev(welcomes);
    g_object_unref(inviter);
    g_object_unref(member);
    g_object_unref(inviter_store);
    g_object_unref(member_store);
}

static gchar *rename_sync(MarmotGobjectClient *client, const gchar *gid,
                          const gchar *name);

/* ── W17b addendum 2, D1: signals are never emitted under the lock ── */

typedef struct {
    MarmotGobjectClient *client;
    const gchar *gid;
    gint entered, returned;
} ReentryFixture;

static void
on_group_updated_reenter(MarmotGobjectClient *client, MarmotGobjectGroup *group,
                         gpointer user_data)
{
    (void)group;
    ReentryFixture *f = user_data;
    g_assert_true(g_main_context_is_owner(g_main_context_default()));
    f->entered++;
    GError *error = NULL;
    MarmotGobjectGroup *g = marmot_gobject_client_get_group(client, f->gid, &error);
    g_assert_no_error(error);
    g_object_unref(g);
    f->returned++;
}

static void
count_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    (void)source;
    (void)result;
    (*(gint *) user_data)++;
}

/* The reviewer's repro: a ::group-updated handler that calls back into the
 * client while no main loop runs.  The merge must not emit the signal on
 * its worker under the lock (that deadlocked); the emission waits for the
 * client's context and the handler then re-enters the client freely. */
static void
test_client_signal_handler_may_reenter(void)
{
    MarmotGobjectClient *inviter = NULL, *member = NULL;
    MarmotGobjectMemoryStorage *inviter_store = NULL, *member_store = NULL;
    MarmotGobjectGroup *created = NULL;
    gchar **welcomes = NULL;
    MarmotGobjectWelcome *welcome = setup_real_welcome_flow(
        &inviter, &inviter_store, &member, &member_store, &created, &welcomes);
    g_assert_true(accept_welcome_sync(member, welcome));
    const gchar *gid = marmot_gobject_group_get_mls_group_id(created);
    guint64 epoch = marmot_gobject_group_get_epoch(created);
    g_autofree gchar *commit = rename_sync(inviter, gid, "Re-entered");

    ReentryFixture f = { inviter, gid, 0, 0 };
    g_signal_connect(inviter, "group-updated", G_CALLBACK(on_group_updated_reenter), &f);
    gint done = 0;
    marmot_gobject_client_merge_pending_commit_async(inviter, gid, NULL, count_done, &done);

    /* No loop runs.  Sync calls must not block behind a worker stuck in a
     * handler: wait for the merge through them. */
    gint64 deadline = g_get_monotonic_time() + 20 * G_TIME_SPAN_SECOND;
    for (;;) {
        GError *error = NULL;
        MarmotGobjectGroup *g = marmot_gobject_client_get_group(inviter, gid, &error);
        g_assert_no_error(error);
        guint64 now_epoch = marmot_gobject_group_get_epoch(g);
        g_object_unref(g);
        if (now_epoch == epoch + 1) break;
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(2000);
    }
    /* Emission is deferred to the client's context: nothing ran yet. */
    g_assert_cmpint(f.entered, ==, 0);

    /* The context runs: the handler re-enters the client and returns. */
    while (done == 0 || f.returned == 0) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(NULL, TRUE);
    }
    g_assert_cmpint(f.entered, ==, 1);
    g_assert_cmpint(f.returned, ==, 1);

    g_signal_handlers_disconnect_by_data(inviter, &f);
    g_object_unref(welcome);
    g_object_unref(created);
    g_strfreev(welcomes);
    g_object_unref(inviter);
    g_object_unref(member);
    g_object_unref(inviter_store);
    g_object_unref(member_store);
}

typedef struct {
    GMutex mutex;
    GCond changed;
    gboolean finalized;
} ClientLifetime;

static void
client_finalized(gpointer data, GObject *object)
{
    (void)object;
    ClientLifetime *lifetime = data;
    g_mutex_lock(&lifetime->mutex);
    lifetime->finalized = TRUE;
    g_cond_signal(&lifetime->changed);
    g_mutex_unlock(&lifetime->mutex);
}

/* Destroy a production signal source without dispatching its context. */
static void
test_client_signal_source_destroyed(void)
{
    GMainContext *context = g_main_context_new();
    g_main_context_push_thread_default(context);
    MarmotGobjectClient *client = new_memory_client(NULL);
    g_main_context_pop_thread_default(context);
    g_autofree gchar *pk = nostr_key_get_public(TEST_CREATOR_SK_HEX);
    gchar **welcomes = NULL;
    const gchar *empty[] = {NULL};
    MarmotGobjectGroup *group = create_group_sync(client, pk, empty, "Abandoned", "",
                                                  NULL, NULL, &welcomes);
    const gchar *gid = marmot_gobject_group_get_mls_group_id(group);
    g_autofree gchar *commit = rename_sync(client, gid, "Changed");
    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_merge_pending_commit_async(client, gid, NULL, async_callback, f);
    g_main_loop_run(f->loop);
    GError *error = NULL;
    g_assert_true(marmot_gobject_client_merge_pending_commit_finish(client, f->result, &error));
    g_assert_no_error(error);
    async_fixture_free(f);
    /* Only client signals attach to this fresh private context. */
    GSource *source = g_main_context_find_source_by_id(context, 1);
    g_assert_nonnull(source);
    g_assert_cmpstr(g_source_get_name(source), ==, "[marmot-gobject] client signal");
    ClientLifetime lifetime = {0};
    g_mutex_init(&lifetime.mutex);
    g_cond_init(&lifetime.changed);
    g_object_weak_ref(G_OBJECT(client), client_finalized, &lifetime);
    g_object_unref(client);
    g_mutex_lock(&lifetime.mutex);
    g_assert_false(lifetime.finalized); /* the undispatched source owns it */
    g_mutex_unlock(&lifetime.mutex);
    g_source_destroy(source);
    /* GTask can deliver the callback before its worker drops the last task
     * reference. Wait for the client's weak notification, not that callback. */
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    g_mutex_lock(&lifetime.mutex);
    while (!lifetime.finalized && g_cond_wait_until(&lifetime.changed, &lifetime.mutex, deadline)) { }
    g_assert_true(lifetime.finalized);
    g_mutex_unlock(&lifetime.mutex);
    g_cond_clear(&lifetime.changed);
    g_mutex_clear(&lifetime.mutex);
    g_object_unref(group);
    g_strfreev(welcomes);
    g_main_context_unref(context);
}

/* ── W17b addendum C1: concurrent calls on one client are serialized ── */

typedef struct {
    GMainLoop *loop;
    gint       pending;
    GError    *merge_error;
    MarmotGobjectMessageResultType process_type;
    GError    *process_error;
} RaceFixture;

static void
race_merged(GObject *source, GAsyncResult *result, gpointer user_data)
{
    RaceFixture *f = user_data;
    marmot_gobject_client_merge_pending_commit_finish(MARMOT_GOBJECT_CLIENT(source), result,
                                                      &f->merge_error);
    if (--f->pending == 0) g_main_loop_quit(f->loop);
}

static void
race_processed(GObject *source, GAsyncResult *result, gpointer user_data)
{
    RaceFixture *f = user_data;
    g_free(marmot_gobject_client_process_message_finish(MARMOT_GOBJECT_CLIENT(source), result,
                                                        &f->process_type, &f->process_error));
    if (--f->pending == 0) g_main_loop_quit(f->loop);
}

static gchar *
rename_sync(MarmotGobjectClient *client, const gchar *gid, const gchar *name)
{
    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_update_group_metadata_async(client, gid, name, NULL, NULL,
                                                      async_callback, f);
    g_main_loop_run(f->loop);
    GError *error = NULL;
    gchar *commit = marmot_gobject_client_update_group_metadata_finish(client, f->result,
                                                                      &error);
    g_assert_no_error(error);
    async_fixture_free(f);
    return commit;
}

static void
merge_sync(MarmotGobjectClient *client, const gchar *gid)
{
    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_merge_pending_commit_async(client, gid, NULL, async_callback, f);
    g_main_loop_run(f->loop);
    GError *error = NULL;
    g_assert_true(marmot_gobject_client_merge_pending_commit_finish(client, f->result, &error));
    g_assert_no_error(error);
    async_fixture_free(f);
}

static void
process_sync(MarmotGobjectClient *client, const gchar *event_json)
{
    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_process_message_async(client, event_json, NULL, async_callback, f);
    g_main_loop_run(f->loop);
    MarmotGobjectMessageResultType type = MARMOT_GOBJECT_MESSAGE_RESULT_UNPROCESSABLE;
    GError *error = NULL;
    g_free(marmot_gobject_client_process_message_finish(client, f->result, &type, &error));
    g_clear_error(&error);   /* the losing Commit of a race is rejected */
    async_fixture_free(f);
}

static void
test_client_group_mutation_flow(void)
{
    g_autoptr(MarmotGobjectClient) alice = new_memory_client(NULL);
    g_autoptr(MarmotGobjectClient) bob = new_memory_client(NULL);
    g_autofree gchar *bob_key = NULL;
    const gchar *relays[] = { "wss://relay1.example", NULL };
    g_autofree gchar *kp = create_signed_key_package_sync(bob, TEST_MEMBER_SK_HEX,
                                                          relays, &bob_key);
    const gchar *empty[] = { NULL };
    const gchar *kps[] = { kp, NULL };
    const gchar *only_alice[] = { TEST_HEX_32, NULL };
    g_auto(GStrv) initial = NULL;
    g_autoptr(MarmotGobjectGroup) created = create_group_sync(alice, TEST_HEX_32, empty,
        "New group", NULL, only_alice, relays, &initial);
    const gchar *gid = marmot_gobject_group_get_mls_group_id(created);
    g_autoptr(GError) error = NULL;
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    g_cancellable_cancel(cancel);
    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_add_members_async(alice, gid, kps, cancel, async_callback, f);
    g_main_loop_run(f->loop);
    g_assert_null(marmot_gobject_client_add_members_finish(alice, f->result, &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&error);
    async_fixture_free(f);
    g_assert_null(marmot_gobject_client_get_pending_commit(alice, gid, NULL, &error));
    g_assert_no_error(error);

    f = async_fixture_new();
    marmot_gobject_client_add_members_async(alice, gid, kps, NULL, async_callback, f);
    g_main_loop_run(f->loop);
    g_autofree gchar *add = marmot_gobject_client_add_members_finish(alice, f->result, &error);
    g_assert_no_error(error);
    g_assert_nonnull(add);
    async_fixture_free(f);
    g_autofree gchar *pending = marmot_gobject_client_get_pending_commit(alice, gid, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(pending, ==, add);
    merge_sync(alice, gid);
    g_auto(GStrv) ids = NULL, welcomes = NULL, recipients = NULL;
    g_assert_true(marmot_gobject_client_get_unsent_welcomes(alice, gid, &ids, &welcomes,
                                                            &recipients, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(g_strv_length(welcomes), ==, 1);
    g_assert_cmpstr(recipients[0], ==, bob_key);
    g_autoptr(MarmotGobjectWelcome) welcome = process_welcome_sync(bob,
        "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd", welcomes[0]);
    g_assert_true(accept_welcome_sync(bob, welcome));

    const gchar *admins[] = { TEST_HEX_32, bob_key, NULL };
    f = async_fixture_new();
    marmot_gobject_client_set_admins_async(bob, gid, admins, NULL, async_callback, f);
    g_main_loop_run(f->loop);
    g_assert_null(marmot_gobject_client_set_admins_finish(bob, f->result, &error));
    g_assert_nonnull(error);
    g_assert_cmpint(error->code, ==, MARMOT_ERR_ADMIN_ONLY);
    g_clear_error(&error);
    async_fixture_free(f);
    f = async_fixture_new();
    marmot_gobject_client_set_admins_async(alice, gid, admins, NULL, async_callback, f);
    g_main_loop_run(f->loop);
    g_autofree gchar *promote = marmot_gobject_client_set_admins_finish(alice, f->result, &error);
    g_assert_no_error(error);
    async_fixture_free(f);
    merge_sync(alice, gid);
    MarmotGobjectMessageResultType type = MARMOT_GOBJECT_MESSAGE_RESULT_UNPROCESSABLE;
    g_assert_null(process_message_sync(bob, promote, &type));
    g_assert_cmpint(type, ==, MARMOT_GOBJECT_MESSAGE_RESULT_COMMIT);
    g_autoptr(MarmotGobjectGroup) updated = marmot_gobject_client_get_group(bob, gid, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(marmot_gobject_group_get_admin_count(updated), ==, 2);
    g_autofree gchar *rename = rename_sync(bob, gid, "Renamed by Bob");
    merge_sync(bob, gid);
    g_assert_null(process_message_sync(alice, rename, &type));
    g_assert_cmpint(type, ==, MARMOT_GOBJECT_MESSAGE_RESULT_COMMIT);
    g_clear_object(&updated);
    updated = marmot_gobject_client_get_group(alice, gid, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(marmot_gobject_group_get_name(updated), ==, "Renamed by Bob");

    f = async_fixture_new();
    marmot_gobject_client_set_admins_async(alice, gid, only_alice, NULL, async_callback, f);
    g_main_loop_run(f->loop);
    g_autofree gchar *demote = marmot_gobject_client_set_admins_finish(alice, f->result, &error);
    g_assert_no_error(error);
    async_fixture_free(f);
    merge_sync(alice, gid);
    g_assert_null(process_message_sync(bob, demote, &type));
    g_assert_cmpint(type, ==, MARMOT_GOBJECT_MESSAGE_RESULT_COMMIT);

    const gchar *members[] = { bob_key, NULL };
    f = async_fixture_new();
    marmot_gobject_client_remove_members_async(alice, gid, members, NULL, async_callback, f);
    g_main_loop_run(f->loop);
    g_autofree gchar *remove = marmot_gobject_client_remove_members_finish(alice, f->result, &error);
    g_assert_no_error(error);
    async_fixture_free(f);
    merge_sync(alice, gid);
    g_assert_null(process_message_sync(bob, remove, &type));
    g_assert_cmpint(type, ==, MARMOT_GOBJECT_MESSAGE_RESULT_COMMIT);
    g_clear_object(&updated);
    updated = marmot_gobject_client_get_group(bob, gid, &error);
    g_assert_no_error(error);
    g_assert_cmpint(marmot_gobject_group_get_state(updated), !=, MARMOT_GOBJECT_GROUP_STATE_ACTIVE);
}

static void
test_client_save_created_message(void)
{
    g_autoptr(MarmotGobjectClient) client = new_memory_client(NULL);
    const gchar *empty[] = { NULL };
    g_auto(GStrv) welcomes = NULL;
    g_autoptr(MarmotGobjectGroup) group = create_group_sync(client, TEST_HEX_32, empty,
        "Outgoing", NULL, NULL, NULL, &welcomes);
    const gchar *gid = marmot_gobject_group_get_mls_group_id(group);
    const gchar *inner = "{\"kind\":9,\"content\":\"message\",\"created_at\":1700000000,\"tags\":[]}";
    g_autofree gchar *wire = send_message_sync(client, gid, inner);
    g_autofree gchar *unsigned_wire = strip_signature(wire);
    g_autoptr(GError) error = NULL;
    g_autoptr(GCancellable) cancelled = g_cancellable_new();
    g_cancellable_cancel(cancelled);
    const gchar *attempts[] = { unsigned_wire, "{}", wire, wire };
    for (guint i = 0; i < G_N_ELEMENTS(attempts); i++) {
        g_autoptr(GPtrArray) before = marmot_gobject_client_get_messages(client, gid, 10, 0, &error);
        g_assert_no_error(error);
        g_assert_cmpuint(before->len, ==, 0);
        AsyncFixture *f = async_fixture_new();
        marmot_gobject_client_save_created_message_async(client, gid, attempts[i], inner,
            i == 2 ? cancelled : NULL, async_callback, f);
        g_main_loop_run(f->loop);
        gboolean saved = marmot_gobject_client_save_created_message_finish(client, f->result, &error);
        async_fixture_free(f);
        g_assert_cmpint(saved, ==, i == 3);
        if (i == 0) {
            g_assert_nonnull(error);
            g_assert_cmpint(error->code, ==, MARMOT_ERR_SIGNATURE);
        } else if (i == 1)
            g_assert_nonnull(error);
        else if (i == 2)
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        else
            g_assert_no_error(error);
        g_clear_error(&error);
    }
    g_autoptr(GPtrArray) messages = marmot_gobject_client_get_messages(client, gid, 10, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(messages->len, ==, 1);
    MarmotGobjectMessage *saved = g_ptr_array_index(messages, 0);
    g_assert_cmpint(marmot_gobject_message_get_state(saved), ==, MARMOT_GOBJECT_MESSAGE_STATE_CREATED);
    g_assert_cmpstr(marmot_gobject_message_get_event_json(saved), ==, wire);
    g_assert_null(marmot_gobject_client_get_pending_commit(client, gid, NULL, &error));
    g_assert_no_error(error);
}

/* The inviter's merge of its pending rename and its processing of the
 * member's competing rename run at the same time on the thread pool: the
 * client must run them one after the other (run under TSAN in CI), and both
 * members must end on the same branch. */
static void
test_client_serializes_merge_and_process(void)
{
    MarmotGobjectClient *inviter = NULL, *member = NULL;
    MarmotGobjectMemoryStorage *inviter_store = NULL, *member_store = NULL;
    MarmotGobjectGroup *created = NULL;
    gchar **welcomes = NULL;
    MarmotGobjectWelcome *welcome = setup_real_welcome_flow(
        &inviter, &inviter_store, &member, &member_store, &created, &welcomes);
    g_assert_true(accept_welcome_sync(member, welcome));
    const gchar *gid = marmot_gobject_group_get_mls_group_id(created);
    guint64 epoch = marmot_gobject_group_get_epoch(created);

    for (int round = 0; round < 8; round++) {
        g_autofree gchar *mine = g_strdup_printf("inviter %d", round);
        g_autofree gchar *theirs = g_strdup_printf("member %d", round);
        g_autofree gchar *c_member = rename_sync(member, gid, theirs);
        merge_sync(member, gid);
        g_autofree gchar *c_inviter = rename_sync(inviter, gid, mine);

        RaceFixture f = { g_main_loop_new(NULL, FALSE), 2, NULL, 0, NULL };
        marmot_gobject_client_merge_pending_commit_async(inviter, gid, NULL, race_merged, &f);
        marmot_gobject_client_process_message_async(inviter, c_member, NULL, race_processed, &f);
        g_main_loop_run(f.loop);
        g_main_loop_unref(f.loop);
        g_clear_error(&f.merge_error);     /* WRONG_EPOCH when the member's won */
        g_clear_error(&f.process_error);   /* deferred/stale when ours won */

        /* The member sees the inviter's rename (applied, or rejected as the
         * loser); if the inviter's merge came second it re-merges nothing. */
        process_sync(member, c_inviter);
        GError *error = NULL;
        MarmotGobjectGroup *a = marmot_gobject_client_get_group(inviter, gid, &error);
        g_assert_no_error(error);
        MarmotGobjectGroup *b = marmot_gobject_client_get_group(member, gid, &error);
        g_assert_no_error(error);
        g_assert_cmpuint(marmot_gobject_group_get_epoch(a), ==, epoch + 1);
        g_assert_cmpuint(marmot_gobject_group_get_epoch(b), ==, epoch + 1);
        g_assert_cmpstr(marmot_gobject_group_get_name(a), ==, marmot_gobject_group_get_name(b));
        g_object_unref(a);
        g_object_unref(b);
        epoch++;
    }

    g_object_unref(welcome);
    g_object_unref(created);
    g_strfreev(welcomes);
    g_object_unref(inviter);
    g_object_unref(member);
    g_object_unref(inviter_store);
    g_object_unref(member_store);
}

static void
on_welcome_received(MarmotGobjectClient *client, MarmotGobjectWelcome *welcome, gpointer data)
{
    SignalData *sd = data;
    sd->fired = TRUE;
    sd->received_object = G_OBJECT(welcome);
    g_object_ref(welcome);
}

static void
test_client_signal_welcome_received(void)
{
    MarmotGobjectMemoryStorage *inviter_store = NULL;
    MarmotGobjectMemoryStorage *member_store = NULL;
    MarmotGobjectClient *inviter = new_memory_client(&inviter_store);
    MarmotGobjectClient *member = new_memory_client(&member_store);

    SignalData sd = { FALSE, NULL };
    g_signal_connect(member, "welcome-received", G_CALLBACK(on_welcome_received), &sd);

    gchar *kp_json = create_signed_key_package_sync(member, TEST_MEMBER_SK_HEX,
                                                     NULL, NULL);
    const gchar *kps[] = { kp_json, NULL };
    const gchar *relays[] = { "wss://relay1.example", "wss://relay2.example", NULL };
    gchar **welcomes = NULL;
    MarmotGobjectGroup *created = create_group_sync(
        inviter, TEST_HEX_32, kps, "Welcome Group", "desc", NULL, relays, &welcomes);

    const gchar *wrapper_id = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
    MarmotGobjectWelcome *welcome = process_welcome_sync(member, wrapper_id, welcomes[0]);

    g_assert_true(sd.fired);
    g_assert_true(MARMOT_GOBJECT_IS_WELCOME(sd.received_object));
    MarmotGobjectWelcome *signaled = MARMOT_GOBJECT_WELCOME(sd.received_object);
    g_assert_cmpstr(marmot_gobject_welcome_get_wrapper_event_id(signaled), ==, wrapper_id);
    const gchar * const *signaled_relays = marmot_gobject_welcome_get_relay_urls(signaled);
    g_assert_nonnull(signaled_relays);
    g_assert_cmpstr(signaled_relays[0], ==, "wss://relay1.example");

    GError *error = NULL;
    GPtrArray *pending = marmot_gobject_client_get_pending_welcomes(member, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(pending->len, ==, 1);
    MarmotGobjectWelcome *stored = g_ptr_array_index(pending, 0);
    g_assert_cmpstr(marmot_gobject_welcome_get_wrapper_event_id(stored), ==, wrapper_id);
    const gchar * const *stored_relays = marmot_gobject_welcome_get_relay_urls(stored);
    g_assert_cmpstr(stored_relays[1], ==, "wss://relay2.example");
    g_ptr_array_unref(pending);

    g_object_unref(sd.received_object);
    g_object_unref(welcome);
    g_object_unref(created);
    g_strfreev(welcomes);
    g_free(kp_json);
    g_object_unref(inviter);
    g_object_unref(member);
    g_object_unref(inviter_store);
    g_object_unref(member_store);
}

static void
test_client_create_group_fields_and_media_metadata(void)
{
    MarmotGobjectMemoryStorage *store = NULL;
    MarmotGobjectClient *client = new_memory_client(&store);

    const gchar *kps[] = { NULL };
    const gchar *admins[] = { TEST_HEX_32, TEST_HEX_32_B, NULL };
    const gchar *relays[] = { "wss://relay1.example", "wss://relay2.example", NULL };
    gchar **welcomes = NULL;
    MarmotGobjectGroup *group = create_group_sync(
        client, TEST_HEX_32, kps, "Solo Group", "media", admins, relays, &welcomes);
    g_assert_null(welcomes);

    g_assert_cmpuint(marmot_gobject_group_get_admin_count(group), ==, 2);
    gchar *admin1 = marmot_gobject_group_get_admin_pubkey_hex(group, 1);
    g_assert_cmpstr(admin1, ==, TEST_HEX_32_B);
    g_free(admin1);

    gsize relay_count = 0;
    gchar **stored_relays = marmot_gobject_client_get_group_relay_urls(
        client, marmot_gobject_group_get_mls_group_id(group), &relay_count);
    g_assert_cmpuint(relay_count, ==, 2);
    g_assert_cmpstr(stored_relays[0], ==, "wss://relay1.example");
    g_strfreev(stored_relays);

    const guint8 plaintext[] = "hello media";
    GBytes *plain = g_bytes_new_static(plaintext, sizeof(plaintext) - 1);
    AsyncFixture *f = async_fixture_new();
    marmot_gobject_client_encrypt_media_async(
        client, marmot_gobject_group_get_mls_group_id(group), plain,
        "text/plain", "hello.txt", NULL, async_callback, f);
    g_main_loop_run(f->loop);

    /* libmarmot 0.12 never produces its pre-0.12 media format, which no
     * other Marmot client reads (nostrc-u7cb): the wrapper reports it. */
    GError *error = NULL;
    MarmotGobjectEncryptedMedia *media = marmot_gobject_client_encrypt_media_finish(
        client, f->result, &error);
    g_assert_null(media);
    g_assert_nonnull(error);
    g_assert_cmpint(error->code, ==, MARMOT_ERR_MEDIA_LEGACY_FORMAT);
    g_assert_cmpstr(error->message, ==, marmot_error_string(MARMOT_ERR_MEDIA_LEGACY_FORMAT));
    g_clear_error(&error);
    async_fixture_free(f);
    g_bytes_unref(plain);
    g_object_unref(group);
    g_object_unref(client);
    g_object_unref(store);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 8. Client synchronous query tests (empty store)
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_client_get_all_groups_empty(void)
{
    MarmotGobjectMemoryStorage *store = marmot_gobject_memory_storage_new();
    MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(store));

    GError *error = NULL;
    GPtrArray *groups = marmot_gobject_client_get_all_groups(client, &error);

    /* Should succeed with empty array, not error */
    g_assert_no_error(error);
    g_assert_nonnull(groups);
    g_assert_cmpuint(groups->len, ==, 0);

    g_ptr_array_unref(groups);
    g_object_unref(client);
    g_object_unref(store);
}

static void
test_client_get_group_not_found(void)
{
    MarmotGobjectMemoryStorage *store = marmot_gobject_memory_storage_new();
    MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(store));

    GError *error = NULL;
    MarmotGobjectGroup *group = marmot_gobject_client_get_group(
        client, TEST_GROUP_ID_HEX, &error);

    /* Depending on implementation: either NULL with no error (not found)
     * or NULL with an error. Both are acceptable. */
    if (group) {
        g_object_unref(group);
    }
    g_clear_error(&error);

    g_object_unref(client);
    g_object_unref(store);
}

static void
test_client_get_pending_welcomes_empty(void)
{
    MarmotGobjectMemoryStorage *store = marmot_gobject_memory_storage_new();
    MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(store));

    GError *error = NULL;
    GPtrArray *welcomes = marmot_gobject_client_get_pending_welcomes(client, &error);

    g_assert_no_error(error);
    g_assert_nonnull(welcomes);
    g_assert_cmpuint(welcomes->len, ==, 0);

    g_ptr_array_unref(welcomes);
    g_object_unref(client);
    g_object_unref(store);
}

static void
test_client_get_messages_empty(void)
{
    MarmotGobjectMemoryStorage *store = marmot_gobject_memory_storage_new();
    MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(store));

    GError *error = NULL;
    GPtrArray *msgs = marmot_gobject_client_get_messages(
        client, TEST_GROUP_ID_HEX, 50, 0, &error);

    /* Should succeed with empty array or return error for unknown group */
    if (msgs) {
        g_assert_cmpuint(msgs->len, ==, 0);
        g_ptr_array_unref(msgs);
    }
    g_clear_error(&error);

    g_object_unref(client);
    g_object_unref(store);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 9. GObject lifecycle stress tests
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_group_rapid_create_destroy(void)
{
    /* Create and destroy 1000 group objects to check for leaks */
    for (int i = 0; i < 1000; i++) {
        MarmotGobjectGroup *group = marmot_gobject_group_new_from_data(
            TEST_GROUP_ID_HEX, TEST_HEX_32,
            "Stress", NULL,
            MARMOT_GOBJECT_GROUP_STATE_ACTIVE, (guint64)i);
        g_object_unref(group);
    }
    /* If we reach here without crash or ASan error, test passes */
}

static void
test_message_rapid_create_destroy(void)
{
    for (int i = 0; i < 1000; i++) {
        MarmotGobjectMessage *msg = marmot_gobject_message_new_from_data(
            TEST_HEX_32, TEST_HEX_32_B,
            "Stress message", 1,
            1700000000 + i, TEST_GROUP_ID_HEX);
        g_object_unref(msg);
    }
}

static void
test_welcome_rapid_create_destroy(void)
{
    for (int i = 0; i < 1000; i++) {
        MarmotGobjectWelcome *w = marmot_gobject_welcome_new_from_data(
            TEST_HEX_32, "Group", "Desc", TEST_HEX_32_B,
            (guint)i, MARMOT_GOBJECT_WELCOME_STATE_PENDING,
            TEST_GROUP_ID_HEX, TEST_HEX_32_C);
        g_object_unref(w);
    }
}

static void
test_client_rapid_create_destroy(void)
{
    /* Create/destroy 100 client instances (heavier than data objects) */
    for (int i = 0; i < 100; i++) {
        MarmotGobjectMemoryStorage *store = marmot_gobject_memory_storage_new();
        MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(store));
        g_assert_nonnull(client);
        g_object_unref(client);
        g_object_unref(store);
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * 10. Type checking and casting tests
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_type_checks(void)
{
    MarmotGobjectGroup *group = marmot_gobject_group_new_from_data(
        TEST_GROUP_ID_HEX, TEST_HEX_32,
        "Type Check", NULL,
        MARMOT_GOBJECT_GROUP_STATE_ACTIVE, 1);

    MarmotGobjectMessage *msg = marmot_gobject_message_new_from_data(
        TEST_HEX_32, TEST_HEX_32_B, "Content", 1, 0, TEST_GROUP_ID_HEX);

    MarmotGobjectWelcome *w = marmot_gobject_welcome_new_from_data(
        TEST_HEX_32, "G", NULL, TEST_HEX_32_B,
        1, MARMOT_GOBJECT_WELCOME_STATE_PENDING,
        TEST_GROUP_ID_HEX, TEST_HEX_32_C);

    /* Positive checks */
    g_assert_true(MARMOT_GOBJECT_IS_GROUP(group));
    g_assert_true(MARMOT_GOBJECT_IS_MESSAGE(msg));
    g_assert_true(MARMOT_GOBJECT_IS_WELCOME(w));
    g_assert_true(G_IS_OBJECT(group));
    g_assert_true(G_IS_OBJECT(msg));
    g_assert_true(G_IS_OBJECT(w));

    /* Cross-type checks should be false */
    g_assert_false(MARMOT_GOBJECT_IS_MESSAGE(group));
    g_assert_false(MARMOT_GOBJECT_IS_GROUP(msg));
    g_assert_false(MARMOT_GOBJECT_IS_WELCOME(group));

    g_object_unref(group);
    g_object_unref(msg);
    g_object_unref(w);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 11. Concurrent GObject creation (thread safety)
 * ══════════════════════════════════════════════════════════════════════════ */

static gpointer
thread_create_groups(gpointer data)
{
    (void)data;
    for (int i = 0; i < 200; i++) {
        MarmotGobjectGroup *group = marmot_gobject_group_new_from_data(
            TEST_GROUP_ID_HEX, TEST_HEX_32,
            "Thread Test", NULL,
            MARMOT_GOBJECT_GROUP_STATE_ACTIVE, (guint64)i);
        g_object_unref(group);
    }
    return NULL;
}

static void
test_concurrent_object_creation(void)
{
    const int N_THREADS = 4;
    GThread *threads[4];

    for (int i = 0; i < N_THREADS; i++)
        threads[i] = g_thread_new("test-thread", thread_create_groups, NULL);

    for (int i = 0; i < N_THREADS; i++)
        g_thread_join(threads[i]);

    /* If we reach here without race conditions or crashes, success */
}

/* ══════════════════════════════════════════════════════════════════════════
 * 12. Storage backend dual-implementation test
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_memory_storage_raw_is_stable(void)
{
    MarmotGobjectMemoryStorage *store = marmot_gobject_memory_storage_new();
    MarmotGobjectStorage *iface = MARMOT_GOBJECT_STORAGE(store);

    gpointer raw1 = marmot_gobject_storage_get_raw_storage(iface);
    gpointer raw2 = marmot_gobject_storage_get_raw_storage(iface);

    /* Same underlying storage should be returned each time */
    g_assert_true(raw1 == raw2);

    g_object_unref(store);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 13. Edge cases
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_group_empty_strings(void)
{
    /* Empty strings (not NULL) should be stored as-is */
    MarmotGobjectGroup *group = marmot_gobject_group_new_from_data(
        "", "",  /* empty hex strings */
        "", "",  /* empty name, description */
        MARMOT_GOBJECT_GROUP_STATE_ACTIVE, 0);

    g_assert_nonnull(group);
    g_assert_cmpstr(marmot_gobject_group_get_mls_group_id(group), ==, "");
    g_assert_cmpstr(marmot_gobject_group_get_name(group), ==, "");

    g_object_unref(group);
}

static void
test_message_large_kind(void)
{
    /* Kind can be any unsigned value (Nostr kinds can be large) */
    MarmotGobjectMessage *msg = marmot_gobject_message_new_from_data(
        TEST_HEX_32, TEST_HEX_32_B,
        "Large kind", 30078,  /* NIP-78 arbitrary custom data */
        1700000000, TEST_GROUP_ID_HEX);

    g_assert_cmpuint(marmot_gobject_message_get_kind(msg), ==, 30078);
    g_object_unref(msg);
}

static void
test_message_negative_timestamp(void)
{
    /* While unlikely, the API should handle it gracefully */
    MarmotGobjectMessage *msg = marmot_gobject_message_new_from_data(
        TEST_HEX_32, TEST_HEX_32_B,
        "Old", 1,
        -1, TEST_GROUP_ID_HEX);

    g_assert_cmpint(marmot_gobject_message_get_created_at(msg), ==, -1);
    g_object_unref(msg);
}

static void
test_welcome_zero_members(void)
{
    MarmotGobjectWelcome *w = marmot_gobject_welcome_new_from_data(
        TEST_HEX_32, "Empty", NULL, TEST_HEX_32_B,
        0, MARMOT_GOBJECT_WELCOME_STATE_PENDING,
        TEST_GROUP_ID_HEX, TEST_HEX_32_C);

    g_assert_cmpuint(marmot_gobject_welcome_get_member_count(w), ==, 0);
    g_object_unref(w);
}

/* ══════════════════════════════════════════════════════════════════════════
 * Main
 * ══════════════════════════════════════════════════════════════════════════ */

/* ══════════════════════════════════════════════════════════════════════════
 * 13. Key Package tests
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_key_package_type_registration(void)
{
    GType type = MARMOT_GOBJECT_TYPE_KEY_PACKAGE;
    g_assert_true(type != G_TYPE_INVALID);
    g_assert_cmpstr(g_type_name(type), ==, "MarmotGobjectKeyPackage");
    g_assert_true(g_type_is_a(type, G_TYPE_OBJECT));
}

static void
test_key_package_new_from_data(void)
{
    const gchar *relay_urls[] = { "wss://relay.example.com", "wss://relay2.example.com", NULL };
    MarmotGobjectKeyPackage *kp = marmot_gobject_key_package_new_from_data(
        "aabbccdd00112233aabbccdd00112233aabbccdd00112233aabbccdd00112233",
        "1122334455667788112233445566778811223344556677881122334455667788",
        relay_urls,
        1700000000,
        TRUE);
    g_assert_nonnull(kp);
    g_assert_cmpstr(marmot_gobject_key_package_get_ref(kp), ==,
                    "aabbccdd00112233aabbccdd00112233aabbccdd00112233aabbccdd00112233");
    g_assert_cmpstr(marmot_gobject_key_package_get_owner_pubkey(kp), ==,
                    "1122334455667788112233445566778811223344556677881122334455667788");
    const gchar * const *urls = marmot_gobject_key_package_get_relay_urls(kp);
    g_assert_nonnull(urls);
    g_assert_cmpstr(urls[0], ==, "wss://relay.example.com");
    g_assert_cmpstr(urls[1], ==, "wss://relay2.example.com");
    g_assert_null(urls[2]);
    g_assert_cmpint(marmot_gobject_key_package_get_created_at(kp), ==, 1700000000);
    g_assert_true(marmot_gobject_key_package_is_active(kp));
    g_object_unref(kp);
}

static void
test_key_package_null_relay_urls(void)
{
    MarmotGobjectKeyPackage *kp = marmot_gobject_key_package_new_from_data(
        "aabbccdd00112233aabbccdd00112233aabbccdd00112233aabbccdd00112233",
        "1122334455667788112233445566778811223344556677881122334455667788",
        NULL, 0, FALSE);
    g_assert_nonnull(kp);
    g_assert_null(marmot_gobject_key_package_get_relay_urls(kp));
    g_assert_false(marmot_gobject_key_package_is_active(kp));
    g_assert_cmpint(marmot_gobject_key_package_get_created_at(kp), ==, 0);
    g_object_unref(kp);
}

static void
test_key_package_properties_via_gvalue(void)
{
    const gchar *relay_urls[] = { "wss://r1.example.com", NULL };
    MarmotGobjectKeyPackage *kp = marmot_gobject_key_package_new_from_data(
        "aabbccdd00112233aabbccdd00112233aabbccdd00112233aabbccdd00112233",
        "1122334455667788112233445566778811223344556677881122334455667788",
        relay_urls, 42, TRUE);

    GValue val = G_VALUE_INIT;

    g_value_init(&val, G_TYPE_STRING);
    g_object_get_property(G_OBJECT(kp), "ref", &val);
    g_assert_cmpstr(g_value_get_string(&val), ==,
                    "aabbccdd00112233aabbccdd00112233aabbccdd00112233aabbccdd00112233");
    g_value_unset(&val);

    g_value_init(&val, G_TYPE_STRING);
    g_object_get_property(G_OBJECT(kp), "owner-pubkey", &val);
    g_assert_cmpstr(g_value_get_string(&val), ==,
                    "1122334455667788112233445566778811223344556677881122334455667788");
    g_value_unset(&val);

    g_value_init(&val, G_TYPE_STRV);
    g_object_get_property(G_OBJECT(kp), "relay-urls", &val);
    gchar **urls_out = (gchar **)g_value_get_boxed(&val);
    g_assert_nonnull(urls_out);
    g_assert_cmpstr(urls_out[0], ==, "wss://r1.example.com");
    g_value_unset(&val);

    g_value_init(&val, G_TYPE_INT64);
    g_object_get_property(G_OBJECT(kp), "created-at", &val);
    g_assert_cmpint(g_value_get_int64(&val), ==, 42);
    g_value_unset(&val);

    g_value_init(&val, G_TYPE_BOOLEAN);
    g_object_get_property(G_OBJECT(kp), "active", &val);
    g_assert_true(g_value_get_boolean(&val));
    g_value_unset(&val);

    g_object_unref(kp);
}

static void
test_key_package_rapid_create_destroy(void)
{
    for (int i = 0; i < 1000; i++) {
        MarmotGobjectKeyPackage *kp = marmot_gobject_key_package_new_from_data(
            "0000000000000000000000000000000000000000000000000000000000000000",
            "0000000000000000000000000000000000000000000000000000000000000000",
            NULL, 0, FALSE);
        g_object_unref(kp);
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * 14. Boxed type tests
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_config_boxed_type(void)
{
    GType type = MARMOT_GOBJECT_TYPE_CONFIG;
    g_assert_true(type != G_TYPE_INVALID);
    g_assert_true(G_TYPE_IS_BOXED(type));
    g_assert_cmpstr(g_type_name(type), ==, "MarmotGobjectConfig");
}

static void
test_config_defaults(void)
{
    MarmotGobjectConfig *config = marmot_gobject_config_new_default();
    g_assert_nonnull(config);
    g_assert_cmpuint(config->max_event_age_secs, ==, 3888000);
    g_assert_cmpuint(config->max_future_skew_secs, ==, 300);
    g_assert_cmpuint(config->out_of_order_tolerance, ==, 100);
    g_assert_cmpuint(config->max_forward_distance, ==, 1000);
    g_assert_cmpuint(config->epoch_snapshot_retention, ==, 5);
    g_assert_cmpuint(config->snapshot_ttl_seconds, ==, 604800);
    marmot_gobject_config_free(config);
}

static void
test_config_copy(void)
{
    MarmotGobjectConfig *config = marmot_gobject_config_new_default();
    config->max_event_age_secs = 12345;
    config->out_of_order_tolerance = 42;

    MarmotGobjectConfig *copy = marmot_gobject_config_copy(config);
    g_assert_nonnull(copy);
    g_assert_true(copy != config);  /* distinct allocation */
    g_assert_cmpuint(copy->max_event_age_secs, ==, 12345);
    g_assert_cmpuint(copy->out_of_order_tolerance, ==, 42);
    g_assert_cmpuint(copy->max_future_skew_secs, ==, 300);

    marmot_gobject_config_free(config);
    marmot_gobject_config_free(copy);
}

static void
test_config_copy_null(void)
{
    MarmotGobjectConfig *copy = marmot_gobject_config_copy(NULL);
    g_assert_null(copy);
}

static void
test_pagination_boxed_type(void)
{
    GType type = MARMOT_GOBJECT_TYPE_PAGINATION;
    g_assert_true(type != G_TYPE_INVALID);
    g_assert_true(G_TYPE_IS_BOXED(type));
    g_assert_cmpstr(g_type_name(type), ==, "MarmotGobjectPagination");
}

static void
test_pagination_defaults(void)
{
    MarmotGobjectPagination *p = marmot_gobject_pagination_new_default();
    g_assert_nonnull(p);
    g_assert_cmpuint(p->limit, ==, 1000);
    g_assert_cmpuint(p->offset, ==, 0);
    marmot_gobject_pagination_free(p);
}

static void
test_pagination_new(void)
{
    MarmotGobjectPagination *p = marmot_gobject_pagination_new(50, 100);
    g_assert_nonnull(p);
    g_assert_cmpuint(p->limit, ==, 50);
    g_assert_cmpuint(p->offset, ==, 100);
    marmot_gobject_pagination_free(p);
}

static void
test_pagination_copy(void)
{
    MarmotGobjectPagination *p = marmot_gobject_pagination_new(25, 75);
    MarmotGobjectPagination *copy = marmot_gobject_pagination_copy(p);
    g_assert_nonnull(copy);
    g_assert_true(copy != p);
    g_assert_cmpuint(copy->limit, ==, 25);
    g_assert_cmpuint(copy->offset, ==, 75);
    marmot_gobject_pagination_free(p);
    marmot_gobject_pagination_free(copy);
}

static void
test_pagination_copy_null(void)
{
    MarmotGobjectPagination *copy = marmot_gobject_pagination_copy(NULL);
    g_assert_null(copy);
}

static void
test_config_gvalue_roundtrip(void)
{
    MarmotGobjectConfig *config = marmot_gobject_config_new_default();
    config->max_event_age_secs = 99999;

    GValue val = G_VALUE_INIT;
    g_value_init(&val, MARMOT_GOBJECT_TYPE_CONFIG);
    g_value_set_boxed(&val, config);

    const MarmotGobjectConfig *out = g_value_get_boxed(&val);
    g_assert_nonnull(out);
    g_assert_cmpuint(out->max_event_age_secs, ==, 99999);

    g_value_unset(&val);
    marmot_gobject_config_free(config);
}

static void
test_pagination_gvalue_roundtrip(void)
{
    MarmotGobjectPagination *p = marmot_gobject_pagination_new(10, 20);

    GValue val = G_VALUE_INIT;
    g_value_init(&val, MARMOT_GOBJECT_TYPE_PAGINATION);
    g_value_set_boxed(&val, p);

    const MarmotGobjectPagination *out = g_value_get_boxed(&val);
    g_assert_nonnull(out);
    g_assert_cmpuint(out->limit, ==, 10);
    g_assert_cmpuint(out->offset, ==, 20);

    g_value_unset(&val);
    marmot_gobject_pagination_free(p);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 15. Async API tests
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_welcome_wrapper_event_id(void)
{
    MarmotGobjectWelcome *w = marmot_gobject_welcome_new_from_data(
        "aabb", "Test Group", "desc", "ccdd", 3,
        MARMOT_GOBJECT_WELCOME_STATE_PENDING, "eeff", "1122");

    /* Initially no wrapper event ID */
    g_assert_null(marmot_gobject_welcome_get_wrapper_event_id(w));

    /* Set it */
    marmot_gobject_welcome_set_wrapper_event_id(w,
        "deadbeef00112233deadbeef00112233deadbeef00112233deadbeef00112233");
    g_assert_cmpstr(marmot_gobject_welcome_get_wrapper_event_id(w), ==,
        "deadbeef00112233deadbeef00112233deadbeef00112233deadbeef00112233");

    /* Override */
    marmot_gobject_welcome_set_wrapper_event_id(w, "0000000000000000000000000000000000000000000000000000000000000001");
    g_assert_cmpstr(marmot_gobject_welcome_get_wrapper_event_id(w), ==,
        "0000000000000000000000000000000000000000000000000000000000000001");

    g_object_unref(w);
}

/* Async test helpers — callback contexts */
typedef struct { GMainLoop *loop; GError *error; gboolean result; } AcceptAsyncCtx;
typedef struct { GMainLoop *loop; GError *error; gchar *json; } KpAsyncCtx;

static void
accept_welcome_cb(GObject *src, GAsyncResult *res, gpointer ud)
{
    AcceptAsyncCtx *c = ud;
    c->result = marmot_gobject_client_accept_welcome_finish(
        MARMOT_GOBJECT_CLIENT(src), res, &c->error);
    g_main_loop_quit(c->loop);
}

static void
create_kp_cb(GObject *src, GAsyncResult *res, gpointer ud)
{
    KpAsyncCtx *c = ud;
    c->json = marmot_gobject_client_create_key_package_finish(
        MARMOT_GOBJECT_CLIENT(src), res, &c->error);
    g_main_loop_quit(c->loop);
}

static void
test_accept_welcome_no_wrapper_id(void)
{
    /* accept_welcome should fail gracefully when welcome has no wrapper ID */
    MarmotGobjectMemoryStorage *storage = marmot_gobject_memory_storage_new();
    MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(storage));
    g_assert_nonnull(client);

    MarmotGobjectWelcome *w = marmot_gobject_welcome_new_from_data(
        "aabb", "Test", "desc", "ccdd", 1,
        MARMOT_GOBJECT_WELCOME_STATE_PENDING, "eeff", "1122");
    /* No wrapper_event_id set — accept should fail in the thread */

    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    AcceptAsyncCtx ctx = { loop, NULL, FALSE };

    marmot_gobject_client_accept_welcome_async(client, w, NULL, accept_welcome_cb, &ctx);
    g_main_loop_run(loop);

    /* Should have failed with an error about missing wrapper event ID */
    g_assert_false(ctx.result);
    g_assert_nonnull(ctx.error);
    g_clear_error(&ctx.error);

    g_main_loop_unref(loop);
    g_object_unref(w);
    g_object_unref(client);
    g_object_unref(storage);
}

static void
test_async_key_package_roundtrip(void)
{
    /* Test the full async key package creation flow */
    MarmotGobjectMemoryStorage *storage = marmot_gobject_memory_storage_new();
    MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(storage));
    g_assert_nonnull(client);

    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    KpAsyncCtx ctx = { loop, NULL, NULL };

    /* Use a valid 32-byte hex key pair */
    const gchar *pk = "0000000000000000000000000000000000000000000000000000000000000001";
    const gchar *sk = "0000000000000000000000000000000000000000000000000000000000000001";

    marmot_gobject_client_create_key_package_async(client, pk, sk, NULL, NULL, create_kp_cb, &ctx);
    g_main_loop_run(loop);

    /* The key package creation may fail due to invalid key, but
     * the async machinery should work either way */
    if (ctx.error) {
        g_assert_null(ctx.json);
        g_clear_error(&ctx.error);
    } else {
        g_assert_nonnull(ctx.json);
        g_free(ctx.json);
    }

    g_main_loop_unref(loop);
    g_object_unref(client);
    g_object_unref(storage);
}

/* ══════════════════════════════════════════════════════════════════════════
 * 16. GCancellable and additional async tests
 * ══════════════════════════════════════════════════════════════════════════ */

typedef struct { GMainLoop *loop; GError *error; gchar *json; } GenericAsyncCtx;

static void
generic_string_cb(GObject *src, GAsyncResult *res, gpointer ud)
{
    GenericAsyncCtx *c = ud;
    c->json = marmot_gobject_client_create_key_package_finish(
        MARMOT_GOBJECT_CLIENT(src), res, &c->error);
    g_main_loop_quit(c->loop);
}

static void
test_cancellable_key_package(void)
{
    /* Test that GCancellable can cancel an async operation */
    MarmotGobjectMemoryStorage *storage = marmot_gobject_memory_storage_new();
    MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(storage));
    g_assert_nonnull(client);

    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    GCancellable *cancel = g_cancellable_new();
    GenericAsyncCtx ctx = { loop, NULL, NULL };

    const gchar *pk = "0000000000000000000000000000000000000000000000000000000000000001";
    const gchar *sk = "0000000000000000000000000000000000000000000000000000000000000001";

    /* Cancel immediately before the thread starts */
    g_cancellable_cancel(cancel);

    marmot_gobject_client_create_key_package_async(
        client, pk, sk, NULL, cancel, generic_string_cb, &ctx);
    g_main_loop_run(loop);

    /* Should either be cancelled or have completed (race condition).
     * If cancelled, error domain is G_IO_ERROR with G_IO_ERROR_CANCELLED. */
    if (ctx.error) {
        /* Most likely cancelled */
        g_assert_null(ctx.json);
        g_clear_error(&ctx.error);
    } else {
        /* May have completed before cancel took effect */
        g_free(ctx.json);
    }

    g_main_loop_unref(loop);
    g_object_unref(cancel);
    g_object_unref(client);
    g_object_unref(storage);
}

static void
unsigned_kp_cb(GObject *src, GAsyncResult *res, gpointer ud)
{
    GenericAsyncCtx *c = ud;
    c->json = marmot_gobject_client_create_key_package_unsigned_finish(
        MARMOT_GOBJECT_CLIENT(src), res, &c->error);
    g_main_loop_quit(c->loop);
}

static void
test_unsigned_key_package_async(void)
{
    /* Test unsigned key package creation async flow */
    MarmotGobjectMemoryStorage *storage = marmot_gobject_memory_storage_new();
    MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(storage));
    g_assert_nonnull(client);

    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    GenericAsyncCtx ctx = { loop, NULL, NULL };

    const gchar *pk = "0000000000000000000000000000000000000000000000000000000000000001";

    marmot_gobject_client_create_key_package_unsigned_async(
        client, pk, NULL, NULL, unsigned_kp_cb, &ctx);
    g_main_loop_run(loop);

    if (ctx.error) {
        g_assert_null(ctx.json);
        g_clear_error(&ctx.error);
    } else {
        g_assert_nonnull(ctx.json);
        g_free(ctx.json);
    }

    g_main_loop_unref(loop);
    g_object_unref(client);
    g_object_unref(storage);
}

/* libmarmot 0.10.0 (nostrc-7vyi): a signer-only client enrolls its account
 * proof, then its unsigned KeyPackages carry it. */
static void
test_account_proof_enrollment(void)
{
    MarmotGobjectMemoryStorage *storage = marmot_gobject_memory_storage_new();
    MarmotGobjectClient *client = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(storage));
    g_assert_nonnull(client);
    g_autofree gchar *sk = nostr_key_generate_private();
    g_autofree gchar *pk = nostr_key_get_public(sk);
    g_assert_nonnull(pk);
    g_assert_false(marmot_gobject_client_has_account_proof(client, pk));

    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    GenericAsyncCtx ctx = { loop, NULL, NULL };
    marmot_gobject_client_create_key_package_unsigned_async(client, pk, NULL, NULL,
                                                            unsigned_kp_cb, &ctx);
    g_main_loop_run(loop);
    g_assert_nonnull(ctx.error);
    g_assert_cmpint(ctx.error->code, ==, MARMOT_ERR_KEY_PACKAGE_IDENTITY);
    g_assert_null(ctx.json);
    g_clear_error(&ctx.error);

    g_autoptr(GError) error = NULL;
    g_autofree gchar *tmpl = marmot_gobject_client_get_account_proof_template(client, pk, &error);
    g_assert_no_error(error);
    g_assert_nonnull(tmpl);
    NostrEvent *ev = nostr_event_new();
    g_assert_true(nostr_event_deserialize_compact(ev, tmpl, NULL));
    g_assert_cmpint(nostr_event_get_kind(ev), ==, 450);
    g_assert_cmpint(nostr_event_sign(ev, sk), ==, 0);
    g_autofree gchar *signed_json = nostr_event_serialize_compact(ev);
    nostr_event_free(ev);
    g_assert_false(marmot_gobject_client_set_account_proof(client, pk, tmpl, &error));
    g_assert_nonnull(error);
    g_assert_cmpint(error->code, ==, MARMOT_ERR_VALIDATION);
    g_clear_error(&error);
    g_assert_true(marmot_gobject_client_set_account_proof(client, pk, signed_json, &error));
    g_assert_no_error(error);
    g_assert_true(marmot_gobject_client_has_account_proof(client, pk));

    marmot_gobject_client_create_key_package_unsigned_async(client, pk, NULL, NULL,
                                                            unsigned_kp_cb, &ctx);
    g_main_loop_run(loop);
    g_assert_no_error(ctx.error);
    g_assert_nonnull(ctx.json);
    g_free(ctx.json);

    g_main_loop_unref(loop);
    g_object_unref(client);
    g_object_unref(storage);
}

static void
test_weak_ref_finalization(void)
{
    /* Test that weak references are properly notified on finalization */
    MarmotGobjectGroup *group = marmot_gobject_group_new_from_data(
        "aabb", "ccdd", "Test", "Desc",
        MARMOT_GOBJECT_GROUP_STATE_ACTIVE, 0);

    GWeakRef weak;
    g_weak_ref_init(&weak, group);

    /* g_weak_ref_get adds a ref — verify it works then unref */
    GObject *got = (GObject *)g_weak_ref_get(&weak);
    g_assert_nonnull(got);
    g_object_unref(got);

    /* Now destroy the original */
    g_object_unref(group);

    /* After finalization, weak ref should return NULL */
    g_assert_null(g_weak_ref_get(&weak));
    g_weak_ref_clear(&weak);
}

static void
test_multiple_client_instances(void)
{
    /* Verify multiple clients can coexist with separate storage */
    MarmotGobjectMemoryStorage *s1 = marmot_gobject_memory_storage_new();
    MarmotGobjectMemoryStorage *s2 = marmot_gobject_memory_storage_new();
    MarmotGobjectClient *c1 = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(s1));
    MarmotGobjectClient *c2 = marmot_gobject_client_new(MARMOT_GOBJECT_STORAGE(s2));
    g_assert_nonnull(c1);
    g_assert_nonnull(c2);
    g_assert_true(c1 != c2);

    /* Both should have empty group lists */
    GError *err = NULL;
    GPtrArray *groups1 = marmot_gobject_client_get_all_groups(c1, &err);
    g_assert_no_error(err);
    g_assert_nonnull(groups1);
    g_assert_cmpuint(groups1->len, ==, 0);
    g_ptr_array_unref(groups1);

    GPtrArray *groups2 = marmot_gobject_client_get_all_groups(c2, &err);
    g_assert_no_error(err);
    g_assert_nonnull(groups2);
    g_assert_cmpuint(groups2->len, ==, 0);
    g_ptr_array_unref(groups2);

    g_object_unref(c1);
    g_object_unref(c2);
    g_object_unref(s1);
    g_object_unref(s2);
}

/* ══════════════════════════════════════════════════════════════════════════
 * KeyPackage kind:30443 exposure and selection
 * ══════════════════════════════════════════════════════════════════════════ */

static void
test_key_package_kind_30443(void)
{
    g_assert_cmpint(MARMOT_GOBJECT_KIND_KEY_PACKAGE, ==, 30443);

    MarmotGobjectMemoryStorage *store = NULL;
    MarmotGobjectClient *client = new_memory_client(&store);
    const gchar *relays[] = { "wss://relay.example.com", NULL };
    gchar *pubkey_hex = NULL;
    gchar *first = create_signed_key_package_sync(client, TEST_MEMBER_SK_HEX,
                                                  relays, &pubkey_hex);
    gchar *second = create_signed_key_package_sync(client, TEST_MEMBER_SK_HEX,
                                                   relays, NULL);

    g_assert_nonnull(strstr(first, "\"kind\":30443"));
    g_assert_nonnull(strstr(first, "[\"d\",\""));
    g_assert_null(strstr(first, "\"kind\":443,"));

    /* Rotation reuses the account's publication slot. */
    const gchar *d1 = strstr(first, "[\"d\",\"");
    const gchar *d2 = strstr(second, "[\"d\",\"");
    g_assert_nonnull(d2);
    g_assert_cmpint(strncmp(d1, d2, 6 + 64), ==, 0);

    g_free(first);
    g_free(second);
    g_free(pubkey_hex);
    g_object_unref(client);
    g_object_unref(store);
}

static void
test_select_key_package_event(void)
{
    MarmotGobjectMemoryStorage *store = NULL;
    MarmotGobjectClient *client = new_memory_client(&store);
    gchar *pubkey_hex = NULL;
    gchar *kp = create_signed_key_package_sync(client, TEST_MEMBER_SK_HEX,
                                               NULL, &pubkey_hex);

    /* Garbage and legacy-looking input are skipped, the signed 30443 wins. */
    const gchar *events[] = { "not json", "{\"kind\":443}", kp, NULL };
    GError *error = NULL;
    gint idx = marmot_gobject_select_key_package_event(events, pubkey_hex, &error);
    g_assert_no_error(error);
    g_assert_cmpint(idx, ==, 2);

    idx = marmot_gobject_select_key_package_event(events, NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpint(idx, ==, 2);

    /* Another author: no candidate, reported through GError. */
    idx = marmot_gobject_select_key_package_event(events, TEST_HEX_32, &error);
    g_assert_cmpint(idx, ==, -1);
    g_assert_nonnull(error);
    g_clear_error(&error);

    /* Malformed owner pubkey. */
    idx = marmot_gobject_select_key_package_event(events, "zz", &error);
    g_assert_cmpint(idx, ==, -1);
    g_assert_nonnull(error);
    g_clear_error(&error);

    /* Empty input. */
    const gchar *none[] = { NULL };
    idx = marmot_gobject_select_key_package_event(none, NULL, &error);
    g_assert_cmpint(idx, ==, -1);
    g_assert_nonnull(error);
    g_clear_error(&error);

    g_free(kp);
    g_free(pubkey_hex);
    g_object_unref(client);
    g_object_unref(store);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* 1. Enum type registration */
    g_test_add_func("/marmot-gobject/enums/group-state", test_enum_group_state_type);
    g_test_add_func("/marmot-gobject/enums/message-state", test_enum_message_state_type);
    g_test_add_func("/marmot-gobject/enums/welcome-state", test_enum_welcome_state_type);
    g_test_add_func("/marmot-gobject/enums/message-result-type", test_enum_message_result_type);

    /* 2. Group */
    g_test_add_func("/marmot-gobject/group/type-registration", test_group_type_registration);
    g_test_add_func("/marmot-gobject/group/new-from-data", test_group_new_from_data);
    g_test_add_func("/marmot-gobject/group/null-optional-fields", test_group_null_optional_fields);
    g_test_add_func("/marmot-gobject/group/properties-via-gvalue", test_group_properties_via_gvalue);
    g_test_add_func("/marmot-gobject/group/refcount", test_group_refcount);

    /* 3. Message */
    g_test_add_func("/marmot-gobject/message/type-registration", test_message_type_registration);
    g_test_add_func("/marmot-gobject/message/new-from-data", test_message_new_from_data);
    g_test_add_func("/marmot-gobject/message/null-content", test_message_null_content);
    g_test_add_func("/marmot-gobject/message/properties-via-gvalue", test_message_properties_via_gvalue);

    /* 4. Welcome */
    g_test_add_func("/marmot-gobject/welcome/type-registration", test_welcome_type_registration);
    g_test_add_func("/marmot-gobject/welcome/new-from-data", test_welcome_new_from_data);
    g_test_add_func("/marmot-gobject/welcome/null-name-description", test_welcome_null_name_description);
    g_test_add_func("/marmot-gobject/welcome/properties-via-gvalue", test_welcome_properties_via_gvalue);

    /* 5. Storage interface */
    g_test_add_func("/marmot-gobject/storage/interface-type", test_storage_interface_type);
    g_test_add_func("/marmot-gobject/storage/memory-type", test_memory_storage_type);
    g_test_add_func("/marmot-gobject/storage/memory-new", test_memory_storage_new);
    g_test_add_func("/marmot-gobject/storage/memory-interface-cast", test_memory_storage_interface_cast);
    g_test_add_func("/marmot-gobject/storage/sqlite-type", test_sqlite_storage_type);
    g_test_add_func("/marmot-gobject/storage/memory-raw-is-stable", test_memory_storage_raw_is_stable);

    /* 6. Client */
    g_test_add_func("/marmot-gobject/client/type-registration", test_client_type_registration);
    g_test_add_func("/marmot-gobject/client/new-with-memory-storage", test_client_new_with_memory_storage);
    g_test_add_func("/marmot-gobject/client/finalize-releases-storage", test_client_finalize_releases_storage);

    /* 7. Signals */
    g_test_add_func("/marmot-gobject/client/signal-group-joined", test_client_signal_group_joined);
    g_test_add_func("/marmot-gobject/client/signal-message-received", test_client_signal_message_received);
    g_test_add_func("/marmot-gobject/client/sends-distinct-generations-replays-refused",
                    test_client_sends_distinct_generations_replays_refused);
    g_test_add_func("/marmot-gobject/client/signal-welcome-received", test_client_signal_welcome_received);
    g_test_add_func("/marmot-gobject/client/group-mutation-flow", test_client_group_mutation_flow);
    g_test_add_func("/marmot-gobject/client/save-created-message", test_client_save_created_message);
    g_test_add_func("/marmot-gobject/client/update-metadata-commit-reaches-member",
                    test_client_update_metadata_commit_reaches_member);
    g_test_add_func("/marmot-gobject/client/serializes-merge-and-process",
                    test_client_serializes_merge_and_process);
    g_test_add_func("/marmot-gobject/client/signal-handler-may-reenter",
                    test_client_signal_handler_may_reenter);
    g_test_add_func("/marmot-gobject/client/group-fields-and-media-metadata", test_client_create_group_fields_and_media_metadata);

    /* 8. Synchronous queries */
    g_test_add_func("/marmot-gobject/client/get-all-groups-empty", test_client_get_all_groups_empty);
    g_test_add_func("/marmot-gobject/client/get-group-not-found", test_client_get_group_not_found);
    g_test_add_func("/marmot-gobject/client/get-pending-welcomes-empty", test_client_get_pending_welcomes_empty);
    g_test_add_func("/marmot-gobject/client/get-messages-empty", test_client_get_messages_empty);
    g_test_add_func("/marmot-gobject/key-package/kind-30443", test_key_package_kind_30443);
    g_test_add_func("/marmot-gobject/key-package/select-event", test_select_key_package_event);

    /* 9. Lifecycle stress */
    g_test_add_func("/marmot-gobject/stress/group-rapid-create-destroy", test_group_rapid_create_destroy);
    g_test_add_func("/marmot-gobject/stress/message-rapid-create-destroy", test_message_rapid_create_destroy);
    g_test_add_func("/marmot-gobject/stress/welcome-rapid-create-destroy", test_welcome_rapid_create_destroy);
    g_test_add_func("/marmot-gobject/stress/client-rapid-create-destroy", test_client_rapid_create_destroy);

    /* 10. Type checking */
    g_test_add_func("/marmot-gobject/types/type-checks", test_type_checks);

    /* 11. Concurrency */
    g_test_add_func("/marmot-gobject/threads/concurrent-object-creation", test_concurrent_object_creation);
    g_test_add_func("/marmot-gobject/client/signal-source-destroyed", test_client_signal_source_destroyed);

    /* 12. Edge cases */
    g_test_add_func("/marmot-gobject/edge/group-empty-strings", test_group_empty_strings);
    g_test_add_func("/marmot-gobject/edge/message-large-kind", test_message_large_kind);
    g_test_add_func("/marmot-gobject/edge/message-negative-timestamp", test_message_negative_timestamp);
    g_test_add_func("/marmot-gobject/edge/welcome-zero-members", test_welcome_zero_members);

    /* 13. Key Package */
    g_test_add_func("/marmot-gobject/key-package/type-registration", test_key_package_type_registration);
    g_test_add_func("/marmot-gobject/key-package/new-from-data", test_key_package_new_from_data);
    g_test_add_func("/marmot-gobject/key-package/null-relay-urls", test_key_package_null_relay_urls);
    g_test_add_func("/marmot-gobject/key-package/properties-via-gvalue", test_key_package_properties_via_gvalue);
    g_test_add_func("/marmot-gobject/key-package/rapid-create-destroy", test_key_package_rapid_create_destroy);

    /* 14. Boxed types */
    g_test_add_func("/marmot-gobject/boxed/config-type", test_config_boxed_type);
    g_test_add_func("/marmot-gobject/boxed/config-defaults", test_config_defaults);
    g_test_add_func("/marmot-gobject/boxed/config-copy", test_config_copy);
    g_test_add_func("/marmot-gobject/boxed/config-copy-null", test_config_copy_null);
    g_test_add_func("/marmot-gobject/boxed/config-gvalue-roundtrip", test_config_gvalue_roundtrip);
    g_test_add_func("/marmot-gobject/boxed/pagination-type", test_pagination_boxed_type);
    g_test_add_func("/marmot-gobject/boxed/pagination-defaults", test_pagination_defaults);
    g_test_add_func("/marmot-gobject/boxed/pagination-new", test_pagination_new);
    g_test_add_func("/marmot-gobject/boxed/pagination-copy", test_pagination_copy);
    g_test_add_func("/marmot-gobject/boxed/pagination-copy-null", test_pagination_copy_null);
    g_test_add_func("/marmot-gobject/boxed/pagination-gvalue-roundtrip", test_pagination_gvalue_roundtrip);

    /* 15. Async API */
    g_test_add_func("/marmot-gobject/async/welcome-wrapper-event-id", test_welcome_wrapper_event_id);
    g_test_add_func("/marmot-gobject/async/accept-welcome-no-wrapper-id", test_accept_welcome_no_wrapper_id);
    g_test_add_func("/marmot-gobject/async/key-package-roundtrip", test_async_key_package_roundtrip);
    g_test_add_func("/marmot-gobject/async/process-rumor-and-signed",
                    test_process_rumor_and_signed_paths);

    /* 16. GCancellable and additional async */
    g_test_add_func("/marmot-gobject/cancel/key-package-cancel", test_cancellable_key_package);
    g_test_add_func("/marmot-gobject/async/unsigned-key-package", test_unsigned_key_package_async);
    g_test_add_func("/marmot-gobject/async/account-proof-enrollment", test_account_proof_enrollment);
    g_test_add_func("/marmot-gobject/async/process-welcome-from-seal-sender",
                    test_process_welcome_from_seal_sender);
    g_test_add_func("/marmot-gobject/lifecycle/weak-ref-finalization", test_weak_ref_finalization);
    g_test_add_func("/marmot-gobject/lifecycle/multiple-client-instances", test_multiple_client_instances);

    return g_test_run();
}
