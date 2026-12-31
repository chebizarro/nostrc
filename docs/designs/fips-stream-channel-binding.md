# FIPS stream channel binding

**Proposed for review.** Manifest `nostrc-e5xzv`; consumer: Metadesk `md-1ujr.10`.
Source baseline: `acd0622a03cd013ebead673dd95c7d571291f372`.
This note does not change the wire protocol, ABI, or Metadesk's TLS policy.

## What is encrypted today?

**For remote mesh traffic between embedded FIPS nodes, the FSP data payload
is encrypted end to end between those nodes, independently of the hop-by-hop
FMP links.** In the embedded configuration each node is inside the process
that owns its end of the stream. This conclusion does not extend to an app
behind a separate FIPS gateway, or to local/loopback traffic.

| Boundary | Source evidence |
| --- | --- |
| Endpoint handshake | [`fips_session_table_open` / `answer`](../../libfips-core/src/node/session.c#L169-L206) instantiate the FSP profile. The endpoint Noise XK completion supplies the transcript hash and authenticated static key ([`noise_completed`](../../libfips-core/src/proto/rekey/noise_profile.h#L7-L23)). The machine checks the completed key against the initiator's expected full key or the responder's claimed source address as appropriate ([bond check](../../libfips-core/src/proto/rekey/proof.c#L10-L22), [completion and key promotion](../../libfips-core/src/proto/rekey/machine.c#L788-L817)). The carrier is separate from that authenticated identity. |
| Send and transit | [`send_message` / `send_data`](../../fipsd/src/node/handlers/session.c#L84-L136) seal the FSP data with the destination session's epoch. [Seal completion](../../fipsd/src/node/dataplane/dispatch.c#L141-L145) routes the ciphertext as a session datagram. [Transit dispatch](../../fipsd/src/node/dataplane/peer_actions.c#L68-L78) forwards nonlocal session datagrams without opening their FSP payload; it only terminates the adjacent FMP link. This is true even when the destination is one hop away: the link and session are still distinct. |
| Endpoint receive | [Session dispatch](../../fipsd/src/node/handlers/session.c#L603-L638) selects the source endpoint's session, not the inbound carrier's link key. [AEAD completion and replay admission](../../fipsd/src/node/dataplane/dispatch.c#L123-L137) must succeed before [delivery](../../fipsd/src/node/handlers/session.c#L646-L669) uses `entry->peer` as the source. The [IPv6 shim](../../fipsd/src/ipv6/shim.c#L324-L337) reconstructs the packet's source from that peer; the TCP payload does not supply it. |
| Public stream API | [`fips_stream_connect`](../../fipsd/src/embed/stream.c#L14-L28) learns the requested key, connects by derived IPv6 address and returns a descriptor. Its accept fiber derives the `npub` from the remote IPv6 address via [`fipsnode_npub_of`](../../fipsd/src/embed/status.c#L37-L63), which can use peer metadata, an identity cache or session status. The [accept contract](../../fipsd/include/fips/node.h#L493-L500) calls the result authenticated, but the implementation does not attach the authenticated handshake key or FSP session generation to the accepted stream. Do not use that lookup, the connect argument, or an address match as proof for TLS removal. |

## Threat model

Trust the two embedded nodes, their host processes and their identity key
custody. A forwarding peer (including an authenticated neighbor) may see
timing, lengths, routing information and endpoint addresses, and may drop,
delay, reroute, duplicate or corrupt packets. It is not trusted with the
FSP payload or with deciding the remote app's identity. Routing metadata
and status snapshots must never confer authority. Endpoint payload integrity
and replay handling are provided by FSP; availability and metadata privacy
are not promised.

A valid node key authenticates a **node**, not a process, user, service,
certificate or Metadesk account. An authorized node can proxy or disclose its
own plaintext; a compromised endpoint can do the same. Replacing pinned TLS
requires an explicit trust mapping to a node key and a dedicated service on
that node, plus the existing app authorization. If several mutually untrusted
services share that key, or the TLS endpoint lives behind the FIPS endpoint,
retain pinned TLS (or separately authenticate the app identity on the bound
channel). Local routing and unproven ingress cannot qualify for bound mode.

## Proposed opt-in API

Keep existing socket-based APIs and behavior unchanged. Add a bound connect
and a bound listener/accept on a separate, explicitly configured service port.
They yield an opaque `fips_bound_stream` only after the peer and binding are
confirmed. Illustrative C surface (not a frozen ABI):

```c
int fips_stream_connect_bound(fips_node *node, const char *expected_npub,
                              uint16_t port, unsigned timeout_ms,
                              fips_bound_stream **out);
int fips_stream_listen_bound(fips_node *node, uint16_t port, fips_listener **out);
int fips_stream_accept_bound(fips_listener *listener, unsigned timeout_ms,
                             fips_bound_stream **out);
int fips_stream_peer_identity(const fips_bound_stream *stream,
                              uint8_t xonly_key[32], char npub[FIPS_NPUB_MAX]);
int fips_stream_channel_binding(const fips_bound_stream *stream,
                                uint8_t binding_v1[32]);
void fips_bound_stream_close(fips_bound_stream *stream);
```

The owned handle identifies a **connection instance**, never a recycled fd
or a mutable peer-table entry. Supply pollable byte I/O through a handle-owned,
mediated data path; do not offer a raw bypass or retrofit an fd-to-identity
registry. The identity getter copies the same pinned authenticated binary
key and canonical `npub` for the lifetime of the live stream. Dial compares
the full binary key to the requested pin. Accept returns the authenticated key
so the app can authorize it before any app data is exchanged. An otherwise
valid identity is not an authorization decision. The handshake and confirmation
share the caller's timeout and node cancellation. On failure, leave outputs
unset (or zero for getters), return a distinct error for unsupported mode,
identity/binding mismatch, timeout or closed connection, and never return a
legacy stream from a bound call.

### Proof and lifetime

1. At authenticated FSP install, retain the full key and final Noise
   handshake hash `h` for the **initial confirmed handshake of the logical
   session**. Give that session a local, non-reused generation. Do not take
   metadata from candidates, a new handshake's mutable status, a link, or
   either peer's self-reported identity in the stream preface. A rekey can
   keep the generation only if it belongs to the same live session and the
   authenticated full key is unchanged. Destruction/re-establishment (even
   with the same key), stop/restart, or key change creates a new generation;
   do not silently reattach a bound TCP connection to it.
2. Preserve authenticated FSP provenance through session delivery, the
   IPv6 shim and the TCP/host bridge. Bind the flow from setup to the local
   generation and key. Fence **both** RX admission and TX enqueue/seal to
   that generation; queue/worker completion must not cross generations.
   If provenance is absent, inconsistent, mixed in a flow (including any
   fragment reassembly), or cannot be enforced, fail closed. On session
   loss revoke the handle and abort I/O, including discarding payload still
   queued by the library; bytes already handed to the application cannot be
   recalled. Lookup after TCP accept alone cannot enforce this invariant.
3. Before exposing the stream, exchange a bounded, versioned library preface
   with an independent fresh 32-byte random nonce from each side. Both sides
   compute the same v1 binding from their **local** lineage hash, the full
   dialer and acceptor keys (in that order), and the dialer and acceptor
   nonces (in that order). Proposed encoding: SHA-256 of ASCII
   `FIPS-Stream-Binding-v1` (no NUL) followed by those five fixed-width
   32-byte values in the order `h`, dialer key, acceptor key, dialer nonce,
   acceptor nonce. Exchange and verify the computed binding on that same
   stream to confirm the lineage agrees; never adopt a peer-supplied hash
   or computed value as the local value. A mismatch (including disagreement
   on the initial handshake after a simultaneous opening) aborts rather than
   picking an arbitrary epoch. Review must specify the preface framing and
   confirmation state machine before implementation.

The resulting value is **public channel-binding data**, not a secret exporter,
credential, or key. It names this stream, not just the shared FSP session.
It stays fixed through carrier/path changes and in-lineage rekey; another
stream or reconnection has fresh nonces and a new binding. Do not expose traffic
keys or derive a secret from `h`, the addresses, or the binding. A secret
exporter, if independently needed, requires a separate reviewed key schedule;
Metadesk does not need one to compare or authenticate a transcript bound to
this channel. See [Noise §11.2](https://noiseprotocol.org/noise.html#channel-binding)
for the handshake-hash precedent, [RFC 5056](https://www.rfc-editor.org/rfc/rfc5056.html)
for channel-binding semantics, and [RFC 9266 §4](https://www.rfc-editor.org/rfc/rfc9266.html#section-4)
for the distinction between channel-binding data and secret keys. This is not
`tls-exporter` and does not claim TLS wire compatibility.

## Metadesk negotiation and review gate

Pinned TLS remains the default. Enable `fips-bound-v1` only by policy for a
pinned full FIPS key and a dedicated service port, provisioned out of band or
advertised over an already authenticated control channel. Do not use
unauthenticated discovery, timeout, or a legacy accept as permission to send
unwrapped application bytes. The listener authorizes the dialer's verified key
against the existing pairing policy; the dialer checks the server pin and the
service mapping. Confirm the selected mode, protocol version, roles and stream
binding in the Metadesk pairing/control transcript before enabling media; use
that app transcript for any app-layer identity proof. No workload data, early
data, or credentials before authorization. Any mismatch closes the connection.
If policy permits legacy use, it is a **new** connection to the separately
configured TLS endpoint with the existing TLS pin checks, never an automatic
mode switch after a binding or identity failure.

Before implementation, reviewers should approve the provenance/lifetime
boundary, the fixed encoding and preface, and Metadesk's node-to-service trust
mapping. Future conformance should cover direct and multi-hop encrypted
streams, wrong pins and unauthorized valid peers, tamper/replay and missing
provenance, distinct bindings for concurrent streams and reconnects, stability
through path changes and ordinary rekey, rejection after a same-key session
replacement, and close/stop races including descriptor reuse and stale queued
work. Exercise mixed old/new peers and confirm the old TLS listener still works
but cannot be mistaken for the bound listener. These are proposed tests, not
results. **Version decision: no bump for this documentation-only proposal.**
