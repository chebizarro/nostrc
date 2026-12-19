/* Linux-only integration fixture. Inject at real library boundaries, not
 * inside the daemon, and use an explicit barrier for the startup race. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <gio/gio.h>
#include <fips/node.h>

typedef struct _GNostrNip46Bunker GNostrNip46Bunker;

int fips_node_create(const fips_node_config *config, fips_node **out, char *error, size_t error_len) {
    int (*create)(const fips_node_config *, fips_node **, char *, size_t) = dlsym(RTLD_NEXT, "fips_node_create");
    g_assert_nonnull(create);
    g_printerr("W4 fixture: node create\n");
    return create(config, out, error, error_len);
}

int fips_node_start(fips_node *node) {
    int (*start)(fips_node *) = dlsym(RTLD_NEXT, "fips_node_start");
    g_assert_nonnull(start);
    const gchar *path = g_getenv("W4_START_BARRIER");
    if (path) {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        g_assert_cmpint(fd, >=, 0);
        g_printerr("W4 fixture: node start blocked\n");
        char byte;
        ssize_t n;
        do { n = read(fd, &byte, 1); } while (n < 0 && errno == EINTR);
        close(fd);
        g_assert_cmpint(n, ==, 1);
    }
    return start(node);
}

gboolean gnostr_nip46_bunker_listen(GNostrNip46Bunker *bunker, const gchar *const *relays,
                                    gsize n_relays, GError **error) {
    if (g_getenv("W4_FAIL_RELAY_LISTEN")) {
        g_printerr("W4 fixture: relay listen failed\n");
        return FALSE;
    }
    gboolean (*listen)(GNostrNip46Bunker *, const gchar *const *, gsize, GError **) =
        dlsym(RTLD_NEXT, "gnostr_nip46_bunker_listen");
    g_assert_nonnull(listen);
    return listen(bunker, relays, n_relays, error);
}

guint g_bus_own_name(GBusType type, const gchar *name, GBusNameOwnerFlags flags,
                     GBusAcquiredCallback bus, GBusNameAcquiredCallback acquired,
                     GBusNameLostCallback lost, gpointer data, GDestroyNotify destroy) {
    guint (*own)(GBusType, const gchar *, GBusNameOwnerFlags, GBusAcquiredCallback,
                 GBusNameAcquiredCallback, GBusNameLostCallback, gpointer, GDestroyNotify) =
        dlsym(RTLD_NEXT, "g_bus_own_name");
    g_assert_nonnull(own);
    if (g_getenv("W4_REPLACE_NAME") && g_str_equal(name, "org.nostr.Signer"))
        flags |= G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT;
    return own(type, name, flags, bus, acquired, lost, data, destroy);
}
