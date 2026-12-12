# Portable backup: recovery bundle (A) and offline archive (B)

Two separate products, never conflated in copy:

- **Recovery bundle (A)** — a `.zip` with `manifest.json`, the SDK-encrypted
  `room-keys.txt` export and optional `settings.json`. It contains **no message
  text and no media**. Restoring it imports room keys into a normally signed-in
  account; history then comes from the server through ordinary sync and
  late decryption. The manifest and settings are readable without the
  passphrase; checksums detect corruption, not malicious authorship.
- **Offline archive (B)** — one age-encrypted file holding the selected rooms'
  message records (and optionally media bytes) as they were when exported.
  It restores nothing into a live account and is browsed read-only. It never
  claims history the server no longer has.

Neither file contains access or refresh tokens, device private identity,
crypto stores, provider keys or authenticated media URLs.

## Stage A fresh-device verification (pj-bak-08)

Status: **NOT RUN** — no live result is claimed by this document. The runs
below are the acceptance protocol; a PASS needs the exact client version,
source SHA, homeserver type/version and the binary/package used, recorded
in this section.

Automated evidence (same-SHA parser/controller suites, reused; not a live
substitute): `backup-file`, `backup-manifest`,
`portable-backup-controller`, `recovery-bundle-qml` in both CTest trees.

Live protocol, two disposable devices plus an Element peer on a real test
homeserver:

1. Device A: create an encrypted room, send text and a media attachment,
   plus an unrelated encrypted room as control. Export a recovery bundle
   scoped to the chosen room only.
2. Device B (fresh profile, normal sign-in as the same test account):
   preview the bundle, confirm, import keys. Open the room and observe the
   server history decrypting through normal sync/late decryption — no
   restart, room switch or manual retry required.
3. Controls: the unrelated room's sessions are not imported (its history
   stays undecryptable by this bundle); a wrong bundle passphrase is
   refused before any import; with the server history unavailable the UI
   says keys were imported and history is unavailable, never that the full
   history was restored.
4. Record per room: selected-session history decrypting, duplicate import
   counts, and a strict separation between "keys missing" (undecryptable
   after import) and "server history missing" (events absent).

Repeat on a second server implementation before claiming that server route;
one implementation proves only that route.

## Stage B format (pj-bak-05 decision record)

Choice recorded before B implementation cards; **B implementation dispatch
and landing remain blocked** until Stage A has a fresh-device PASS meeting
the protocol in the Stage A section above, with the exact client version,
source SHA, homeserver type/version and binary/package used recorded in
that Stage A section. Automated same-SHA evidence alone does not unblock B:

- **Envelope:** a normal binary age v1 file, scrypt recipient, produced by the
  maintained `age` crate pinned at `=0.12.1` (already the vault dependency;
  verify `rust/Cargo.toml` and `cargo-sources.json` hashes before any bump).
  The decrypted payload starts with the shared secret-envelope binding line
  (`lightning-secret-envelope/1 archive <account-record-id>`, see
  `rust/src/secretenvelope.rs`) so a vault file can never be opened as an
  archive and vice versa. No custom KDF, AEAD, nonce or chunk scheme exists
  in Lightning; authentication runs through the age stream to EOF, and a
  truncated or tampered final chunk is never a successful open.
- **Library APIs (exact surface):** write path in
  `rust/src/secretenvelope.rs` — `age::scrypt::Recipient::new(passphrase)`
  with `set_work_factor(17)`, `age::Encryptor::with_recipients(...)` and
  `wrap_output(...)` producing the streaming writer; read path —
  `age::Decryptor::new(...)`, an `is_scrypt()` gate, then
  `age::scrypt::Identity::new(passphrase)` with
  `set_max_work_factor(18)` passed to `decryptor.decrypt(...)`. The writer
  wraps that encrypt stream in `tar::Builder::new(...)` (regular-file
  `tar::Header`s only); the reader iterates `tar::Archive::new(plain)`
  via `entries()`. The viewer index open in `rust/src/archiveindex.rs`
  uses the same `Decryptor`/`scrypt::Identity` (max work factor 18) read
  path. No other cipher, KDF or chunk format is used.
