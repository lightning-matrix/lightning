// Paired plain/keyed SQLCipher workload from docs/store-encryption.md §6.
// Run explicitly: cargo test -- --ignored search_resource_gate --nocapture

use super::*;
use std::fs;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

const MESSAGES: usize = 100_000;
const ROOMS: usize = 100;
const SEARCH_SAMPLES: usize = 100;
const REOPEN_SAMPLES: usize = 7;
const IDLE_SECONDS: u64 = 30;
const ROW_CAP: usize = MESSAGES;

#[derive(Clone)]
struct Row {
    event_id: String,
    room_id: String,
    sender: String,
    sender_name: String,
    body: String,
    ts: i64,
}

#[derive(Clone, Copy, PartialEq)]
enum Mode {
    Plain,
    Keyed,
}

impl Mode {
    fn name(self) -> &'static str {
        match self {
            Mode::Plain => "plain",
            Mode::Keyed => "keyed",
        }
    }
}

fn key() -> SearchKey {
    SearchKey([0x5a; SEARCH_KEY_BYTES])
}

fn scratch(tag: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!(
        "lightning-search-gate-{tag}-{}",
        std::process::id()
    ));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    dir
}

fn open(dir: &Path, mode: Mode) -> Result<SearchIndex, String> {
    match mode {
        Mode::Plain => SearchIndex::open_with(dir, &SearchAccess::Plain, false),
        Mode::Keyed => SearchIndex::open_with(dir, &SearchAccess::Keyed(key()), true),
    }
}

// Latin, Cyrillic, CJK, Arabic and accented Latin share the trigram index.
const SCRIPTS: [&str; 6] = [
    "the quick brown fox jumps over the lazy dog near Köln",
    "быстрая коричневая лиса перепрыгивает через ленивую собаку",
    "敏捷的棕色狐狸跳过懒狗 这是一条测试消息",
    "الثعلب البني السريع يقفز فوق الكلب الكسول",
    "el año pasado el niño comió una acción del corazón",
    "مرحبا بالعالم quick brown fox 你好 世界",
];

fn dataset() -> Vec<Row> {
    (0..MESSAGES)
        .map(|i| {
            let room = i % ROOMS;
            let script = SCRIPTS[i % SCRIPTS.len()];
            let body = format!("{script} marker{i:06} lorem ipsum dolor sit amet {}", i % 97);
            Row {
                event_id: format!("${i:06}"),
                room_id: format!("!room{room}:fixture"),
                sender: format!("@user{}:fixture", i % 17),
                sender_name: format!("User {}", i % 17),
                body,
                ts: 1_700_000_000_000 + i as i64,
            }
        })
        .collect()
}

fn queries() -> Vec<String> {
    let words = [
        "quick", "brown", "лиса", "быстрая", "测试消息", "敏捷的", "الثعلب", "الكلب", "niño", "corazón",
    ];
    (0..SEARCH_SAMPLES)
        .map(|i| words[i % words.len()].to_owned())
        .collect()
}

fn write_rows(ix: &SearchIndex, rows: &[Row]) {
    ix.conn.execute_batch("BEGIN IMMEDIATE;").unwrap();
    for row in rows {
        ix.upsert(
            &row.event_id,
            &row.room_id,
            &row.sender,
            &row.sender_name,
            &row.body,
            "m.text",
            row.ts,
        )
        .unwrap();
    }
    ix.conn.execute_batch("COMMIT;").unwrap();
}

fn files(dir: &Path) -> (u64, u64, u64) {
    let read = |suffix: &str| {
        fs::metadata(dir.join(format!("{INDEX_FILE}{suffix}")))
            .map(|meta| meta.len())
            .unwrap_or(0)
    };
    (read(""), read("-wal"), read("-shm"))
}

fn cpu_ticks(stat: &str) -> Option<u64> {
    let (_, tail) = stat.rsplit_once(')')?;
    let fields: Vec<&str> = tail.split_whitespace().collect();
    let user = fields.get(11)?.parse::<u64>().ok()?;
    let system = fields.get(12)?.parse::<u64>().ok()?;
    user.checked_add(system)
}

