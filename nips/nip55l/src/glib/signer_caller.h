/* signer_caller.h - who is calling org.nostr.Signer (nostrc-phk4, nostrc-1e31)
 *
 * A caller's principal is derived from what the bus daemon attests about the
 * connection (org.freedesktop.DBus.GetConnectionCredentials: UnixUserID,
 * ProcessID and, where the bus supports it, ProcessFD) plus /proc (Linux) or
 * proc_pidpath (macOS). It is never taken from an argument. Mirrors
 * gnome/nostr-wallet-agent/src/nwa-caller.c; the differences are noted inline.
 *
 * Principal strings (the ACL key, and ApprovalRequested's app_id):
 *
 *   flatpak:<app-id>            /proc/<pid>/root/.flatpak-info (attested)
 *   app:<app-id>;exe:<path>     systemd app scope/service + executable
 *   snap:<name>;exe:<path>      snap cgroup + executable
 *   exe:<path>                  executable only
 *   <web origin>                "https://site" asserted by the browser bridge
 *
 * Unlike the wallet agent (scope id wins over the executable) a scoped caller
 * is keyed on both: every program started from a terminal emulator inherits
 * the terminal's app scope, and every GJS/Python app shares its interpreter's
 * executable, so either part alone would let one program inherit another's
 * grants. Launching the same program differently only costs a new prompt.
 *
 * NULL principal = unidentified (other uid, /proc unreadable, process gone,
 * or a path that cannot be stored as an ACL key). Unidentified callers can
 * still be prompted, but nothing is ever remembered for them.
 *
 * Platforms whose bus cannot attest a PID (macOS: dbus-daemon reports only
 * UnixUserID for clients) mark same-user callers `unattested`: their
 * principal is "claimed:<app_id argument>" - the pre-0.4.0 model, labelled as
 * unverified - and any same-user process may answer approvals. Never set on
 * Linux, where a missing PID leaves the caller unidentified.
 *
 * Trust: only an unsandboxed same-user process can hold an exe/app principal,
 * and such a process can also edit the ACL file, so for those the ACL is a
 * guard against mistakes and confused deputies, not a security boundary. The
 * boundary is against sandboxed (Flatpak) apps and against a local process
 * claiming another app's or a website's identity over the bus. Consequences
 * accepted under that model: an unsandboxed same-user process can run a
 * trusted binary itself (e.g. drive the browser bridge's stdin to speak for
 * any origin, or inject code with LD_PRELOAD) and so inherit its grants;
 * without a pidfd (dbus-daemon < 1.15) a process that hands its bus socket to
 * another and exits could, after PID reuse, be read as a different process.
 * Only Flatpak-attested principals resist both.
 */
#ifndef NIP55L_SIGNER_CALLER_H
#define NIP55L_SIGNER_CALLER_H

#include <gio/gio.h>

G_BEGIN_DECLS

typedef enum {
  SIGNER_CALLER_UNKNOWN = 0,
  SIGNER_CALLER_FLATPAK,
  SIGNER_CALLER_SNAP,
  SIGNER_CALLER_SYSTEMD_SCOPE,
  SIGNER_CALLER_EXE,
  SIGNER_CALLER_WEB_ORIGIN,
  SIGNER_CALLER_NIP46, /* signature-authenticated transport key, not a local UI */
} SignerCallerKind;

typedef struct {
  gchar            *sender;     /* unique bus name */
  gchar            *principal;  /* ACL key part; NULL = unidentified */
  gchar            *app_id;     /* flatpak/scope/snap id, or origin; nullable */
  SignerCallerKind  kind;
  gboolean          attested;   /* identity set by a sandbox (Flatpak) */
  gboolean          same_uid;
  guint32           pid;
  gchar            *exe;        /* unsandboxed same-uid callers; nullable */
  guint64           exe_dev;
  guint64           exe_ino;
  gchar            *via;        /* WEB_ORIGIN: the bridge's principal */
  gboolean          unattested; /* same uid, but the bus cannot attest the process */
} SignerCaller;