- **Payload:** an *uncompressed* tar stream (maintained `tar` crate pinned at
  `=0.4.46`, already vendored transitively) holding only generated entry
  names: `format.json` first and `manifest.json` last are fixed; the middle
  entries (one `rooms/<ordinal>.jsonl` per selected room, optional
  `media/<ordinal>.bin`, optional `settings.json`) follow in the order the
  writer emits them, so a room's media may precede that room's entry when
  records for the room resume after the media. No compression, no directory
  extraction, no links/devices/sparse/PAX path entries, no unknown entries, no duplicate names. “Offline/read-only”
  is a property of the viewer, never of the writer path: the writer streams
  records into the age encryptor and finishes it before publication; the
  reader decrypts into an ephemeral encrypted index and exposes nothing
  until EOF and every manifest digest verify. The optional `settings.json`
  entry, when present, is the SettingsPortable allow-listed export
  (`settingsport::readSettings(..., Export)`, serialized as a settings
  document) — never a raw settings store or QSettings dump; access/refresh
  tokens, device private keys and crypto-store/secret-storage material
  are excluded by that allow-list.
- **Viewer index:** a SQLCipher database accessed through `rusqlite`
  (the `sqlcipher` feature; `PRAGMA key` with a `cipher_version` check).
  Each open generates a fresh random 32-byte key held in memory only —
  never persisted and never written beside the database. Entries are
  decrypted straight into that encrypted index (media as BLOBs); there is
  no plaintext scratch database and no extracted media tree. On
  close/drop the connection is dropped first, only then is the key wiped,
  then the index files (including `-wal`/`-shm`/`-journal`) are removed.
- **Offline viewer limits:** the viewer (`ArchiveViewer.qml` over
  `ArchiveModel`/`ArchiveOpenController`) has no send, edit or reaction
  controls, performs no automatic link-preview, homeserver or
  trust/verification operations, and renders bodies as plain text, never
  trusted HTML. An external link opens only through an explicit
  confirmation dialog showing the URL as plain text, and included media
  is shown only on explicit request from the archive's own bytes. Nothing
  is merged or imported into a live account or the SDK event cache; no
  account is needed to browse.
- **Records:** one JSON object per line inside encryption — type/version,
  room/event ids, sender/display name, timestamp, plain body, relation
  references (reply/thread_root/replaced_by), `redacted` and
  `undecryptable` markers, and the included-media ordinal when present.
  Record bodies are data, never trusted HTML.
- **Manifest:** binds every entry's exact byte count and SHA-256 and carries
  per-room coverage: requested range, first/last observed event and time,
  whether the readable history start was reached, gaps, undecryptable and
  redacted counts, unresolved edits, media included/failed/omitted counts,
  and the cap/network/stall reason when the walk stopped early. “Complete”
  means all history this account could retrieve within the chosen scope and
  declared limits — never all events ever sent.
