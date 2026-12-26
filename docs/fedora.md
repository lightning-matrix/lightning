# Lightning in Fedora: checklist

From "0.11.2 is tagged" to "in Fedora". **You** is the maintainer: these steps
need your own accounts and your own words. The files are in
[`packaging-ci/packaging/fedora/`](../packaging-ci/packaging/fedora); the COPR
and release packages do not change.

Two packages are submitted: `google-material-symbols-fonts` (the icons) and
`lightning-matrix`, which needs it.

## 1. Accounts (you, once)

- [ ] Fedora account at <https://accounts.fedoraproject.org>: sign the FPCA under
      "Agreements" and add an SSH key.
- [ ] Bugzilla account at <https://bugzilla.redhat.com> with the **same e-mail**.
      A ticket from another address is closed as invalid.

## 2. Source packages (CI, then you)

- [ ] Start the CI job on the commit of the tag, with `FEDORA_REVIEW=1` and
      `FEDORA_RELEASE=1` ([`packaging-ci/ci/fedora-review.yml`](../packaging-ci/ci/fedora-review.yml)).
      Its artifacts are both `.src.rpm` files, both specs, the build log, rpmlint
      and the licence check.
- [ ] Read both specs until you can explain every line. The reviewer and the
      sponsor will ask you, not the tools.
- [ ] Build them in a new COPR project with the chroots `fedora-rawhide-x86_64`
      and `fedora-rawhide-aarch64`, and more if you like (ppc64le, s390x):

      ```sh
      copr-cli create lightning-review --chroot fedora-rawhide-x86_64 --chroot fedora-rawhide-aarch64
      copr-cli build lightning-review google-material-symbols-fonts-*.src.rpm
      copr-cli build lightning-review lightning-matrix-*.src.rpm
      ```

      The reviewer needs direct links to the spec and the `.src.rpm`; both are on
      the build's page in COPR.
- [ ] Optional, on a Fedora system: `fkinit -u <account>` and
      `koji build --scratch rawhide lightning-matrix-*.src.rpm`. It builds on every
      architecture. An architecture that cannot work gets an `ExcludeArch` line
      with the reason.

## 3. Submit (you)

- [ ] Open the font review, then the Lightning review:
      <https://bugzilla.redhat.com/enter_bug.cgi?product=Fedora&format=fedora-review>.
      In "Blocks" write `FE-NEEDSPONSOR`. In the Lightning ticket, put the font
      ticket's number in "Depends On".
- [ ] Introduce yourself on the devel list, with the links to both tickets:
      <https://lists.fedoraproject.org/admin/lists/devel@lists.fedoraproject.org/>.
- [ ] Ask for a sponsor: <https://forge.fedoraproject.org/packaging/sponsors/issues>.
- [ ] Say in the ticket that AI tools were used, as the
      [policy](https://docs.fedoraproject.org/en-US/council/policy/ai-contribution-policy/)
      asks, and put `Assisted-by:` in the commits to Fedora's repositories.

## 4. During the review (you)

- [ ] Answer every comment, and post new links to the spec and the `.src.rpm` in
      the same ticket after each change.
- [ ] Review two or three other packages informally and link them in your ticket.
      This is what sponsors look at. An offer to swap reviews goes to
      <https://discussion.fedoraproject.org/c/workflows/pkg-review-swap/91>.

## 5. After "fedora-review +" and sponsorship

On a Fedora system or container with `fedora-packager`, fonts first:

```sh
fkinit -u <account>
fedpkg request-repo lightning-matrix <ticket number>
fedpkg clone lightning-matrix && cd lightning-matrix
fedpkg import ../lightning-matrix-*.src.rpm
git commit -s && fedpkg push && fedpkg build        # rawhide
fedpkg request-branch f45                            # then the same for f44
git switch f45 && git merge rawhide && fedpkg push && fedpkg build && fedpkg update
```

- [ ] Log in once at <https://src.fedoraproject.org> before `request-repo`.
- [ ] Add both packages at <https://release-monitoring.org>, so new versions open a
      ticket.
- [ ] Close the review tickets if the update did not.

## 6. Every new release

1. Set `Version` in the spec. Compare the bundled versions, the crate count and the
   licence list (`packaging-ci/tests/fedora-spec-checks.py` and the CI job do).
2. Run the CI job with `FEDORA_RELEASE=1`, upload the new sources with
   `fedpkg new-sources`, commit, build, update.
3. A security fix in any bundled crate is ours to ship.

## Notes for the reviewer's likely questions

- **Vendored crates.** 87 of the 440 crates have no compatible version in Fedora
  (rawhide, 2026-12-26), the Matrix SDK among them. Three SDK crates carry local
  changes: [`rust/patched/README.md`](../rust/patched/README.md).
- **Bundled SQLCipher.** Fedora has 4.5.2 on SQLite 3.39.2 without FTS5. We need
  4.14.0 with FTS5. The change for Fedora's package is drafted in
  `packaging-ci/packaging/fedora/drafts/`; when it lands, switch the spec's
  `system_sqlcipher` on. Fedora's `tdlib` bundles SQLCipher too.
- **CC0-1.0.** Not allowed for code. No linked crate is CC0 only: `blake3` and
  `constant_time_eq` offer other licences. `tiny-keccak` is CC0 only and is in
  `Cargo.lock` through DeepFilterNet, which this build leaves out; the vendor
  tarball has only an empty stub of it. CC0 stays for the provider logos and the metainfo,
  which are content.
- **CDLA-Permissive-2.0.** Allowed. It came with `webpki-roots`, a compiled-in
  list of certificates. Lightning now trusts only the system's, so the licence is
  not in the tag. If the licence check reports it again, find out why.
- **aws-lc.** Allowed through the Rust crates for low-level cryptography; TLS is
  rustls.
- **No updater, no local AI, no GIF keys, no DeepFilterNet** in this build. The
  keys in `org.lightning_matrix.Lightning.yaml` belong to the Flathub build and
  are public on purpose; the Fedora build does not read that file.
