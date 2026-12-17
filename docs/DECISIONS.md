# Decisions

## uBlock Origin stays an MV2 extension, not a rewrite in the engine (2026-11-24)

- Chromium 158 still loads MV2 and allows `webRequestBlocking` for MV2 extensions on
  every platform, including Android.
- uBlock has about 67k lines of its own JS plus WASM. A C++ rewrite would fork the filter
  engine and lose upstream filter-syntax updates.
- If phone RAM turns out to be a problem, move only network-request matching into the
  engine and keep the rest as the extension.

## Android extensions: `is_desktop_android = true` (2026-11-24)

- `enable_desktop_android_extensions` alone fails `gn gen`: WebUI components assert on
  `is_desktop_android`.
- Side effects on phones: WebUI NTP, native URL overriding and WebUI theming on by default
  (`ChromeFeatureList.java`), plus about 30 C++ sites. Revisit after the first device run.

## uBlock loading

- Desktop: files next to the binary in `resources/enclave_ublock`, loaded as a component
  extension (no store updates, cannot be removed).
- Android: one uncompressed `assets/enclave_ublock.zip` in the APK, unpacked once per version
  into app data on the extension file thread. A `.pak` does not work: extension locales are
  read from disk.

## Theme

- Palette overrides go into the `kColorSys*` tokens right after the ui sys mixers
  (`ui/color/enclave_sys_color_mixer.h`), so Views and WebUI derive from it. A later mixer
  cannot cascade: recipes resolve against the mixers before them.
- `force-dark-mode` at startup: Enclave's design is dark only. Web pages also see
  `prefers-color-scheme: dark`.

## Sync through Shard, on Chromium's own sync engine (2026-11-26)

