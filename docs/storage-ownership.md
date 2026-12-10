# Account store ownership

An account's SDK data lives in `<app data>/<slug>/matrix-rust-sdk-store/`
(`src/storage/AppDataPaths.cpp`, `kRustStoreName`). Account removal
(`removeAccountRustState`) closes the SDK stores and deletes that directory, so
every row below marked *yes* under **Account removal** goes with the account.
"Only copy" asks whether the data can exist nowhere else: a *yes* means losing
it loses user data, not a re-download.

| Directory / database | Creator | Key owner | Cleanup route(s) | Only copy | Account removal | Source anchor |
|---|---|---|---|---|---|---|
| `matrix-sdk-state.sqlite3` (+`-wal`, `-shm`), including `send_queue_events` and `dependent_send_queue_events` | matrix-sdk-sqlite through `mediastore::open_account_stores` | none (no store cipher) | SDK close only; no periodic delete | yes: unsent request content and queue metadata, but no attachment bytes | yes | `rust/src/mediastore.rs:open_account_stores` |
| `matrix-sdk-crypto.sqlite3` (+`-wal`, `-shm`) | matrix-sdk-sqlite through `mediastore::open_account_stores` | none (SDK's own at-rest format) | SDK close only; no periodic delete | yes: Olm account and Megolm sessions cannot be fetched again | yes | `rust/src/mediastore.rs:open_account_stores` |
| `cache/` and `cache/CACHEDIR.TAG` | `cachelayout::create_cache_dir` | none | A tag-aware backup or cleaner may delete the whole tree; `cachelayout` removes it only when a failed migration left it empty | no: only the event cache and re-fetchable kept media files; the media store is outside it | yes | `rust/src/cachelayout.rs:create_cache_dir` |
| `cache/matrix-sdk-event-cache.sqlite3` (+`-wal`, `-shm`, `-journal`) | matrix-sdk-sqlite, placed by `cachelayout` | none | `cachelayout::migrate_event_cache` drops damaged or stale copies; the SDK event-cache clear; account removal | no: refetched from the homeserver (encrypted rooms need the crypto store) | yes | `rust/src/cachelayout.rs:migrate_event_cache` |
| `lightning-media-store/`: `matrix-sdk-media.sqlite3` (+`-wal`, `-shm`) and `lightning-key-id` | `mediastore::ensure_marked` and matrix-sdk-sqlite | the C++ `mediaStoreKey` secret (32 bytes, per account), handed over by `mx_rust_set_media_store_key` | SDK `clean()` under the retention policy (pinned rows survive); preserved in place when the key is missing, unreadable or belongs to another key; account removal. `cachelayout::migrate_media_out_of_cache` moves an older `cache/lightning-media-store/` here with one rename and never deletes a copy | mixed: yes for an attachment the send queue has not uploaded, no for received media | yes | `rust/src/cachelayout.rs:migrate_media_out_of_cache`, `rust/src/mediastore.rs:prepare`, `src/matrix/MediaStoreKey.cpp:resolve` |
| `cache/lightning-media-files/` | `mediafiles::write` | none (plaintext; never from an encrypted room) | `mediafiles::trim` on every open (60 days unused, 1 GiB total); `rooms::clear_kept_media` through `mediafiles::clear`; account removal | no: refetched from the homeserver | yes | `rust/src/mediafiles.rs:write` |
| Legacy plaintext `matrix-sdk-media.sqlite3` (+`-wal`, `-shm`) in the store directory | the old SDK media store | none | `mediastore::legacy_state`: kept and used while it holds a pinned row, whatever its `last_access`; removed only when it is a readable idle store with no pinned row; damaged files and lone sidecars are preserved; account removal | mixed: yes while it holds a pin for an unuploaded attachment | yes | `rust/src/mediastore.rs:legacy_state`, `rust/src/mediastore.rs:plan` |
| `lightning-search.sqlite3` (+`-wal`, `-shm`) | `localsearch` | none | rebuilt from the local timeline; account removal | no: derived from events the client already has | yes | `rust/src/localsearch.rs:INDEX_FILE` |
| `lightning-index-all.json` | `indexall` | none | progress file, rewritten; account removal | no | yes | `rust/src/indexall.rs:PROGRESS_FILE` |
| `lightning-homeserver-url`, `lightning-store-layout` | `lib.rs`, `cachelayout::write_atomically` | none | written atomically; `lightning-store-layout` is `durable-media-v2` after the media-store move, otherwise an older value or absent; account removal | no | yes | `rust/src/lib.rs:resolved_homeserver_path`, `rust/src/cachelayout.rs:write_atomically` |

## Temporary preparation and scratch files

| Directory / file | Creator | Key owner | Cleanup route(s) | Only copy | Account removal | Source anchor |
|---|---|---|---|---|---|---|
| `lightning-stripped-*/`, holding stripped image copies under the queued entry's original filename | `ImageSendPrep::nextSub` and `ImageSendPrep::run`, through `ScratchFile` | none | `ImageSendPrep::finished`/`discard`, the destructor's `releaseAll`, `portable::cleanStaleTempDirs` at the next start, the OS temp cleaner | mixed: the only copy of the stripped rendition, never of the user's original; a removal before dispatch loses that queued send | no: session scratch, not account-scoped | `src/media/ImageSendPrep.cpp:nextSub` |
| `lightning-animated-*/` (also holds playable files) and the `lightning-*` scratch directories under `mediaScratchRoot()`: crop, voice, SVG raster/send, sticker republish | `MediaBridge`, `PlayableFileWriter`, `ImageCropper`, `VoiceRecorder`, `SvgRasterJob`, `StickerPackManager` | none | per-owner release, `portable::cleanStaleTempDirs` at the next start, the OS temp cleaner | no: decrypted previews and conversions of media that is fetched again | no | `src/storage/PortableMode.cpp:mediaScratchRoot` |
| Unprefixed `QTemporaryDir` in the system temp directory, holding `.gif` preview files | `GifPreviewCache::store` | none | deleted with the cache/process; not covered by `cleanStaleTempDirs` | no | no | `src/gif/GifPreviewCache.cpp:store` |

`ScratchFile` (`src/storage/ScratchFile.h`) is a writer for these scratch
directories, not a storage location: it renames a complete file over the target
and leaves nothing when cancelled.

## Recorded exposure

- `lightning-media-store/` now sits in the account store directory, outside
  `cache/`; the placement fixture
  `cachelayout::tests::rel_s03::media_store_lives_outside_disposable_cache`
  records it. Installs migrated by an older build keep it beneath `cache/`
  until the reverse move in `cachelayout` finishes.
- The ordinary SDK clean (`matrix-sdk-sqlite` `media_store.rs`, `clean_inner`)
  deletes only rows with `ignore_policy IS FALSE`, so the zero-size policy in
  `rooms::clear_kept_media` preserves pinned rows. The fixture
  `mediastore::tests::rel_s01::queued_attachment_pin_survives_sdk_clean` records
  that, and that an unpinned row is evicted.
- A tag-aware cleaner that deletes `cache/` as a tree, or a user deleting that
  directory, no longer removes the media store. No such loss was reproduced;
  the fixtures assert placement and SDK-clean behaviour, not a deletion by an
  external tool.

## Layout marker and downgrade

`lightning-store-layout` holds `durable-media-v2` once the media store is
outside `cache/`. `split-cache-v1`, or no marker, marks an older layout: the
media store is moved out of `cache/` with one directory rename at the next
start, before any store opens, under the profile and store ownership lock. A
failed rename leaves the old location authoritative and is retried at the next
start; nothing is deleted.

If both `lightning-media-store/` and `cache/lightning-media-store/` exist,
the layout is ambiguous: both copies are kept, neither is opened, and
`mx_rust_media_store_state` reports `layout_blocked`. The state repeats until
the copies are reconciled. A layout marker names a version; it is not proof
that either directory owns this store, so even `durable-media-v2` does not
break the tie.

A marker this build does not understand, or one it cannot read, is also
blocked: nothing is migrated or rewritten and the existing copies stay where
they are. A cache directory or media path whose existence cannot be read is
treated the same way: no competing store is created and neither location is
moved or deleted. A media path that exists but is not a directory (a symlink,
a file or another special file) is not used: both locations are preserved and
the media store reports `layout_blocked`.

A marker that is not exactly `durable-media-v2` or `split-cache-v1` (a partial
write, or an unreadable file) is treated as no durable marker. If both media
store locations exist, the layout stays blocked and neither copy is touched.

An older binary does not know this layout. Its own migration moves
`lightning-media-store/` back beneath `cache/` and rewrites the marker to
`split-cache-v1`, so the store is in the disposable tree again until the next
start of a version that knows `durable-media-v2` moves it out. If a downgrade
leaves both locations, the newer version reports `layout_blocked` and deletes
neither copy.

## Media-store preservation decisions

`mediastore::plan(legacy, have_key, disk)` decides the session from the legacy
plaintext state, whether a key was handed over, and the keyed store's marker.
No decision deletes a pinned row or a keyed store; account removal is the only
destructive path.

| Legacy plaintext | Key this session | Keyed store on disk | Decision | Session media | Plaintext store |
|---|---|---|---|---|---|
| pending / unknown / **abandoned** (pinned, any age) | any | any | `migration_pending` | legacy store, so the upload can finish | preserved |
| damaged, or only sidecars | none (locked, unreadable or no credentials) | any | `unreadable_preserved` | memory | preserved |
| absent | none | any | `temporarily_unavailable` | memory | absent |
| idle (no pinned row) | none | any | `temporarily_unavailable` | memory | removed |
| absent / idle / damaged / sidecars | present | nothing or this key | `ready` | keyed store | idle removed; damaged/sidecars preserved |
| absent / idle / damaged / sidecars | present | marked for another key | `key_mismatch_preserved` | memory | idle removed; damaged/sidecars preserved |
| absent / idle / damaged / sidecars | present | unmarked, or unreadable | `unreadable_preserved` | memory | idle removed; damaged/sidecars preserved |

A keyed store whose marker matches but which the SDK cannot open is kept
unchanged and reported as `unreadable_preserved`; the session uses memory.
The same applies to a readable key-ID marker that is not 32 hex digits (empty,
truncated or malformed): it is not proof of another key, so the store is
preserved and reported unreadable. Only a well-formed different id is
`key_mismatch_preserved`. Opening an `Unknown` legacy path that the SDK cannot
open likewise keeps the bytes and falls back to memory. A readable pinned store
still opens as `migration_pending` so its upload can finish.

The state strings `ready` (`encrypted_admits`/`encrypted`), `migration_pending`,
`temporarily_unavailable`, `key_mismatch_preserved`, `unreadable_preserved` and
`layout_blocked` are returned by `mx_rust_media_store_state` and carry no path
or key material.
A preserved store stays in place for the key it belongs to: restoring that key
makes it readable again. Until then media is kept in memory, not re-keyed.
A legacy store whose state cannot be read (for example it is locked or its
database path is not a file) is tried once; if it still cannot be opened, the
bytes are preserved and the session reports `unreadable_preserved` rather than
failing the account open.

## Cache clearing and account removal

`rooms::clear_kept_media` (and `mx_rust_media_cache_clear`) runs the SDK's own
clean under a zero-size retention policy, then restores the normal policy. The
SDK deletes only rows with `ignore_policy IS FALSE`; a row the send queue
pinned for an upload survives, and the whole `lightning-media-store/`
directory and its `lightning-key-id` are never deleted by cache clearing.
Account removal is the only path that deletes the media store, together with
the rest of the account store directory.

## Memory sessions and durable enqueue

`media_store_state` (`mx_rust_media_store_state`) reports a memory session as
`memory`, `temporarily_unavailable`, `key_mismatch_preserved`,
`unreadable_preserved` or `layout_blocked`, according to why no on-disk store
can be used. All five have `Active::persists() == false`; consumers must not
infer durability merely because the state is not `memory`. In these states
nothing the SDK enqueues for media is durable: the session cannot promise an
attachment survives quit or restart, and the state string never claims otherwise.
The send-side refusal or "session only"
labelling is the outbox task's decision; this contract only fixes that a
memory session is reported as such, not as `encrypted` or `ready`, and that no
plaintext store is created or deleted to make the state look durable.

## Fault evidence

In-process Rust fixtures (no subprocess, no real full disk):

- legacy plaintext store with a pending upload, including a missing key:
  `mediastore::tests::the_old_store_is_read_for_unsent_attachments`,
  `a_locked_keyring_keeps_a_fresh_unsent_attachment_available`,
  `an_unsent_attachment_survives_the_upgrade`;
- pinned item older than the old seven-day window:
  `mediastore::tests::stale_pinned_legacy_item_is_preserved`;
- mismatched key id: `mediastore::tests::key_mismatch_preserves_old_store`;
- missing key with an encrypted pending payload, then key recovery:
  `mediastore::tests::without_a_key_nothing_is_written_and_nothing_is_deleted`;
- unreadable or locked legacy store:
  `mediastore::tests::rel_s05::an_unreadable_legacy_store_is_preserved_and_the_session_stays_in_memory`,
  `mediastore::tests::rel_s05::a_locked_legacy_store_is_preserved_and_the_session_stays_in_memory`;
- a legacy store is never reported as encrypted:
  `mediastore::tests::rel_s05::a_pending_plaintext_store_is_never_reported_as_encrypted`;
- partially written layout marker:
  `cachelayout::tests::rel_s05::a_partially_written_layout_marker_preserves_both_media_stores`;
- read-only/permission-denied media move through the existing rename-failure
  hook, with payload readback and the session category before and after retry:
  `cachelayout::tests::rel_s05::a_read_only_media_move_preserves_the_pending_payload_and_state`;
- write error at the layout marker, then retry:
  `cachelayout::tests::rel_s05::a_layout_marker_write_failure_keeps_every_store_and_is_retried`;
- media store open while migration would run:
  `cachelayout::tests::rel_s05::an_open_media_store_is_not_moved_out_of_the_cache`,
  `cachelayout::tests::nothing_moves_under_a_store_this_process_holds`;
- two accounts opening during migration:
  `cachelayout::tests::rel_s05::two_accounts_opening_together_keep_their_own_store_and_key`;
- healthy new install at the new location:
  `cachelayout::tests::a_fresh_install_opens_its_caches_in_the_cache_directory`.

NOT TESTED live: real Windows file locking, a real full disk, power loss
during a rename, a tag-aware cleaner deleting `cache/` externally, and a
migration of a real account profile. The marker-write fixture injects the
error by making the marker path unreadable as a file; it does not fill a disk.

The added read-only-move fixture and strengthened missing-key/open-store
assertions have been statically reviewed only; execution is deferred to CI.
The permission-denied fixture injects the filesystem result and does not
establish real platform permission or locking behaviour.
