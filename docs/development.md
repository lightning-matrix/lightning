# Developing Lightning

The rules every change follows. How to build is in
[build-and-test.md](build-and-test.md), how to send a change is in
[CONTRIBUTING.md](../CONTRIBUTING.md), and what each feature promises is in
[feature-contracts.md](feature-contracts.md): read the part you touch before you
change it.

## Who owns what

- **QML** owns presentation: layout, controls, dialogs, focus, accessibility and
  animation. It never owns Matrix protocol, credentials, cryptography, sync or
  storage.
- **C++** owns the application: state, models, controllers, settings, navigation,
  notifications and the safe boundary QML sees.
- **The Rust Matrix SDK** owns Matrix: login, sync, timelines, threads, media,
  end-to-end encryption, key backup, verification and receipts.

Lightning is a native client. Nothing is replaced by a web view.

The non-Rust builds hold a mock and an experimental HTTP backend for tests and
development. They must keep building, but they are not a reference for how
Matrix behaves.

## Security

- All encryption goes through the SDK. No cryptography, key transfer or emoji
  verification of our own.
- A device is never trusted automatically, and trust labels come from the SDK.
- The crypto store is never edited, and never reset as a repair. Deleting it is a
  last resort the user asks for, with its consequences named.
- Access tokens never reach QML. Authenticated media links never leave the app.
- Nothing logs message text, tokens, passwords, recovery keys, room keys or
  provider keys. What users are asked to share also holds no paths and no account
  names.
- Decrypted text is not written to caches of our own. The local search index is
  the one exception; it lives in the account's store and is deleted with it.
- SVG from the network is never rendered as active content. A type somebody else
  declares is not proof: look at the bytes.
- Link previews and downloads keep their checks on scheme, address, redirects,
  type and size.
- The store an account uses is recorded, never worked out again from a name. A
  keyring that cannot be read is not a missing account, so it never leads to
  deleting anything.
- Signing out deletes the store that was in use, and a clean-up that removed
  nothing says so.

## Threads

- A thread reply never appears in the main timeline as an ordinary message. The
  Inline style shows it there on purpose, with a tag.
- Text and files for a thread use the SDK's thread timeline, never an ordinary
  room send.
- Links, details and notifications carry real room and event IDs, never the
  internal timeline ID.

## Code

- Comments only where a competent developer would otherwise make a real mistake: a
  security rule, a lifetime or protocol quirk, a workaround that must stay. One
  line if possible, no history.
- Text people see goes through `qsTr()` or `tr()`. Translations are refreshed
  once per release, not in feature changes.
- Colours come from `AppTheme`. Everything that can be clicked can be reached by
  keyboard and has an accessible name.
- Remote text is shown as plain text.
- Settings that only matter in rare cases are not added.
- Dependencies come from the lock files and change only on purpose.

## Tests

- Unit and QML tests run through CTest, Rust tests through Cargo. Run Qt tests
  offscreen and on a private bus:
  `QT_QPA_PLATFORM=offscreen dbus-run-session -- ctest --test-dir build-rust --output-on-failure`
- Register every new test in `CMakeLists.txt`; a file alone is never run.
- A test for a bug must fail without the fix.
- Test what changed first, and widen when the change crosses a boundary. Changes
  to sign-in, encryption, storage, the Rust interface, packaging or dependencies
  need the complete suites.
- A build or a start is not proof that a feature works. Say what was tried, and
  say "not tested" for the rest. What has been confirmed live is in
  [live-validation.md](live-validation.md).

## Before you change one of these

| Area | Read |
| --- | --- |
| Scrolling, history, the timeline | [timeline-scrolling.md](timeline-scrolling.md) |
| Calls and screen sharing | [voice-calls.md](voice-calls.md), [matrixrtc.md](matrixrtc.md) |
| Packages and builder images | [packaging-traps.md](packaging-traps.md) |
| Releases and updates | [release-operations.md](release-operations.md), [updates.md](updates.md) |
| Updater, calls, plain-text rule | [security-audit-2026-09-02.md](security-audit-2026-09-02.md) |
| A feature that looks unfinished | [open-items.md](open-items.md) |

## Licence

GPL-3.0-or-later. Every commit keeps its author's name.
