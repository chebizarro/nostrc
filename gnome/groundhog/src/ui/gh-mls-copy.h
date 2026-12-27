#ifndef GH_MLS_COPY_H
#define GH_MLS_COPY_H

#include "gh-mls-invitee.h"

G_BEGIN_DECLS

/*
 * The encrypted-group UI's words (nostrc-9xf5; privacy charter §7.1 "always
 * an explanation", §7.9, §7.10, §7.15 #13, §1.4, D7), GTK-free so the
 * display-free test reads exactly what the dialogs show. Every state has its
 * own copy; nothing says more than GhMlsService knows.
 */

/* A person's KeyPackage check, as a row subtitle ("Ready to invite",
 * "Hasn't set up encrypted groups", "Ready to invite. Their app can't prove
 * their account...", ...). */
const gchar *gh_mls_invitee_copy(GhMlsInviteeState state);
/* Whether a person in this state can be invited now (the READY states; which
 * group format they can join: gh_mls_invitee_can_join()). */
gboolean gh_mls_invitee_can_invite(GhMlsInviteeState state);
/* Whether someone in this state can join a group of this format (adopted,
 * else MDK 0.8: nostrc-lf62). */
gboolean gh_mls_invitee_can_join(GhMlsInviteeState state, gboolean adopted);

/* This device's enrollment (the account proof, GhMlsIdentityState). NULL
 * title: nothing to show (enrolled, or not required). ready: groups can be
 * created. busy: waiting on the signer (a spinner). can_retry: offer Try
 * Again (gh_mls_service_retry_identity()). */
typedef struct {
  const gchar *title;
  const gchar *description;
  gboolean ready;
  gboolean busy;
  gboolean can_retry;
} GhMlsIdentityCopy;

GhMlsIdentityCopy gh_mls_identity_copy(GhMlsIdentityState state);

/* This device's invitation key (its KeyPackage) in plain words: whether
 * invitations made for this device can reach it, else why not (the account
 * proof's state when nothing is published). Static. */
const gchar *gh_mls_device_key_copy(GhMlsKeyPackageState state, gboolean held,
                                    GhMlsIdentityState identity);

/* A failed create, add, remove, rename or accept, in plain words (transfer
 * full). */
gchar *gh_mls_error_copy(const GError *error);

/* A member whose identity isn't confirmed (nostrc-6ukh): badge NULL for a
 * PROVEN or VERIFIED one; else "Identity not verified" (or "Checking
 * identity…" while a Verify runs) with an explanation: "Added by
 * <added_by>. Groundhog couldn't confirm this account owns this device."
 * (added_by: the admin's cached name or short npub), "They added this
 * device themselves…" (added_by_self), or, with nobody known, a gentle
 * note that older apps can't prove their account (owkh); and both for
 * screen readers. Clear with gh_mls_member_copy_clear(). */
typedef struct {
  const gchar *badge;
  gchar *explanation;
  gchar *accessible;
} GhMlsMemberCopy;

GhMlsMemberCopy gh_mls_member_copy(GhMlsMemberIdentity identity, const gchar *added_by,
                                   gboolean added_by_self, gboolean verified_by_welcome);
void gh_mls_member_copy_clear(GhMlsMemberCopy *copy);

/* An admin's change refused for good ("change-refused", nostrc-prrl): why
 * the group can't be read past it, by the refusal's recorded cause (W24
 * review L4), never "waiting". NULL for GH_MLS_REFUSAL_NONE. */
const gchar *gh_mls_refused_copy(GhMlsRefusal refusal);

/* Verify (W24 review H1): what asking relays reveals, before the user
 * agrees (name: the member's name or short npub), and the outcome (error:
 * the finish error, or NULL). Transfer full. */
gchar *gh_mls_verify_prompt(const gchar *name);
gchar *gh_mls_verify_result_copy(GhMlsMemberIdentity identity, const GError *error,
                                 const gchar *name);

/* Why the composer can't send to group (transfer full), or NULL when it can:
 * no service (encrypted groups aren't running for this account), left,
 * removed by an admin (nostrc-xrya; remover: the admin's cached name or
 * short npub, NULL when not known), or not read (offline or not the active
 * account: the service refuses sends then). */
gchar *gh_mls_send_reason(GhMlsService *service, GhMlsGroup *group, const gchar *remover);

/* An ended group's state for Group Info (transfer full): "You left…" (for
 * everyone, or on this device only, nostrc-2um6),
 * "You were removed from this group by …", or, when why can't be read,
 * "This group has ended…", with where its messages are. */
gchar *gh_mls_end_copy(GhMlsGroupEnd end, const gchar *remover);

/* What Leave does, for its confirmation (nostrc-2um6): for everyone, or on
 * this device only and why. */
const gchar *gh_mls_leave_copy(GhMlsLeave kind);
/* "Alice left the group" (transfer full); member: a name or short npub. */
gchar *gh_mls_member_left_copy(const gchar *member);
/* nostrc-xrza: the group resolved a conflict between changes made at the
 * same time ("conflict-resolved"): what it undid (a GhMlsUndone mask) and
 * how many messages it withdrew. Transfer full. */
gchar *gh_mls_conflict_copy(guint withdrawn, guint undone);

/* "Owner" / "Admin" badge text, NULL for a member. */
const gchar *gh_mls_role_copy(GhMlsRole role);

/* How the group is read now (GhMlsReadState), for Group Info. */
const gchar *gh_mls_read_copy(GhMlsReadState read);

/* An invitation's subtitle: who invited ("From Alice", or the short npub
 * with "not in your contacts") and the member count (transfer full).
 * inviter_name: the cached name of a contact, or NULL. */
gchar *gh_mls_invite_subtitle(const gchar *inviter_npub_short, const gchar *inviter_name,
                              gboolean contact, guint member_count);

/* A group relay the user typed: trimmed, the secure websocket scheme added
 * when none is given, and valid for GhMlsService (gh_relay_url_validate()); plain ws only
 * for a loopback or .onion host. NULL with error (plain words). */
gchar *gh_mls_parse_relay(const gchar *text, GError **error);

/* The NIP-17 fallback note, shown when Marmot DM creation fails and the
 * dialog opens a NIP-17 room instead (L1, brief's "honest copy"). `who`
 * is the peer's display name or short pubkey (transfer full). */
gchar *gh_mls_fallback_note(const gchar *who);

G_END_DECLS
#endif
