#pragma once

#include <gio/gio.h>
#include <string.h>

/* Internal session-bus protocol. Groundhog claims Intent and queues for
 * Delivery; the fallback daemon releases Delivery after closing its alert
 * gate and withdrawing. Neither requester permits replacement. */
#define GN_NOTIFY_INTENT "org.nostr.NotificationIntent"
#define GN_NOTIFY_DELIVERY "org.nostr.NotificationDelivery"
#define GN_NOTIFY_DBUS "org.freedesktop.DBus"
#define GN_NOTIFY_DBUS_PATH "/org/freedesktop/DBus"

static inline gchar *
gn_notify_name(const gchar *prefix, const gchar *account)
{
  if (!account || strlen(account) != 64 ||
      strspn(account, "0123456789abcdef") != 64)
    return NULL;
  return g_strdup_printf("%s.a%s", prefix, account);
}

typedef enum {
  GN_NOTIFY_NO_OWNER = 0,
  GN_NOTIFY_PRIMARY_OWNER = 1,
  GN_NOTIFY_QUEUED = 2,
  GN_NOTIFY_ALREADY_OWNER = 4,
} GnNotifyRequest;

static inline GnNotifyRequest
gn_notify_request(GDBusConnection *bus, const gchar *name, gboolean queue)
{
  g_autoptr(GVariant) result = g_dbus_connection_call_sync(
    bus, GN_NOTIFY_DBUS, GN_NOTIFY_DBUS_PATH, GN_NOTIFY_DBUS, "RequestName",
    g_variant_new("(su)", name, queue ? 0u : 4u /* DO_NOT_QUEUE */),
    G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, NULL, NULL);
  guint reply = 0;
  if (result)
    g_variant_get(result, "(u)", &reply);
  if (reply == GN_NOTIFY_PRIMARY_OWNER || reply == GN_NOTIFY_QUEUED ||
      reply == GN_NOTIFY_ALREADY_OWNER)
    return (GnNotifyRequest)reply;
  return GN_NOTIFY_NO_OWNER;
}

static inline void
gn_notify_release(GDBusConnection *bus, const gchar *name)
{
  if (name && !g_dbus_connection_is_closed(bus))
    g_dbus_connection_call(bus, GN_NOTIFY_DBUS, GN_NOTIFY_DBUS_PATH,
                           GN_NOTIFY_DBUS, "ReleaseName", g_variant_new("(s)", name),
                           G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
                           -1, NULL, NULL, NULL);
}