/* PRECONDITION: the transport MUST have verified the NIP-46 event signature,
 * successful NIP-44 request decryption and the authenticated client binding
 * before calling (G05 is the first production consumer). This constructor
 * does NOT authenticate: it only validates/canonicalises the supplied hex.
 * Invalid hex returns NULL; principal and sender/conn_key are
 * nip46:<lowercase hex>. Identified and rememberable, never same_uid,
 * unattested or an approver. */
SignerCaller *signer_caller_for_nip46(const gchar *verified_client_hex);

void          signer_caller_free(SignerCaller *c);
SignerCaller *signer_caller_copy(const SignerCaller *c);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(SignerCaller, signer_caller_free)

const gchar  *signer_caller_kind_to_string(SignerCallerKind kind);

/* Identify @sender on @bus. Blocking (one or two bus round trips, then
 * /proc); results are cached per unique name, which the bus never reuses.
 * Never NULL: an unidentified caller has principal == NULL. Borrowed. */
const SignerCaller *signer_caller_lookup(GDBusConnection *bus, const gchar *sender);
/* Identify again, bypassing the cache (the process may have exec'd since
 * it was first seen). For privileged checks such as approvals. */
SignerCaller *signer_caller_identify_fresh(GDBusConnection *bus, const gchar *sender);
/* Drop the cache entry (call when the unique name leaves the bus). */
void          signer_caller_forget(const gchar *sender);

/* A Unix-socket peer (NIP-5F, nostrc-q23h) as the kernel reported it when
 * the connection was accepted (SO_PEERCRED / getpeereid + LOCAL_PEERPID),
 * resolved exactly like a bus caller, so the principal has the same shape
 * and grants are shared between the transports. @label names the
 * connection (the "sender" in logs and requests). @pidfd (Linux, or -1)
 * pins the process; without one the process must still be the same one
 * (same start time) after the reads, else the peer is unidentified. Same
 * residual risk as a bus caller without a pidfd: a process that hands its
 * connection to another and exits could, after PID reuse, be read as a
 * different process. have_uid == FALSE (TCP) gives an unidentified caller.
 * Blocking (/proc reads). Never NULL. */
SignerCaller *signer_caller_for_peer(const gchar *label, gboolean have_uid, guint32 uid,
                                     guint32 pid, gint pidfd);

/* TRUE iff @c may name the web origin it acts for: same uid, EXE or
 * SYSTEMD_SCOPE kind, and its executable is an installed browser bridge by
 * path AND device/inode (see signer_caller_origin_bridges). */
gboolean      signer_caller_may_assert_origin(const SignerCaller *c);
/* TRUE iff @c may answer ApproveRequest / read GetApprovalInfo: its
 * executable is an installed approval UI (path AND device/inode), or the
 * approval UI next to the daemon's own executable (see
 * signer_caller_approver_sibling), or it is the attested Flatpak app of that
 * UI. */
gboolean      signer_caller_is_approver(const SignerCaller *c);
/* Installed Settings host: PID + exact path/device/inode; no UID-only or
 * sandbox app-id fallback. Control1 enforces a closed manager allowlist. */
gboolean      signer_caller_is_manager(const SignerCaller *c);
/* New WEB_ORIGIN principal for @origin acting through @bridge. */
SignerCaller *signer_caller_for_origin(const SignerCaller *bridge, const gchar *origin);
/* Unattested caller (see above): copy whose principal is "claimed:<app_id>"
 * (NULL if @app_id cannot be stored). */
SignerCaller *signer_caller_for_claim(const SignerCaller *base, const gchar *app_id);

/* "https://<host>[:port]" or "http://" + localhost / *.localhost /
 * 127.0.0.1 / [::1]: lowercase, no default port, userinfo, path, query or
 * fragment (browser-serialized secure-context origin). Same rule as
 * nwa_caller_is_web_origin. */
