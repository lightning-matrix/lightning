// Run by LightningSystemCrypto.cmake: can the installed SQLCipher hold
// Lightning's stores? Prints one line per missing need and exits non-zero.
#include <sqlite3.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

int failures = 0;

void missing(const char *what)
{
    std::printf("  missing: %s\n", what);
    ++failures;
}

bool run(sqlite3 *db, const char *sql)
{
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

// First column of the first row, or an empty string.
std::string text(sqlite3 *db, const char *sql)
{
    std::string out;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK
        && sqlite3_step(stmt) == SQLITE_ROW) {
        if (const unsigned char *value = sqlite3_column_text(stmt, 0))
            out = reinterpret_cast<const char *>(value);
    }
    sqlite3_finalize(stmt);
    return out;
}

void removeStore(const std::string &path)
{
    for (const char *suffix : { "", "-wal", "-shm", "-journal" })
        std::remove((path + suffix).c_str());
}

const char *const kKey =
    "PRAGMA key = \"x'000102030405060708090a0b0c0d0e0f"
    "101112131415161718191a1b1c1d1e1f'\";";

}

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    const std::string path = argv[1];
    removeStore(path);

    std::string cipher;
    sqlite3 *db = nullptr;
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK || !run(db, kKey)) {
        missing("a database that opens with a key");
    } else {
        cipher = text(db, "PRAGMA cipher_version");
        if (cipher.empty())
            missing("SQLCipher itself (this is a plain SQLite)");
        // libsqlite3-sys needs 3.45.3 and the search index 3.45.0 (trigram with
        // remove_diacritics). 3.51.3 fixed a WAL bug that can corrupt a database
        // several connections use, as the stores' pools do.
        if (sqlite3_libversion_number() < 3051003)
            missing("SQLite 3.51.3 or newer");
        if (sqlite3_threadsafe() == 0)
            missing("a thread-safe build");
        const std::string temp = text(db,
            "SELECT compile_options FROM pragma_compile_options"
            " WHERE compile_options LIKE 'TEMP_STORE=%'");
        if (temp != "TEMP_STORE=2" && temp != "TEMP_STORE=3")
            missing("SQLITE_TEMP_STORE=2 (else decrypted rows reach temporary files)");
        // Qt's SQLite driver calls sqlite3_column_table_name16() and binds to
        // this library's symbols once it is loaded with the application.
        if (!sqlite3_compileoption_used("SQLITE_ENABLE_COLUMN_METADATA"))
            missing("SQLITE_ENABLE_COLUMN_METADATA");
        if (text(db, "PRAGMA journal_mode = WAL") != "wal")
            missing("write-ahead logging in an encrypted database");
        if (!run(db, "CREATE VIRTUAL TABLE t USING fts5(body,"
                     " tokenize='trigram remove_diacritics 2');"
                     "INSERT INTO t(body) VALUES('lightning');")
            || text(db, "SELECT count(*) FROM t WHERE t MATCH '\"ghtn\"'") != "1")
            missing("FTS5 with the trigram tokenizer (SQLITE_ENABLE_FTS5)");
        if (!run(db, "CREATE TABLE plain(v); INSERT INTO plain VALUES('visible');"))
            missing("a writable encrypted database");
    }
    sqlite3_close(db);

    db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK
        || !run(db, "CREATE TABLE a(v); INSERT INTO a VALUES(1);"
                    "ATTACH DATABASE ':memory:' AS copy;"
                    "SELECT sqlcipher_export('copy');")
        || text(db, "SELECT count(*) FROM copy.a") != "1")
        missing("sqlcipher_export()");
    sqlite3_close(db);

    char header[16] = {};
    if (std::FILE *file = std::fopen(path.c_str(), "rb")) {
        if (std::fread(header, 1, sizeof(header), file) != sizeof(header)
            || std::memcmp(header, "SQLite format 3", sizeof(header)) == 0)
            missing("an encrypted file on disk");
        std::fclose(file);
    } else {
        missing("a database file on disk");
    }

    // Without the key the same file must not open.
    db = nullptr;
    if (sqlite3_open(path.c_str(), &db) == SQLITE_OK
        && run(db, "SELECT count(*) FROM sqlite_master;"))
        missing("refusal to read the file without its key");
    sqlite3_close(db);
    removeStore(path);

    std::printf("SQLCipher %s, SQLite %s\n",
                cipher.empty() ? "none" : cipher.c_str(), sqlite3_libversion());
    return failures == 0 ? 0 : 1;
}