- Google's sync servers are unavailable to this build. Chromium's local sync backend
  (`LoopbackServer`) runs on each device and its entities are replicated through the
  Connector API of [Shard](https://github.com/SelfHold/shard). All
  data-type logic and merging stays upstream.
- Passwords go to Shard's own password store, not to our records, through the
  `passwords` scope Shard added for us ([Connector guide](https://github.com/SelfHold/shard/blob/main/docs/CONNECTOR.md) § 12).
- Details and order of work: `docs/SHARD.md`.

## Shard replication details (2026-11-26)

- Last writer wins per entity, by `(changed_ms, device)`, kept by the replicator (tombstones
  in LoopbackServer have no mtime). Records are rewritten only when their content hash
  changes, because every Shard write stays in the journals forever.
- History records are per week, so a flush rewrites one record, not every history shard.
- Passwords: a mirror between the login DB and Shard's password store instead of our
  own `PasswordStoreBackend`: far less code, and the login DB is the offline cache that Connector
  guide § 12.3 asks for anyway.
- chrome://shard is a string-served WebUI page, not a settings page in TS/Lit: no grit
  resources, cheap to rebase.

## App icon (2026-11-26)

- A monitor bezel around a dark `--hm-bg` screen with the cyan grid, HUD corner brackets and a
  glowing `--hm-accent` dot, all from the dark-only design palette. Square, small radius: the
  design has no rounded "app" feel.
- Rendered files replace the upstream Chromium icons at their own paths through the overlay,
  so no patch and no GN change. 16 px uses a pixel-aligned variant without the grid.
- Android: the foreground layer is opaque (upstream `ic_launcher.xml` puts it on white), and
  the screen stays inside the 66 dp safe zone so every launcher mask keeps the bezel.
- Not replaced: document, PDF, incognito and web store icons, and macOS (not a target yet).
- Linux desktop identity (2026-11-26): GNOME/KDE on Wayland take the dock icon from the
  `.desktop` file whose id equals the window's `app_id`, not from the PNGs in the binary.
  Upstream sends `chromium-browser`, which has no desktop file here, so the dock showed a gear.
  Patch 0016 makes the default id `enclave` (app_id, WM_CLASS, fallback shortcut icon);
  `./enclave.py desktop` installs `enclave.desktop` and hicolor icons into `~/.local/share`.
  `CHROME_DESKTOP` in `Exec` keeps builds without the patch matching too.

## Name: Enclave (2026-11-26)

- Users see "Enclave": a browser that keeps to itself and pairs only with its own sync,
  Shard.
- The internal prefix is `enclave` too (files, GN targets, C++ and Java symbols, the
  `Enclave Sync` profile directory). Renamed on 2026-11-27 as a clean break: profile data
  synced under the old names is not migrated.
- `./enclave.py apply` renames the product (`rebrand()`) instead of carrying a patch: a patch over
  `chromium_strings.grd`, its `.grdp` and 160+ `.xtb` files would conflict on every rebase.
  A translation id is a hash of the English text, so the step reads the old and new ids from grit
  and moves every translation to its new id. The share of untranslated strings stays as upstream.
- Kept as "Chromium": "The Chromium Authors" (copyright), the link to the Chromium project on the
  About page, ChromiumOS strings, `org.chromium.*` ids and the Android package name.
- The Linux user data directory is `~/.config/enclave` (cache `~/.cache/enclave`) since
  2026-11-29: `rebrand()` edits `data_dir_basename` in `chrome/common/chrome_paths_linux.cc` and
  stops the build if that line is gone. Profiles in `~/.config/chromium` are not moved
  automatically; move the directory by hand while the browser is closed. (The Linux app_id /
  WM_CLASS is `enclave` since patch 0016.)

## Profiles in Shard: one space per profile, matched by name (2026-11-26)

- The owner's choice: every browser profile syncs into its own space; profiles with the same
  name on different devices are one profile; passwords belong to a profile.
- The pairing is per device (Shard allows one per app and device), shared by profiles.
- Slots have their own ids, so a rename does not move data; a rename onto another slot's
  name merges the two.
- Untagged logins belong to no profile (owner, 2026-11-29): passwords live in the browser
  only with a profile tag. Before, they went to the oldest slot ("primary"), so one
  profile got every password made in Shard or imported there and the others none.

## Android: no Google sign-in (2026-12-03)

- Public Chromium registers no `AccountManagerDelegate` on Android (Chrome's comes from
  internal code), so `AccountManagerFacade` is `NullAccountManagerDelegate` and adding or
  listing accounts throws. With microG installed the Play Services checks pass anyway, and the
  first-run page offered "Add account to device", which crashed (first device run).
- Patch 0018: `AccountManagerFacadeProvider.isAccountManagerAvailable()`; without it
  `SigninManagerImpl.isSigninSupported` and the fullscreen sign-in page treat sign-in as
  unsupported. Desktop sign-in is unchanged. Sync on Android is Shard only.

## Android: MV2 `browserAction` schema (2026-12-03)

- Chromium 158 builds `browser_action.json` only with `enable_extensions`; desktop-android
  has `enable_extensions_core`, so the renderer knew the API from `_api_features.json` but had
  no schema and crashed when uBlock Origin (MV2, `browser_action`) loaded.
- Patch 0019 moves the schema into the common list. The functions
  (`extension_action_api.cc`) are already built on Android. `page_action.json` stays desktop
  only: uBlock does not use it.

## Android: the user picks the vault profile (2026-12-03)

- Profiles match by name, and Android has one unnamed profile ("Default"), so a phone made its
  own empty slot and never met the desktop profiles. The owner wants the phone to sync with a
  chosen desktop profile. chrome://shard on Android lists the vault's profiles plus "New
  profile"; see "Browser profiles" in `SHARD.md`.
- Switching between picked profiles clears the phone's synced data first rather than merging
  it: the owner switches the one phone profile between desktop profiles, and a merge would
  copy each profile's bookmarks and history into the next one. Nothing is lost: the old
  profile stays in the vault. The first pick still merges, so data made before sync is kept.

## Passwords: an older copy from the browser is not a change (2026-12-13)

- The password manager reads a site's logins when the page loads (`FormFetcherImpl` does not
  follow the store) and, after a filled form is sent, writes that copy back through
  `FormSaverImpl::Update` with the old `date_password_modified`. Shard stamps every new
  password with its own time, so the old password, once written, won on every device.
- The owner wants Shard and the browser to be equal peers: an edit in Shard must reach the
  browser and stay there. So a local password with an older date than the one last synced is
  taken as a stale copy: Shard's login is applied again and only the use counters go to Shard.
  An equal date is not enough to tell, and counts as a change.