- **Limits (initial, reviewed budgets rather than measurements):** archive
  hard cap 10 GiB; decoded JSONL record 512 KiB; 100,000 messages per room;
  manifest 1 MiB; settings 512 KiB; one media file 512 MiB. Media is opt-in,
  off by default, with a user-visible total budget (1 GiB offered/default
  when enabled; the chooser accepts 1–2048 MB) — 1 GiB is that
  offered/default budget, not the reader hard cap: the reader hard-caps
  total media at 2 GiB. In-flight content is budgeted at 16 MiB in the
  history sink and 2 MiB per media chunk. Passphrase opens write scrypt
  work factor 17 and accept at most 18; a higher factor is rejected before
  decryption. At most one archive export runs per account at a time, and
  at most one expensive archive import/open runs per process at a time
  (export holds a process-wide busy flag; open holds its single job on
  the app's `ArchiveOpenController`). Unsupported
  format/manifest/record versions are rejected deterministically — never
  an empty successful archive.
- **Rejected alternatives:** a home-grown chunked AEAD format (rejected: no
  reviewed implementation, and age already provides streaming
  authentication); compressed tar (rejected: inflation bounds must hold
  during the read and compression buys nothing inside an already-encrypted
  stream); extracting entries to a plaintext tree or database (rejected:
  plaintext scratch); importing archive rows into the live SDK event cache
  (rejected: the viewer is isolated and read-only by construction).
- **Gate honesty:** Stage A has automated same-SHA evidence and the live
  protocol above, but no fresh-device live PASS exists yet, and Stage A's
  status remains NOT RUN. The format choice is therefore recorded and
  frozen here as specified, but **B implementation dispatch and landing
  remain blocked** until a Stage A fresh-device PASS meeting that
  protocol (client version, source SHA, homeserver type/version and
  binary/package recorded in the Stage A section) exists; automated
  same-SHA evidence alone does not unblock B. B's live claims stay NOT
  TESTED until the pj-bak-23 protocol runs on a real exported archive.

## Stage B live verification (pj-bak-23)

Status: **NOT TESTED** on every row below. This chain implements and
unit-tests the format, sinks, controller, dialog and viewer; it performs no
live runs, so no live claim is made. Each row names the exact observation a
live run must produce (with client/server/binary versions and SHA recorded)
before the row may be called PASS:

| Check | Required live observation | Result |
|---|---|---|
| Export from real history | Disposable account with replies/edits/redactions/UTDs and known audio/image/video fixtures; export selected range with media off and on; manifest coverage matches what the server still had | NOT TESTED |
| Offline open | Copy the file to a clean profile with no signed-in account, network denied with a counter/trace proving zero requests; room list, search, relations and included media render; no composer/trust/autoplay controls | NOT TESTED |
| Omissions truthful | Unavailable-history and unavailable-media controls show as recorded gaps/omissions, never as repaired content; unrelated rooms absent | NOT TESTED |
| Failure safety | Wrong passphrase, tampered file and cancel mid-export preserve all accounts and leave no plaintext scratch (sentinel scan included) | NOT TESTED |
| GUI pass | Keyboard-only flow, focus return on close, RTL, 200% text, narrow window, in the packaged build | NOT TESTED |
| Resources | RAM/CPU/latency and cleanup measured per supported package on a huge-history fixture; formats without a codec in the package stay NOT TESTED for that format | NOT TESTED |

Automated evidence behind this table (same-SHA suites, not live substitutes):
`archive` Rust tests (codec + `archiveindex`), `archive-coverage`,
`archive-history-sink`, `archive-media-sink`, `archive-export-controller`,
`archive-export-qml`, `archive-model`, `archive-viewer-qml`, `localization`.

Threat-to-test mapping (each row is owned by the named card's suite):

| Threat | Proof |
|---|---|
| Truncation/tamper, incl. final age chunk | pj-bak-13 codec tests; pj-bak-22 boundary matrix |
| Hostile tar/JSON, duplicate/hostile entries | pj-bak-13 writer rejection; pj-bak-17/22 reader tests |
| Resource bounds (record/room/archive/media) | pj-bak-13/14/15/16 budget tests; pj-bak-22 memory cases |
| Plaintext scratch | pj-bak-16/17/22 sentinel scans of scratch paths |
| Redaction after emission | pj-bak-15 sink abort + pj-bak-16 revision mismatch omission |
| Offline viewer network/leak paths | pj-bak-18/19 model+QML tests; pj-bak-23 live protocol |
| Wrong passphrase / unsupported version | pj-bak-13/14/20 tests; never a successful handle |


## Evidence base

Automated suites above were measured on code tip
`d4ce36e9e04534a63349172a87b44815b7906d13` (focused pipeline 3188309639:
Rust-tree ctest 7/7 passed for the listed suites with zero `FAIL!` lines;
cargo `archive` filter 25 passed, 0 failed, 1 ignored). The focused runner
does not run the non-Rust tree; focused re-runs on the landing tip are the
authority for exact totals there.
Every live/platform row in this document remains NOT TESTED until its
protocol runs: Stage A fresh-device restore, Stage B offline open, GUI
passes and per-package resource/codec checks. No platform (Linux, Windows,
macOS) is claimed beyond what those runs exercised.
