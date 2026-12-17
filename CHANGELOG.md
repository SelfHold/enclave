# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).
Enclave has no version of its own: a version is the Chromium release it is built on plus a
package release, `<Chromium version>-<release>`. The release starts at 1 for every Chromium
release and goes up by one with each of our own changes on the same Chromium.

## [Unreleased]

## [158.0.8127.88-5] - 2026-12-13

### Fixed

- **A password changed in Shard came back with its old value.** After a password change in
  Shard, signing in on a page loaded before the change made the browser write its old copy
  back, and Enclave sent that copy to Shard as a new password. Now an older copy keeps Shard's
  password and only counts the use. When the password changes on both sides at once, the
  later change wins, also on a retry after a conflict. Desktop and Android.

## [158.0.8127.88-4] - 2026-12-08

### Added

- **Profile choice on Android.** chrome://shard on a phone lists the profiles of your other
  devices: pick one to sync with it, or make a new one. Until then nothing syncs, and the phone
  no longer creates an empty profile named "Default". Switching to another profile later (after
  a confirmation) replaces the phone's bookmarks, history, autofill and reading list with that
  profile's, instead of merging them in; the old profile stays in Shard as it was.

### Fixed

- **Android: crash on "Add account to device".** Google sign-in is not offered on Android: this
  build has no account manager, and microG made the first-run page think it had. The page
  shows only "Continue"; sync goes through Shard (Settings, "Sync via Shard").
- **Android: uBlock Origin's renderer crashed** with "Unknown API browserAction". The MV2
  `browserAction` schema is now built on Android too.

## [158.0.8127.88-3] - 2026-12-02

### Added

- **Profile name in the window title** (Linux). With more than one profile, a browser window
  is titled `<page> - <profile> Enclave`, so windows of different profiles can be told apart
  in the task switcher. With one profile, and in a guest window, the title stays as it was.

## [158.0.8127.88-2] - 2026-11-30

### Changed

- No changes to the browser: the same build as 158.0.8127.88-1, packaged again.

## [158.0.8127.88-1] - 2026-11-30

The first packaged version, built on Chromium 158.0.8127.88. Not published as a release:
Enclave is built from source by whoever uses it.

### Added

- **Chromium without tracking.** Off or removed: UMA/UKM and crash upload, RLZ, the Google
  updater, Finch (variations seed and field trial configs), Gemini in Chrome, optimization
  guide hints and model downloads, server-side AI and page text extraction, the on-device
  model service, local UKM and the segmentation platform, Topics and Attribution Reporting,
  network time queries to Google, the Discover feed and NTP promos, autofill server votes,
  Remoting, WebXR, Network Error Logging and the Hangouts services extension. Google sign-in
  (for Google web services), search suggestions and page preloading are kept on purpose.
- **Private first-run defaults** (desktop): Safe Browsing, hyperlink auditing (`<a ping>`),
  alternate error pages and the default-browser check are off; no first-run UI and no
  bookmark import. No infobar about missing Google API keys.
- **uBlock Origin 1.74.0 built in** (Manifest V2) on Linux and Android, as a component
  extension that cannot be removed and never updates from the store.
- **Dark only.** One dark palette of design tokens for the browser UI, the Android UI and
  Enclave's own pages; web pages see `prefers-color-scheme: dark`. On Android the palette
  replaces Material You colors.
- **Enclave branding**: own name and icons. On Linux the app id, `WM_CLASS` and icon name are
  `enclave`, and the user data lives in `~/.config/enclave` (cache `~/.cache/enclave`).
  Profiles in `~/.config/chromium` are not moved: move the directory by hand while the
  browser is closed.
- **Sync through Shard** instead of Google's servers. Chromium's own sync engine runs against
  a local backend on each device, and its data is replicated through Shard's Connector API:
  bookmarks, history, open tabs, settings and the other synced types. Sync is opt-in on
  chrome://shard (also reached from chrome://settings/people and Android settings), which
  shows the state, the pairing code, the records used and the last write, and can stop sync
  or remove the synced data from Shard. The browser works without Shard.
- **Profiles in Shard**: each browser profile syncs into its own space, shared by profiles of
  the same name on other devices. One pairing per device serves every profile.
- **Passwords in Shard's password safe**, never in sync records. On desktop the login
  database stays as the offline copy; on Android the browser reads and writes Shard
  directly, and "Passwords" in settings opens the Shard app. Each login carries the profile
  it belongs to as a label that Shard shows with the profile's name; a login can be moved to
  another profile in Shard. Logins made in Shard itself or by other apps belong to no
  profile and are not shown in the browser: to bring passwords into a profile, import them
  there (CSV in chrome://password-manager).
- **Linux packages**: deb, rpm and Arch, installing into `/opt/selfhold/enclave` with a
  system-wide launcher.

[Unreleased]: https://github.com/SelfHold/enclave/commits/main
