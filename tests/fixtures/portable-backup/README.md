# Portable-backup fixtures

No binary fixtures are committed: hostile archives are generated at test
time so the matrix stays reproducible from the codec itself.

- Truncation/tamper at sampled ciphertext offsets and the final-block
  boundary: `archive::tests` in `rust/src/archive.rs`.
- Body changed after the manifest digest was computed (re-encrypted so only
  the digest check can catch it): `reader_rejects_archive_whose_body_changed_after_manifest`.
- Hostile entries (`hostile_entries_and_manifest_mismatch_rejected`), a
  duplicated `format.json` (`duplicate_format_entry_is_rejected`) and an
  oversized tar zero tail (`oversized_zero_tail_is_rejected_without_scratch_index`):
  `archiveindex::tests` plus the codec rejection tests.
- Plaintext sentinel scans over export scratch: `ArchiveExportControllerTest`
  and `ArchiveMediaSinkTest` (synthetic sentinels only, never real content).
