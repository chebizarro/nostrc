/* The kind-22242 template a relay scope/publish hands its signer for
 * (url, challenge): libnostr's NIP-42 session builds it (nostrc-090as). */
#ifndef GH_TEST_AUTH_TEMPLATE_H
#define GH_TEST_AUTH_TEMPLATE_H

#include <glib.h>
#include <nostr-auth-session.h>
#include <stdlib.h>

static G_GNUC_UNUSED gchar *
gh_test_auth_template(const gchar *url, const gchar *challenge, const gchar *expected_pubkey)
{
  NostrAuthSession *session = nostr_auth_session_new(url, NOSTR_RELAY_AUTH_ON_CHALLENGE,
                                                     NOSTR_AUTH_SESSION_DEFAULT);
  g_assert_nonnull(session);
  nostr_auth_session_set_identity(session, TRUE, 0, expected_pubkey);
  guint64 attempt = nostr_auth_session_challenge(session, 0, challenge);
  g_assert_cmpuint(attempt, !=, 0);
  char *raw = nostr_auth_session_attempt_template(session, attempt);
  g_assert_nonnull(raw);
  gchar *json = g_strdup(raw);
  free(raw);
  nostr_auth_session_free(session);
  return json;
}

#endif
