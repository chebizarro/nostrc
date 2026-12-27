#ifndef GH_SIGNER_H
#define GH_SIGNER_H

#include <gio/gio.h>

G_BEGIN_DECLS

typedef struct _GhSigner GhSigner;
typedef struct _GhNip46Session GhNip46Session;
typedef enum {
  GH_SIGNER_ERROR_INVALID_INPUT = 1,
  GH_SIGNER_ERROR_UNAVAILABLE,
  GH_SIGNER_ERROR_DENIED,
  GH_SIGNER_ERROR_TIMED_OUT,
  GH_SIGNER_ERROR_CANCELLED,
  GH_SIGNER_ERROR_KEY_MISMATCH,
  GH_SIGNER_ERROR_INVALID_RESULT,
  GH_SIGNER_ERROR_NO_APPROVER,
  GH_SIGNER_ERROR_DECRYPT_FAILED
} GhSignerError;
#define GH_SIGNER_ERROR gh_signer_error_quark()
GQuark gh_signer_error_quark(void);

/* Backend-neutral signer facade. The Grotto constructor below preserves the
 * existing D-Bus contract; gh_signer_new_nip46 binds a remote session.
 * For the Grotto backend:
 * Calls always use the selected npub as the signer selector. Signed events are
 * independently verified; NIP-44 replies carry no pubkey, so their key binding
 * relies on the service contract rather than an attestation in the reply.
 * Errors are classified by D-Bus error name only. Each call opts in to typed
 * approval errors (nip55l >= 0.5.0): Error.ApprovalTimedOut -> TIMED_OUT,
 * Error.NoApprovalAgent -> NO_APPROVER, Error.IdentityChanged (approved, but
 * the selected npub no longer resolves to the approved key) -> KEY_MISMATCH,
 * Error.ApprovalDenied -> DENIED. A pre-0.5.0 service reports all of these
 * as ApprovalDenied, hence DENIED. Each operation uses its own private
 * connection to the same session bus. Cancelling an operation closes only
 * its sender, revoking that approval without cancelling same-account peers.
 * Address lookup and connection setup run asynchronously. */
GhSigner *gh_signer_new(GDBusConnection *bus, const gchar *selected_npub,
                        GError **error);
GhSigner *gh_signer_new_nip46(GhNip46Session *session, const gchar *selected_npub,
                              GError **error);
/* Revokes pending service approvals and cancels their D-Bus calls. The owning
 * thread-default main context must keep iterating until callbacks finish. */
void gh_signer_free(GhSigner *signer);
/* Revokes all outstanding calls before changing the selected public identity. */
gboolean gh_signer_select(GhSigner *signer, const gchar *npub, GError **error);

typedef struct {
  const gchar *reason, *purpose, *flow_id;
  guint flow_size; /* total destination envelopes, including self-copy */
  /* Automatic work the user did not just ask for (an encrypted draft
   * revision, nostrc-9lwl7.8): a remote NIP-46 signer queues it on its bulk
   * lane behind nothing of the user's own, so it can never delay a message
   * the user is sending. Grotto ignores the hint. */
  gboolean background;
} GhSignerContext;
/* Context is copied at submission; remote/legacy signers retain existing behavior. */
void gh_signer_sign_with_context_async(GhSigner *signer, const gchar *unsigned_event,
    const GhSignerContext *context, GCancellable *cancellable,
    GAsyncReadyCallback callback, gpointer user_data);
void gh_signer_nip44_encrypt_with_context_async(GhSigner *signer, const gchar *plaintext,
    const gchar *peer_pubkey_hex, const GhSignerContext *context,
    GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data);
void gh_signer_sign_async(GhSigner *signer, const gchar *unsigned_event,
                          GCancellable *cancellable, GAsyncReadyCallback callback,
                          gpointer user_data);
gchar *gh_signer_sign_finish(GAsyncResult *result, GError **error);
void gh_signer_nip44_encrypt_async(GhSigner *signer, const gchar *plaintext,
                                    const gchar *peer_pubkey_hex,
                                    GCancellable *cancellable,
                                    GAsyncReadyCallback callback, gpointer user_data);
void gh_signer_nip44_decrypt_async(GhSigner *signer, const gchar *ciphertext,
                                    const gchar *peer_pubkey_hex,
                                    GCancellable *cancellable,
                                    GAsyncReadyCallback callback, gpointer user_data);
/* NIP-04 decryption (W33: older DMs, shown read-only). Finished with
 * gh_signer_nip44_finish(). Groundhog never encrypts with NIP-04. */
void gh_signer_nip04_decrypt_async(GhSigner *signer, const gchar *ciphertext,
                                    const gchar *peer_pubkey_hex,
                                    GCancellable *cancellable,
                                    GAsyncReadyCallback callback, gpointer user_data);
gchar *gh_signer_nip44_finish(GAsyncResult *result, GError **error);

/* Declared permission set (G18, nip55l 0.8.0 RequestPermissions). Groundhog
 * declares, on first contact with the account's signer, every operation it
 * will ask for: the signer raises ONE review and later covered calls never
 * prompt. The Grotto backend sends the declaration; operations issued while
 * it is unanswered wait for the answer, so a first review is never joined by
 * per-kind prompts. A pre-0.8.0 signer answers UnknownMethod
 * (GH_SIGNER_ERROR_UNAVAILABLE): per-request consent continues unchanged. A
 * remote NIP-46 signer already received its permissions at connect time and
 * completes at once. Tokens use the NIP-46/NIP-55 vocabulary
 * ("sign_event:<kind>", "nip44_encrypt", ...). */
const gchar *const *gh_signer_declared_permissions(void);
void gh_signer_declare_permissions_async(GhSigner *signer, const gchar *const *tokens,
                                         GCancellable *cancellable,
                                         GAsyncReadyCallback callback, gpointer user_data);
gboolean gh_signer_declare_permissions_finish(GAsyncResult *result, GError **error);

G_END_DECLS
#endif
