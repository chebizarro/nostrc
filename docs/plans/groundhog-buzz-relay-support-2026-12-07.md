# Groundhog Buzz Relay Support: Plan

Status: plan only. No code was changed and no checks were run while producing it.

Path conventions: Groundhog paths are relative to `gnome/groundhog/` unless they start with a repository directory (`nips/`, `libnostr/`, `packaging/`, `docs/`). Buzz paths are relative to the Buzz checkout at `/Users/bizarro/Documents/Projects/Third Party/buzz`; `buzz-app/` is its sibling checkout.

## 1. Goal

Make a Buzz relay (https://github.com/block/buzz) a first-class **Workspace** in Groundhog: adding one community relay gives the account its channels, community-scoped DMs and member roster, built on Groundhog's existing NIP-29 service, relay layer and encrypted store, plus the Buzz-only message features in §2.

## 2. Owner decisions (fixed, up-front interview 2026-12-07)

1. **Scope beyond baseline NIP-29 interop** (auth, join, read, send, react, delete, membership): edits (kind 40003), rich content (kind 40002), threads (NIP-10 `e`-tag replies on kind 9), relay-hosted media, presence and typing (kinds 20001/20002), search (NIP-50).
2. **Community model: Workspace.** Adding a Buzz relay creates a community with a channel browser and its channels grouped together in the sidebar.
3. **DMs: full Buzz DMs.** Discover, open and start DMs with community members, scoped to that relay.
4. **Target and auth: NIP-43 membership.** The relay admits members only; handle the not-a-member state and the invite/join flow.

Added by the owner on 2026-12-09:

5. **Also in this release:** adding people to an existing DM, creating channels, community admin actions, forum and workflow channels, and read-state sync.
6. **Presence and typing defaults are configurable.** The default for new Workspaces is a user preference; each Workspace can still override it.
7. **Release vehicle.** Buzz support ships as Groundhog **0.14.0** and is developed on a separate feature branch until the project is ready to upgrade.

## 3. Summary

A Workspace belongs to one account and one normalized relay URL. It provides a channel browser, a community roster and relay-scoped direct messages, while joined channels keep using Groundhog's NIP-29 conversation, history, reaction and durable-send machinery. A new GTK-free `GhBuzzService` owns Buzz discovery, admission, DM commands and live community state; narrowly scoped extensions let `GhNip29Service` consume that state without becoming a general community service. The release covers invite claims, channel join/read/send/react/delete, DM discovery/open/start and adding people to a DM, edits, rich-message rendering, threads, authenticated media, presence, typing, channel search, channel creation and administration, community administration (members, roles, invites, workspace icon), forum and workflow channels, and read-state sync with other Buzz clients.

Buzz DMs and channel messages are relay-readable plaintext. Groundhog labels that difference before the user starts or sends a Buzz DM, and never gives a Buzz conversation the affordances of its NIP-17 or MLS conversations.

## 4. Background and current-state analysis

### 4.1 Buzz: what a third-party client sees

**Community scope.** The relay host selects the community for WebSocket and HTTP alike. There is no tenant tag; `h` tags name channels and are checked against the host-derived community. Events without `h` (profiles, gift wraps, membership notices, lists, status) are global only inside the connected community (`NOSTR.md:5-20`).

**NIP-11** (`crates/buzz-relay/src/nip11.rs`):
- Fixed `name: "Buzz Relay"`, `software: "https://github.com/block/buzz"`, `version`; `pubkey`/`contact` unset (`:324-355`).
- `supported_nips` base `[1,2,10,11,16,17,23,25,29,33,38,42,50,56]`; 43 is appended only when membership is enforced *and* a stable relay key exists (`:16-22`, `:271-274`).
- `supported_extensions` always includes `nip-er`, `nip-ar`, `nip-cl`, `buzz-search-sort`, `buzz-search-from`, `buzz-unlisted-channels`, `buzz-admin-adds`, `buzz-solo-member-role`, `buzz-dm-agents`; `buzz-gif` conditional (`:276-302`).
- `self`, the relay's event-signing pubkey, is optional and omitted without a stable key (`:94-96`, test `:794`).
- `limitation.auth_required` and `restricted_writes` are always true (`:178-197`); `max_limit` is advertised.
- `federated_identity` is present only when NIP-FI is advertised (`:313-320`).

**Auth and admission.**
- `["AUTH", <challenge>]` is sent immediately on connect (`ARCHITECTURE.md:237`).
- REQ before auth: `CLOSED` with `auth-required: authenticate before subscribing` (`crates/buzz-relay/src/handlers/req.rs:113`).
- Non-member with membership enforced: AUTH fails with `restricted: not a relay member` (`handlers/auth.rs:349`).
- Channel refusals: `restricted: not a channel member`, `restricted: only members can post in this channel` (`handlers/ingest.rs:984-985`).
- The generic `auth-required: verification failed` covers an allowlist refusal, a relay-tag mismatch and a bad signature alike (`NOSTR.md:88-103`; `crates/buzz-auth/src/nip42.rs:68-75`; `handlers/auth.rs:731`, `:1084`). A client cannot tell them apart.
- The AUTH `relay` tag must equal `<ws|wss from the operator's config>://<Host header, incl. port>` with an empty path; only a trailing slash and `localhost`/`::1` → `127.0.0.1` are normalized (`crates/buzz-relay/src/api/bridge.rs:703-712`; `crates/buzz-auth/src/nip42.rs:19-33`). A relay URL with a path can never authenticate.
- **The AUTH outcome is terminal per connection.** After a failure every later AUTH on that socket gets `auth-required: authentication already failed`; after a success, `auth-required: already authenticated` (`handlers/auth.rs:529-556`).
- NIP-FI communities deny with `["NOTICE","restricted: authorization denied"]` (`crates/buzz-relay/src/nip_fi_session.rs:156`); NIP-FI needs an issuer-signed identity assertion (`docs/nips/NIP-FI.md:15-27`), which Groundhog cannot supply.

**Relay membership.**
- Roster is relay-signed, NIP-70-protected kind 13534 with `["member", <pubkey>, <role>]` tags; roles `owner`/`admin`/`member`; it is a replacement snapshot, not a merge of 8000/8001 deltas (`NOSTR.md:627-649`; `buzz-app/src/features/communities/roster.ts:1-30`).
- Buzz defines 13534, 8000, 8001 and 28936 (`crates/buzz-core/src/kind.rs:480-486`) but **no NIP-43 join request (28934) or invite (28935)**. Admin changes use kinds 9030–9033.
- Joining is HTTP: `POST /api/invites/claim`, exempt from the membership gate (`crates/buzz-relay/src/router.rs:124`, `:562`), authenticated with a host-bound, replay-checked NIP-98 event over the request body (`crates/buzz-relay/src/api/invites/claim_auth.rs:36-47`). Body is `{code, policy_receipt?}` (`api/invites.rs:140-145`); success statuses are `joined` and `already_member` (`:635-643`). Invite links are `https://<host>/invite/v2.<opaque-token>` (`router.rs:149`, `:760`). 
- Join policy is relay-wide. `GET /api/join-policy` returns `{"policy":{terms_markdown, privacy_markdown, age_attestation_required, version}}`, or `{}` when none is configured (`api/invites.rs:161-173`; `router.rs:547`). `POST /api/invites/accept-policy` is an **unsigned** JSON POST (no NIP-98 principal yet) taking `{code, policy_version, age_confirmed}` and returning `{"receipt": …}`, which the claim then carries as `policy_receipt` (`api/invites.rs:148-158`; `router.rs:126`, `:559`). `GET /api/join-policy/{terms,privacy}` serve HTML pages (`router.rs:551-555`).

**Channels (NIP-29 + NIP-CL).**
- Channel id is a UUID: `h` on events, `d` on 39000–39002.
- Types (`t`): `stream`, `forum`, `dm`, `workflow`, `system`. Flags: `public`/`private`, `restricted`, `closed`, `hidden` (DMs and private system channels), `unlisted`, `admin_adds`, `auto_join`; `join_role` `member`/`guest`; channel roles guest/member/bot/admin/owner (`NOSTR.md:47-78`, `:105-315`).
- 39000 always carries `d`, `name`, `t`, `P`, `created_at`, `join_role`; 39001 owners/admins; 39002 all members. **39003 is never emitted** (`NOSTR.md:85`).
- A historical `{"kinds":[39000]}` lists visible channels; **a live unnamed 39000 subscription does not receive new or changed channels**, while a `#d`-named one does (`NOSTR.md:392-396`). Unlisted open channels appear only when named.
- Own memberships: 39002 with `#p:[me]`, plus relay-signed 44100 (added) / 44101 (removed), which must be queried with `#p:[me]` and, for all types, `#t:[stream,forum,dm,workflow,system]` (`NOSTR.md:398-424`; `docs/nips/NIP-CL.md:215-252`).
- Join 9021 works on open channels without `admin_adds`; private channels reject. 9009 is accepted but a no-op. 9002 is a partial update. 9007 requires `h` and `name`. 9000 is forbidden in DMs. Archived channels are readable but refuse writes.

**Messages.**
- Kind 9 with `h`; the SDK also adds `["ms", <millis>]` and optionally `["broadcast","1"]`, p-tag mentions (max 50), `imeta` and NIP-30 `emoji` tags; content ≤ 64 KiB (`crates/buzz-sdk/src/builders.rs:263-290`).
- Threads are kind 9 with NIP-10 markers: direct reply `["e", root, "", "reply"]`; nested reply `["e", root, "", "root"]` + `["e", parent, "", "reply"]` (`builders.rs:179-191`; `crates/buzz-sdk/src/lib.rs:30-37`). Unknown parents are rejected. Kinds 11/12 are not used.
- Kind 40002 is agent output: content is a JSON object whose string `content` field is the readable text; buzz-app falls back to "Agent message" (`buzz-app/src/app/shell/useSearchMessages.ts:52-73`). The SDK has no 40002 builder for ordinary clients.
- Kind 40003 edit: tags `h`, `e` (target), then only `imeta` and `emoji`; its content is the full replacement text, ≤ 64 KiB (`builders.rs:467-490`). Editable targets are the five kinds 9, 40002, 40008, 45001, 45003 (`crates/buzz-core/src/media.rs:7`). Only the target's author, or the owning human of an agent author, is honoured; the live edit with greatest `(created_at, id)` wins; the edit's `imeta` set replaces the original's entirely, and an empty set is authoritative. An authenticated `POST /query` with `effective_edit:1`, `consistency:"strong"` returns `{effective_edit:1, original, edit}` (`docs/effective-message-edits.md:1-35`).
- Reactions kind 7: channel derived from the `e` target, so a signed reaction may carry no `h`; live delivery needs `#h` on the filter. Deletions kind 5 are self-authored; 9005 is the admin tombstone.
- Kind 40099 system messages, 40008 diff messages, forum 45001/45003, pins 40010/40011 → 30623: not in scope beyond not breaking on them.
- Kinds 39005 (thread summary) and 39006/39007 (window bounds) are relay-signed overlays returned by HTTP queries, not WebSocket history events (`docs/bridge-channel-window.md`, `docs/nips/NIP-CW.md`).
- Channel roles, community (roster) roles and DM visibility are three separate things; none implies another.

**DMs.**
- A DM is a `dm`-type channel whose 39000 carries `hidden`; at most 9 people including the caller, agents not counted (`crates/buzz-relay/src/handlers/command_executor.rs:578-600`).
- Open/create: kind 41010, empty content, one `p` per other participant, optional `["history","include"]` (`builders.rs:2076-2086`). Relay answers `OK true` with `response:{"channel_id":"<uuid>","created":<bool>}`; a resent identical event gives `duplicate: already processed`; reopening unhides the DM (`command_executor.rs:605-682`). The relay assigns the channel id from the participant set.
- Messages inside a DM are plain kind 9 with `h`: relay-readable, not end-to-end encrypted. buzz-app opens DMs with 41010 (`buzz-app/src-tauri/src/relay/channel_writes.rs:313-337`).
- 41011 adds members. 41012 hides: empty content with one `h` tag naming the DM (`crates/buzz-cli/src/commands/dms.rs:121`); the SDK has no builder for it. Kind 30622 is the relay-signed per-viewer hide snapshot: `d` = `p` = viewer pubkey, one `h` per hidden DM, read with `kinds:[30622], #p:[me], limit:1`; hiding is not leaving (`docs/nips/NIP-DV.md:23`, `:70-81`, `:107`).
- NIP-17 kind 1059 is separately accepted community-globally; kind 10050 is deferred (`NOSTR.md:74`, `:86`).
- Kind 41011 adds one person or agent: empty content, `h` = DM UUID, one `p`, optional `["history", "include"|"ask"|"agents"]` (`crates/buzz-sdk/src/builders.rs:2107-2137`). It is answered like 41010 with `response:{"channel_id","created"}`: adding a person can move the conversation to a **different** DM, since a DM's identity is its set of people. With `ask`, a person joining a DM of two or more people is refused with exactly `needs-choice: history` and nothing changes; with `agents`, anyone who is not an agent is refused with `invalid: only agents join this DM in place`.

**Channel creation and administration.**
- Create: kind 9007 with a client-chosen UUID `h` and `name` (canonicalized), optional `visibility` (`open`/`private`), `channel_type`, `about`, `ttl`, `["unlisted","true"]`, `["admin_adds","true"]` (`builders.rs:1066-1100`). A listed channel whose name another listed channel has is refused with `invalid: an open channel named "<name>" already exists` (`NOSTR.md:51`). `unlisted` and `admin_adds` are honoured only when NIP-11 advertises `buzz-unlisted-channels` / `buzz-admin-adds`.
- Update: kind 9002 as a partial patch of `name`, `about`, `visibility`, `ttl` (empty clears), `join_role`, `unlisted`, `admin_adds`, `auto_join` (relay owner/admin, open unarchived stream only), plus `topic`/`purpose` for any non-guest member; archive and unarchive are 9002 `["archived","true"|"false"]` (`builders.rs:936-1042`, `:1109-1125`). A private channel that has, or had, other members cannot be made open (`NOSTR.md:54`).
- Channel members: 9000 adds up to 100 people, role as the `p` tag's third element, with a `members: {added, updated, already_member, rejected}` JSON in the OK message when several are named; 9001 removes; 9008 deletes the channel (owner only) (`NOSTR.md:52-57`).

**Community administration.**
- Owner/admin-signed WebSocket events: 9030 add member, 9031 remove, 9032 change role (`p` plus `role` = `member`|`admin`), 9033 workspace icon (`["icon", <https or data:image URL>]`, empty clears). Each republishes the 13534 roster (`NOSTR.md:591-630`).
- Invites over NIP-98 HTTP: `POST /api/invites` mints (`ttl_secs`, `max_uses`, `never_expires` + `confirm_never_expires`), `GET /api/invites` lists (owner/admin), `POST /api/invites/revoke` revokes (admin or creator) (`crates/buzz-relay/src/router.rs:541-546`; `api/invites.rs:72-93`).
- Moderation is a separate surface: 9040–9044 ban, unban, timeout, untimeout, resolve report (`crates/buzz-core/src/kind.rs:440-452`).

**Forum channels.** Channel type `forum`. Kind 45001 is a post (thread root: `h`, mentions, `imeta`), 45003 a comment carrying the same NIP-10 thread tags as kind-9 replies, 45002 a vote with content `+` or `-` and `h` + `e` (`builders.rs:331-362`, `:547-562`). Posts and comments are edit-governed and searchable like kind 9.

**Workflow channels.** Channel type `workflow`. Workflow output is relay-signed kind 9 marked `["buzz:workflow","true"]`, whose first `p` tag `["p", <owner>, "", "owner"]` is attribution rather than a mention, with `buzz:workflow-owner` and optional `buzz:workflow-mention` tags (`NOSTR.md:426-470`). Run events are 46001–46007 (triggered, step started/completed/failed, completed, failed, cancelled) and 46010–46012 (approval requested/granted/denied). Client commands: 46020 trigger, 46030 grant and 46031 deny, the last two addressed by a `d` tag holding the SHA-256 of the approval token, with an optional note as content (`kind.rs:671-697`; `builders.rs:2033-2060`). Definitions are kind 30620.

**Read state.** Two mechanisms that never synchronize with each other (`docs/buzz-v1-read-state.md:1-24`):
- `buzz_v1`, an HTTP accessory API advertised in NIP-11 only when the operator enables it (off by default), and the one buzz-app uses. Every request is NIP-98-signed. `GET /buzz/v1/me/sidebar` pages joined channels with `unread`, `mentions`, `read_through_id`, `latest_id` and up to 25 unread threads each; `POST /buzz/v1/me/read-state` takes 1–100 `mark_through` intents (channel, or channel + `root_id`) and returns per-intent `applied`/`blocked`/`invalid` outcomes plus updated rows (`:49-150`). Channel and thread positions are independent. Absence of the capability means read state is unavailable, not that everything is read.
- NIP-RS, NIP-44-encrypted kind 30078 events with `d` = `read-state:<slot-id>`; always served, but context ids are client-family-specific (`docs/nips/NIP-RS.md:9-60`).

**Media.** `PUT /media/upload` (BUD-02) and `GET`/`HEAD /media/{sha256}.{ext}` (BUD-01); 50 MB cap; upload needs kind 24242 and reads need 24242 `t=get`; private-channel reads are access-checked (`NOSTR.md:71`; `ARCHITECTURE.md:750-765`; `docs/operator-private-media.md`; `handlers/media_access.rs:102`).

**Presence, typing, search.**
- Presence kind 20001: the relay accepts any status string up to 128 chars and `offline` clears (`NOSTR.md:66`); the SDK sends `online`/`away`/`offline` plus a `["status", …]` tag (`builders.rs:2143-2155`). Server TTL is 180 s, i.e. three one-minute heartbeats (`crates/buzz-pubsub/src/presence.rs:16`, `:178-180`). Live presence fan-out is node-local, unlike typing (`NOSTR.md:66-68`).
- Kind 40902, the relay-signed bulk presence snapshot, is **not delivered over WebSocket**. It is synthesized only by authenticated HTTP `POST /query` when every filter is a single kind `[20001]` or `[40902]` with `authors`; an empty result is an authoritative "all offline" and a backend failure is an error (`crates/buzz-relay/src/api/bridge.rs:3217-3245`).
- Typing kind 20002: empty content, `h` required, optional root/reply `e` (`handlers/event.rs:1307-1335`).
- Search: one-shot NIP-50 REQ scoped by `#h`, relevance-ordered, then EOSE (`NOSTR.md:72`). buzz-app searches kinds `[9, 40002, 40008]` (`useSearchMessages.ts:66`).

### 4.2 Groundhog today

- **Account and trust boundary.** `GhAppServices` (`src/app/gh-app-services.{h,c}`) and `src/app/gh-app-outbox.c` (`:176` NIP-29, `:246` MLS) assemble services over the active account's SQLCipher store. `GhNip29Service` is a GTK-free `GListModel` of `GhNip29Room`, owns its scopes and outbox, and borrows the store and conversation model. Room identity is `(normalized relay URL, group id)`; the conversation key is `relay_url + "\x1f" + group_id` (`src/nip29/gh-nip29-service.h:14-20`). `GhNip29Group` validates relay-signed snapshots against the key pinned from NIP-11 `self` and holds them until it is known (`room_set_relay_key`, `room_admit_snapshot`, `on_relay_key`, `relay_ensure_key` at `gh-nip29-service.c:566`, `:595`, `:1023`, `:1076`). `GhNip29Metadata` already has `is_hidden` (`src/nip29/gh-nip29-group.h:127`); what is missing is a Buzz presentation of it.
- **Receive and restore.** One live REQ per relay: 39000–39003 by `#d`; kinds 9–12 by `#h` with `since = max(cursor − 600, 1)`; 5 and 7 by `#h`; 9005 by `#h`; 9000/9001 by `#h` + `#p` (`relay_filters`, `gh-nip29-service.c:842-936`). Complete EOSE governs cursor advancement (notice handling at `:1323-1358`); paging is 500 × 16 pages (`GH_NIP29_SERVICE_MAX_PAGES`, `gh-nip29-service.h:148`). `room_admit_message` builds a `GhMessage` with `gh_message_new_from_nip29_event` (`src/app/gh-message.c:639`) and admits it through `gh_conversation_store_admit()` (`gh-nip29-service.c:1151-1171`). A relay is limited to 16 subscribed groups (`GH_NIP29_SERVICE_MAX_GROUPS_PER_RELAY`, `gh-nip29-service.h:141`). `GhMessage` exposes a reply reference (`gh_message_get_reply_to_id`, `src/app/gh-message.h:128`) filled by `read_reply_id` from the marked `reply` `e` tag, else the first `q`, else the last unmarked `e`, lowercase hex only (`src/app/gh-message.c:603-637`), and persisted as `messages.reply_to`. It mixes replies and quotes; it is not a thread relation.
- **Writes and authentication.** `GhNip29Template` builds unsigned events; `GhNip29Outbox` commits before signing and seals to exactly one relay target; `GhRelayPublish` handles `OK`, retries and lazy NIP-42 with outcomes ACCEPTED/REJECTED/AUTH_REQUIRED/CONNECTION_FAILED/CANCELLED/BLOCKED_BY_LOCAL_POLICY (`src/relay/gh-relay-publish.h:73-80`, result struct `:104`). `GhRelayScope` delivers EVENT/EOSE/CLOSED/AUTH/OK notices and can write on its connection (`src/relay/gh-relay-scope.h:116-137`, `:241`). Group scopes use `GH_AUTH_PURPOSE_GROUP`, one of eleven purposes in `src/app/gh-auth-policy.c:22-33`. Neither a suppressed AUTH `OK` nor the policy's signer-approved state is evidence that the relay admitted the account.
- **HTTP and media.** `src/net/gh-nip11.{h,c}` fetches one bounded document through `GhNetHttp` and returns only `self` (`gh-nip11.h:58-69`). `GhBlossomClient` takes its servers from the account, builds `<server>/upload` and `<server>/<sha256>[.<ext>]`, and passes only ciphertext (public issue uploads aside), capped at 25 MiB (`src/media/gh-blossom-client.h:12-21`, `:62`; `.c:518-519`, `:594`). It supports explicit server lists for some uploads, but its account consent, path construction, public-issue upload and unauthenticated download are the wrong contract for private Buzz attachments. `GhNetHttp` already provides network-mode and Tor handling, non-redirecting authenticated requests and connection-time public-address checks. `nips/bud02` already implements upload/get auth events and header encoding; `nips/nip98` exists.
- **UI and persistence.** The sidebar is a flat list with "Pinned"/"Recent" sections over a `GtkSortListModel` (`src/ui/gh-conversation-list.c:155-207`, `:778-787`); sidebar and content templates (`data/ui/gh-sidebar-page.blp`, `gh-content-page.blp`, `gh-window.blp`) are bound from `src/app/gh-shell.c` and `src/app/gh-window.c`. `GhConversationBackend` values `NIP17=1`, `NIP29=2`, `MLS=3` are persisted (`src/app/gh-conversation.h:12-17`). The message row renders safe Markdown (`gn_markdown_parse()` + `gh_link_policy_format_markdown()`); the composer owns text, drafts, attachments and mention candidates (`src/ui/gh-composer.h:189-193`). Schema is at v15 (`GH_STORE_SCHEMA_VERSION`, `src/store/gh-store.h:828`; migrations array asserted in `src/store/gh-store-schema.c:530`); `messages` has `body`, `raw_json`, `reply_to` and is unique per `(conversation_id, backend_msg_id)` (`gh-store-schema.c:48-62`). `reactions.reaction_msg_id` and `pending_reactions.reaction_msg_id` are globally `UNIQUE` (`:381`, `:395`); `reaction_tombstones` is already room-scoped (`:405`). `GhNetHttp` has one user-controlled local-network policy, off by default and off in Tor mode (`src/net/gh-net-http.h:55-59`), and a per-request `public_only` flag (`:150-156`); `gh_net_http_send_async` accepts GET/PUT/HEAD and reduces a non-2xx answer to a status plus `X-Reason`.
- **Not present today:** a user-added community relay, any NIP-11 capability model, edits, a thread view, typing/presence, relay-side search, `imeta` on NIP-29 messages, ephemeral-kind publishing, `nips/nip43`.
- **Tests.** `tests/nip29/nip29-relay.h` is a rule-driven in-process libsoup WebSocket + NIP-11 relay double that issues AUTH challenges, answers AUTH/EVENT with OK, serves EVENT + EOSE or CLOSED, and can hold EOSE, REQs and NIP-11 responses. CTest names include `groundhog-nip29-service`, `groundhog-nip29-group-list`, `groundhog-auth-policy`, `groundhog-blossom`, `groundhog-relay*`, `groundhog-store*`, `groundhog-privacy-*`, `groundhog-blueprint`, `groundhog-packaging-version` (`TestInventory.cmake:270-273`, `:423-425`).

### 4.3 Prior art and house rules

- `docs/plans/groundhog-gnome-messaging-2026-09-25.md` §3/§6: protocol-specific services stay separate; never collapse groups by `h`; relay-signed state trusted only after relay-key validation; membership needs relay-backed evidence; REQ/EOSE history with an explicit catch-up/live boundary; durable state in the encrypted store behind migrations.
- `docs/plans/groundhog-cordn-support-2026-11-11.md` §6.1, §6.7, §6.8, §9.1: codec/core → service/persistence → UI adapter → widgets, each layer tested.
- `AGENTS.md`: event-driven relay behaviour, handle `OK false`/`CLOSED`/`AUTH`, NIP-11 capability probing, dedupe by event id, protocol review before merging relay changes, the Banned Relays rule (applies to fixtures, examples and relay suggestions too), SemVer decision per component, Groundhog leaks fixed not suppressed, Beads for tracking.
- Related open beads: `nostrc-92fp` (group relay-state banner), `nostrc-i1sk` (per-relay role policy), `nostrc-avj7` (`nostr:` group links), `nostrc-2lpm` (group drafts), `nostrc-ficd` (9005 for admins), `nostrc-4cg9` (refused-group metadata read), `nostrc-q1974` (P1 baseline NIP-29 history-resume failure on Linux). No Buzz work exists (`bd search buzz` is empty).

## 5. Design

### 5.1 Boundaries and protocol contracts

Use a **Buzz-specific service with a managed-relay extension to NIP-29**. The Buzz layer supplies discovery and policy; the group layer still owns joined rooms, durable messages and writes; the transport stays protocol-neutral.

- Buzz wire constants and codecs live in `src/buzz/gh-buzz-wire.{h,c}`; standard kinds come from `libnostr/include/nostr-kinds.h`.
- Do not add `nips/nip43`, change libnostr's classification of kinds ≥ 40000, or create a new public shared-library API for this one consumer.

*Rejected alternative:* a fourth `GhConversationBackend` or a generic community/group service. It would rebuild the conversation tables, duplicate history, read-state and outbox semantics, and contradict the messaging plan's rule against a protocol-erasing group service.

**Source-validation gates.** Before implementing each wire slice, record the checked Buzz revision and add contract fixtures taken from the corresponding relay handler, SDK or client. These are checks with a fixed fallback, not choices left to the implementer.

| Contract | What to check, and the decision if it cannot be established |
|---|---|
| AUTH URL and membership refusal | Established (§4.1): the `relay` tag is the bare origin with the operator-configured scheme. Send the URL Groundhog connected to; never retry identity against an alternate origin or scheme, or relax signed-event validation. Freeze fixtures for root slash, custom port and a scheme-mismatched proxy. Capture the non-member reason (`restricted: not a relay member`) separately from the generic verification failure, signer refusal and NIP-FI denial. |
| Invite policy | Established (§4.1): `GET /api/join-policy`, unsigned `POST /api/invites/accept-policy`, receipt passed to the claim. Freeze the three envelopes and the `api_error` codes (e.g. `join_policy_not_configured`) as fixtures. If the policy envelope is unrecognized, stop before claim and say this community's policy cannot be accepted in this client. Never bypass or auto-accept. |
| Kind 40002 | Take positive and negative fixtures from ingest validation and the current client renderer, and freeze the schema in codec tests. Established so far: JSON object with a string `content`. Minimum rendering: visible text and supported links in order, plus supported `imeta` attachments, no HTML execution, no automatic network fetch. Anything else renders as "Unsupported rich message" with the signed original retained. |
| Threads | Established: direct reply `["e", root, "", "reply"]`; nested `root` + `reply` markers. Still pin one-level and nested fixtures from ingest and a real client, and confirm the `broadcast` tag contract. Never infer a thread from `q` or send kinds 11/12. |
| Forum | Pin 45001/45002/45003 fixtures from ingest: required tags, whether a vote can be changed or withdrawn, and how the relay rejects kind 9 in a forum channel. If vote replacement cannot be established, show tallies read-only. |
| Workflow | Pin 46010 (approver identity, token-hash tag), 46030/46031 acceptance rules, and which definitions a member may trigger with 46020. If approvals cannot be pinned, render requests read-only; if triggering cannot, omit "Run Workflow". |
| Admin and invites | Pin the OK messages of 9030–9033, the `members:` result of 9000, and the mint/list/revoke envelopes and error codes. Unknown error bodies are never shown verbatim. |
| Read state | Pin the `buzz_v1` descriptor, sidebar row and intent outcome shapes, and the NIP-98 URL rule (exact externally addressed URL including the encoded query). Unknown response fields make the response unusable; never treat that as "read". |
| Media and ephemeral state | Check upload descriptor fields, GET auth hash/server binding and limits, and the typing tag shape and cadence used by a real client. Established: presence TTL 180 s, and 40902 only through `POST /query`. If a required field or live-delivery path cannot be established against a real relay, block that slice; do not ship a simulated contract. |

### 5.2 Workspace lifecycle, trust and admission

**Types and ownership.** Add `GhBuzzService` and `GhBuzzWorkspace` as final GObjects.

- `GhAppServices` owns one service for the active account, creates it alongside `GhNip29Service` and disposes it first. It borrows the account store, account controller and group service, and holds references to its HTTP client and list models.
- The service exposes a read-only `GListModel` of Workspaces. Each Workspace exposes read-only `relay-url`, `display-name`, `state`, `detail`, `discovery-incomplete`, `roster-available`, and read-only channel, DM and roster models.
- Channel item (final GObject): UUID, display name, type (`stream`, `forum`, `dm`, `workflow`, `system`, `unknown`), metadata flags, membership projection, nullable `GhNip29Room`.
- Member item (final GObject): pubkey, role (`owner`, `admin`, `member`), optional workspace-local display name, current presence.
- Model changes signal `items-changed`; status and row changes notify properties after state is committed. The UI gets no mutable model and no raw socket.

**Service interface.**
- Synchronous, fallible: `add_workspace(relay_url, error) → workspace`, `lookup_workspace(relay_url) → workspace?`, `remove_workspace(workspace, error) → bool`. Returned references are full. `add_workspace` inserts an idempotent pending record and starts the asynchronous probe.
- Cancellable async/finish pairs on the Workspace: `claim`, `open_dm`, `search`, `load_thread`, `refresh_channels`. Results are caller-owned.
- `join_channel` returns the existing `GhNip29Op` or an error; it never creates membership optimistically.
- GTK supplies ids from the selected Workspace, never an independent publish destination.

**States.** `PROBING`, `CONNECTING`, `INVITE_REQUIRED`, `CLAIMING`, `READY`, `OFFLINE`, `AUTH_REFUSED`, `ACCESS_REMOVED`, `UNSUPPORTED`, `ERROR`.
- `READY` requires a successful authenticated access probe, not a signed AUTH event or an HTTP claim response. An accepted discovery EOSE proves read access even without a roster; an absent roster is not proof of removal.
- A verified current live roster that omits a previously listed account suspends access and triggers one fresh admission probe; an explicit non-member AUTH refusal confirms removal.
- Initial non-member refusal shows `INVITE_REQUIRED`. `AUTH_REFUSED` covers every generic verification failure (allowlist, relay-URL or scheme mismatch, signature); its wording is "This relay refused this account's sign-in" and never suggests a cause the relay did not state. Signer refusal stays distinct from both.
- Because AUTH is terminal per connection, every re-admission (after a claim, a regained membership, a signer approval following a refusal, or a key epoch reset) **closes and reopens the Workspace URL's connection, with every scope on it, before the admission probe**.
- NIP-FI, detected from the document or a known denial, is `UNSUPPORTED`; no attempt to synthesize a federated assertion.

**URL handling.**
- Normalize with `gh_nip29_normalize_relay_url()` (`src/nip29/gh-nip29-group.h:31`). User-entered `https://` maps to `wss://`; an invite URL maps to the same origin's relay root, or to the already selected same-origin endpoint.
- Confirm account and destination before the first identified operation. A pasted link is never fetched as a page.
- Accept the `v2.` token as opaque; reject query, fragment, userinfo and origin mismatch; never store or log the link, code, receipt or auth header.
- Derive HTTP API paths at the relay origin, not by appending to the WebSocket path. Preserve host and effective port; never alias Workspaces by relay key.
- Reject a Workspace URL with a non-root path at add time: AUTH can never succeed there.
- A TLS-terminating proxy whose operator config says `ws://` refuses every `wss://` client; Groundhog reports `AUTH_REFUSED` and does not retry with another scheme.

**NIP-11.** Add `GhNip11Document` and `gh_nip11_fetch_document_async/finish`: an immutable owned result with optional `self`, `name`, `software`, `icon`, supported NIPs and extensions, `auth_required`, `restricted_writes`, `max_limit`, NIP-FI descriptor presence, and the optional `buzz_v1` read-state descriptor. Existing key-only parse/fetch signatures and errors stay, routed through the shared parser.
- Admission requires: the exact Buzz software identifier after trailing-slash normalization, **or** `nip-cl` plus a known `buzz-*` extension; NIPs 29, 42 and 43; a valid `self`; no incompatible federation requirement. Name and admin `pubkey` are never evidence.
- A missing `self` is `UNSUPPORTED`; there is no alternate trust source in scope.
- A changed key from a fresh, successfully fetched document resets the pinned snapshot epoch: stop scopes and writes, discard old authority projections, rebuild from fresh evidence. A mismatched event signer alone never rotates it.

**Auth purpose.** Add `GH_AUTH_PURPOSE_BUZZ_WORKSPACE`, mapped to account AUTH like `GROUP` (`src/app/gh-auth-policy.c:28`). What differs is provenance and reach: a destination is eligible only if it is a `buzz_workspaces` record the user explicitly added and confirmed; the purpose also authorizes that Workspace's HTTP signing (NIP-98 claim and `/query`, kind 24242 media), which `GROUP` never does; and privacy checks and diagnostics name it separately. Generic NIP-29 keeps `GROUP`.

**Network policy.** A Workspace is a user-chosen destination, so it honours the existing local-network setting (`gh_net_http_allows_local_network`): with it off, or in Tor mode, loopback and private addresses are refused; with it on, they are allowed. The same rule applies to WebSocket, NIP-11, claim, `/query` and media. Requests are non-redirecting, and URLs taken from relay data (descriptor and `imeta` URLs) stay same-origin. Existing network mode and deny policy apply on every path. No fallback to public relays or direct network in Tor mode. Tests reach the loopback double through the test seam or the setting, never a production exception.

**AUTH refusal evidence.**
- Add a distinct `GhRelayScope` notice for a **matched terminal AUTH refusal** carrying the uncomposed relay detail. Neither the challenge response nor an arbitrary `OK` is membership evidence. Existing `CLOSED` delivery stays compatible.
- If the managed outbox needs it, add a nullable raw AUTH-refusal detail to `GhRelayPublishResult` (borrowed during the callback); outcome and existing `message` behaviour are preserved. Callers must not infer membership by parsing the composed diagnostic.
- Only the **first** refusal reason on a connection is evidence. `authentication already failed` and `already authenticated` are classified as non-evidence, including when they come back from `GhRelayPublish`'s lazy AUTH on a reused socket.
- Refusal handling is idempotent even when accompanied by `CLOSED`. Services do not call low-level AUTH-mode setters. `gh-relay-auth.c`'s event binding and lazy signing policy are unchanged.

**Join policy.** Before a claim, `GET /api/join-policy`. If a policy is present, render `terms_markdown` and `privacy_markdown` in-app through the existing safe Markdown path (the `/api/join-policy/terms` pages are not fetched), ask for age confirmation only when `age_attestation_required` is set, then send the **unsigned** `POST /api/invites/accept-policy` with `{code, policy_version, age_confirmed}` and keep the returned receipt in memory for the claim. No account signature is attached to either request.

**Invite claim.** Through a Buzz HTTP adapter using `nips/nip98` and the generation's account signer.
- Kind 27235 with exact `u`, `method=POST`, and `payload` digest over the **same serialized bytes** that are sent. Verify the signed event id, signature, expected author and request binding before sending.
- A later explicit retry uses a new signature; there is no automatic POST retry.
- Extend `GhNetHttp` additively with a non-redirecting structured-response async API for bounded JSON POSTs returning `{status, body}` even for HTTP refusals; transport, policy and cancel failures remain `GError`. Existing `send`/GET behaviour is unchanged.
- Map known claim/consent codes to local UI strings; unknown bodies are never shown verbatim.
- Record the pending claim **before** remote effects. After `joined`/`already_member`, or after a timeout/restart where the claim may have committed, do a fresh authenticated read before allowing another claim.
- An interrupted sign or claim leaves the Workspace recoverable; never persist a credential or silently consume another invite use. Never auto-publish a profile, time zone or roster record.
- Removing a Workspace while a claim is on the wire cancels the HTTP request; a late `joined` result is discarded by the access-epoch fence and never recreates the record. UI copy says the invite use may already have been consumed.

### 5.3 Discovery, channel lifecycle and DMs

On admission or reconnect, install the live roster, own-membership-notice and DM-visibility scopes and reconcile history. Catalog reads use separate one-shot `GhRelayScope`s cancelled at EOSE, explicit cancellation or terminal error. Do not add a multiplexed REQ API. Where an operation needs a finite failure bound, report failure/incomplete; never use a timer to declare a successful close.

| Source | Filter and use |
|---|---|
| Channel directory | Historical 39000, pinned author, explicit `#t` for supported types including `system`. Page with existing scope paging and `min(500, max_limit)` when known. Refresh on opening the browser, explicit refresh, reconnect and confirmed directory mutations; no polling. Named `#d` lookup opens an unlisted channel by UUID. |
| Own channel membership | Historical 39002, pinned author, `#p:[me]`, explicit types. Live pinned-author 44100/44101 with `#p:[me]` and `#t:[stream,forum,dm,workflow,system]`; reconcile by channel UUID and fetch fresh named state for affected channels. |
| Workspace roster | Live 13534, pinned author, `limit:1`, no `#h`. Require valid signature and the protected snapshot shape. Deduplicate valid pubkeys; absent/unknown roles display as `member` and grant nothing locally. Replace the whole roster. Profiles are bounded same-workspace kind-0 requests by roster pubkey, on demand for visible rows; no global directory fallback. |
| Viewer hide state | Live 30622, pinned author, `#p:[me]`, `limit:1`; require singleton `p = d = me`, empty content, valid `h` UUIDs; NIP-01 replacement ordering. No snapshot at a successful EOSE means nothing hidden. An interrupted read never clears a known hide set. |
| Joined channel traffic | Named 39000/39001/39002 by `#d`, no 39003 dependency. Messages 9/40002 and scoped auxiliary events by `#h`; channel-local bounded target lookups for auxiliary events that cannot be safely associated. |

**Reconciliation rules.**
- Named snapshots use the existing `GhNip29Group` validator; directory snapshots use the same signature, key, time and replacement checks.
- Notice duplicates are idempotent; a delayed add must not resurrect a removed channel. Keep a per-channel newest-notice token; on conflict or equal-time ambiguity re-read named 39002 rather than trusting arrival order.
- Fence reads by reconciliation epoch and overlay notices received during backfill. Incomplete or failed discovery never implies absence.
- After explicit removal, suspend subscriptions and writes immediately, then revalidate. A *complete* own-membership reconciliation may drop a previously joined channel absent from the listing, after accounting for notices received during the round. The generic rule stands: absence from a partial 39002 does not prove non-membership.
- Signed membership evidence opens a room. Seeing 39000, `auto_join`, or a 41010 response does not.
- Browser rows for public channels show metadata without creating local conversations or fetching history.

**Managed NIP-29 API.** Add an internal per-relay registration on `GhNip29Service` carrying an immutable Buzz dialect descriptor and the Workspace access epoch, with operations to apply a verified relay key, adopt a channel from verified membership, and suspend/remove a managed relay or room.
- The group service owns all room mutations and repeats scope checks (normalized relay, UUID, account, generation) at its boundary. Existing signatures stay valid.
- Add read-only room getters/notifications for Buzz access and flags instead of changing `GhConversationBackend`.
- Existing local rows at that URL are attached in place, preserving conversation ids and history, only after fresh evidence. Never issue 9021 to import defaults or pre-existing memberships.
- Subscriptions: keep the generic 16-room behaviour and shard Buzz joined rooms into stable batches of at most 16 (fewer if the verified filter budget requires). Never put the whole catalog in a live group REQ. Batch changes reissue only affected scopes; EOSE and cursors stay per room; old scope epochs are rejected.
- Bound concurrent catch-up and prioritize the selected room; queued batches show as syncing, never silently dropped.

**Writes.**
- Managed rooms keep the existing join, leave, send, react and delete entry points.
- Self-join 9021 only for joinable open channels without `admin_adds`; send no generic invite code. 9022 leaves a channel; hiding a DM is not leaving.
- Read-only guest or archived channels stay readable; deny writes on explicit restrictions and let the relay decide where role evidence is unknown. A relay rejection never changes permissions or membership optimistically.
- Keep own kind-5 and same-channel authorized 9005 semantics; promise no admin action Buzz does not implement.
- Buzz rooms never enter the generic create/invite/metadata-replace screens: Buzz 9007 has different requirements, 9009 is a no-op and 9002 is a patch. Creation and administration use the Buzz-specific flows in §5.8.

**DMs.**
- Start from the Workspace roster with one to eight distinct other members, sorted for command deduplication. Do not infer human/agent from names; the picker uses a conservative total of nine keys including self. Existing larger DMs stay readable.
- Build kind 41010: empty body, one `p` per peer, no `h`, no history tag by default.
- Publish with signed, generation-fenced `GhRelayPublish`, no automatic command retry, one in-flight command per peer set.
- Parse only the matching relay's `OK true` with a bounded `response:` object, canonical `channel_id` and boolean `created`. Resolve the named channel and open only after verified `dm` metadata and own membership.
- On a lost or malformed result, or `duplicate:`, refresh own DM memberships once and reuse a **unique** verified match by active participant set; otherwise show "Couldn't confirm the conversation" with an explicit retry. Never guess a UUID or create a placeholder conversation.
- Titles come from 39002, with short keys until local profiles resolve. `GhConversation` gains no participant-set identity.
- Hide with kind 41012: empty content, exactly one `h` set to the DM UUID, published with `GhRelayPublish` like 41010 (not the durable outbox), and confirmed only through 30622. An explicit reopen may open a verified DM while its hide state is still being confirmed. Neither missing snapshots during reconnect nor message arrival order toggles the hide set locally.
- **Adding people (41011).** From the DM's info page, pick roster members not already in it. Send one 41011 per person (`h`, one `p`) with `["history","ask"]`, through `GhRelayPublish` like 41010.
  - On `needs-choice: history`, ask whether the newcomer should see the existing history, then resend with `include` (joins in place, sees history) or untagged (a DM of the grown set is found or created, no history). Never choose for the user.
  - Parse the correlated `response:` object. If `channel_id` differs from the current DM, the conversation moved: verify the named channel's `dm` metadata and membership, open it, and leave the original in place.
  - The nine-person cap, relay refusals and lost responses are handled as for 41010. Adding agents in place (`history: agents`, gated on `buzz-dm-agents`) is offered only when the roster entry is known to be an agent; otherwise the relay decides.
- Out of this release: NIP-17 gift wraps on Buzz hosts.

### 5.4 Message admission, edits, threads and search

**Originals and auxiliary events.**
- Add a Buzz-specific construction/restore path for `GhMessage` that reuses the NIP-29 envelope validator but allows exactly kinds 9 and 40002 in managed rooms, plus 45001/45003 in `forum` rooms (§5.9) and the workflow run kinds in `workflow` rooms (§5.10). The generic constructor is not loosened.
- Original id, raw signed JSON, timestamp, author, sequence and provenance stay immutable. Effective text and attachments are a separate projection with read-only `edited`, `effective-body` and an attachment-change notification. Display text, previews, copy and visibility filtering update coherently, without a new unread message or notification.
- Reactions and deletions reuse the room paths. For tagless reactions/deletes, bind the signed target to an original or auxiliary event in that Workspace before mutating anything; a transport filter hit is not a signed room association. Reject conflicting scope tags.
- For unknown targets keep bounded pending evidence or resolve by a typed room-scoped read; never dispatch by global event id alone.
- Dedup scope. Messages are already unique per conversation, and `seen` is not used by the NIP-29 path, so originals, edits and their tombstones are room-scoped. Buzz reactions reuse the existing `reactions`/`pending_reactions`/`reaction_tombstones` machinery; `buzz_event_tombstones` covers only original and edit deletions, so kind 5 has one authority per target type.
- Known limitation, shared with generic NIP-29 today: `reactions.reaction_msg_id` is globally unique, so an identical signed reaction replayed into a second relay is recorded once. This release does not rebuild those tables; v16 stays additive.

**Edit fold.**
1. For 40003, the content is the full replacement body (≤ 64 KiB; whether empty content is valid is pinned by fixture). Normalize the first valid 64-hex `e` target to lowercase. Require same relay and channel, a live supported original, a valid signature and author match. For a different signer accept only verified Buzz agent-owner provenance attributable to that target, or confirmation of that exact edit by the strong effective-edit lookup; never a display profile or arbitrary owner tag. Unsupported target kinds are not editable.
2. Store validated candidates and author/room-bound deletion evidence, deduplicated by scoped id. The winner is the greatest `(created_at, id)` among eligible, non-deleted candidates; if the winner is deleted, recompute from the rest or the original. Original deletion removes the projection and blocks replay from restoring it. Buffer edit-before-original and delete-before-edit within the §5.7 bounds; on exhaustion mark the room's auxiliary state incomplete and recover on target load through effective lookup. An invalid event or a storage failure never advances a cursor past an uncommitted change.
3. The winner's `imeta` tags are the replacement set exactly, including *zero*. Never fall back to an earlier attachment-bearing edit. Body, attachments and visibility commit in one store transaction, then loaded rows are notified. Reloads and older-history requests use the same projection.

**Edit send.** Explicit, and limited to the account's own supported messages.
- Before signing, issue the exact five-kind same-channel `POST /query` filter from `docs/effective-message-edits.md` with `effective_edit:1`, `consistency:"strong"`. Verify the versioned envelope, both signed events, original id, channel, target kind and edit target.
- Copy the effective `imeta` verbatim unless the user explicitly removes attachments.
- If the observed head changed since editing began, keep the draft and show the new text/attachments for review; never overwrite silently. Timestamp after the observed head; refuse while that is more than 60 s ahead of local time. There is no compare-and-swap guarantee.
- An older relay's plain array, an inaccessible target or a failed lookup aborts before signing.
- Publish 40003 through the durable group outbox without an extra chat row. Apply from the verified echo or a fresh lookup after acceptance, never from the pending local edit. Refused edits stay as retryable user work; an ambiguous outcome is reconciled before any retry.
- Editing a 40002 is enabled only for a representation that can be edited without losing unsupported content. Groundhog sends kind 9, never 40002.

**Threads.**
- Add a Buzz-only parent/root projection, separate from `gh_message_get_reply_to_id()`, with a room-local parent index. The Buzz codec derives it from the signed tags (`root`/`reply` markers, case-normalized) and stores it in its own column (§5.7); `reply_to` keeps its generic reply-or-quote meaning. A `q` tag never makes a thread reply.
- In managed rooms the generic reply label is suppressed where it would only repeat the thread relation (a direct reply to the root shown in that root's thread pane); it stays for quotes and for nested replies to a non-root parent. Replies live in the same conversation; the top-level view excludes ordinary thread replies and a thread pane shows the root and known descendants. A broadcast reply appears at top level only when the verified wire contract marks it.
- The main timeline pages through the existing raw REQ history path; a raw page with no top-level rows is not an empty channel.
- Load roots by same-channel id and descendants through bounded `#e` queries; breadth-first expansion of parent-only links uses a visited set and one EOSE-delimited batch at a time.
- A missing or deleted root keeps a non-interactive placeholder and shows available replies without reparenting or looping. Report partial threads when paging cannot close the gap.
- Send through `gh_nip29_service_send_with_tags()` (`gh-nip29-service.h:342`) with canonical NIP-10 tags and a verified parent in that room.
- Do not advertise exact global reply counts or implement the NIP-CW HTTP window.

**Search.**
- Channel-only NIP-50 for accessible channels, enabled when NIP 50 is advertised. Submitted explicitly, not per keystroke.
- One generation-fenced one-shot scope with `nostr_filter_set_search()` (`libnostr/include/nostr-filter.h:256`), kinds `[9, 40002]` (`[45001, 45003]` in a forum channel), `#h:[uuid]`, limit `min(50, max_limit)`, no paging. Preserve relay relevance order, dedupe first-seen, stop at EOSE.
- Results never enter the conversation store or move read state or cursors. `CLOSED`/disconnect is an error, never a partial result presented as complete.
- Cancel on replacement, channel/account change or closing search. Activating a hit uses a same-room id lookup/history jump; show unavailable if removed.
- Label it relay-side: indexed text can lag edits. Diff messages (40008), which Buzz also indexes, are deliberately excluded from Groundhog results.

### 5.5 Media, presence and typing

**Media.** Add `GhBuzzMedia`, private to the per-account Buzz service, over `GhNetHttp` and the `nips/bud02` codec. `GhBlossomClient` and the NIP-17/MLS transfer policies are unchanged.

*Rejected alternative:* extending `GhBlossomClient`. Its account-server consent, ciphertext default, path construction and unauthenticated download are a different contract; bending it risks plaintext going to an account server or auth leaking off-origin.

- Cancellable pairs: `upload(workspace, room, approved bytes, media type) → descriptor` and `download(workspace, room, message id, attachment index) → verified bytes`. Downloads take a message reference, never a free-form URL. The descriptor holds canonical URL, lowercase SHA-256, byte size, MIME hint and optional safe filename/dimensions, plus the verified wire `imeta` fields needed for interoperability.
- **HTTP API.** Transfers use the existing `gh_net_http_send_async` (PUT/GET/HEAD, status plus `X-Reason`); the structured POST API is not needed here. Map 401/403 to "not allowed", 413 to "file too large for this workspace", 503 to explicit retry.
- **Upload.** Capture destination and draft; tell the user the plaintext file and account signature go to this Workspace; hash the exact bytes; sign one short-lived kind 24242 with `t=upload`, `x`, expiration and the verified server binding; `PUT /media/upload`. Validate the response's hash, size and canonical same-origin `/media/<hash>[.<ext>]` address. Reject off-origin descriptor URLs; never forward auth through redirects. The cap is the lesser of Groundhog's 25 MiB and the verified relay limit.
- **Send.** Emit the verified NIP-92-style `imeta` through the ordinary tagged send path. An attachment-only message uses only the kind-9 representation pinned by the fixture; other backends keep the composer's text-only behaviour. Nothing is enqueued until every selected upload succeeds and the captured draft/room is still current. If an upload succeeds without a publication, tell the user and promise no remote deletion.
- **Download.** On explicit request, resolve only the effective attachment; permit validated same-origin absolute and root-relative URLs; verify the path's literal hash against any `x`; authorize with kind 24242 `t=get` on the canonical path. Bound the response size and verify bytes before preview or save.
- No persistent Buzz media cache: repeated opens re-authorize, so bytes are never served after membership or an edit revoked the reference. Destroy transient buffers and cancel on scope loss, edit removal or logout; exported files cannot be recalled.
- `404` is "Attachment unavailable" (removal and inaccessibility are indistinguishable); `503` allows explicit retry. No `GhStoreMedia` change, fallback server, automatic preview fetch or unsigned private GET.

**Ephemeral state.**
- Maps are indexed by Workspace and pubkey, plus channel/root for typing.
- A Workspace-level 20001 scope and an active-channel 20002 `#h` scope (thread key projected locally).
- Initial presence comes from `gh-buzz-http` `POST /query` with `kinds:[40902]` and roster `authors` in bounded batches, with the relay signature verified. An error means "presence unavailable", never "all offline". Refresh on Workspace selection and roster replacement only (event-triggered, not polling); live 20001 then updates the map. Because live fan-out is node-local, the snapshot is the baseline, not an optimization.
- The 20001 codec accepts any status string up to 128 characters: `offline` clears, `away` is away, anything else is shown as a neutral "active". The raw string is never displayed with markup.
- Validate author, time, scope and tag shape on receipt; use a monotonic expiry clock; a stale snapshot never overrides a newer live status.
- Typing expires locally after 6 s; outgoing typing is throttled to one event per 3 s, or slower if the peer contract requires.
- Presence is kept no longer than the 180 s relay TTL and refreshed no faster than half of it (slower if the peer contract requires), only while enabled, foregrounded and the Workspace is selected. Send a best-effort `offline` when leaving if signer and connection are still valid.
- **Outbound presence and typing are per-Workspace switches whose initial value comes from a user preference.** Two GSettings keys, `buzz-share-presence-default` and `buzz-share-typing-default` (both `false` as shipped), are exposed in Preferences as "Share presence in new workspaces" and "Share typing in new workspaces". Their values are copied into `buzz_workspaces.share_presence`/`share_typing` when a Workspace is added; changing the preference later never rewrites existing Workspaces. Each Workspace's own switches live on its info page.
- Send on a live authenticated scope's write seam, correlate the pending `OK` by event id, drop on refusal/disconnect; never queue or retry through the durable outbox.
- The composer's local `user-activity` signal carries no text and excludes programmatic draft restore, read-only state and uncommitted input-method text.
- Expiry timers are local UI timers, not polling or subscription-completion signals. Clear transient state and pending ephemeral sends on reconnect and account switch.

### 5.6 UI and privacy presentation

Keep the existing adaptive split view. Follow the GNOME HIG (use the `gnome-hig` skill during implementation). Workspace widgets bind to the service models; room history, read markers and durable operations stay in the existing conversation and NIP-29 layers and are not reimplemented in widgets.

- Add a **Workspaces** entry to the sidebar root, shown even when the conversation list is empty. It opens a sidebar navigation page listing Workspaces and **Add Workspace…**.
- Selecting a Workspace drills down to its joined Channels and Direct Messages, with **Browse Channels**, **New Channel**, **Members** and **New Direct Message** actions. Admin-only actions (invites, member management, workspace icon, channel settings) appear only for the roles that may use them and live on the Members, Workspace info and channel info pages, not in the sidebar.
- Forum channels open a post list and post page; workflow channels show status rows and approval cards (§5.9, §5.10).
- Destructive actions (delete channel, remove member, revoke invite, leave) use a confirmation dialog with a destructive-styled button; the two sharing defaults live in Preferences, per-Workspace switches on the Workspace info page. A channel opens in the existing content pane. Compact Back returns to the Workspace list that selected it.
- Workspace rooms are filtered out of flat Pinned/Recent and of global New Message suggestions; local pins sort within their Workspace.
- Ordinary conversation search is preserved; "Search Channel" is a separate action and results view.
- Use libadwaita navigation pages, status pages for empty/error states, and inline actionable banners for persistent invite, offline and access-revoked states. Transient successes may use the existing toast overlay. Never show an empty roster or catalog in place of an unsuccessful read.
- Label a Buzz DM in the creation flow, header and conversation info: **"Not end-to-end encrypted. This workspace's relay can read these messages."** Visible at compact widths, not tooltip-only; no secure-conversation icon or inherited MLS/NIP-17 affordance. An analogous disclosure precedes plaintext attachment upload in any Buzz channel.
- Removed or unverified rooms are not selectable as live rooms; cached content is hidden while authority is re-established after explicit removal or key change. Offline established history may be shown read-only with a stale/offline label.
- A separate thread pane/page; an edit mode with Cancel and Save Changes, where cancelling leaves the regular draft untouched.
- Bind rows to effective-message notifications and disconnect handlers on recycled rows. Give add/back/search/attachment controls accessible names, preserve focus on dialog close, test keyboard navigation and the existing 360×294 layout. Translations use the existing pipeline. No markup for user or relay strings.

### 5.7 Persistence, lifecycle and bounds

**Schema v16.** Append a migration, bump `GH_STORE_SCHEMA_VERSION`, leave released migrations intact. All columns are required unless a default is given.

| Table | Fields and ownership |
|---|---|
| `buzz_workspaces` | `relay_url TEXT PRIMARY KEY`, `created_at INTEGER NOT NULL`, `display_name TEXT NULL`, `relay_pubkey TEXT NULL`, `claim_pending INTEGER NOT NULL DEFAULT 0`, `share_presence INTEGER NOT NULL`, `share_typing INTEGER NOT NULL` (both set at insert from the GSettings defaults of §5.5), `sync_read_state INTEGER NOT NULL DEFAULT 1`; booleans constrained to 0/1. Written only by `GhStoreBuzz`. |
| `buzz_read_intents` | `relay_url TEXT NOT NULL` FK → `buzz_workspaces` cascade, `channel_id TEXT NOT NULL`, `root_id TEXT NOT NULL DEFAULT ''`, `message_id TEXT NOT NULL`, `queued_at INTEGER NOT NULL`; PK `(relay_url, channel_id, root_id)`, so a newer intent for the same scope replaces the older. Unsent `mark_through` intents only. |
| `buzz_read_rows` | `conversation_id INTEGER NOT NULL` cascading FK, `root_id TEXT NOT NULL DEFAULT ''`, `unread INTEGER NOT NULL`, `mentions INTEGER NOT NULL`, `read_through_id TEXT NULL`, `latest_id TEXT NULL`; PK `(conversation_id, root_id)`. Last verified server rows, so counts survive a restart; cleared when the capability disappears. |
| `buzz_votes` | `conversation_id INTEGER NOT NULL` cascading FK, `target_id TEXT NOT NULL`, `voter_pubkey TEXT NOT NULL`, `vote_id TEXT NOT NULL`, `direction INTEGER NOT NULL` (±1), `created_at INTEGER NOT NULL`; PK `(conversation_id, target_id, voter_pubkey)`. Latest vote per voter and target. |
| `buzz_edits` | `conversation_id INTEGER NOT NULL` FK → `conversations` cascade; `event_id TEXT NOT NULL`, `target_id TEXT NOT NULL`, `created_at INTEGER NOT NULL`, `event_json TEXT NOT NULL`; PK `(conversation_id, event_id)`; index `(conversation_id, target_id, created_at DESC, event_id DESC)`. Verified signed candidates; originals are never rewritten. |
| `buzz_event_tombstones` | `conversation_id INTEGER NOT NULL` cascading FK, `target_id TEXT NOT NULL`, `deletion_id TEXT NOT NULL`, `event_json TEXT NOT NULL`; PK `(conversation_id, target_id, deletion_id)`. Reviewed deletion evidence; re-verify target authorization if the target arrives later. |

- Reuse `nip29_groups` for joined-channel snapshots/cursors; managed identity is its URL joined to `buzz_workspaces`.
- Add a nullable `messages.buzz_thread_parent TEXT` column (`ALTER TABLE … ADD COLUMN`, additive) holding the verified Buzz parent, with a partial `(conversation_id, buzz_thread_parent)` index on non-null values; root is derived. `messages.reply_to` is left generic. Restore re-derives the relation from `raw_json` when the column is null for a managed room.
- On edit commit keep `raw_json` unchanged and update `messages.body` and the visibility projection in place. Restore derives effective attachments from the signed winner and never shows a stale body after a failed validation.
- Persist no catalog, roster, search history, presence, typing or downloaded media. Re-fetch roster and hide state on activation; keep the last verified hide state in memory across ordinary reconnects; do not list DMs before the initial visibility read completes.
- Per-Workspace options live in SQLCipher. The only GSettings change is the two new-Workspace default keys in §5.5.

**Existing data and kind 10009.**
- No bulk rewrite. Existing rows stay generic until the user adds that Workspace.
- Managed URLs are suppressed from kind-10009 import and new publication; synced entries never recreate a removed Workspace. Unrelated entries and remote versions are untouched until the next normal list publication. Release notes warn that previously synced entries can stay visible to older clients.
- Read state for generic conversations stays local with existing arrival ordering; Buzz rooms follow §5.11.

**Removal.**
- Removing a Workspace is **local**, not a relay-membership leave: suspend it, cancel queued operations, and transactionally remove its record, rooms, messages and state using existing forget semantics. Transmitted commands cannot be recalled. A store error keeps the record, leaves operations paused and offers retry.
- Explicit membership loss suspends durable work and removes room presentation, but is not a destructive local forget.

**Startup and ordering.**
- Register saved managed URLs before generic group-list restore, room subscription or outbox resume can contact them.
- Add an internal managed-target eligibility gate to `GhNip29Outbox`; generic behaviour is unchanged, but Buzz operations stay queued while account, Workspace or channel access is unverified, suspended or removed. Recheck before sign, seal and publish. A fresh membership epoch resumes eligible work at its existing phase.
- Cancel in-flight transport, HTTP and signer operations before store teardown. Fence every completion by account generation and Workspace access epoch; room/search/thread jobs also check selection/request identity.
- On a current-generation pause, discard late callbacks without treating an unobserved `OK` as rejection; an event already on the wire may have committed.
- Serialize model/store mutations on the owner main context. A hashing worker owns only its bounded bytes and immutable parameters; no UI pointer, borrowed event buffer or borrowed store survives into a worker.

**Bounds.**
- Existing relay page and future-skew bounds apply.
- Speculative auxiliary evidence with unknown targets: **512 entries per Workspace**, oldest receipt first, **24-hour** local lifetime. Admitted edit history follows the original's retention; tombstones are kept until room forget.
- One-shot queries are bounded by their page/result budgets and report incomplete on overflow or on a dense timestamp that cannot be paged safely.
- Reconciliation is linear in records returned, with hash-indexed Workspace/channel/member lookup and indexed per-target edit-winner queries. Never scan the account timeline on a live edit or membership change.

### 5.8 Channel creation and administration, community administration

All of it lives behind what the verified evidence shows the account may do: channel role from 39001/39002, community role from the 13534 roster. Roles only decide which controls are offered; the relay decides every change, and a refusal never alters local state. (This also gives `nostrc-i1sk` its role-policy source for Buzz rooms.)

**Create channel.** A Workspace action opening a Buzz-specific dialog: name, description, open/private, and `stream` or `forum` type. "Unlisted" and "Only admins can add people" appear only when NIP-11 advertises the matching extension.
- Generate the UUID locally, build 9007 through `gh-buzz-wire`, and send it through the durable group outbox to this Workspace only.
- No room exists until the relay's verified 39000 and own membership arrive; the dialog shows progress and maps `invalid: an open channel named … already exists` to an inline name error.
- Creating `system` or `workflow` channels is not offered.

**Channel settings** (owner/admin, from the channel info page): rename, description, visibility, unlisted, admin-adds, join role, archive/unarchive, and delete (owner only, with a destructive confirmation). Topic and purpose are offered to any non-guest member.
- Each save sends a 9002 carrying **only the changed tags**, since an absent tag leaves the setting unchanged; `ttl` cleared with an empty value. Never resend the whole metadata.
- `auto_join` is offered only to community owners/admins on an open, unarchived stream channel.
- Private → open is offered, but the relay's refusal for channels with other members is shown as its own message, not a generic failure.
- The UI updates from the verified 39000 echo, not from the pending patch.

**Channel members.** Add people from the roster with 9000 (role as the `p` tag's third element, at most 100 per event) and remove with 9001. Parse the `members:` result and report added, already-member and rejected people separately. Role changes follow the relay's rules; the UI does not pre-compute them beyond hiding owner-only actions from non-owners.

**Community administration** (roster owners/admins, from the Members page): add member by npub (9030), remove (9031), change role between member and admin (9032), set or clear the workspace icon (9033).
- Published with `GhRelayPublish`, one in-flight command per target, no automatic retry; the roster updates only from the next verified 13534.
- Removing a member and deleting a channel require confirmation; removing oneself is routed to an explicit "Leave Workspace" wording.
- The icon accepts an `https` URL; a locally chosen image is first uploaded through `GhBuzzMedia`.

**Invites** (`gh-buzz-http`, NIP-98): mint with expiry and optional use limit, list, revoke.
- A never-expiring invite needs an explicit second confirmation, which sets `confirm_never_expires`.
- The minted link is shown once with Copy; it is never logged or stored locally. The list comes from the relay each time the page opens.

Moderation (ban, timeout, report resolution, 9040–9044) is not part of this release.

### 5.9 Forum channels

A `forum` channel opens a post list instead of a chat timeline; it is the same managed room and conversation underneath.

- **Model.** 45001 posts are thread roots; 45003 comments reuse the thread projection of §5.4 (`buzz_thread_parent`), so a forum is a room whose top level shows only posts. 45002 votes are stored like reactions keyed by target and voter, the voter's latest vote winning; the row shows the tally and the account's own vote.
- **Subscription.** Forum rooms add 45001/45002/45003 to their `#h` filters. Posts page through the same history path; comments load per post through the thread loader.
- **Compose.** "New Post" sends 45001; replying inside a post sends 45003 with the canonical thread tags; attachments use `imeta` as in chat. Kind 9 is never sent into a forum channel.
- **Edits, deletes, search, read state.** Posts and comments use the same edit fold (both are edit-governed kinds), the same deletion paths, channel search with kinds `[45001, 45003]`, and thread-level read positions.
- **UI.** A post list with title line (first line of content), author, comment count from loaded comments (not a global count), and vote controls; a post page with the comment thread.

### 5.10 Workflow channels

A `workflow` channel is readable like a stream channel, with workflow output and run status rendered for what they are.

- **Workflow messages.** A kind 9 is treated as workflow output only when it is signed by the pinned relay key **and** carries `["buzz:workflow","true"]`. Show the owner from `buzz:workflow-owner` as "Workflow · run for <owner>". The marked owner `p` tag is attribution: it never counts as a mention of the account or raises a notification. A client-signed event carrying these tags is an ordinary message with no workflow badge.
- **Run events.** 46001–46007 and 46011/46012 render as compact status rows in the timeline (the existing local-event row style), never as chat messages, and never count as unread.
- **Approvals.** 46010 renders as an actionable card with Approve and Deny and an optional note. The action publishes 46030 or 46031 with the `d` tag from the request, through `GhRelayPublish`, to this Workspace only; the card resolves only from the relay's 46011/46012.
- **Trigger.** Where a channel exposes a workflow the account may run, "Run Workflow" sends 46020 for that workflow id.
- **Not included:** authoring or editing workflow definitions (30620), and webhook management.
- Source-validation gate: how a 46010 identifies its approver and carries the token hash, and which definitions a member may trigger, are pinned from the relay's workflow handlers before this slice is built.

### 5.11 Read-state sync

Use **`buzz_v1`** when the relay advertises it; it is what buzz-app uses, so it is the only path that actually syncs with a user's other Buzz devices. NIP-RS is not implemented: it would not synchronize with buzz-app, and its context ids are client-family-specific.

- **Capability.** Parsed from NIP-11 into `GhNip11Document` (`version`, `base_path`, `max_channels`, `max_intents`, `eligible_kinds`). Without it, Buzz rooms keep Groundhog's local read state, and the Workspace info page says read state is not synced on this relay.
- **Reads.** On Workspace activation and reconnect, page `GET <origin><base_path>/me/sidebar` and apply each row's channel and thread positions; refresh named channels with `channel_ids` when a live arrival or membership change touches them. No timer.
  - The server row is authoritative for `unread`, `mentions` and `read_through_id` of a synced room; the local unread counter is driven from it, with live arrivals classified by the advertised `eligible_kinds`.
  - A failed or absent read shows no count rather than zero and never marks anything read. An unfinished paging run never proves a channel was removed.
- **Writes.** Reading a channel or thread queues a `mark_through` intent at the scope's `latest_id` (channel, or channel + `root_id`). Intents are persisted before sending, coalesced per scope to the newest, batched up to `max_intents`, and sent with a fresh NIP-98 signature over the exact body.
  - Apply returned rows by replacement. `blocked`/`invalid` drop that intent; `status: unknown` keeps it for a later attempt with a new signature.
  - 429/503 honour `Retry-After`; this is the one place a delay is allowed, because the server names it.
- **Threads.** Thread positions are independent of the channel's, which matches the thread pane of §5.4: opening a thread marks that thread, not the channel.
- **Privacy.** Read positions go to the Workspace relay, which already sees the messages. The sync is on by default where available, with a per-Workspace switch (`sync_read_state`), and is stated on the Workspace info page.
- **Fencing.** Requests are fenced by account generation and access epoch; queued intents for a removed Workspace are deleted with it.

## 6. Errors and edge cases

| Case | Behaviour |
|---|---|
| NIP-11 without `self` | `UNSUPPORTED`; no snapshot is trusted. |
| Relay key changes | Epoch reset: stop scopes/writes, discard authority projections, rebuild. Event-signer mismatch alone changes nothing. |
| Not a relay member | `INVITE_REQUIRED` from the matched AUTH refusal; claim flow offered. |
| Generic verification failure (allowlist, relay-URL or scheme mismatch, signature) | `AUTH_REFUSED`, "This relay refused this account's sign-in"; no invite prompt, no cause guessed, no scheme retry. |
| Workspace URL with a path | Rejected at add time. |
| Re-admission on a used connection | Never attempted: reconnect first; `already failed`/`already authenticated` are not evidence. |
| Local or private relay address | Allowed only with the local-network setting on and outside Tor mode. |
| Workspace removed during a claim | Request cancelled; late result discarded; record not recreated. |
| Presence query fails | "Presence unavailable"; never shown as everyone offline. |
| 41011 answers `needs-choice: history` | Ask the user; resend with `include` or untagged. Nothing changed on the relay meanwhile. |
| 41011 returns a different `channel_id` | The conversation moved to another DM: verify and open it; the original stays. |
| Channel name already taken | Inline error on the name field; no room created. |
| Admin action refused by the relay | Shown as refused; roles, roster and channel settings change only from verified relay state. |
| Private → open refused | The relay's specific reason is shown; settings unchanged. |
| Invite mint/list/revoke by a non-admin, or 401/403 | "You can't manage invites in this workspace"; no retry. |
| Kind 9 arriving in a forum channel, or 45001 in a stream channel | Kept and rendered as an ordinary message row; never dropped, never re-typed. |
| Workflow tags on a client-signed event | Ordinary message; no workflow badge, mention rules unchanged. |
| Approval already resolved by someone else | Card resolves from the relay's 46011/46012; a late local action reports the relay's refusal. |
| `buzz_v1` absent, or disappears later | Local read state; server rows cleared; unsent intents kept only while the Workspace still advertises the capability. |
| Read-state request fails or is rate limited | No count shown rather than zero; nothing marked read; `Retry-After` honoured. |
| NIP-FI community | `UNSUPPORTED`; no assertion synthesized. |
| Policy-required invite with unknown policy contract | Stop before claim; explain it cannot be accepted here. |
| Claim response lost | Fresh authenticated read before any second claim. |
| Removed from community | Roster omission suspends and re-probes; explicit refusal confirms `ACCESS_REMOVED`; local history kept, hidden while unverified. |
| Removed from channel | 44101 suspends the room at once, then named 39002 is re-read. |
| Archived / guest channel | Readable; writes denied locally only on explicit restriction, otherwise the relay decides. |
| Unlisted channel | Not in the browser; openable by UUID through a named lookup. |
| More than 16 joined channels | Stable batches of ≤ 16 scopes; queued batches show syncing. |
| Edit before its original, or of an unknown target | Buffered within bounds; recovered by effective lookup when the target loads. |
| Deleted winning edit / deleted original | Recompute from remaining candidates; original deletion removes the projection permanently. |
| Reconnect | Scopes reissued from committed cursors; hide set retained; ephemeral state cleared. |
| Same UUID or event id on two Workspaces | Messages, edits and their tombstones are room-scoped; no cross-suppression. An identical replayed reaction is recorded once (known limitation, §5.4). |
| Account switch or sign-out mid-request | Cancel before store teardown; completions fenced by generation and epoch. |
| DM response lost or `duplicate:` | One membership refresh, reuse only a unique verified match, else explicit retry. |
| Media 404 / 503 / off-origin URL / bad digest | "Attachment unavailable" / explicit retry / refused / refused before preview. |

## 7. File-by-file impact

Confirm exact build and resource registration and the restore call sites in work item W0 instead of adding parallel owners.

| Files | Change and dependency |
|---|---|
| **New** `src/buzz/gh-buzz-wire.{h,c}` | Buzz constants and typed codecs (channel, roster, visibility, DM command/response, edit, rich envelope, thread tags); fixture-backed, no I/O or GTK. Depends on the relevant §5.1 gate. |
| **New** `src/buzz/gh-buzz-service.{h,c}`, `gh-buzz-workspace.{h,c}` | Service ownership, models, scopes, access epochs, search/thread jobs, ephemeral maps. Depends on typed NIP-11, transport notices, store and managed-room interfaces. |
| **New** `src/buzz/gh-buzz-http.{h,c}`, `src/media/gh-buzz-media.{h,c}` | The first owns the unsigned join-policy GET and accept-policy POST, the NIP-98 invite claim, and the authenticated `/query` requests (strong effective-edit, presence snapshot); the second owns BUD-02 transfers. Both pin the destination, verify signer results, reuse `GhNetHttp`, and have no GTK or account-server fallback. |
| `src/net/gh-nip11.{h,c}`, `src/net/gh-net-http.{h,c}` | Full-document API and bounded structured POST response API; key-only and existing HTTP consumers unchanged. |
| `src/relay/gh-relay-scope.{h,c}`, `gh-relay-publish.{h,c}` | Structured AUTH-refusal evidence, old notices/outcomes preserved. Update exhaustive notice switches in existing scope consumers, including NIP-29, to ignore the new notice unless handled. Constructors and signatures unchanged; validate propagation through the real dispatcher. |
| `src/app/gh-auth-policy.{h,c}`, `tests/check_privacy.py` | The Workspace AUTH purpose; privacy allowlists updated only to recognize that purpose and the verified Buzz HTTP signing entry points. No whole-subsystem exemption. `src/relay/gh-relay-auth.{h,c}` unchanged. |
| `src/nip29/gh-nip29-service.{h,c}`, `gh-nip29-group-list.{h,c}` | Register managed URLs before restores/resumes; adopt, refresh and revoke rooms from Workspace evidence; batch Buzz scopes; exclude managed URLs from kind-10009 sync. |
| `src/nip29/gh-nip29-outbox.{h,c}`, `gh-nip29-template.{h,c}` | Managed eligibility fence, group-scoped 40003 template, no-echo operation validation; signed replay and ordinary kind-9 echo preserved. DM commands are encoded in `gh-buzz-wire` and published with `GhRelayPublish`, outside the durable outbox: 41010 has no `h`, 41012 has exactly one. |
| `src/app/gh-message.{h,c}`, `src/app/gh-conversation.c`, conversation-store implementation and private headers | Buzz message/restore path, effective-state seam, separate thread relation, coherent model/preview updates. `gh-conversation.h`'s backend enum and participants contract unchanged; DM identity lives in the Workspace projection. |
| `src/store/gh-store-schema.c`, `gh-store.h`, **new** `gh-store-buzz.{h,c}`, `gh-store-nip29.{h,c}` | v16 (`buzz_workspaces`, `buzz_edits`, `buzz_event_tombstones`, `buzz_read_intents`, `buzz_read_rows`, `buzz_votes`, `messages.buzz_thread_parent`, indexes), typed Workspace CRUD, edit/tombstone transactions, indexed ancestry, Buzz restoration. Reaction tables unchanged. Check the shared admit/retention SQL owners (`src/store/gh-store.c`) and update those statements and their tests in the same slice; cover insert, restore, purge, forget and queued cancel. |
| `src/app/gh-app-services.{h,c}`, `gh-app-outbox.c`, `gh-shell.c`, `gh-window.c` | Startup/teardown ownership; Workspace actions and navigation; managed admission gates installed before NIP-29 starts. `gh-account-relays.c` does not add Workspaces to NIP-65 or inbox routing. |
| **New** `src/ui/gh-buzz-ui.{h,c}`, `data/ui/gh-buzz-workspaces-page.blp`, `gh-buzz-workspace-page.blp`, `gh-buzz-add-dialog.blp` | Workspace list, channel/member/DM modes, join flows; reuse the existing sidebar navigation. |
| **New** `src/ui/gh-buzz-admin-ui.{h,c}`, `data/ui/gh-buzz-new-channel-dialog.blp`, `gh-buzz-channel-settings-page.blp`, `gh-buzz-members-page.blp`, `gh-buzz-invites-page.blp`, `gh-buzz-workspace-info-page.blp` | Channel creation and settings, channel and community member management, invites, workspace icon, per-Workspace sharing and read-sync switches. Role-gated; binds to service models and operations only. |
| **New** `src/ui/gh-buzz-forum-ui.{h,c}`, `data/ui/gh-buzz-forum-page.blp`, `gh-buzz-forum-post-page.blp`; `src/ui/gh-buzz-workflow-row.{h,c}`, `data/ui/gh-buzz-approval-card.blp` | Forum post list, post page and vote controls; workflow status rows and approval cards. |
| **New** `src/buzz/gh-buzz-read-state.{h,c}` | `buzz_v1` sidebar reads, intent queue, coalescing and row application; owned by the Workspace, HTTP through `gh-buzz-http`. |
| `data/org.nostr.Groundhog.gschema.xml`, `src/ui/gh-preferences-dialog.{h,c}` and its template | Keys `buzz-share-presence-default`, `buzz-share-typing-default` (boolean, default `false`) and their two Preferences rows. |
| `src/ui/gh-conversation-list.c`, `gh-new-message-page.c`, `gh-group-ui.c`, `gh-conversation-view.c`, `gh-message-row.c`, `src/app/gh-send-ui.c`, conversation-info/menu and attachment action owners | Workspace visibility/navigation, privacy and access state, tagged send, effective row state, content actions, thread and search panes, media confirmation/open. Prefer private helpers, properties and actions to changing generic UI APIs. |
| `src/ui/gh-composer.{h,c}`, `data/ui/gh-sidebar-page.blp`, `gh-content-page.blp` | Text-free activity signal, opt-in attachment-send eligibility, Workspace entry, content status and auxiliary panes. `gh-window.blp` breakpoint/split structure unchanged. |
| `CMakeLists.txt`, `src/app/gh-features.h`, `TestInventory.cmake`, `po/POTFILES`, `data/groundhog.gresource.xml` | Internal Buzz target(s); feature availability only when the NIP-29/account dependency closure exists; compile and register Blueprints; localize strings; describe real CTest targets and requirements. |
| `tests/nip29/nip29-relay.h`, **new** `tests/buzz/test_buzz_wire.c`, `test_buzz_service.c`, `test_buzz_store.c`, `test_buzz_http_media.c`, `test_buzz_ui.c` | Extend the rule-driven relay double behind opt-in Buzz rules; generic fixtures unchanged; GUI tests registered display-required, headless tests not. |
| `VERSION_MANIFEST.md` and Groundhog version sources | Record the supported Buzz revision, effective-edit prerequisite, privacy boundary and version decision. No changes to Buzz, buzz-app or buzz-mobile. |

## 8. Risks and migration

- **Store rollback.** v16 is additive (new tables, one nullable column, indexes; no table rebuild), but a v15 binary that rejects a newer `user_version` cannot open it. Test v15 → v16 with ordinary data and a fresh install, and confirm the actual old-version error. Roll back with a pre-upgrade encrypted backup or a supported older-format export, never by lowering `user_version`. Keeping backend 2 avoids rebuilding conversation tables and preserves read/outbox semantics.
- **Long-lived branch.** `master` keeps moving under the areas this touches (NIP-29 service, relay layer, store). Merge `master` into the feature branch at each work-item boundary, never rebase shared history. If `master` adds a schema migration first, the Buzz migration is renumbered to follow it before merge: migration numbers are assigned at merge time, and no build from the feature branch is given to users whose store must later open on `master`.
- **Scope size.** The 2026-12-09 additions roughly double the UI surface. Each addition is its own work item behind W4, so the core path can be exercised on the branch before they land.
- **Admin actions are irreversible on the relay.** Removing a member, deleting a channel and revoking an invite cannot be undone from the client; each needs confirmation and updates only from relay evidence.
- **Relay feature drift.** Discovery is not a live feed for new open channels; refresh at the documented triggers. Older relays without the strong effective lookup stay readable but cannot accept Groundhog edits. Media authorization mode is operator-controlled, so do not promise channel-level revocation on every deployment; include the enforce-mode test before claiming private-media interoperability.
- **Ordering and isolation.** Notice/EOSE races, the same UUID or event id across hosts, and a late signer/publish completion are release risks; storage, scope and UI tests must exercise them together. Do not fix unrelated baseline paging failures (e.g. `nostrc-q1974`) here unless they reproduce as a blocker on the new route.
- **Versioning and branch (owner decision 7).** Buzz support is Groundhog **0.14.0**. All work lands on the long-lived branch `feature/groundhog-buzz`, cut from `master`; nothing Buzz-related, including schema v16 and the version bump, reaches `master` until the owner decides to upgrade. The bump to 0.14.0 is made on the feature branch in the release item, so `master` keeps 0.13.x and can still ship it. When bumping, update in one commit: `gnome/groundhog/CMakeLists.txt`, `flake.nix` (`desktopVersion`), `packaging/archlinux/groundhog/PKGBUILD`, `packaging/rpm/groundhog.spec`, `packaging/debian-desktop/changelog`, `gnome/groundhog/data/org.nostr.Groundhog.metainfo.xml`, and the manifest's Declared version (`VERSION_MANIFEST.md:256`). No bump for libnostr, `nips/bud02`, nostr-gobject or nostr-gtk: their shipped interfaces are unchanged; record that decision. Do not touch release-tag or latest-release columns before publication.

## 9. Implementation order

Create Beads for these items before coding, after searching existing work (`bd search`, `bd list --all`). Every item lands on `feature/groundhog-buzz` (§8), never directly on `master`. Each item lands independently on that branch; nothing user-visible appears before W3 and W4 are both in.

| # | Goal | Done when | Key files | Depends on | Size |
|---|---|---|---|---|---|
| W0 | Freeze wire contracts and confirm real entry points | Buzz revision recorded; fixtures and `groundhog-buzz-wire` codec tests pass; verified that Buzz kinds ≥ 40000 reach `GhRelayScope`, tagless reactions are not dropped by a client-side matcher, and `search` survives filter serialization; exact owners of build/resource registration and restore call sites noted. Checked against the Buzz source and a local Buzz relay at the recorded revision; if a check fails, fix only that boundary inside W0 with a regression test. No feature exposed | `src/buzz/gh-buzz-wire.{h,c}`, `tests/buzz/test_buzz_wire.c`, `CMakeLists.txt`, `TestInventory.cmake` | — | M |
| W1 | Additive network foundations | Full NIP-11 document API, structured POST API, AUTH-refusal notice and `BUZZ_WORKSPACE` purpose exist; generic NIP-29, Blossom and privacy checks still pass | `src/net/gh-nip11.*`, `src/net/gh-net-http.*`, `src/relay/gh-relay-scope.*`, `gh-relay-publish.*`, `src/app/gh-auth-policy.*`, `tests/check_privacy.py` | W0 | M |
| W2 | Store v16 | Migration (all six `buzz_*` tables and `messages.buzz_thread_parent`), version constant, `GhStoreBuzz` and retention queries land atomically, so later items add no further migration; `groundhog-buzz-store` passes | `src/store/gh-store-schema.c`, `gh-store.h`, `gh-store-buzz.*`, `gh-store-nip29.*`, `tests/buzz/test_buzz_store.c` | W0 | M |
| W3 | Workspace admission and managed NIP-29, atomically | Startup gate, probe, AUTH with reconnect-before-re-admission, join policy and invite claim, discovery, adoption of non-`dm` rooms only, kind-10009 exclusion and outbox pause/resume work against the extended relay double; `groundhog-buzz-service` and the claim half of `groundhog-buzz-http-media` pass | `src/buzz/gh-buzz-service.*`, `gh-buzz-workspace.*`, `gh-buzz-http.*`, `src/nip29/*`, `src/app/gh-app-services.*`, `gh-app-outbox.c`, `tests/nip29/nip29-relay.h` | W1, W2 | L |
| W4 | Workspace UI | Add → Workspace → browse/join channel → read/send/react/delete works; invite, policy, offline and revoked banners; compact Back; no DM room is shown anywhere; `groundhog-buzz-ui` core path passes | `src/ui/gh-buzz-ui.*`, `data/ui/gh-buzz-*.blp`, `gh-sidebar-page.blp`, `gh-content-page.blp`, `src/ui/gh-conversation-list.c`, `gh-new-message-page.c`, `src/app/gh-shell.c`, `gh-window.c` | W3 | L |
| W5 | DMs | `dm` room adoption gated on the initial 30622 read, privacy label in place before any DM is listed, roster picker, 41010 open with correlated result, 41011 add with the history choice and moved-conversation handling, 41012 hide, 30622 reconciliation | `src/buzz/*`, `src/ui/gh-buzz-ui.*`, `tests/nip29/nip29-relay.h` | W3, W4 | M |
| W6 | Rich messages and threads | 40002 renders or falls back; thread projection, pane, loading and tagged send land with their restore and UI consumers | `src/app/gh-message.*`, `src/buzz/*`, `src/ui/gh-conversation-view.c`, `gh-message-row.c`, `src/app/gh-send-ui.c` | W3, W4 | L |
| W7 | Edits | Fold, visibility projection, strong lookup and 40003 publishing land together | `src/buzz/*`, `src/nip29/gh-nip29-outbox.*`, `gh-nip29-template.*`, `src/store/gh-store-buzz.*`, `src/ui/gh-message-row.c` | W2, W6 | L |
| W8 | Media | Authenticated upload/download with `imeta`; disclosure before upload | `src/media/gh-buzz-media.*`, `src/ui/gh-composer.*`, attachment action owners | W4, W7 (effective attachments) | M |
| W9 | Presence and typing | Initial presence from `POST /query`, live 20001/20002, ephemeral send with local expiry, the two GSettings defaults with their Preferences rows, and per-Workspace switches seeded from them | `src/buzz/*` incl. `gh-buzz-http.*`, `src/ui/gh-composer.*`, `src/ui/gh-buzz-ui.*`, `data/org.nostr.Groundhog.gschema.xml`, `src/ui/gh-preferences-dialog.*` | W4 | M |
| W10 | Search | One-shot channel search with jump-to-hit | `src/buzz/*`, `src/ui/gh-conversation-view.c`, `gh-buzz-ui.*` | W4 | S |
| W11 | Channel creation and administration | New Channel dialog; channel settings as 9002 patches of changed tags only; archive, delete; channel member add/remove with the `members:` result; all role-gated and updated only from relay evidence | `src/buzz/*`, `src/ui/gh-buzz-admin-ui.*`, `data/ui/gh-buzz-new-channel-dialog.blp`, `gh-buzz-channel-settings-page.blp` | W4 | M |
| W12 | Community administration | Roster add/remove/role (9030–9032), workspace icon (9033), invite mint/list/revoke over NIP-98 | `src/buzz/gh-buzz-http.*`, `src/ui/gh-buzz-admin-ui.*`, `data/ui/gh-buzz-members-page.blp`, `gh-buzz-invites-page.blp`, `gh-buzz-workspace-info-page.blp` | W4, W8 (icon upload) | M |
| W13 | Forum channels | 45001/45003 admitted, composed, edited, searched; 45002 votes stored and tallied; post list and post page | `src/buzz/*`, `src/store/gh-store-buzz.*`, `src/ui/gh-buzz-forum-ui.*` | W6, W7 | L |
| W14 | Workflow channels | Relay-signed workflow output with owner attribution and no false mentions; run status rows; approval cards with 46030/46031; trigger 46020 where pinned | `src/buzz/*`, `src/ui/gh-buzz-workflow-row.*`, `data/ui/gh-buzz-approval-card.blp` | W6 | M |
| W15 | Read-state sync | `buzz_v1` sidebar reads, persisted coalesced intents, server-driven unread and mention counts for channels and threads, local fallback when absent | `src/buzz/gh-buzz-read-state.*`, `gh-buzz-http.*`, `src/store/gh-store-buzz.*`, `src/net/gh-nip11.*` | W4, W6 (threads) | L |
| W16 | Release | Version set to 0.14.0 on the feature branch (§8), `master` merged in and migration number confirmed, release notes, protocol review, two-account smoke recorded in Beads; the merge to `master` waits for the owner's go-ahead | `VERSION_MANIFEST.md`, version sources | all | S |

## 10. Verification

**Relay double (`tests/nip29/nip29-relay.h`), added behind opt-in Buzz rules:** Buzz NIP-11 (with and without `self`), membership-gated AUTH, roster replacements and removal, named-only discovery fan-out, own-membership notices, controllable EOSE/disconnect, 41010 correlated JSON outcomes incl. duplicate and lost responses, per-viewer 30622, authenticated media with `imeta` access rules, deterministic search ranks + EOSE, ephemeral delivery, and terminal-per-connection AUTH (`already failed` / `already authenticated`).

Also on the WebSocket side: 41011 with each history mode incl. `needs-choice: history` and a moved `channel_id`; 9007 with the duplicate-name refusal; 9002 patches echoed as 39000; 9000 with a multi-person `members:` result; 9030–9033 followed by a roster replacement; forum kinds 45001–45003; relay-signed workflow output and run events, and 46030/46031 acceptance.

**HTTP routes on the same double** (it already serves NIP-11), each with controllable status and body, a holdable response for lost-response tests, and request capture: `GET /api/join-policy`; unsigned `POST /api/invites/accept-policy`; `POST /api/invites/claim` with NIP-98 body/URL verification and replay rejection; `POST /query` for the strong effective-edit lookup and for presence snapshots; `PUT /media/upload`, `GET`/`HEAD /media/<sha256>.<ext>`; `POST`/`GET /api/invites` and `POST /api/invites/revoke`; `GET /buzz/v1/me/sidebar` (paged and `channel_ids` forms) and `POST /buzz/v1/me/read-state` with per-intent outcomes, `status: unknown`, and 429 with `Retry-After`. NIP-11 can advertise or omit `buzz_v1`.

**Named tests and the cases each must cover.**
- `groundhog-buzz-wire`: positive and negative fixtures for every codec in §5.1, including 41012 with its single `h`, 40003 content as full replacement (and the empty-content case), mixed-case thread tags, and presence status strings.
- `groundhog-buzz-store`: v15 → v16 upgrade, reopen, foreign keys, identical message and edit ids in two relay rooms, thread parent kept apart from a quote in `reply_to`, purge, forget.
- `groundhog-buzz-service`: missing `self`; false authority; URL with a path rejected; AUTH refusal before and after `CLOSED`; refusal → claim → reconnect → `READY`; `already failed` not treated as evidence; removal during a pending claim; non-member recovery; no `dm` room adopted before the initial 30622 read; presence query error shown as unavailable; more than 16 joined channels; unread/cursor invariants; account switch during a pending sign/read; a hidden DM that still receives messages and reappears only after a fresh visibility snapshot; edit-before-original, mixed-case `e`, equal-second tie, deleted winner, original deletion, explicit empty attachment replacement, abort before sign on a missing/old lookup; thread scoping, missing parent, partial history, no duplicate unread/notifications; typing expiry without sleeps; search writes nothing and moves no read markers.
- `groundhog-buzz-http-media`: exact NIP-98 body/URL binding, accept-policy sent unsigned, receipt carried into the claim, invite refusal, stop on an unrecognized policy envelope, lost-response recovery; plaintext upload only to the captured Workspace; authenticated hash-bound GET; wrong-host and redirect refusal; bad digest; no cache after revocation; no stale callback after a switch.
- `groundhog-buzz-admin` (headless): 9002 carries only changed tags; no room before verified 39000 on create; duplicate name mapped to a name error; `members:` result reported per person; roster changes only after a verified 13534; never-expiring invite needs the second confirmation flag; minted link never logged or stored; non-admin refusal.
- `groundhog-buzz-forum`: post/comment thread projection; kind 9 never sent into a forum room; latest vote per voter wins; edits and deletes of posts and comments; forum search kinds.
- `groundhog-buzz-workflow`: workflow badge only for relay-signed marked events; marked owner `p` tag raises no mention or notification; run events never unread; approval card resolves only from 46011/46012; client-signed lookalike is an ordinary message.
- `groundhog-buzz-read-state`: capability absent → local read state and no count shown as zero; sidebar paging and named refresh; channel and thread positions independent; intents persisted before send, coalesced per scope, re-signed on retry; `unknown` kept, `blocked`/`invalid` dropped; `Retry-After` honoured with an injected clock; intents deleted with the Workspace.
- Presence/typing defaults (in `groundhog-buzz-service` and `groundhog-buzz-store`): a new Workspace copies the two GSettings values; changing the preference later leaves existing Workspaces untouched; per-Workspace switch overrides.
- DM adds (in `groundhog-buzz-service`): `needs-choice: history` prompts and resends; a different returned `channel_id` opens the verified new DM and keeps the original.
- `groundhog-buzz-ui` (display-required; a skip is not a pass): Add → Workspace → channel/member/DM actions, compact Back, keyboard focus, privacy label, refused send, sign-out while a request is pending.
- Existing suites that must stay green: `groundhog-nip29-service`, `groundhog-nip29-group-list`, `groundhog-auth-policy`, `groundhog-blossom`, `groundhog-relay*`, `groundhog-store*`, `groundhog-privacy-*`, `groundhog-blueprint`, `groundhog-packaging-version`.

Tests use held frames, injected clocks and observable state transitions; no sleep-based ordering.

**Commands.**
- `scripts/test-gate.sh --base "$BASE" --head "$HEAD_SHA" --explain`, then the same without `--explain`; confirm Buzz plus affected NIP-29, store, relay, media and privacy checks are selected.
- In an isolated configured build: `ctest --test-dir "$BUILD_DIR" --output-on-failure -R 'groundhog-(buzz|nip29|auth-policy|blossom|privacy|blueprint|packaging-version)'`.
- `python3 gnome/groundhog/tests/check_data.py` (or its CTest wrapper) for the new GSettings keys.
- Run the `nostr-protocol-smells` skill (or the `nostr-protocol-review` workflow) before merge.

**Manual smoke, two accounts, local Buzz relay** at the pinned revision with a stable key, enforced membership and media enforcement: invite claim and lost-response recovery; default and manually joined channels; roster updates; DM create/reopen/hide and adding a third person with and without history; creating, renaming, archiving and deleting a channel; adding and removing a community member and changing a role; minting, claiming and revoking an invite; a forum post, comment and vote; a workflow run with an approval; read positions marked in Groundhog showing as read in buzz-app and the reverse, with `BUZZ_V1_ENABLED=true`, and local fallback with it off; replies; rich receive; successive edits and attachment removal; authenticated download; presence/typing; search; reconnect; removal. Repeat a same-UUID isolation case against a second Workspace. Use isolated test identities and the repository's private-bus/keychain rules. Record what ran, with commit and version evidence, in Beads; deployment qualification is tracked separately.

## 11. Open questions (material)

Unverified against source; each has a safe fallback already in the design:

1. **Agent-owner edits.** How a client verifies "owning human of an agent author" (NIP-OA) without the strong lookup; until pinned, such edits are honoured only when the lookup confirms them.
2. **Typing cadence** used by buzz-app; until pinned, the local 3 s throttle and 6 s expiry apply.
3. **Media contract details:** upload descriptor fields, GET auth binding, and the exact `imeta` fields buzz-app emits (§5.1 gate).

Decisions made here that the owner may want to overrule:

4. **Workflow contract** (§5.1 gate): how a 46010 names its approver and token hash, and which workflows a member may trigger.
5. **Forum votes:** whether a vote can be changed or withdrawn on the relay.

Decisions made here that the owner may want to overrule:

6. **Local and LAN Buzz relays** follow the existing local-network setting rather than being always blocked or always allowed (§5.2).
7. **Reaction dedup is left global**, so v16 stays additive; the alternative is a v16 rebuild of `reactions` and `pending_reactions` with room-scoped uniqueness (§5.4).
8. **Read-state sync uses `buzz_v1` only.** It is the path buzz-app uses but is off by default on relays; where it is off, read state stays local. NIP-RS is not implemented (§5.11).
9. **"Community admin actions" is read as** members, roles, invites and the workspace icon, plus channel administration. Moderation (bans, timeouts, report resolution) is left out (§5.8).
10. **"Workflow channels" is read as** reading them, approvals and triggering existing workflows. Authoring workflow definitions is left out (§5.10).
11. **The shipped value of the two sharing defaults is off**; the user can turn either on in Preferences (§5.5).
12. **Branch name** `feature/groundhog-buzz`, following the existing `feature/fips` (§8).

## 12. Resolved during planning

- **Relay without `self`** → unsupported; it also cannot advertise NIP-43.
- **Kinds 11/12** → not used by Buzz; the Buzz path admits only 9 and 40002.
- **Thread tag shape** → confirmed from `crates/buzz-sdk/src/builders.rs:179-191`.
- **Kind 40002** → JSON envelope with string `content`; Groundhog renders, never sends.
- **Roster tag shape** → `["member", pubkey, role]`, confirmed in `buzz-app/src/features/communities/roster.ts`.
- **Invite claim** → NIP-98 `POST /api/invites/claim`, `{code, policy_receipt?}`, `joined`/`already_member`.
- **Presence TTL** → 180 s (`crates/buzz-pubsub/src/presence.rs:16`).
- **Media** → a separate `GhBuzzMedia`, not an extension of `GhBlossomClient`.
- **Workspace record and kind 10009** → own `buzz_workspaces` table; managed URLs excluded from 10009.
- **Search kinds** → `[9, 40002]` rather than the draft's `[9]`, since Groundhog renders 40002 and buzz-app searches it (`useSearchMessages.ts:66`).
- **Corrections to the planning draft:** sidebar/content templates are bound in `src/app/gh-shell.c` and `gh-window.c` (there is no `src/ui/gh-sidebar-page.c` or `gh-content-page.c`); `gh-send-ui.c` is in `src/app/`; the metainfo XML is an additional version source; the privacy tests are `groundhog-privacy-*`.
- **`nips/nip43`** → not added; Buzz implements only the 13534 roster, parsed in `gh-buzz-wire`.
- **Invite policy contract** → pinned from `crates/buzz-relay/src/api/invites.rs`; accept-policy is unsigned; terms render in-app.
- **AUTH relay tag** → bare origin with the operator-configured scheme; URLs with a path are rejected at add time.
- **AUTH is terminal per connection** → reconnect before every re-admission (found in review; absent from the planning draft).
- **Initial presence** → HTTP `POST /query` for kind 40902, since it is never delivered over WebSocket.
- **Thread parent storage** → a dedicated `messages.buzz_thread_parent` column; the draft's reuse of `reply_to` would have mixed thread replies with quotes.
- **41012** → carries one `h`; the draft grouped it with tag-less commands.
- **DM exposure order** → `dm` rooms are adopted only from W5, with the privacy label and hide-state gate.
- **Auth purpose** → kept, with its difference from `GROUP` stated (explicit Workspace provenance and HTTP signing reach).
- **Version** → 0.14.0 on `feature/groundhog-buzz`, by owner decision on 2026-12-09 (this supersedes the review's fold-into-0.13.x suggestion).
- **Scope additions of 2026-12-09** → 41011, channel creation and administration, community administration, forum and workflow channels and read-state sync moved from "out of this release" into §5.3 and §5.8–§5.11, with work items W11–W15.
- **Presence/typing defaults** → configurable through two GSettings keys; the earlier "no GSettings change" no longer holds.
- **Read state** → `buzz_v1` sync where advertised (was: local only).
- Review record: `docs/reviews/groundhog-buzz-relay-support-plan-critique-2026-12-07.md`.

## 13. References

- Buzz: `NOSTR.md`, `ARCHITECTURE.md`, `docs/nips/NIP-CL.md`, `NIP-CW.md`, `NIP-DV.md`, `NIP-FI.md`, `NIP-RS.md`, `docs/effective-message-edits.md`, `docs/operator-private-media.md`, `crates/buzz-core/src/kind.rs`, `crates/buzz-relay/src/nip11.rs`, `crates/buzz-relay/src/handlers/`, `crates/buzz-relay/src/api/invites.rs`, `crates/buzz-sdk/src/builders.rs`; `buzz-app/src/features/communities/`. Upstream: https://github.com/block/buzz
- NIPs: [29](https://github.com/nostr-protocol/nips/blob/master/29.md), [43](https://github.com/nostr-protocol/nips/blob/master/43.md), [42](https://github.com/nostr-protocol/nips/blob/master/42.md), [11](https://github.com/nostr-protocol/nips/blob/master/11.md), [10](https://github.com/nostr-protocol/nips/blob/master/10.md), [50](https://github.com/nostr-protocol/nips/blob/master/50.md), [92](https://github.com/nostr-protocol/nips/blob/master/92.md), [98](https://github.com/nostr-protocol/nips/blob/master/98.md), [Blossom](https://github.com/hzrd149/blossom).
- nostrc: `AGENTS.md`, `VERSION_MANIFEST.md`, `docs/TESTING.md`, `docs/plans/groundhog-gnome-messaging-2026-09-25.md`, `docs/plans/groundhog-cordn-support-2026-11-11.md`.

## 14. Findings from implementation

Facts established while building, checked against Buzz `88e740075fea7a088ade2eb8abd8ee4f1444e2a4` (0.3.0). Where these differ from earlier sections, these win.

### From W0 (wire contracts)

- **Forum channels (W13):** the relay accepts kind 9 in a forum channel. Groundhog enforces the forum composer restriction itself and must tolerate kind 9 events it receives there. Opposite votes are stored as separate events; vote withdrawal is unverified.
- **Workflow channels (W14):** kind 46020 (trigger) is owner-only, not available to every channel member. No usable 46010 approval-request envelope was established, so the codec does not define one; W14 must derive it from the Buzz source before rendering approval cards.
- **Community administration (W12):** kind 9033 updates the icon without republishing the roster. The relay returns an empty success message for 9030–9033, so an `OK` confirms receipt only; the roster change is confirmed by the next kind 13534.
- **Presence (W9):** the relay accepts a legacy JSON status, truncates long bare statuses by bytes, and fans out through Redis globally in the pinned source. Multi-node delivery was not exercised.
- **Policy and channels (W3):** join-policy documents can be `null`; kind 39000 can carry extra `t` tags (labels) after the channel type. `gh-buzz-wire` handles both.
- **Entry points:** `GhRelayScope` delivers kinds ≥ 40000 and reactions without `h`; `search` survives filter serialization. No transport change was needed.
- **Test gate on macOS:** `scripts/test-gate.sh` does not execute Groundhog under the macOS projection and currently fails in core on a missing target (`nostrc-ga48s`). Direct `ctest` in a Groundhog build is the local verification until that is fixed.

### From W1–W3 (network, store, admission)

- **Filter budget:** the pinned relay enforces 10 filters per `REQ`. Managed rooms are subscribed four per batch, with at most two batches catching up together. Selected-room priority is not implemented.
- **No discovery deadline:** catalog, membership and named-channel reads end only on EOSE, CLOSED, AUTH refusal, disconnect, the caller's `GCancellable` or Workspace suspension. A relay that keeps the socket open but never answers leaves the read pending and cancellable; the UI (W4) must offer Cancel and must not add a timer.
- **Converting a generic relay:** rooms a user already joined as generic NIP-29 groups on a relay later added as a Workspace are hidden until re-verified, then reattached with history intact. Purged events from before the conversion carry no room in their seen key and can replay across it (`nostrc-qozaz`).
- **Seen keys:** the store scopes the message seen key by room only for rooms whose relay is a registered Workspace; generic NIP-29 is unchanged.
- **Claim result:** a successful invite claim is only the HTTP acknowledgement. Joined state is shown when the Workspace reaches `READY`.
- **TLS:** Workspace WebSockets keep the TLS requirement for LAN relays; plaintext is allowed only for loopback literals and onion services, matching HTTP.
- **Not yet exercised:** a live or hosted Buzz deployment, multi-account membership enforcement, signer re-approval, and every refusal ordering. These belong to the W16 smoke.

### From W4–W15 (UI, DMs, threads, presence, search, admin, workflow, read state)

- **Signer permissions:** every kind the account signs must be declared in `gh_signer_declared_permissions()`; an identity test checks each token appears exactly once in the `RequestPermissions` payload. Declared so far for Buzz: 9000, 9001, 9002, 9007, 9008, 20001, 20002, 27235 (NIP-98), 41010–41012.
- **DMs (W5):** `history: include` can move the conversation to an existing DM, not only grow in place. Hide returns `{}` and visibility arrives separately as kind 30622; an `OK` alone never hides a DM. An incoming message can make the relay publish an un-hide snapshot. The roster exposes roles, not agent identity, so the picker does not offer `history: agents`. If the relay acknowledges a hide but never publishes 30622, Groundhog keeps the last verified state and lets the user cancel the wait.
- **Threads (W6):** Buzz's NIP-10 parser uses exact `e`/marker spelling and the last valid occurrence; uppercase `E` is not equivalent to `e` (W7 corrected the W0 fixture). `broadcast=1` is exact, and only depth-one broadcasts surface in the channel. Rich URLs are literal text. Thread-scoped typing is not sent from the thread pane (`nostrc-dsdu3.19`).
- **Presence (W9):** kind 40902 is only the query selector; `POST /query` returns relay-signed kind 20001 rows with a `p` subject tag, timestamped at synthesis time. Timers in use: one local expiry timer (180 s presence, 6 s typing, from event time), a 90 s presence heartbeat while sharing is on and the Workspace is selected and foregrounded, and a 6 s freshness bound on the best-effort offline pulse. Buzz Desktop displays typing for 8 s; Groundhog uses 6 s.
- **Search (W10):** kinds 9 and 40002, scoped by `#h`, relevance order, EOSE on success and `CLOSED` on failure; the relay's cap is 1,000, Groundhog requests at most 50. Search hits are never admitted into history; only activating a hit pages history.
- **Channel admin (W11):** only a batched kind 9000 returns `members:` (results include `updated`; an all-refused batch can be `invalid: members:`). The 9000 role is the third `p` element; in 39002 it is the fourth. Buzz can publish 39002 before 44100 with an earlier timestamp, so the membership floor is the last verified removal. Deletion is evidenced by 44101 plus a named read. The New Channel dialog offers Stream and Forum only.
- **Workflow (W14):** only relay-signed workflow output attribution shipped. Buzz at the pinned revision does not emit 46001–46007 on the WebSocket route or 46010–46012 at all (`crates/buzz-workflow/src/executor.rs:891`, `approval_not_supported`), so run status rows, approval cards and the trigger are deferred to `nostrc-dsdu3.20`. Member-signed forgeries of 46001–46012 and of marked output are rejected or shown as ordinary chat.
- **Read state (W15):** `unread` is a boolean, `mentions` is numeric, and frontiers are ordered by server arrival time, which is not exposed; Groundhog shows an unread indicator, mention counts and the number of unread threads. Refresh happens on `READY`, re-admission, window focus, verified membership change, a newly admitted live message and intent outcomes; the only timer is a one-shot `Retry-After` wake-up. Queued intents are cleared on confirmed capability loss (the pinned docs advise keeping them; the plan's rule was followed). The API is off by default and does not sync with NIP-RS kind 30078.
- **Test coverage gaps to close before release:** send, react and delete through the real composer and message menu (`nostrc-dsdu3.18`).

### From W7, W8, W12, W13 and W16 (edits, media, community admin, forum, release)

- **Edits (W7):** the relay-signed deletion notice is kind 40099 (`message_deleted`), accepted only from the pinned relay key; 9005 is the command. Buzz requires exactly one lowercase `e` tag on a new edit. Relay-signed workflow output cannot be edited. An edit never creates unread state. A committed edit whose `OK` is lost is not replayed automatically.
- **Media (W8):** `/media/upload` is a legacy media-only alias of `/upload`. Relay defaults are 50 MiB images, 10 MiB GIFs, 500 MiB video and 100 MiB other files, not advertised in NIP-11; Groundhog enforces 25 MiB locally. One file per send; GET without a HEAD preflight; Open is offered only after an explicit local export. Forum comments can carry attachments; the New Post editor cannot.
- **Community administration (W12):** kind 9032 is owner-only; admins may remove ordinary members only; owner rows are protected; self-removal and self-role changes are refused by the relay. The icon change is read back from NIP-11. Invite management is limited to verified owners and admins, although Buzz lets a member revoke an invite they created.
- **Forum (W13):** posts and comments use plain content with NIP-10 thread tags; votes use `h`/`e` and `+` or `-`. Groundhog computes the tally from the latest vote per voter. Withdrawal is not implemented (`nostrc-dsdu3.21`).
- **Workspace actions (found by the composer-path UI test):** reactions and deletions in a Workspace appear only after relay evidence; generic NIP-29 keeps its optimistic behaviour. Archived channels offer no compose, edit, delete or react.
- **Release (W16):** version 0.14.0 on `feature/groundhog-buzz`; `origin/master` unchanged at `5399de531`, schema 16 free. Protocol review: `docs/reviews/groundhog-buzz-protocol-review-2026-12-10.md` (presence snapshot request must be a filter array; terminal AUTH closes release batch slots; stream thread reads wait for recoverable AUTH). Automated two-account smoke against Buzz 0.3.0 with membership enforcement passed every step except media, which was not run for lack of object storage. Full Groundhog suite on macOS at `3f334f6c5`: 152 pass, 6 skip, 1 fail (`groundhog-nip46-nak`, also failing at the base commit, `nostrc-6ctmo`).
- **Before merging to `master`:** the owner checks in `nostrc-dsdu3.22`.
