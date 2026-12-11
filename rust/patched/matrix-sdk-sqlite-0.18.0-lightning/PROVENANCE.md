# Lightning patch provenance

Upstream package: `matrix-sdk-sqlite` 0.18.0 from crates.io.

- Archive: <https://static.crates.io/crates/matrix-sdk-sqlite/matrix-sdk-sqlite-0.18.0.crate>
- SHA-256: `a49133429271005745f8d5a05362d2ba6567274777250236799927ca30dc0670`
- Upstream source: <https://github.com/matrix-org/matrix-rust-sdk/tree/matrix-sdk-0.18.0/crates/matrix-sdk-sqlite>
- Licence: Apache-2.0 (unchanged).

Lightning changes, all additive:

1. `SqliteStoreConfig::connection_key` and the internal `ConnectionKey` type.
   `connection::Manager::create` applies the SQLCipher key with `PRAGMA key`
   before the connection's first schema query and verifies that the linked
   SQLite is SQLCipher. `close_connections`/`reopen_connections` retain the
   key because every store keeps its `ConnectionKey`.
2. `migration::copy_plain_database_to_encrypted`, a schema-agnostic
   plaintext-to-SQLCipher copy using SQLCipher's `sqlcipher_export`, plus
   explicit `page_size`, `auto_vacuum`, `user_version` and `application_id`
   handling and post-copy keyed verification.

The SDK value cipher (`Secret`, `SqliteStoreConfig::key`/`passphrase`) and the
SQLCipher connection key are separate layers; the patch does not change the
former.