fn cpu_clock_rate() -> u64 {
    // Linux exposes these counters in USER_HZ, not necessarily 100 Hz.
    let result = std::process::Command::new("getconf")
        .arg("CLK_TCK")
        .output()
        .expect("getconf CLK_TCK");
    assert!(result.status.success(), "getconf CLK_TCK failed");
    let hz: u64 = std::str::from_utf8(&result.stdout)
        .expect("CLK_TCK text")
        .trim()
        .parse()
        .expect("numeric CLK_TCK");
    assert!(hz > 0, "invalid CLK_TCK");
    hz
}

fn cpu_time(hz: u64) -> Duration {
    let stat = fs::read_to_string("/proc/self/stat").expect("read process CPU counters");
    let ticks = cpu_ticks(&stat).expect("valid process CPU counters");
    Duration::from_secs_f64(ticks as f64 / hz as f64)
}

fn reset_peak_rss() {
    fs::write("/proc/self/clear_refs", "5").expect("reset process peak RSS");
}

fn rss_bytes(status: &str, name: &str) -> Option<u64> {
    let rest = status.lines().find_map(|line| line.strip_prefix(name))?;
    let mut fields = rest.split_whitespace();
    let kb = fields.next()?.parse::<u64>().ok()?;
    if kb == 0 || fields.next()? != "kB" || fields.next().is_some() {
        return None;
    }
    kb.checked_mul(1024)
}

fn measured_rss(name: &str) -> u64 {
    let status = fs::read_to_string("/proc/self/status").expect("read process RSS counters");
    rss_bytes(&status, name).expect("valid nonzero process RSS counter")
}

fn peak_rss_bytes() -> u64 {
    measured_rss("VmHWM:")
}

fn current_rss_bytes() -> u64 {
    measured_rss("VmRSS:")
}

#[test]
fn invalid_process_counters_cannot_be_measured_as_zero() {
    assert_eq!(cpu_ticks("1 (a ) name) S 0 0 0 0 0 0 0 0 0 0 12 3"), Some(15));
    assert_eq!(cpu_ticks("1 (name) S 0 0 0 0 0 0 0 0 0 0 12 broken"), None);
    assert_eq!(cpu_ticks("1 (name) S"), None);
    assert_eq!(cpu_ticks(""), None);
    assert_eq!(rss_bytes("VmHWM: 42 kB\nVmRSS: 21 kB", "VmHWM:"), Some(42 * 1024));
    for invalid in ["", "VmRSS: 0 kB", "VmRSS: invalid kB", "VmRSS: 42 MB"] {
        assert_eq!(rss_bytes(invalid, "VmRSS:"), None);
    }
}

struct Build {
    wall: Duration,
    cpu: Duration,
    peak_rss: u64,
    rows: i64,
    db: u64,
    wal: u64,
    shm: u64,
}

fn build(dir: &Path, mode: Mode, rows: &[Row], fresh: bool, hz: u64) -> Build {
    if fresh {
        let _ = fs::remove_dir_all(dir);
        fs::create_dir_all(dir).unwrap();
    }
    reset_peak_rss();
    let cpu = cpu_time(hz);
    let start = Instant::now();
    let ix = open(dir, mode).expect("index open");
    write_rows(&ix, rows);
    ix.conn.execute_batch("PRAGMA wal_checkpoint(PASSIVE);").unwrap();
    let wall = start.elapsed();
    let cpu = cpu_time(hz).checked_sub(cpu).expect("monotonic CPU counters");
    assert!(!cpu.is_zero(), "indexing CPU counter did not advance");
    let peak_rss = peak_rss_bytes();
    let count = ix.stats().unwrap().messages;
    let (db, wal, shm) = files(dir);
    assert_eq!(count, ROW_CAP as i64, "{} index row count", mode.name());
    drop(ix);
    Build { wall, cpu, peak_rss, rows: count, db, wal, shm }
}

fn percentile(samples: &mut [Duration], fraction: f64) -> Duration {
    samples.sort();
    if samples.is_empty() {
        return Duration::ZERO;
    }
    let index = ((samples.len() as f64 * fraction).ceil() as usize)
        .saturating_sub(1)
        .min(samples.len() - 1);
    samples[index]
}

