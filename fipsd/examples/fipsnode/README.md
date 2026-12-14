# fipsnode-exchange: an embedded FIPS node in a few lines

`exchange.c` runs a FIPS mesh node inside an ordinary process with
[libfipsnode](../../include/fips/node.h). It needs no daemon, no TUN device and
no root. Two copies of it, in two processes, link over UDP, open a stream and
each sends the other a payload. The stream is TCP over the nodes' `fd00::/8`
addresses, so a TUN-mode `fipsd` can be either end. The program shows the
calls a host makes:

1. **Configuration.** fipsd's YAML, held in memory
   (`fips_node_config_set_yaml`). Here that is a UDP transport and, optionally,
   one peer. A log callback is set; without one, logging is discarded.
2. **Lifecycle.** `fips_node_create`, then `fips_node_start`. At the end,
   `fips_node_stop` (graceful) and `fips_node_destroy`.
3. **Events.** `fips_node_event_fd` returns a level-triggered descriptor that
   sits in the same `poll()` set as the streams (on Windows a `SOCKET`, in the
   same `select()` set). Each wake-up drains
   `fips_node_next_event`. The program treats events as hints and re-reads
   `fips_node_peer_status` until `route_usable` holds.
4. **Streams.** `fips_stream_listen` and `fips_stream_accept` (woken through
   `fips_listener_fd`), or `fips_stream_connect` to an npub. The descriptors
   they return are plain connected sockets: `send`, `recv`, `poll`,
   `shutdown`, and `SSL_set_fd` if you need TLS. The accept call also returns
   the remote node's authenticated npub.

The program links two nodes whose addresses it knows. A host that learns its
counterpart's npub only at run time, and must reach it over the Nostr
rendezvous (`node.rendezvous.nostr` in the YAML, policy `configured_only`),
names the counterpart with `fips_node_peer_add(node, npub, 0)` once its own
node runs (ABI 3). The node then follows that peer's advert and answers its
traversal offers, and the link arrives as `FIPS_EVENT_PEER_UP`.
`fips_node_peer_remove` stops answering the peer's offers but keeps a link
that is already up. These calls return `ENOTSUP` when the node has no Nostr
rendezvous (`node.rendezvous.nostr.enabled` is false).

The rendezvous reports its health (ABI 5). `fips_node_status.rendezvous`
is `FIPS_RENDEZVOUS_CONNECTING`, `FIPS_RENDEZVOUS_UP` (an advert relay and a
signal relay are live) or `FIPS_RENDEZVOUS_FAILED`, with counts of the
configured, usable and live relays and whether the node's advert is
published. Each change is a `FIPS_EVENT_RENDEZVOUS`. A relay is used only if
its NIP-11 document shows the capabilities `fips/node.h` lists (NIP-1 and
NIP-40 among them). When no relay qualifies, or the rendezvous stops on an
error, it is FAILED: the node is `FIPS_NODE_DEGRADED` and
`fips_node_peer_add` returns `ENETDOWN`, so the host learns at once rather
than when a connect times out.

A host that already knows a peer's address can dial it once, like the control
`connect` command, with `fips_node_peer_connect(node, npub, "tcp",
"192.0.2.1:8443", 0, &outcome)` (ABI 4). The dial is not persisted or retried,
and the link arrives as `FIPS_EVENT_PEER_UP`. Calling it again for a linked
peer returns `FIPS_CONNECT_PEER_LIVE` (or `FIPS_CONNECT_PATH_CANDIDATE` with
multipath enabled).

## Build against an installed libfipsnode

Install only the library from a nostrc build tree:

```sh
cmake --build build --target fipsnode fipsnode_static_archive
cmake --install build/fipsd --component fipsnode --prefix "$HOME/.local/fipsnode"
export PKG_CONFIG_PATH="$HOME/.local/fipsnode/lib/pkgconfig"
```

Then build this directory on its own:

```sh
cmake -S fipsd/examples/fipsnode -B exchange-build                        # shared
cmake -S fipsd/examples/fipsnode -B exchange-build -DFIPSNODE_STATIC=ON   # static archive
cmake --build exchange-build
```

Or call the compiler directly:

```sh
cc exchange.c $(pkg-config --cflags --libs libfipsnode) -Wl,-rpath,"$(pkg-config --variable=libdir libfipsnode)"
cc exchange.c $(pkg-config --cflags --libs libfipsnode-static)
```

On Windows (MSYS2, e.g. CLANGARM64) the same commands work. The
component installs `bin/libfipsnode.dll` with its import library
`lib/libfipsnode.dll.a`. Windows has no rpath, so a shared build runs with
`<prefix>/bin` on `PATH`. The program also links Winsock itself:

```sh
cc exchange.c $(pkg-config --cflags --libs libfipsnode) -lws2_32
PATH="$HOME/.local/fipsnode/bin:$PATH" ./a.exe --bind 127.0.0.1:9100 listen 7000
cc exchange.c $(pkg-config --cflags --libs libfipsnode-static) -lws2_32
```

## Run two nodes

```sh
$ fipsnode-exchange --bind 127.0.0.1:9100 listen 7000
node npub1xyz... fd8f:...
ready npub1xyz... fd8f:... 7000
```

In a second terminal, give it the npub that the first one printed:

```sh
$ fipsnode-exchange --peer npub1xyz...@127.0.0.1:9100 connect npub1xyz... 7000
node npub1abc... fd3c:...
connected npub1xyz...
received npub1xyz... 1048576
done
```

The listener then prints `accepted npub1abc...`, `received npub1abc...
1048576` and `done`. Each sender's payload is derived from its own npub. When
the receiver verifies the payload against the remote npub the library
reported, it also checks who sent the bytes.

The program's standard output is a stable, line-per-step protocol, described
in the header comment of `exchange.c`. On Windows its lines end in `\r\n`. On
any platform, a reader should act only on complete lines. The nostrc tests drive the program
through it:

- `FipsNodeExampleTest`: the in-tree build, two processes.
- `FipsNodeOutOfTree{Shared,Static}Test`: install the `fipsnode` component
  into a scratch prefix, build this directory through pkg-config, then run
  two processes.
- `FipsNodeNetnsInteropTest`: opt-in and privileged. Kernel TCP through a
  TUN-mode fipsd talks to this program, which runs unprivileged.

## Notes for hosts

- **One node per process.** The fiber scheduler and the userspace TCP stack
  are process-wide. If a host needs two nodes, it runs two processes, as this
  example does.
- **Blocking calls.** `fips_stream_connect` blocks for up to its timeout. A
  host with a GUI main loop calls it from a worker thread.
- **SIGPIPE.** On Linux, write with `MSG_NOSIGNAL` or ignore `SIGPIPE`. On
  macOS the library sets `SO_NOSIGPIPE` for you.
- **macOS.** Do not block in `recv()` under `SO_RCVTIMEO` on these
  descriptors. Wait in `poll()` or kqueue instead, as this program does.
- **Windows.** The descriptors are `SOCKET`s: call `WSAStartup` first, then
  use `send`, `recv`, `shutdown(SD_SEND)`, `ioctlsocket(FIONBIO)` and
  `closesocket`. `WSAPoll` reports `POLLHUP` as soon as the peer shuts down
  its side, whatever events you asked for. An end that is still writing
  would therefore spin. This program waits in `select()` (`WSAEventSelect`
  also works), which reports a socket writable only once a send can
  proceed.