gboolean      signer_caller_is_web_origin(const gchar *origin);

/* Executables allowed to assert web origins / approve requests: build-time
 * NIP55L_ORIGIN_BRIDGE_PATHS / NIP55L_APPROVER_PATHS (colon-separated). Test
 * builds (NIP55L_TEST_TRUST_ENV) take NOSTR_SIGNER_TEST_ORIGIN_BRIDGES /
 * NOSTR_SIGNER_TEST_APPROVERS instead when set. */
GStrv         signer_caller_origin_bridges(void);
GStrv         signer_caller_approvers(void);

/* Relocatable bundles (AppImage, nostrc-mevv): the approval UI is also
 * trusted as the file named NIP55L_APPROVER_SIBLING (CMake
 * NIP55L_APPROVAL_UI_SIBLING; empty = off) in the directory of the daemon's
 * own executable, pinned by path and device/inode on first use (signer_export
 * pins it at startup). Fails closed: unresolvable own executable, symlinked,
 * non-regular, or group/other-writable or foreign-owned sibling or directory
 * gives no sibling. Test builds take NOSTR_SIGNER_TEST_APPROVER_SIBLING
 * (set, even empty, replaces the name). Borrowed; NULL = none. */
typedef struct {
  gchar   *path;
  guint64  dev;
  guint64  ino;
} SignerCallerSibling;
const SignerCallerSibling *signer_caller_approver_sibling(void);
/* This process's executable: /proc/self/exe (still naming the running file)
 * on Linux, proc_pidpath on macOS; NULL if it cannot be resolved. */
gchar        *signer_caller_self_exe(void);
/* Pure parts, exposed for tests. resolve pins @name next to @self_exe. */
gboolean      signer_caller_sibling_resolve(const gchar *self_exe, const gchar *name,
                                            SignerCallerSibling *out);
void          signer_caller_sibling_clear(SignerCallerSibling *s);
/* @c (same uid) runs exactly @s: same path, pinned device/inode, and the
 * path still names that file now. */
gboolean      signer_caller_sibling_matches(const SignerCaller *c, const SignerCallerSibling *s);

/* Bus PIDs name processes in this process's /proc only if the bus knows
 * this process as getpid(): same PID namespace, no proxy relaying the
 * connection (nostrc-l1azx). A daemon inside a Flatpak sandbox (behind
 * xdg-dbus-proxy) or in another PID namespace fails this and would resolve
 * callers against unrelated local processes, so signer_export refuses to
 * serve and identification leaves every caller unidentified. Linux only;
 * TRUE elsewhere (macOS buses attest no PIDs: see `unattested`). Blocking
 * (one round trip); a positive result is cached on @bus. */
gboolean      signer_caller_bus_pids_local(GDBusConnection *bus, GError **error);
/* PID of the process @pidfd refers to, in this process's PID namespace
 * (/proc/self/fdinfo "Pid:"): 0 = not visible here, -1 = exited or unknown.
 * A bus or peer pidfd must name the attested PID, else the caller is
 * unidentified. */
gint64        signer_caller_pidfd_pid(gint pidfd);

/* ---- pure helpers (exposed for tests) ---- */
gint64        signer_caller_parse_fdinfo_pid(const gchar *fdinfo);
gchar        *signer_caller_parse_flatpak_info(const gchar *keyfile_data);
gchar        *signer_caller_parse_cgroup(const gchar *cgroup_data, SignerCallerKind *kind);
/* Principal for the resolved parts, or NULL if it cannot be an ACL key
 * (empty, control characters, '=', '[', ']', '|', surrounding blanks). */
gchar        *signer_caller_build_principal(SignerCallerKind kind, const gchar *app_id,
                                            const gchar *exe);

G_END_DECLS

#endif /* NIP55L_SIGNER_CALLER_H */