fn search_samples(dir: &Path, mode: Mode, queries: &[String]) -> (Duration, Duration, Vec<Duration>) {
    let ix = open(dir, mode).expect("index reopen");
    let first = Instant::now();
    let hits = ix.search(&queries[0], "", 20, 0).unwrap();
    let cold_query = first.elapsed();
    assert!(!hits.is_empty(), "{} cold query found nothing", mode.name());
    let mut warm = Vec::with_capacity(queries.len());
    for query in queries {
        let start = Instant::now();
        let hits = ix.search(query, "", 20, 0).unwrap();
        warm.push(start.elapsed());
        assert!(!hits.is_empty(), "{} query {query:?} found nothing", mode.name());
    }
    let mut sorted = warm.clone();
    let p95 = percentile(&mut sorted, 0.95);
    (cold_query, p95, warm)
}

fn reopen_samples(dir: &Path, mode: Mode, query: &str) -> (Duration, Duration, Duration) {
    let mut opens = Vec::with_capacity(REOPEN_SAMPLES);
    let mut firsts = Vec::with_capacity(REOPEN_SAMPLES);
    for _ in 0..REOPEN_SAMPLES {
        let start = Instant::now();
        let ix = open(dir, mode).expect("reopen");
        opens.push(start.elapsed());
        let first = Instant::now();
        assert!(!ix.search(query, "", 20, 0).unwrap().is_empty());
        firsts.push(first.elapsed());
        drop(ix);
    }
    (
        percentile(&mut opens, 0.50),
        percentile(&mut opens, 0.95),
        percentile(&mut firsts, 0.95),
    )
}

fn deletion(dir: &Path, mode: Mode) {
    let ix = open(dir, mode).expect("deletion open");
    for i in (0..MESSAGES).step_by(1000) {
        ix.remove_event(&format!("${i:06}")).unwrap();
    }
    ix.remove_room("!room0:fixture").unwrap();
    assert_eq!(ix.prune().unwrap(), 0, "prune below the row cap must be a no-op");
    let (db, wal, _) = files(dir);
    println!(
        "SEARCH_RESOURCE_GATE deletion mode={} db={db} wal={wal}",
        mode.name()
    );
    drop(ix);
}

fn idle(dir: &Path, mode: Mode) -> (u64, u64) {
    let ix = open(dir, mode).expect("idle open");
    assert!(!ix.search("quick", "", 20, 0).unwrap().is_empty());
    let mut low = u64::MAX;
    let mut high = 0;
    for _ in 0..IDLE_SECONDS {
        std::thread::sleep(Duration::from_secs(1));
        let rss = current_rss_bytes();
        low = low.min(rss);
        high = high.max(rss);
    }
    assert!(
        high.saturating_sub(low) <= 4 * 1024 * 1024,
        "{} idle RSS grew {} bytes over {IDLE_SECONDS}s",
        mode.name(),
        high - low
    );
    drop(ix);
    (low, high)
}

fn concurrent_read_write(dir: &Path, mode: Mode) {
    let ix = open(dir, mode).expect("concurrent open");
    let path = dir.join(INDEX_FILE);
    let mut more = Vec::new();
    for i in 0..2_000 {
        more.push(Row {
            event_id: format!("$concurrent{i:06}"),
            room_id: "!concurrent:fixture".to_owned(),
            sender: "@a:fixture".to_owned(),
            sender_name: "Ann".to_owned(),
            body: format!("concurrent quick brown fox {i}"),
            ts: 1_800_000_000_000 + i,
        });
    }
    std::thread::scope(|scope| {
        let reader = scope.spawn(|| {
            let conn = Connection::open(&path).unwrap();
            match mode {
                Mode::Plain => {}
                Mode::Keyed => apply_key(&conn, &key()).unwrap(),
            }
            let mut found = 0;
            for _ in 0..20 {
                let count: i64 = conn
                    .query_row(
                        "SELECT count(*) FROM messages_fts WHERE messages_fts MATCH '\"quick\"'",
                        [],
                        |r| r.get(0),
                    )
                    .unwrap();
                assert!(count > 0);
                found += count;
            }
            found
        });
        write_rows(&ix, &more);
        assert!(reader.join().unwrap() > 0);
    });
    println!(
        "SEARCH_RESOURCE_GATE concurrent mode={} rows={}",
        mode.name(),
        ix.stats().unwrap().messages
    );
}

