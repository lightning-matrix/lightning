# Protected-search resource fixture

The Rust test `localsearch::search_resource_gate` builds the dataset in
`docs/store-encryption.md` §6 twice: plain SQLite and SQLCipher with the same
key discipline as `SearchIndex::open_with`. It is ignored in the normal suite
and is run explicitly on the declared NixOS runner:

```sh
cargo test --manifest-path rust/Cargo.toml -- --ignored search_resource_gate --nocapture
```

Dataset: 100,000 messages, 100 rooms, six scripts (Latin, accented Latin,
Cyrillic, CJK, Arabic), 100 trigram queries, one room deletion, redaction,
`prune()` under the 250,000-row cap, a checkpoint/reopen, a concurrent reader
and writer, and a 30-second idle sample. Cold is the first build after the
directory is created; warm is the rebuild in the same process. Per mode it
prints `SEARCH_RESOURCE_GATE metrics {...}` with p50/p95 query and reopen
wall time, indexing CPU, peak RSS, database/WAL bytes and idle RSS.

Measured evidence is in `search-resource-gate-5dc8c404.json` and
`flatpak-package-smoke-1956c79d.json`. The recorded numbers are for that
source SHA and runner; they are not a claim for other hardware or platforms.
The resource JSON is historical and does not establish a complete paired
gate: it omits reopen p50 and separate warm query samples, and its idle
workloads differ. Preserve it as a historical record; use the revised
fixture's phase-specific output for a new complete measurement record.
