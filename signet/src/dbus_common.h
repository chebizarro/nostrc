/* SPDX-License-Identifier: MIT
 *
 * dbus_common.h - Shared authenticated D-Bus Signer/Credentials dispatch.
 */

#ifndef SIGNET_DBUS_COMMON_H
#define SIGNET_DBUS_COMMON_H

#include <gio/gio.h>

struct SignetAuditLogger;
struct SignetKeyStore;
struct SignetPolicyRegistry;
struct SignetPolicyStore;
struct SignetStore;
struct SignetFidoService;
struct SignetDenyList;

typedef struct {
  struct SignetKeyStore *keys;
  struct SignetPolicyRegistry *policy;
  struct SignetPolicyStore *identity_policy;
  struct SignetStore *store;
  struct SignetAuditLogger *audit;
  struct SignetFidoService *fido;
  struct SignetDenyList *deny;   /* live deny list; deny > any capability */
  const char *transport;
  GSList **session_jobs; /* transport-owned; only accessed on dispatch context */
  /* SG-01 (security review 2026-11-29): identity pubkey proved by the
   * transport session at authentication time, or NULL when the transport did
   * not prove one (Unix route keeps legacy behavior). When set, signing
   * requires the key currently stored for agent_id to still match it — a
   * management key rotation must not silently re-key an old session. */
  const char *authenticated_pubkey;
} SignetDbusDispatchContext;

void signet_dbus_dispatch_authenticated(const SignetDbusDispatchContext *ctx,
                                        const char *agent_id,
                                        const gchar *interface_name,
                                        const gchar *method_name,
                                        GVariant *parameters,
                                        GDBusMethodInvocation *invocation);

/* Call on the dispatch context after stopping admission, before freeing store/audit. */
void signet_dbus_session_jobs_stop(GSList **jobs);

#endif /* SIGNET_DBUS_COMMON_H */
