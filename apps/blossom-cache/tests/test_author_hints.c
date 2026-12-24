/* SPDX-License-Identifier: MIT */
#include "bc-author-hints.h"
#include <libsoup/soup.h>
#include <string.h>

static void
on_message(SoupWebsocketConnection *ws, SoupWebsocketDataType type,
           GBytes *message, gpointer data)
{
  (void)data;
  gsize size;
  const gchar *text = g_bytes_get_data(message, &size);
  if (type != SOUP_WEBSOCKET_DATA_TEXT || size < 6 || memcmp(text, "[\"REQ\"", 6) != 0)
    return;
  soup_websocket_connection_send_text(ws,
    "[\"EVENT\",\"bh\",{\"tags\":[[\"r\",\"https://blossom.example\"]]}]");
  soup_websocket_connection_send_text(ws, "[\"EOSE\",\"bh\"]");
}

static void
on_connection(SoupServer *server, SoupServerMessage *message, const gchar *path,
              SoupWebsocketConnection *ws, gpointer data)
{
  (void)server;
  (void)message;
  SoupWebsocketConnection **peer = data;
  g_set_object(peer, ws);
  g_assert_cmpstr(path, ==, "/");
  g_signal_connect(ws, "message", G_CALLBACK(on_message), NULL);
}

static void
lookup(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
  (void)source;
  (void)cancellable;
  BcAuthorHintCache *cache = bc_author_hint_cache_new(data, 60);
  g_autofree gchar *pubkey = g_strnfill(64, 'a');
  gchar **urls = bc_author_hint_cache_lookup(cache, pubkey);
  bc_author_hint_cache_free(cache);
  g_task_return_pointer(task, urls, (GDestroyNotify)g_strfreev);
}

static void
lookup_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_auto(GStrv) urls = g_task_propagate_pointer(G_TASK(result), NULL);
  g_assert_nonnull(urls);
  g_assert_cmpstr(urls[0], ==, "https://blossom.example");
  g_assert_null(urls[1]);
  g_main_loop_quit(data);
}

static void
test_rootless_relay(void)
{
  g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
  g_autoptr(GError) error = NULL;
  g_assert_true(soup_server_listen_local(server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
  g_assert_no_error(error);
  g_autoptr(SoupWebsocketConnection) peer = NULL;
  soup_server_add_websocket_handler(server, "/", NULL, NULL, on_connection, &peer, NULL);
  GSList *listeners = soup_server_get_uris(server);
  g_autofree gchar *url = g_strdup_printf("ws://127.0.0.1:%d", g_uri_get_port(listeners->data));
  g_slist_free_full(listeners, (GDestroyNotify)g_uri_unref);

  g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
  g_autoptr(GTask) task = g_task_new(NULL, NULL, lookup_done, loop);
  g_task_set_task_data(task, url, NULL);
  g_task_run_in_thread(task, lookup);
  g_main_loop_run(loop);
  soup_server_disconnect(server);
}

int
main(int argc, char **argv)
{
  g_test_init(&argc, &argv, NULL);
  g_test_add_func("/blossom-cache/author-hints/rootless-relay", test_rootless_relay);
  return g_test_run();
}