fn p95_ms(value: Duration) -> f64 {
    value.as_secs_f64() * 1000.0
}

fn within_gate(keyed: Duration, plain: Duration) -> bool {
    keyed.as_secs_f64() <= plain.as_secs_f64() * 1.5 + 0.020
}

fn paired_within_gate(
    keyed: [Duration; 2],
    plain: [Duration; 2],
    allowance: Duration,
) -> bool {
    keyed[0].as_secs_f64() <= plain[0].as_secs_f64() * 1.5 + allowance.as_secs_f64()
        && keyed[1].as_secs_f64()
            <= plain[1].as_secs_f64() * 1.5 + allowance.as_secs_f64()
}

#[test]
fn a_slow_cold_baseline_cannot_hide_a_warm_regression() {
    let plain = [Duration::from_millis(100), Duration::from_millis(10)];
    let keyed = [Duration::from_millis(100), Duration::from_millis(40)];
    assert!(within_gate(keyed[0].max(keyed[1]), plain[0].max(plain[1])));
    assert!(!paired_within_gate(keyed, plain, Duration::from_millis(20)));
    assert!(!paired_within_gate(
        [keyed[1], keyed[0]],
        [plain[1], plain[0]],
        Duration::from_millis(20),
    ));
    assert!(paired_within_gate(plain, plain, Duration::from_millis(20)));
    assert!(!paired_within_gate(
        [Duration::from_millis(100), Duration::from_millis(20)],
        plain,
        Duration::ZERO,
    ));
}

