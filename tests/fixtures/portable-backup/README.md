# Portable-backup fixtures

No binary fixtures are committed: hostile archives are generated at test
time so the matrix stays reproducible from the codec itself.

- Truncation/tamper at sampled ciphertext offsets and the final-block
  boundary: `archive::tests` in `rust/src/archive.rs`.
- Body changed after the manifest digest was computed (re-encrypted so only
  the digest check can catch it): `reader_rejects_archive_whose_body_changed_after_manifest`.
- Hostile entries, duplicate names, oversized records and wrong
  passphrases: `archiveindex::tests` plus the codec rejection tests.
- Plaintext sentinel scans over export scratch: `ArchiveExportControllerTest`
  and `ArchiveMediaSinkTest` (synthetic sentinels only, never real content).
