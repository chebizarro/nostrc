/* Standalone, opt-in KC-6 fixture. Uses GCR's normal system prompt protocol
 * (including its secret exchange) on the private test bus only. */
#define GCR_API_SUBJECT_TO_CHANGE
#include <gcr/gcr.h>

#define PROMPTER "org.gnome.keyring.SystemPrompter"
#define PASSWORD "kc6-test"

typedef struct {
  GObject parent;
  GValue values[12];
} ScriptPrompt;

typedef GObjectClass ScriptPromptClass;

static const gchar *const properties[] = {
  "caller-window", "cancel-label", "choice-chosen", "choice-label",
  "continue-label", "description", "message", "password-new",
  "password-strength", "title", "warning",
};
G_STATIC_ASSERT(G_N_ELEMENTS(properties) + 1 == G_N_ELEMENTS(((ScriptPrompt *)0)->values));

static gboolean create, dismiss;
static const gchar *receipt;
static void prompt_iface_init(GcrPromptInterface *iface);
G_DEFINE_TYPE_WITH_CODE(ScriptPrompt, script_prompt, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(GCR_TYPE_PROMPT, prompt_iface_init))

static void
prompt_get(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  g_value_copy(&((ScriptPrompt *)object)->values[id], value);
  /* A nonempty scripted password is not the daemon's empty-password
   * confirmation path. GCR publishes the strength with its response. */
  if (g_str_equal(pspec->name, "password-strength"))
    g_value_set_int(value, dismiss ? 0 : 1);
}

static void
prompt_set(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
  (void)pspec;
  g_value_copy(value, &((ScriptPrompt *)object)->values[id]);
}

static void
prompt_finalize(GObject *object)
{
  for (guint i = 1; i <= G_N_ELEMENTS(properties); i++)
    g_value_unset(&((ScriptPrompt *)object)->values[i]);
  G_OBJECT_CLASS(script_prompt_parent_class)->finalize(object);
}

static void
script_prompt_class_init(ScriptPromptClass *klass)
{
  klass->get_property = prompt_get;
  klass->set_property = prompt_set;
  klass->finalize = prompt_finalize;
  for (guint i = 0; i < G_N_ELEMENTS(properties); i++)
    g_object_class_override_property(klass, i + 1, properties[i]);
}

static void
script_prompt_init(ScriptPrompt *self)
{
  for (guint i = 0; i < G_N_ELEMENTS(properties); i++) {
    GParamSpec *spec = g_object_class_find_property(G_OBJECT_GET_CLASS(self), properties[i]);
    g_value_init(&self->values[i + 1], G_PARAM_SPEC_VALUE_TYPE(spec));
    g_param_value_set_default(spec, &self->values[i + 1]);
  }
}

static void
password_async(GcrPrompt *prompt, GCancellable *cancel, GAsyncReadyCallback callback,
               gpointer data)
{
  g_assert_cmpint(gcr_prompt_get_password_new(prompt), ==, create);
  g_object_notify(G_OBJECT(prompt), "password-strength");
  g_assert_false(g_file_test(receipt, G_FILE_TEST_EXISTS));
  g_autoptr(GError) error = NULL;
  g_assert_true(g_file_set_contents(receipt, "password prompt answered\n", -1, &error));
  g_assert_no_error(error);
  g_autoptr(GTask) task = g_task_new(prompt, cancel, callback, data);
  g_task_return_boolean(task, !dismiss);
}

static const gchar *
password_finish(GcrPrompt *prompt, GAsyncResult *result, GError **error)
{
  g_assert_true(g_task_is_valid(result, prompt));
  return g_task_propagate_boolean(G_TASK(result), error) ? PASSWORD : NULL;
}

static void
prompt_iface_init(GcrPromptInterface *iface)
{
  iface->prompt_password_async = password_async;
  iface->prompt_password_finish = password_finish;
}

int
main(int argc, char **argv)
{
  if (argc != 5 || !g_str_has_prefix(argv[2], "unix:path="))
    return 2;
  create = g_str_equal(argv[1], "create");
  dismiss = g_str_equal(argv[1], "dismiss");
  if (!create && !dismiss && !g_str_equal(argv[1], "unlock"))
    return 2;
  /* Do not connect to an arbitrary user bus even if someone runs this
   * executable directly: require the test-bus socket prefix and scratch directory. */
  g_autofree gchar *dir_name = g_path_get_basename(argv[3]);
  if (!g_str_has_prefix(dir_name, "nostrc-test-bus-") || !g_str_has_prefix(argv[2], "unix:path=/tmp/nostrc-bus-") ||
      strchr(argv[2], ';'))
    return 2;
  receipt = argv[4];
  g_autoptr(GError) error = NULL;
  g_autoptr(GDBusConnection) bus = g_dbus_connection_new_for_address_sync(
    argv[2], G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
    G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);
  g_assert_no_error(error);
  g_dbus_connection_set_exit_on_close(bus, TRUE);
  g_autoptr(GcrSystemPrompter) prompter =
    gcr_system_prompter_new(GCR_SYSTEM_PROMPTER_SINGLE, script_prompt_get_type());
  gcr_system_prompter_register(prompter, bus);
  g_autoptr(GVariant) owned = g_dbus_connection_call_sync(
    bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
    "RequestName", g_variant_new("(su)", PROMPTER, 4u), G_VARIANT_TYPE("(u)"),
    G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &error);
  g_assert_no_error(error);
  guint32 result;
  g_variant_get(owned, "(u)", &result);
  g_assert_cmpuint(result, ==, 1);
  g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
  g_main_loop_run(loop);
  return 0;
}
