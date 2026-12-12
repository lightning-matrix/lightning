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
source SHA, homeserver type/version and the binary/package used.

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
