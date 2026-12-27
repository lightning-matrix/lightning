<div align="center">

<img src="data/icons/lightning.svg" width="96" alt="Lightning logo">

# Lightning

**A native Matrix client for the desktop. Qt 6, not Electron.**<br>
Built on the official Rust Matrix SDK, with search that works in encrypted
rooms and MatrixRTC group calls.

**[Linux (Flathub)](https://flathub.org/apps/org.lightning_matrix.Lightning)** ·
**[Windows](https://www.lightning-matrix.org/#download-windows)** ·
**[macOS](https://www.lightning-matrix.org/#download-macos)** ·
**[Other packages](docs/install.md)**<br>
<sub>Windows 11 or newer, files not signed yet · macOS 26 or newer on Apple Silicon</sub>

[![Latest release](https://img.shields.io/github/v/release/lightning-matrix/lightning?label=release)](https://github.com/lightning-matrix/lightning/releases/latest)
[![Flathub](https://img.shields.io/flathub/v/org.lightning_matrix.Lightning?logo=flathub&label=flathub)](https://flathub.org/apps/org.lightning_matrix.Lightning)
[![Licence: GPL-3.0-or-later](https://img.shields.io/badge/licence-GPL--3.0--or--later-blue.svg)](LICENSE)
[![GitHub stars](https://img.shields.io/github/stars/lightning-matrix/lightning?style=flat&logo=github)](https://github.com/lightning-matrix/lightning/stargazers)
[![Matrix space](https://img.shields.io/badge/matrix-%23lightning--community%3Amatrix.smetonis.net-0dbd8b?logo=matrix)](https://matrix.to/#/%23lightning-community%3Amatrix.smetonis.net)
[![Support on Ko-fi](https://img.shields.io/badge/Ko--fi-support%20Lightning-ff5e5b?logo=ko-fi&logoColor=white)](https://ko-fi.com/lightningmatrix)

**[Website](https://www.lightning-matrix.org)** ·
**[All downloads](https://github.com/lightning-matrix/lightning/releases/latest)** ·
**[Sponsor](https://ko-fi.com/lightningmatrix)**

<a href="https://flathub.org/apps/org.lightning_matrix.Lightning"><img width="200" alt="Get it on Flathub" src="https://flathub.org/api/badge?locale=en"></a>

<img src="docs/screenshots/flathub/01-conversation.png" width="900" alt="Lightning in its default theme: a room conversation with a shared picture, replies, reactions and a thread">

<table>
  <tr>
    <td><img src="docs/screenshots/flathub/02-call.png" width="280" alt="A group call with a screen share on the stage"></td>
    <td><img src="docs/screenshots/flathub/03-threads.png" width="280" alt="A thread and its replies beside the conversation"></td>
    <td><img src="docs/screenshots/flathub/04-themes.png" width="280" alt="The theme editor building a custom theme"></td>
  </tr>
  <tr>
    <td align="center">Group calls</td>
    <td align="center">Threads</td>
    <td align="center">Themes</td>
  </tr>
</table>

</div>

> **Beta.** Lightning is usable day to day but young, and is listed as Beta in
> the [Matrix client directory](https://matrix.org/ecosystem/clients/lightning/).
> Expect rough edges, and please [report them](https://github.com/lightning-matrix/lightning/issues).

## Why Lightning

- **Actually native.** Qt 6 / QML with C++ for the app. No Electron, no web
  view, not a fork of another client.
- **The official SDK does the Matrix part.** Sync, timelines, threads, media
  and end-to-end encryption come from `matrix-rust-sdk`. Lightning implements
  no cryptographic primitives of its own; call media frames are encrypted with
  OpenSSL (HKDF, AES-GCM) in the MatrixRTC frame format.
- **Search that covers encrypted rooms.** A local index on your computer, since
  a server cannot search ciphertext. The catch: message content is stored
  unencrypted on disk (see [Security and privacy](#security-and-privacy)).
- **Several chats at once.** Up to four rooms or threads side by side, saved as
  workspaces you can switch between.
- **Group calls.** MatrixRTC audio, camera and screen sharing, tested against
  Element Call, Sable and Lightning on Linux and Windows. Not tested on macOS.
- **Linux first, also Windows and macOS.** Flatpak, AppImage, deb, rpm, snap,
  a Nix flake, and Windows and macOS builds. Windows and macOS packages are
  unsigned.
- **No telemetry.** No analytics or crash reporting. Lightning has not been
  formally security audited.
- **Free software.** GPL-3.0-or-later.

If Lightning is useful to you, a star on GitHub helps other people find it.
Bug reports and patches help more: see [Contributing](#contributing).

Lightning is a [Matrix](https://matrix.org/) client for Linux, Windows and
macOS. The interface is Qt 6 / QML with C++ for the application layer, and the
official [`matrix-rust-sdk`](https://github.com/matrix-org/matrix-rust-sdk)
does synchronisation, timelines, end-to-end encryption, threads and media.

## Features

- **Messaging:** replies, edits, reactions, mentions, read receipts, pinned
  messages, polls, drafts, and forwarding to several rooms at once.
- **Threads:** real Matrix threads in a side panel, encrypted rooms included.
- **Encryption:** handled by the SDK. Cross-signing, emoji and QR verification,
  key backup restore, and messages that decrypt in place when a key arrives.
- **Search:** a local index on your computer, so encrypted rooms are
  searchable too; server search where the server can read the room.
- **Calls:** MatrixRTC group calls with audio, camera and screen sharing that
  work with Element Call. Not yet tested on macOS.
- **Spaces:** a single activity-ordered list, or a Spaces rail with nested
  subspaces, drag-to-reorder and local folders.
- **Accounts:** password or browser (OAuth 2.0 / OIDC) sign-in, several
  accounts on different homeservers, and signing your other devices in from
  this one with a code.
- **Media:** inline images, video, audio and voice messages; stickers, custom
  emoji and a GIF picker (GIPHY or KLIPY) that sends only your search term.
- **Desktop:** eleven themes and a theme editor that checks contrast, eleven
  languages including Arabic, native notifications (with reply where
  supported), tray, Ctrl+K switcher and rebindable shortcuts.
- **Updates:** checks for new releases and installs them where the package
  format allows, verified against a signed manifest.

The full tour, more screenshots and the known limits are in
[docs/features.md](docs/features.md).

[Message keyboard navigation](docs/message-keyboard-navigation.md)
covers compose focus, message and range selection, which actions operate
on a range, and shared shortcuts in dialogs, popups and menus. It includes
configuration examples for rebindings and cursor blinking.

## Install

On Linux, [Flathub](https://flathub.org/apps/org.lightning_matrix.Lightning) is the easiest route. The Flatpak brings its own Qt,
GStreamer and C library, so it also runs on distributions too old for the deb,
the rpm and the AppImage.

Every release also ships these on
[GitHub Releases](https://github.com/lightning-matrix/lightning/releases/latest),
with a `SHA256SUMS` file:

| Platform | Packages |
|---|---|
| Linux (x86-64) | AppImage, `.deb` for Debian 13+ or Ubuntu 26.04+, `.rpm` for Fedora 44+, `.flatpak`, `.snap` |
| Arch Linux | The Flatpak from Flathub, or the AppImage ([commands](docs/install.md#arch-linux)) |
| NixOS | `nix run github:lightning-matrix/lightning`, or the flake with its Home Manager module ([NixOS guide](docs/nixos.md)) |
| Windows 11+ (x86-64) | MSI, Setup EXE or portable ZIP, per-user by default. Unsigned, so SmartScreen warns |
| macOS 26+ (Apple Silicon) | ZIP. Not notarized, so the first launch needs *Open Anyway*. Does not update itself |

[docs/install.md](docs/install.md) has the commands, which distributions each
package is known to work on, the NixOS flake, all-users installs on Windows and
the macOS first-launch steps.

## Build from source

With the repository's Nix flake on Linux:

```sh
git clone https://github.com/lightning-matrix/lightning.git
cd lightning
nix develop -c cmake -S . -B build-rust -G Ninja -DENABLE_RUST_SDK_BACKEND=ON
nix develop -c cmake --build build-rust
scripts/run-dev.sh
```

[docs/building.md](docs/building.md) covers the mock-backend tree, the tests,
build options and how the layers fit together.

## Contributing

Bug reports, testing and focused patches are welcome. Read
[CONTRIBUTING.md](CONTRIBUTING.md) first.

- The public repository is <https://github.com/lightning-matrix/lightning>. A change
  arrives as a pull request there or as a patch emailed to the maintainer.
- A pull request is applied on the maintainer's own repository, which GitHub
  is synchronised from, and then closed, not merged, even when it ships. The
  [issue tracker](https://github.com/lightning-matrix/lightning/issues) is the place to
  report a bug.
- Credit: your commits keep your name and email whichever route you use, and
  you appear in the contributor list. Details in
  [CONTRIBUTING.md](CONTRIBUTING.md).
- Mirrors: GitHub is the public home and the place for issues and pull
  requests. Release packages are also mirrored to
  [gitlab.com/lightning-matrix/lightning](https://gitlab.com/lightning-matrix/lightning)
  as a last-resort download source. It is not a separate project.
- Chat: the [#lightning-community:matrix.smetonis.net](https://matrix.to/#/%23lightning-community%3Amatrix.smetonis.net) Space (announcements, general chat and support).
  Website: <https://www.lightning-matrix.org>.

## Security and privacy

End-to-end encryption is handled entirely by the Rust Matrix SDK. Lightning
collects nothing: no analytics, telemetry or crash reporting. Besides your
homeserver it contacts the update hosts (GitHub, then gitlab.com, then the
project's GitLab at gitlab.smetonis.net) for an anonymous update check of a
signed manifest (on by default and switchable off in Settings → Updates,
sending only `Lightning/<version>` — no Matrix or installation identifier —
while those hosts also see the connecting IP address). An update file is
downloaded only when you choose to install it. It otherwise contacts a GIF
provider only while the GIF picker is open, a linked site only for a link
preview you ask for that your homeserver could not provide, and a call's SFU
and TURN servers while you are in a call. The full list is in the privacy
policy.

Message content, from encrypted rooms too, is stored **unencrypted** on disk
in your account's store directory, readable only by your user account;
full-disk encryption is what protects it at rest. Lightning has **not** been
formally security audited.

- [Privacy policy](docs/privacy.md): every network path, what is sent, and how
  to turn it off
- [Application updates](docs/updates.md): how an update is verified
- [Code signing policy](docs/code-signing-policy.md): Windows and macOS
  packages are unsigned today; the Ed25519-signed update manifest is the
  integrity check on every platform
- [Third-party notices](docs/third-party-notices.md): what ships inside a
  release, and under which licence
- [Threat model](docs/threat-model.md) and the
  [security rules for contributors](CONTRIBUTING.md#security-sensitive-areas)

## Support

Lightning is free and open source. If it's useful to you, you can support its
development on [Ko-fi](https://ko-fi.com/lightningmatrix).

## Licence

Copyright © 2026 Rokas Smetonis. Lightning is free software licensed under the GNU
General Public License v3.0 **or later** — see [LICENSE](LICENSE).

**Maintainer:** Rokas Smetonis — [contact@lightning-matrix.org](mailto:contact@lightning-matrix.org)
