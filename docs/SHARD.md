# Sync through Shard

Enclave syncs browser data and passwords through [Shard](https://github.com/SelfHold/shard), a
serverless, encrypted file sync with a password safe.

Status (2026-11-26): steps 1–9 written. Linux: unit tests pass, `chrome` not rebuilt since
step 2. Android: first full build running, not run on a device yet. See "Order of work" and "Open issues".
Contract: the [Connector guide](https://github.com/SelfHold/shard/blob/main/docs/CONNECTOR.md) (Connector API v1 with the `passwords` scope,
§ 12; "CONNECTOR.md § N" below and in code comments means that file). Shard's
`proto/connector.proto` is copied into `src_overlay/components/enclave_shard/proto/`.
Pinned Chromium: 158.0.8127.88.

## Decisions taken by the owner (2026-11-26)

- Chrome Sync with Google servers does not work in this build. Sync goes through Shard.
- We keep Chromium's own sync engine and replace only its server: the local sync backend
  (`LoopbackServer`) runs on every device and copies its entities to Shard.
- Data: every type the engine can sync, history included.
- Passwords are **not** kept in our records. They go to Shard's own password store
  (see "Passwords").
- Desktop transport: our own minimal gRPC client over h2c, built on the HTTP/2 code that
  is already in the tree (quiche). No `third_party/grpc`.

## How it fits together

```
 Chromium sync engine (SyncServiceImpl, unchanged data-type code)
        │  ClientToServerMessage (commit / get_updates)
        ▼
 LoopbackConnectionManager ──▶ LoopbackServer   (local replica, profile.pb)
                                   │ entity committed / imported
                                   ▼
                          EnclaveShardReplicator  (new, src_overlay)
                                   │ Put / Get / Watch (app id "enclave")
                                   ▼
             ShardConnector: desktop = h2c gRPC; Android = AIDL via JNI
                                   ▼
                              shardd / Shard app
```

Patch 0009 (`local-sync-backend`) does the engine side:

- `kEnableLocalSyncBackend` defaults to true on desktops (Android: false until step 6;
  `sync_service_factory.cc` only honours it on Win/Mac/Linux anyway).
- Backend file on Linux/Mac: `<user data>/<profile>/Enclave Sync/profile.pb` (upstream has
  a default only on Windows, the roaming profile).
- `kSyncMigrateLoopbackServerBookmarksToClientTagHash` on by default.
- In local mode the configure context reports a consumer account
  (`kConsumerNotWellKnown`); upstream leaves it `kPending`, which keeps HISTORY and
  CONTACT_INFO stopped forever.
- Local-sync support (`data_type.cc`): HISTORY, HISTORY_DELETE_DIRECTIVES and CONTACT_INFO
  turned on; PASSWORDS and WEBAUTHN_CREDENTIAL turned off, so passwords never enter
  `profile.pb` (they go to Shard's password store, step 8).
- Local sync starts by itself: `GetSyncAccountStateForPrefs()` treats it as a syncing user
  and `ConfigureDataTypeManager` skips the "setup complete" check for it.
- In local mode `SyncServiceImpl` gets no `IdentityManager`: sync does not depend on the
  Google account. Google sign-in stays for Google web services only.
- Payment cards: Chromium never syncs local cards (only Google Pay's server cards, which
  need Google). Syncing them would be a data type of our own; not planned yet.
- Android: the Java sync settings expect an account. Patch them to show the Shard
  state. Check this first, before any other Android work.

## Replicating LoopbackServer through Shard

Each device has its own LoopbackServer. Store birthday, progress markers and version
counters stay per device and are never uploaded. Only entities are uploaded.

- **Entity ids are the same everywhere.** Client-tagged types have deterministic ids
  (client tag hash); bookmarks too, with the feature above (patch 0009).
- **Keystore key** is the same on every device: `HKDF-SHA256(AppKey, "enclave-keystore-v1")`
  instead of `RandBytes` in `LoopbackServer::GenerateNewKeystoreKey`. The Nigori entity is
  replicated like any other, so every device decrypts the same data. Before pairing the
  server has a random key; when sync via Shard is switched on, the replicator stops
  the engine, recreates `profile.pb` with the derived key (new store birthday) and lets
  the client merge its local data into it, as after a server reset (step 3).
- **Import:** an entity from another device gets a new local version (`version_ + 1`), so
  the client receives it in the next GetUpdates. Then `SyncService::TriggerRefresh` for
  its type: a push without GCM.
- **Merge of concurrent writes (§6.2):** union by entity id; for one id the one with the
  larger `(mtime, version id)` wins. Tombstones are kept 90 days.
- **Vault id changed:** stop replicating, keep the local replica, ask the user.

### Browser profiles (2026-11-26)

Each browser profile syncs into its own space; profiles with the same name on different
devices share it.

- One pairing per device for all profiles (`<user data>/Enclave Sync/pairing.json`, 0600,
  `SharedPairing`): Shard keeps one pairing per app and device, so a second pairing
  would revoke the first. Pairing in one profile pairs the device; the pairing is given up
  (`Unpair`) only when the last profile with sync on switches it off.
- Record `profiles` (`ProfileSlots`): slot id (8 hex), name, created / renamed times.
  Switching sync on in a profile takes the slot with the same name (trimmed, case-folded),
  or makes a new one. A rename here renames the slot, or, if another slot already has
  the new name, joins it (the local server is reset with that slot's key and merges in).
  A rename on another device is kept as it is. Concurrent versions merge by id; the newest
  name wins.
- Android (2026-12-03): one browser profile and no profile names, so the user picks the
  vault profile on chrome://shard (`ShardController::set_choose_profile`, `ChooseProfile`).
  With sync on and nothing picked, the controller only lists the slots and makes none. The
  pick is kept in `shard_state.json` (`chosen_name`); browser renames are ignored. A pick
  forgets the previous slot first, so it joins by name or makes a new slot and never renames
  the old one, which other devices share. On the first pick the local server takes the new
  slot's data and merges in its own, as on a desktop join. A switch from one picked profile
  to another clears the phone's copy instead (bookmarks, history, autofill, reading list; not
  passwords, which are Shard's store there, and not open tabs): the old replicator flushes
  and stops, the local server is reset with a random key, then the browser deletes
  (`ClearLocalDataCallback`), then the new slot is resolved. The random key makes the next
  replicator start reset the server whatever the slot, so the client's deletions never
  leave the device. `clear_pending` in `shard_state.json` repeats the clearing after a
  restart in the middle of it.
- A profile's records are `p/<slot>/meta`, `p/<slot>/t/...`, `p/<slot>/h/...`,
  `p/<slot>/s/...`. The keystore key is per slot: `HKDF(AppKey, "enclave-keystore-v1/" + slot)`.
- The 256-record limit is shared: the replicator counts the other profiles' records.
- Passwords: Shard's password store is one per vault, so every login the browser
  writes carries the label `labels["enclave.profile"] = <slot>` (CONNECTOR.md § 12.5),
  and the same value in `extra` for a Shard without labels; the label wins when both are
  there. Shard shows the label with the profile's name (record `shard.labels`, below),
  filters by it, and the user can move a login to another profile there. A profile mirrors only its own logins;
  untagged logins (made in Shard, other apps) belong to no profile and are never shown in
  the browser (2026-11-29; before that they went to the slot created first). A login
  mapped untagged by an older build is dropped from the profile's login DB, unless it
  was changed locally: then it is written to Shard as a new login with the tag.
  To bring passwords into a profile, import them there (CSV in chrome://password-manager).
- chrome://shard shows the profile's slot ("Work") and its share of records.

### Records (limit: 256 records, 256 KiB each, every write kept forever)

Every write stays in Shard's journals forever, so records are rewritten rarely and
only when their content changed. Values are a `Shard` proto (list of `SyncEntity` +
mtime + device), zlib-compressed.

| Key | Contents | Written |
|---|---|---|
| `profiles` | profile slots (`ProfileSlots`), not under a prefix | on enable / rename |
| `shard.labels` | JSON for Shard: the name of every slot (`enclave.profile` label values), not under a prefix | when a slot name changes |
| `meta` | format version, list of shards | on shard layout change |
| `t/<type>/<n>` | entities of one type, `n = hash(id) % shards(type)` | 60 s after a change |
| `h/<yyyy>-W<ww>` | history visits of one ISO week | at most every 4 h and at exit |
| `s/<device>` | this device's open tabs (sessions) | at most every 15 min and at exit |

- The number of shards per type doubles when one would pass 192 KiB (rehash, one write per
  shard).
- History: 12 weeks are kept in Shard (at most ~12 records). Older weeks are deleted
  from Shard only; local history stays as it is. A week bigger than 256 KiB keeps the
  latest visits and drops the oldest.
- Budget: about 200 records for `t/` and `h/`, the rest for `s/` and `meta`. If the budget
  runs out, stop writing new shards and show an error in settings. Never drop data quietly.

## Connector client

- App id `enclave` (the browser is called Enclave in Shard). App name `Enclave`, pairing description
  `"Enclave <version> on <os>"`, e.g. "Enclave 158.0.8127.88 on Linux".
- Desktop: the token goes into `<profile>/Enclave Sync/shard_state.json` (mode 0600),
  never synced. The daemon is found through `<config dir>/selfhold/shard/connector.json`
  (Linux: `$XDG_CONFIG_HOME`), read again on every
  connect; Hello is retried every 30 s while Shard is not running.
- h2c: unix socket (`net::UnixDomainClientSocket`) or `127.0.0.1:port`, HTTP/2 through
  quiche `OgHttp2Adapter`, gRPC framing (5-byte prefix) and `grpc-status` trailers by hand.
  Unary calls plus the one server stream (`Watch`).
- Android: AIDL files from the Connector guide, appendix B, a Java bridge bound to
  `dev.selfhold.shard`, and JNI into the same C++ `ShardConnector` interface.
  `<queries>` entry in the manifest.
- States (§4): `READY`: replicate; `OFFLINE`: queue writes; `LOCKED`: settings show
  "Unlock Shard"; `NO_VAULT` / not running: local sync only, nothing leaves the device.

## UI

chrome://shard (desktop and Android): status per vault state, the pairing code
(`123 456`) while Shard waits for the user, records used, last write, passwords scope,
"Stop sync" (`Unpair`) and "Remove synced data from Shard" (`Delete` of every record).
Plain HTML/JS served from strings (no grit), with Enclave's dark-only design tokens and a
phone layout below 768 px. UI strings are English only. Reached from a
row in chrome://settings/people and in Android main settings.

## Passwords

Passwords live in Shard's own password store ([Connector guide](https://github.com/SelfHold/shard/blob/main/docs/CONNECTOR.md) § 12), never in Enclave
records. Pairing asks for the `passwords` scope next to the records.

- The replicator ignores `PASSWORDS`, `INCOMING_PASSWORD_SHARING_INVITATION`,
  `OUTGOING_PASSWORD_SHARING_INVITATION` and `WEBAUTHN_CREDENTIAL`.
- Browser side: our own `PasswordStoreBackend` on the login methods, with the local login
  DB as the offline cache, kept in step through `ListChanges` and `Watch` (§ 12.3).
- Chromium-only fields (`scheme`, password issues, form signatures) go into `extra` under
  `enclave.*` keys.
- `TouchLogin` on every fill: Shard keeps the use counters per device.
- A conflict copy (`<id>~<op id>`) is an ordinary second login: the user sees both.
- Older copies (2026-12-13): the password manager keeps the logins a page read when it loaded
  and, after a filled form is sent, writes that copy back with new use counters. A local
  password with an older `date_password_modified` than the one last synced
  (`IsOlderPasswordCopy`) is such a copy, never a change: Shard's version stays (desktop:
  applied again to the login DB; Android: the write becomes `TouchLogin`). A password set in
  the browser always gets a new date. Retries after `ABORTED` use the same merge rule
  (`LocalWins`) instead of re-applying the local change.

### Passwords on Android (decided 2026-11-26)

Chromium 158 compiles no login DB on Android: the profile store is Google Play Services
or, without them, `PasswordStoreEmptyBackend`. So the mirror has nothing to mirror, and
the owner chose a backend directly on Shard instead of bringing the login DB back.

- `ShardPasswordBackend` (`enclave_shard_password_backend.{h,cc}`) is the profile
  store's `PasswordStoreBackend` on Android (patch 0015, `password_store_backend_factory.cc`).
  It loads the profile's logins with `ListLogins(data)` into memory, follows `Watch` through
  `ListChanges` + `GetLogins`, and writes every change with `PutLogin` / `DeleteLogin`
  (CAS on the revision; one retry on top of a re-read after `ABORTED`). Fills only move the
  use counters: `TouchLogin`, no new revision.
- No copy of the secrets on disk: Shard keeps its own copy on the device and answers
  while offline (§ 12.4). Without a usable connection (sync off, no `passwords` scope,
  Shard locked or not installed) the store is empty and writes fail.
- Profiles as on desktop: the backend sees only its slot's logins (never the untagged ones)
  and tags every write with `enclave.profile`.
- Two Shard entries with the same Chromium key (a conflict copy): one is shown, the
  other stays hidden until the first is gone.
- Joining: `EnclaveShardService` cannot depend on the password store on Android
  (SyncService already depends on it), so the controller and the backend meet in
  `ShardPasswordLink`, keyed by profile directory.
- The account store (Google account) uses the empty backend.
- Saving needs a settings service: patch 0015 uses the desktop, pref-based
  `PasswordManagerSettingsServiceImpl` instead of the Play Services one.
- Managing passwords happens in Shard: "Passwords" in settings opens the Shard app
  (`PasswordManagerHelper.showPasswordSettings`); the "Google Password Manager stopped
  working" subtitle is gone.
- Tests: `ShardPasswordBackendTest.*` in `enclave_password_mirror_unittests` (Linux).

## Order of work

1. Connector client on desktop (h2c + gRPC) with a test against a fake server. **Done**
   (2026-11-26): `components/enclave_shard` (`ConnectorClient`, `GrpcTransport`,
   `H2cConnection`), tests in `enclave_shard_unittests` (target added to `gn_all` by
   patch 0008):
   ```bash
   autoninja -C out/Enclave-linux enclave_shard_unittests
   systemd-run --user --scope -p MemoryMax=1G -p MemorySwapMax=0 --quiet \
     out/Enclave-linux/enclave_shard_unittests --test-launcher-jobs=1
   ```
   `ConnectorInteropTest.DISABLED_RealDaemon` runs against a real shardd (set
   `ENCLAVE_SHARD_CONNECTOR_JSON`, add `--gtest_also_run_disabled_tests`). Checked
   against shardd `dev` without a vault: Hello, UNAUTHENTICATED on Get and Watch.
2. Local sync backend on Linux: prefs, profile path, bookmark ids. **Done** (2026-11-26,
   patch 0009). Checked with a headless build on a fresh profile: sync starts by itself,
   `Default/Enclave Sync/profile.pb` gets device info, prefs, Nigori, a seeded bookmark with
   a client-tag-hash id, open tabs (SESSIONS) and visits (HISTORY). The shared keystore
   key moved to step 3: it needs AppKey, so it is set when sync via Shard is switched on.
3. Replicator. **Written**: `replicator.{h,cc}`, `loopback_bridge.{h,cc}` (patch 0010
   makes LoopbackServer a `LoopbackReplica`), `proto/enclave_records.proto`. The keystore key
   comes from AppKey; on the first start with it the server is reset and takes the vault's
   entities in the same task, before the client syncs again. Change times live in
   `Enclave Sync/shard_index.pb`. Tests: `ReplicatorTest.*` (two devices on an in-memory
   store, `fake_record_store.{h,cc}`).
4. Pairing and UI. **Written**: `shard_controller.{h,cc}` (Hello, pairing with the
   `passwords` scope, Watch with backoff, vault id check, state file
   `Enclave Sync/shard_state.json` 0600), `chrome/browser/enclave/shard/` (KeyedService,
   registered by patch 0011), chrome://shard (`chrome/browser/ui/webui/enclave_shard/`,
   patch 0012, also a "Sync via Shard" row in chrome://settings/people).
5. History and sessions limits: in the replicator (weekly `h/w<week>` records, 12 weeks,
   written every 4 h; `s/<device>` every 15 min; other records 60 s after a change).
6. Android. **Written, not compiled**: `chrome/browser/enclave/shard/android/` (AIDL copies,
   `ShardConnectorBridge.java`, JNI transport), patch 0013 (manifest `<queries>`, local
   sync enabled in `sync_service_factory.cc`, settings row opening chrome://shard),
   0004 (Java target in `chrome_java`), 0009 (local sync on by default everywhere).
7. Windows: dropped. Windows is no longer a target; leftover Windows code paths are not
   maintained.
8. Passwords. **Written**: `enclave_password_mirror.cc` + `enclave_password_conversion.{h,cc}`
   (tests: `enclave_password_mirror_unittests`). Not a `PasswordStoreBackend`: the login DB
   stays the backend and the mirror keeps it in step with § 12 (ListChanges cursor,
   CAS, TouchLogin for fills, Chromium fields in `extra` as `enclave.*`). Mapping in
   `Enclave Sync/shard_logins.json` (no passwords in it).

9. Android passwords. **Written**: `ShardPasswordBackend`, `ShardPasswordLink`,
   patch 0015 (see "Passwords on Android"). Unit tests pass on Linux; not run on a device.

## Open issues

- **Android passwords:** with Shard locked there is no autofill and saving fails (the
  prompt is lost); a pending-writes queue would need secrets kept somewhere. Passwords
  exported to CSV by the login-DB deprecation flow of upstream are not imported.
- **Android sync toggles:** per-type toggles in Android sync settings call
  `SetSelectedType` without an account and do nothing (`DUMP_WILL_BE_NOTREACHED` in DCHECK
  builds). Type choice should move to chrome://shard.
- **Passkeys** (WEBAUTHN_CREDENTIAL) are not synced: § 12 has no passkeys.
- **Password mirror limits:** a password changed while the mirror is off without a date
  change is missed; a login deleted while the mirror is off comes back from Shard.
- **Watch gaps:** after a reconnect the replicator re-reads every record (up to 64 MiB);
  fine for a local daemon, but slow on Android if records are large.
- Not run yet: a real two-device test through shardd, Android builds on a device,
  `components_unittests` for the touched upstream tests (`data_type_unittest.cc`).
