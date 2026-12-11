# fipsd/src/node/lifecycle

Bringing the node up and down: the supervised bring-up, the graceful drain
and the teardown. Mirrors upstream jmcorgan/fips
`6e44e88b7f89cceea36f8c02e9b4d1baa1882801` `crates/fips/src/node/lifecycle/`
(`supervisor.rs`, `workers.rs` and the `start`/`stop`/`enter_drain`/
`finish_shutdown` driver in `mod.rs`). Tracked by `nostrc-qtpj9.9`.

## The supervisor split

`supervisor.c` is the sans-IO machine (`fipsd_supervisor_step`): no clock, no
I/O, time enters as an event. `lifecycle.c` is its driver, one actor fiber
that performs each action and publishes the status snapshot.

- **Order.** Children spawn in table order (`node/context.c`): config,
  identity, registry, the transports, netmon, dispatcher, the worker pool.
  Teardown is the reverse, with the transports as one ascending block.
- **Health.** When start-up's pending set empties: no transport up, or a
  required child failed, is `FAILED`; a transport up but an optional child
  failed, a pool short or a transport absent is `DEGRADED`; else `READY`.
  `ABSENT`/`PRESENT` are reversible and recomputed in both directions; an
  absent transport counts as up. A runtime exit republishes; the last
  transport out publishes `FAILED` and the node keeps serving. No restarts.
- **Fatal start.** A start that resolves `FAILED` tears down what came up and
  fails the subsystem start, so `fipsd_runtime_start` fails and the daemon
  exits (upstream `NodeError::NoOperationalTransports`).
- **Drain.** The first SIGINT/SIGTERM (`fipsd_runtime_drain`) runs the
  runtime's drain hooks before the root context is cancelled. The node's
  hook steps `DRAIN`: it publishes `DRAINING`, then `BROADCAST_DISCONNECT`
  and `EMPTY_PEERING` go to the node's seam, which hands the live peer set to
  `fipsd_node_options.drain` on the dispatcher fiber.
  `fipsd_lifecycle_drain_via_handlers` (`drain.c`) sends each peer the
  handlers' disconnect command, which sends the shutdown Disconnect and drops
  its retry. The node keeps serving until its table is empty or
  `node.drain_timeout_secs` (default 2) passes, whichever is first. The
  runtime then cancels, and the actor's `DRAIN_COMPLETE` tears down with the
  same plan `STOP` uses, without a second broadcast. A second signal during
  the drain stops at once.

## Differences from upstream, and why

- The C node has required substrate children (config, identity, registry,
  netmon, dispatcher). Their failure is fatal the same way upstream's
  constructor and start errors are.
- Nostr, mDNS, TUN, DNS, the native API and control are runtime subsystems,
  not lifecycle children. Each starts in registration order and stops in
  reverse after the node's drain (`fipsd/src/main.c`).
- The worker pool is torn down (upstream never stops its pools): its queues
  must close so the dispatcher sees completion EOF before the runtime joins.
- A pool that started short is `UP_DEGRADED` (upstream `SubstrateFailed`),
  because the C pool stays owned for that teardown. Health is the same
  `DEGRADED`. A pool with no live worker refuses dispatch, so every job runs
  inline, which is upstream's "drop the pool". C worker threads only exit
  when their queue closes, so upstream's runtime loss sweep
  (`poll_worker_liveness`) has nothing to observe and is not ported.
- At drain entry the C handlers remove each disconnected peer right away;
  upstream keeps the peer until it clears. The remote drops the link on the
  Disconnect either way. The early close here follows the local removal.
- Listener lifetime (upstream b2fbad2e). Upstream's accept loops outlived a
  stopped node. Here the control and native API listeners are runtime
  subsystems: stop ends the accept loop, a following run rebinds the path,
  and an owner's clear removes only its own file. The C IPv6 adapter has no
  status socket. Pinned by `tests/test_node_listeners.c`.

## Still with the peering owner

Upstream suspends every peer-loss reflex and the retry dial for the whole
`DRAINING` state (`Gate::from_state`). Here the drain's disconnect command
drops the connected configured peers' retries, but a scheduled retry for a
configured peer that is not connected can still fire inside the drain window.
Closing that needs the handlers' retry path to read the published `DRAINING`
state (see `../peering/` and `nostrc-qtpj9.8`).

## Tests

`tests/test_node_lifecycle.c` covers the reducer table, order, drain policy
and the driver's fatal start and drain windows. `tests/test_node_drain.c`
drains real handlers over loopback. `tests/test_node_context.c` covers the
real node's required-child failure. `tests/test_node_listeners.c` covers
listener lifetime.
