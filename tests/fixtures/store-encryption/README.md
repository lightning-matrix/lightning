# Protected-search resource fixture

The Rust test `localsearch::search_resource_gate` builds the dataset in
`docs/store-encryption.md` §6 twice: plain SQLite and SQLCipher with the same
key discipline as `SearchIndex::open_with`. It is ignored in the normal suite
and is run explicitly on the declared Linux/NixOS runner with readable procfs,
a writable `/proc/self/clear_refs` and `getconf CLK_TCK`:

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

Measured evidence is in `search-resource-gate-0694ee72.json`,
`flatpak-package-smoke-1956c79d.json` and the historical
`search-resource-gate-5dc8c404.json`. Each record is for its source SHA and
runner; it is not a claim for other hardware or platforms.

`search-resource-gate-0694ee72.json` is the complete paired record: separate
cold and warm query distributions (100 retained samples each), reopen p50 and
p95 (7 samples), the same deletion/prune/concurrent-write workload in both
modes, post-workload row counts, and RSS extrema from 30 one-second idle samples
per mode. Reopen and idle values are aggregates; their individual samples
are not retained. These records predate the integrated marker/key-custody port.
The same gate was re-run on the integrated port at `2c4b6831` (focused pipeline
`3177805455`) and passed; per-sample values for that run were not retained, so
the JSON above remains the recorded numeric source.
`search-resource-gate-5dc8c404.json` is historical: it omits reopen p50 and
separate warm query samples and its idle workloads differ. Keep it as a
historical record; it does not establish the paired gate.