#[test]
#[ignore = "resource gate: run with --ignored search_resource_gate --nocapture"]
fn paired_plain_and_keyed_workload_meets_resource_budgets() {
    assert!(cfg!(feature = "sqlcipher"), "the default build must provide SQLCipher");
    assert!(cfg!(target_os = "linux"), "resource counters require Linux procfs");
    let hz = cpu_clock_rate();
    let rows = dataset();
    let queries = queries();
    let plain_dir = scratch("plain");
    let keyed_dir = scratch("keyed");

    let plain_cold = build(&plain_dir, Mode::Plain, &rows, false, hz);
    let keyed_cold = build(&keyed_dir, Mode::Keyed, &rows, false, hz);
    let (plain_cold_query, plain_query_p95, plain_queries) =
        search_samples(&plain_dir, Mode::Plain, &queries);
    let (keyed_cold_query, keyed_query_p95, keyed_queries) =
        search_samples(&keyed_dir, Mode::Keyed, &queries);
    let (plain_reopen_p50, plain_reopen_p95, plain_first_p95) =
        reopen_samples(&plain_dir, Mode::Plain, "quick");
    let (keyed_reopen_p50, keyed_reopen_p95, keyed_first_p95) =
        reopen_samples(&keyed_dir, Mode::Keyed, "quick");

    let plain_warm = build(&plain_dir, Mode::Plain, &rows, true, hz);
    let keyed_warm = build(&keyed_dir, Mode::Keyed, &rows, true, hz);
    let (_, plain_warm_p95, plain_warm_queries) =
        search_samples(&plain_dir, Mode::Plain, &queries);
    let (_, keyed_warm_p95, keyed_warm_queries) =
        search_samples(&keyed_dir, Mode::Keyed, &queries);

    for (mode, dir) in [(Mode::Plain, &plain_dir), (Mode::Keyed, &keyed_dir)] {
        let (db, wal, _) = files(dir);
        let bytes = fs::read(dir.join(INDEX_FILE)).expect("read measured database");
        assert!(!bytes.is_empty(), "measured database is empty");
        let wal_bytes = match fs::read(dir.join(format!("{INDEX_FILE}-wal"))) {
            Ok(bytes) => bytes,
            Err(err) if err.kind() == std::io::ErrorKind::NotFound => Vec::new(),
            Err(err) => panic!("cannot read measured WAL: {err}"),
        };
        if mode == Mode::Keyed {
            assert!(
                !bytes.starts_with(SQLITE_HEADER),
                "keyed database kept a plaintext SQLite header"
            );
            assert!(
                !wal_bytes.starts_with(SQLITE_HEADER),
                "keyed WAL kept a plaintext SQLite header"
            );
            assert!(
                !bytes.windows(9).any(|window| window == b"marker000"),
                "plaintext body in the keyed database"
            );
        } else {
            assert!(bytes.starts_with(SQLITE_HEADER), "plain index lost its header");
        }
        println!(
            "SEARCH_RESOURCE_GATE disk mode={} db={db} wal={wal}",
            mode.name()
        );
    }

    // A wrong key must fail without rewriting any bytes.
    let before = fs::read(keyed_dir.join(INDEX_FILE)).unwrap();
    let wrong = SearchKey([0x5b; SEARCH_KEY_BYTES]);
    assert!(
        SearchIndex::open_with(&keyed_dir, &SearchAccess::Keyed(wrong), true).is_err(),
        "a wrong key opened the keyed index"
    );
    assert_eq!(
        fs::read(keyed_dir.join(INDEX_FILE)).unwrap(),
        before,
        "a wrong-key open rewrote the keyed index"
    );

    let mut post_workload = Vec::new();
    for (mode, dir) in [(Mode::Plain, &plain_dir), (Mode::Keyed, &keyed_dir)] {
        deletion(dir, mode);
        concurrent_read_write(dir, mode);
        let rows = open(dir, mode).unwrap().stats().unwrap().messages;
        assert_eq!(rows, (MESSAGES - MESSAGES / ROOMS + 2_000) as i64);
        let (db, wal, _) = files(dir);
        post_workload.push((rows, db, wal));
    }
    let (plain_post_rows, plain_post_db, plain_post_wal) = post_workload[0];
    let (keyed_post_rows, keyed_post_db, keyed_post_wal) = post_workload[1];
    let (plain_idle_low, plain_idle_high) = idle(&plain_dir, Mode::Plain);
    let (keyed_idle_low, keyed_idle_high) = idle(&keyed_dir, Mode::Keyed);

    let rss_allowance = (plain_cold.peak_rss / 5).max(32 * 1024 * 1024);
    let keyed_rss_growth = keyed_cold.peak_rss.saturating_sub(plain_cold.peak_rss);
    let warm_rss_allowance = (plain_warm.peak_rss / 5).max(32 * 1024 * 1024);
    let keyed_warm_rss_growth = keyed_warm.peak_rss.saturating_sub(plain_warm.peak_rss);

    let mut sorted_plain = plain_queries.clone();
    let mut sorted_keyed = keyed_queries.clone();
    let mut sorted_plain_warm = plain_warm_queries.clone();
    let mut sorted_keyed_warm = keyed_warm_queries.clone();
    println!(
        "SEARCH_RESOURCE_GATE metrics {}",
        serde_json::json!({
            "messages": MESSAGES,
            "rooms": ROOMS,
            "searches": SEARCH_SAMPLES,
            "reopens": REOPEN_SAMPLES,
            "cpu_clock_hz": hz,
            "plain": {
                "build_cold_ms": p95_ms(plain_cold.wall),
                "build_warm_ms": p95_ms(plain_warm.wall),
                "cpu_cold_ms": p95_ms(plain_cold.cpu),
                "cpu_warm_ms": p95_ms(plain_warm.cpu),
                "peak_rss_cold": plain_cold.peak_rss,
                "peak_rss_warm": plain_warm.peak_rss,
                "db": plain_cold.db, "wal": plain_cold.wal, "shm": plain_cold.shm,
                "query_cold_ms": p95_ms(plain_cold_query),
                "query_p50_ms": p95_ms(percentile(&mut sorted_plain, 0.50)),
                "query_p95_ms": p95_ms(plain_query_p95),
                "query_samples_ms": plain_queries.iter().map(|value| p95_ms(*value)).collect::<Vec<_>>(),
                "query_warm_p50_ms": p95_ms(percentile(&mut sorted_plain_warm, 0.50)),
                "query_warm_p95_ms": p95_ms(plain_warm_p95),
                "query_warm_samples_ms": plain_warm_queries.iter().map(|value| p95_ms(*value)).collect::<Vec<_>>(),
                "reopen_p50_ms": p95_ms(plain_reopen_p50),
                "reopen_p95_ms": p95_ms(plain_reopen_p95),
                "first_search_p95_ms": p95_ms(plain_first_p95),
                "post_workload_rows": plain_post_rows,
                "post_workload_db": plain_post_db,
                "post_workload_wal": plain_post_wal,
                "idle_rss_low": plain_idle_low,
                "idle_rss_high": plain_idle_high,
                "idle_rss_growth": plain_idle_high.saturating_sub(plain_idle_low),
            },
            "keyed": {
                "build_cold_ms": p95_ms(keyed_cold.wall),
                "build_warm_ms": p95_ms(keyed_warm.wall),
                "cpu_cold_ms": p95_ms(keyed_cold.cpu),
                "cpu_warm_ms": p95_ms(keyed_warm.cpu),
                "peak_rss_cold": keyed_cold.peak_rss,
                "peak_rss_warm": keyed_warm.peak_rss,
                "db": keyed_cold.db, "wal": keyed_cold.wal, "shm": keyed_cold.shm,
                "query_cold_ms": p95_ms(keyed_cold_query),
                "query_p50_ms": p95_ms(percentile(&mut sorted_keyed, 0.50)),
                "query_p95_ms": p95_ms(keyed_query_p95),
                "query_samples_ms": keyed_queries.iter().map(|value| p95_ms(*value)).collect::<Vec<_>>(),
                "query_warm_p50_ms": p95_ms(percentile(&mut sorted_keyed_warm, 0.50)),
                "query_warm_p95_ms": p95_ms(keyed_warm_p95),
                "query_warm_samples_ms": keyed_warm_queries.iter().map(|value| p95_ms(*value)).collect::<Vec<_>>(),
                "reopen_p50_ms": p95_ms(keyed_reopen_p50),
                "reopen_p95_ms": p95_ms(keyed_reopen_p95),
                "first_search_p95_ms": p95_ms(keyed_first_p95),
                "post_workload_rows": keyed_post_rows,
                "post_workload_db": keyed_post_db,
                "post_workload_wal": keyed_post_wal,
                "idle_rss_low": keyed_idle_low,
                "idle_rss_high": keyed_idle_high,
                "idle_rss_growth": keyed_idle_high.saturating_sub(keyed_idle_low),
            },
            "budgets": {
                "query_p95_limit_ms": p95_ms(plain_query_p95) * 1.5 + 20.0,
                "query_warm_p95_limit_ms": p95_ms(plain_warm_p95) * 1.5 + 20.0,
                "reopen_p95_limit_ms": p95_ms(plain_reopen_p95) * 1.5 + 20.0,
                "cpu_cold_limit_ms": p95_ms(plain_cold.cpu) * 1.5,
                "cpu_warm_limit_ms": p95_ms(plain_warm.cpu) * 1.5,
                "rss_limit_bytes": plain_cold.peak_rss + rss_allowance,
                "rss_growth_bytes": keyed_rss_growth,
                "rss_warm_limit_bytes": plain_warm.peak_rss + warm_rss_allowance,
                "rss_warm_growth_bytes": keyed_warm_rss_growth,
                "idle_limit_bytes": 4 * 1024 * 1024,
            },
        })
    );

    assert!(
        paired_within_gate(
            [keyed_query_p95, keyed_warm_p95],
            [plain_query_p95, plain_warm_p95],
            Duration::from_millis(20),
        ),
        "a keyed query p95 exceeds its phase's 1.5x plain baseline + 20 ms"
    );
    assert!(
        within_gate(keyed_reopen_p95, plain_reopen_p95),
        "keyed reopen p95 {keyed_reopen_p95:?} exceeds 1.5x plain {plain_reopen_p95:?} + 20 ms"
    );
    assert!(
        paired_within_gate(
            [keyed_cold.cpu, keyed_warm.cpu],
            [plain_cold.cpu, plain_warm.cpu],
            Duration::ZERO,
        ),
        "keyed indexing CPU exceeds its phase's 1.5x plain baseline"
    );
    assert!(
        keyed_rss_growth <= rss_allowance,
        "keyed peak RSS grew {keyed_rss_growth} bytes over plain, allowance {rss_allowance}"
    );
    assert!(
        keyed_warm_rss_growth <= warm_rss_allowance,
        "keyed warm peak RSS grew {keyed_warm_rss_growth} bytes over plain, allowance {warm_rss_allowance}"
    );

    let _ = fs::remove_dir_all(&plain_dir);
    let _ = fs::remove_dir_all(&keyed_dir);
}
