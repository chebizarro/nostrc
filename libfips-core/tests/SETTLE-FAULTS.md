# Settlement fault inventory

Pinned upstream: `6e44e88b7f89cceea36f8c02e9b4d1baa1882801`.

181 upstream catalog names and 10 C-local extension names;
138 have C mutation sites. Site presence is not
a passing mutation result: `FipsSettleFaults` must kill every enabled mutation
with an invariant assertion after each runner passes with none.

No production fault selection, environment reads or mutable global state.
Test threads explicitly borrow caller-owned scopes through a TLS pointer.
Mutant resend scratch is bounded to64 outputs per poll; never used in production.
Unsupported names refuse activation, rather than silently doing nothing.

| Fault | C site / explicit boundary | Upstream sites |
|---|---|---|
| `IndexStale` | C derives its index directly from records; no cached index exists to leave stale | `links.rs` |
| `CloseByPeerAddress` | links.c | `links.rs` |
| `CloseBySetupAddress` | links.c | `links.rs` |
| `ProbingCounts` | links.c, table.c | `links.rs` |
| `KeepIgnored` | links.c | `links.rs` |
| `ReleasedSetupIndexed` | links.c | `links.rs` |
| `CapableIgnored` | links.c | `links.rs` |
| `UnheardInclusive` | gates.c | `gates.rs` |
| `HeardFromInstall` | gates.c | `gates.rs` |
| `HeardNeedsFrame` | gates.c | `gates.rs` |
| `DampenerFromRefusal` | gates.c | `gates.rs` |
| `OutboundGated` | gates.c | `gates.rs` |
| `DampenerAtMsg2` | gates.c | `gates.rs` |
| `ReplayUnbounded` | gates.c | `gates.rs` |
| `ReplaySeenIgnored` | gates.c | `gates.rs` |
| `HeardKeepsMemory` | gates.c | `gates.rs` |
| `FrameForgetsReplays` | table.c | `table.rs` |
| `SilentReadsHeard` | table.c | `table.rs` |
| `StandbyRoamResets` | join.c | `join.rs` |
| `MemoryNeverDropped` | gates.c | `gates.rs` |
| `SilentEarly` | gates.c | `gates.rs` |
| `SilentFlat` | gates.c | `gates.rs` |
| `IntervalTen` | params.c | `params.rs` |
| `LegNeverReaped` | legs.c, table.c | `legs.rs` |
| `ResendFresh` | legs.c, table.c | `legs.rs` |
| `AnswerFresh` | legs.c, table.c | `legs.rs` |
| `PollAhead` | legs.c, table.c | `legs.rs` |
| `DeadlineWraps` | faults.c | `params.rs` |
| `LeaseKept` | legs.c, table.c | `legs.rs` |
| `UnsentStaysDue` | legs.c | `legs.rs` |
| `UnsentDueAtWake` | legs.c | `legs.rs` |
| `UnsentPastCap` | legs.c | `legs.rs` |
| `MoveKeepsOldPair` | table.c | `table.rs` |
| `MoveKeepsInboundLink` | table.c | `table.rs`, `tests/legacy/master.rs` |
| `MoveClosesNewPair` | table.c | `table.rs` |
| `MoveLeavesDialOpen` | table.c | `table.rs` |
| `AdoptedKeepsDir` | table.c | `table.rs` |
| `MoveNoReset` | table.c | `table.rs` |
| `MoveLeavesUnheard` | table.c | `table.rs`, `tests/legacy/master.rs` |
| `MoveKeepsReplayMemory` | table.c | `table.rs` |
| `IgnoreOwnDial` | table.c | `table.rs` |
| `CrossedRunsKeep` | table.c | `table.rs` |
| `TouchKeepsHeardInstant` | table.c | `table.rs` |
| `MovedLeavesEntry` | table.c | `table.rs` |
| `EpochAtCutover` | table.c | `table.rs` |
| `ModelFallbackInCore` | table.c | `table.rs` |
| `ReplacementUngated` | table.c | `table.rs` |
| `RedialInstallsAtSent` | table.c | `table.rs` |
| `LegHeardIgnored` | table.c | `table.rs` |
| `RedialUngated` | gates.c | `gates.rs` |
| `RedialHeardFloored` | gates.c | `gates.rs` |
| `RedialSlotIgnored` | table.c | `table.rs` |
| `RedialLegKept` | table.c | `table.rs` |
| `RedialEntryKeptAtPromote` | table.c | `table.rs` |
| `RedialMemoryIgnored` | table.c | `table.rs` |
| `RedialSkipsDampener` | table.c | `table.rs` |
| `RedialTearsDownAtMsg1` | table.c | `table.rs` |
| `RestartTearsDownAtMsg1` | table.c | `table.rs` |
| `RestartStampsAtOpen` | gates.c | `gates.rs` |
| `RedialNeverExpires` | table.c | `table.rs` |
| `AuthorizedRedialUnnoted` | table.c | `table.rs` |
| `RedialMemoryLapses` | gates.c | `gates.rs` |
| `LoopNeverBars` | gates.c | `gates.rs` |
| `LoopEarly` | gates.c | `gates.rs` |
| `LoopIgnoresSplit` | gates.c | `gates.rs` |
| `SplitGraceIgnored` | gates.c | `gates.rs` |
| `SplitIgnoresReadable` | gates.c | `gates.rs` |
| `LoopWindowUnbounded` | gates.c | `gates.rs` |
| `LoopSpansEpochs` | gates.c | `gates.rs` |
| `LoopCountsAdoption` | table.c | `table.rs` |
| `LoopRecordsUnswapped` | table.c | `table.rs` |
| `LoopCountsRestart` | table.c | `table.rs` |
| `ChainLostOnHeard` | gates.c | `gates.rs` |
| `FlipNeverBars` | gates.c | `gates.rs` |
| `FlipEarly` | gates.c | `gates.rs` |
| `FlipComparesPair` | table.c | `table.rs` |
| `FlipSurvivesSameTransport` | gates.c | `gates.rs` |
| `FlipSpansEpochs` | gates.c | `gates.rs` |
| `FlipSurvivesAdoption` | table.c | `table.rs` |
| `FlipReadsCurrentOnly` | table.c | `table.rs` |
| `BarNeverLapses` | gates.c | `gates.rs` |
| `BarFlat` | gates.c | `gates.rs` |
| `UnbarIgnored` | gates.c | `gates.rs` |
| `BarredAdmitted` | gates.c | `gates.rs` |
| `BarredMsg2Admitted` | table.c | `table.rs` |
| `BarredConnecting` | table.c | `table.rs` |
| `BarKeepsDials` | table.c | `table.rs` |
| `RedialSwapHeard` | table.c | `table.rs` |
| `CrossedLegSwaps` | table.c | `table.rs` |
| `LateLegUncrossed` | table.c | `table.rs` |
| `RestartLegUncrossed` | table.c | `table.rs` |
| `CrossingWindowOutlivesFrame` | table.c | `table.rs` |
| `CrossingWindowOutlivesTimeout` | table.c | `table.rs` |
| `AdoptedRedialCountsOwn` | table.c | `table.rs` |
| `RedialKeptAtDisconnect` | table.c | `table.rs` |
| `RedialProofLeavesHeldLink` | table.c | `table.rs` |
| `RedialProofAnyTransport` | table.c | `table.rs` |
| `UnsendableKeepsRedial` | table.c | `table.rs` |
| `AttributeBySetupOnly` | links.c | `links.rs` |
| `AttributeByCurrent` | table.c | `table.rs` |
| `PathMoveIgnored` | table.c | `table.rs` |
| `SwitchIgnored` | table.c | `table.rs` |
| `SwitchLeavesPeer` | table.c | `table.rs` |
| `HeardMovesPeer` | table.c | `table.rs` |
| `FollowResets` | table.c | `table.rs` |
| `SwitchWritesLive` | table.c | `links.rs` |
| `ReleaseKeepsPair` | table.c | `table.rs` |
| `StateIgnored` | table.c | `table.rs` |
| `PunchedDropped` | table.c | `table.rs` |
| `SendFailedDropsLeg` | table.c | `table.rs` |
| `OrphanedIgnored` | table.c | `table.rs` |
| `OrphanedNoRetry` | table.c | `table.rs` |
| `RestartNoRetry` | table.c | `table.rs` |
| `RedialNoRetry` | table.c | `table.rs` |
| `RemovalClosesEveryPair` | table.c | `table.rs` |
| `CapLifted` | table.c | `table.rs` |
| `AnswerBeforeAdmit` | table.c | `table.rs` |
| `CapNotCounted` | table.c | `table.rs` |
| `FlightByHash` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/world.rs` |
| `FrameOpensAny` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/world.rs` |
| `NoHeartbeat` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/party.rs` |
| `ReplyNewConn` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/world.rs` |
| `EofDropped` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/world.rs` |
| `BleSecondConn` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/world.rs` |
| `SendAtDial` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/world.rs` |
| `DelayUnbounded` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/world.rs` |
| `ConnectRefusedSilent` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/world.rs` |
| `RefusedConnKept` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/party.rs`, `tests/legacy/maint.rs`, `tests/legacy/master.rs`, `tests/party.rs` |
| `ReplacedConnKept` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/party.rs`, `tests/party.rs` |
| `ShapeBlind` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/world.rs` |
| `ShapeLoose` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/world.rs` |
| `ExemptByPath` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/oracle.rs` |
| `RightLinkOff` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/oracle.rs` |
| `RightLinkPairOnly` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/oracle.rs` |
| `RightLinkNoDirection` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/oracle.rs` |
| `OneSessionNoSplit` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/oracle.rs` |
| `OneSessionNoPending` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/oracle.rs` |
| `OneSessionNoFresh` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/oracle.rs` |
| `ClassifiedNoRefusal` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/shadow.rs` |
| `ResyncKeepsAll` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/shadow.rs` |
| `PacketStamp` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/party.rs` |
| `StoredByBytes` | table.c | `table.rs` |
| `StoredAnswersAny` | table.c | `table.rs` |
| `YieldKept` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/shadow.rs` |
| `RekeyOutlivesPeer` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/shadow.rs` |
| `PreviousUnheard` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/shadow.rs` |
| `ReachablePeeks` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/party.rs` |
| `NoShrink` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/sim.rs` |
| `RecordedCompared` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/shadow.rs` |
| `FrameCutoverMissed` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/shadow.rs` |
| `CandidateHoldsNothing` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/party.rs` |
| `AgedTieBreak` | alternative candidate-policy experiments; not production rules | `table.rs` |
| `WireByNumber` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/world.rs` |
| `MoveBuildsFresh` | join.c | `join.rs` |
| `RenewSkipped` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/machines.rs` |
| `ModeIgnored` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/machines.rs` |
| `ReplaceDropped` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/route.rs` |
| `PathsUnmirrored` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/route.rs` |
| `RestartDropped` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/route.rs` |
| `KeyFromView` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/machines.rs` |
| `KeyOmitsBundle` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/machines.rs` |
| `HeardFeedDropped` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/feeds.rs` |
| `ArrivalIgnored` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/mod.rs` |
| `ProvenCompared` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/shadow.rs` |
| `RedialCompared` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/shadow.rs` |
| `RedialUnnoted` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/drive.rs`, `tests/joint/party.rs`, `tests/legacy/master.rs` |
| `ReopenedCompared` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/shadow.rs` |
| `MoveBuildsStale` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/machines.rs` |
| `ReplaceKeepsMachine` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/party.rs` |
| `LeaseForgotten` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/party.rs` |
| `CloseSkipped` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/party.rs` |
| `OrphanKept` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/route.rs` |
| `BackoffDoubles` | params.c | `params.rs` |
| `FirstResendAtInterval` | legs.c | `legs.rs` |
| `OriginIgnored` | legs.c | `legs.rs` |
| `ConnectingUnlinked` | table.c | `table.rs` |
| `ConnectingCloses` | table.c | `table.rs` |
| `UnsendableCloses` | table.c | `table.rs` |
| `TeardownIgnoresKeep` | table.c | `table.rs` |
| `UnpinOwnOnly` | table.c | `table.rs` |
| `TimerNever` | guard of upstream's Rust oracle harness (run at the pin by capture-settle-worlds.sh's meta-sweep) | `tests/joint/party.rs` |
| `RetiredEpochForgotten` | table.c | C-local: a committed epoch change remembers no retired epoch |
| `RetiredEpochIgnored` | table.c | C-local: Msg1 ignores retired epochs |
| `RetiredRefusesUnheld` | table.c | C-local: the memory also refuses a peer that is not held |
| `RetiredAnyPeer` | table.c | C-local: an entry refuses every identity, not only its own |
| `RetiredNeverEvicts` | table.c | C-local: a full ring drops new entries instead of overwriting the oldest |
| `RetiredSkipsCheckpoint` | table.c | C-local: the transaction checkpoint does not carry the ring |
| `CooldownForgotten` | table.c | C-local: a reaped candidate starts no cooldown |
| `CooldownNeverLapses` | table.c | C-local: a cooldown refuses forever |
| `CooldownInclusive` | table.c | C-local: a cooldown still refuses at exactly its end |
| `CooldownOnDenial` | table.c | C-local: Unsendable (a denial after the answer) starts a cooldown |

The three candidate-policy alternatives are not enabled by this API.
They need the retained-session test-shell protocol, not a production config knob.
