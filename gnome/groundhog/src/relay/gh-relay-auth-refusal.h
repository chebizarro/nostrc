#ifndef GH_RELAY_AUTH_REFUSAL_H
#define GH_RELAY_AUTH_REFUSAL_H

#include <glib.h>

/* Buzz auth.rs at 88e740075fea7a088ade2eb8abd8ee4f1444e2a4: these OK-false
 * reasons describe a previous AUTH, not the one named by this OK's id. */
static inline gboolean
gh_relay_auth_reason_is_prior_state(const gchar *reason)
{
  if (!reason)
    return FALSE;
  if (g_str_has_prefix(reason, "auth-required:")) {
    reason += sizeof("auth-required:") - 1;
    while (g_ascii_isspace(*reason))
      reason++;
  }
  return g_str_equal(reason, "already authenticated") ||
         g_str_equal(reason, "authentication already failed");
}

#endif
