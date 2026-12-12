//! The migration journal: one durable record routing every coordinated
//! store to a single generation. The journal phase at or past Activated is
//! the commit point; the marker's `active_generation` is reconciled to it.
#![allow(dead_code)]

use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::Duration;

use std::collections::BTreeMap;

use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};

use crate::storecrypt;
use crate::storecrypt::{StoreKind, StoreMode};

pub(crate) const JOURNAL_FILE: &str = "lightning-store-migration.json";
pub(crate) const JOURNAL_VERSION: u32 = 1;
pub(crate) const GENERATIONS_DIR: &str = "generations";
pub(crate) const LEGACY_GENERATION: &str = "gen-1";

const MAX_JOURNAL_BYTES: usize = 64 * 1024;
const MAX_OPERATION_BYTES: usize = 64;

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub(crate) enum Phase {
    Planned,
    Copied,
    Verified,
    Activated,
    CleanupPending,
    Complete,
}

impl Phase {
    fn name(self) -> &'static str {
        match self {
            Phase::Planned => "planned",
            Phase::Copied => "copied",
            Phase::Verified => "verified",
            Phase::Activated => "activated",
            Phase::CleanupPending => "cleanup_pending",
            Phase::Complete => "complete",
        }
    }

    fn from_name(name: &str) -> Option<Self> {
        [
            Phase::Planned,
            Phase::Copied,
            Phase::Verified,
            Phase::Activated,
            Phase::CleanupPending,
            Phase::Complete,
        ]
        .into_iter()
        .find(|phase| phase.name() == name)
    }

    pub(crate) fn activates(self) -> bool {
        self >= Phase::Activated
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum Event {
    Copied,
    Verified,
    RecordKeyFingerprint(String),
    Activated,
    CleanupPending,
    Complete,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Refuse {
    MalformedJournal,
    MalformedMarker,
    UnsupportedVersion,
    InvalidField,
    InvalidGeneration,
    StaleOperation,
    MalformedTransition,
    MissingKeyRecord,
    InconsistentRouting,
    Io,
}

fn marker_refuse(error: storecrypt::Refuse) -> Refuse {
    match error {
        storecrypt::Refuse::UnsupportedVersion => Refuse::UnsupportedVersion,
        storecrypt::Refuse::InvalidGeneration => Refuse::InvalidGeneration,
        storecrypt::Refuse::InvalidField => Refuse::InvalidField,
        _ => Refuse::MalformedMarker,
    }
}

fn read_marker(path: &Path) -> Result<Option<storecrypt::ProtectionMarker>, Refuse> {
    match fs::read(path) {
        Ok(bytes) => Ok(Some(
            storecrypt::parse_marker(&bytes).map_err(marker_refuse)?,
        )),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(None),
        Err(_) => Err(Refuse::Io),
    }
}

impl From<storecrypt::Refuse> for Refuse {
    fn from(cause: storecrypt::Refuse) -> Self {
        match cause {
            storecrypt::Refuse::MalformedMarker => Refuse::MalformedJournal,
            storecrypt::Refuse::UnsupportedVersion => Refuse::UnsupportedVersion,
            storecrypt::Refuse::InvalidGeneration => Refuse::InvalidGeneration,
            _ => Refuse::InvalidField,
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct Journal {
    pub version: u32,
    pub account_record_id: String,
    pub operation_id: String,
    pub from_generation: String,
    pub to_generation: String,
    pub phase: Phase,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub key_record_fingerprint: Option<String>,
}

impl Journal {
    pub(crate) fn begin(
        account_record_id: &str,
        operation_id: &str,
        from_generation: &str,
        to_generation: &str,
    ) -> Result<Self, Refuse> {
        let journal = Journal {
            version: JOURNAL_VERSION,
            account_record_id: account_record_id.to_owned(),
            operation_id: operation_id.to_owned(),
            from_generation: from_generation.to_owned(),
            to_generation: to_generation.to_owned(),
            phase: Phase::Planned,
            key_record_fingerprint: None,
        };
        journal.validate()?;
        Ok(journal)
    }

    pub(crate) fn validate(&self) -> Result<(), Refuse> {
        if self.version != JOURNAL_VERSION {
            return Err(Refuse::UnsupportedVersion);
        }
        if !storecrypt::valid_account_id(&self.account_record_id) || !valid_operation(&self.operation_id) {
            return Err(Refuse::InvalidField);
        }
        if !storecrypt::valid_generation(&self.from_generation)
            || !storecrypt::valid_generation(&self.to_generation)
            || self.from_generation == self.to_generation
        {
            return Err(Refuse::InvalidGeneration);
        }
        if let Some(fingerprint) = &self.key_record_fingerprint {
            if !storecrypt::valid_key_id(fingerprint) {
                return Err(Refuse::InvalidField);
            }
        }
        if self.phase.activates() && self.key_record_fingerprint.is_none() {
            return Err(Refuse::MissingKeyRecord);
        }
        Ok(())
    }

    pub(crate) fn apply(&mut self, operation_id: &str, event: Event) -> Result<Phase, Refuse> {
        if operation_id != self.operation_id {
            return Err(Refuse::StaleOperation);
        }
        self.validate()?;
        match event {
            Event::RecordKeyFingerprint(fingerprint) => {
                if self.phase.activates() || !storecrypt::valid_key_id(&fingerprint) {
                    return Err(Refuse::MalformedTransition);
                }
                if let Some(existing) = &self.key_record_fingerprint {
                    if *existing != fingerprint {
                        return Err(Refuse::MalformedTransition);
                    }
                } else {
                    self.key_record_fingerprint = Some(fingerprint);
                }
            }
            Event::Copied if self.phase == Phase::Planned => self.phase = Phase::Copied,
            Event::Verified if self.phase == Phase::Copied => self.phase = Phase::Verified,
            Event::Activated if self.phase == Phase::Verified => {
                if self.key_record_fingerprint.is_none() {
                    return Err(Refuse::MissingKeyRecord);
                }
                self.phase = Phase::Activated;
            }
            Event::CleanupPending if self.phase == Phase::Activated => {
                self.phase = Phase::CleanupPending
            }
            Event::Complete if self.phase == Phase::CleanupPending => self.phase = Phase::Complete,
            _ => return Err(Refuse::MalformedTransition),
        }
        self.validate()?;
        Ok(self.phase)
    }

    fn to_json(&self) -> Result<Vec<u8>, Refuse> {
        serde_json::to_vec_pretty(self).map_err(|_| Refuse::MalformedJournal)
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct RawJournal {
    version: u32,
    account_record_id: String,
    operation_id: String,
    from_generation: String,
    to_generation: String,
    phase: String,
    #[serde(default)]
    key_record_fingerprint: Option<String>,
}

pub(crate) fn parse_journal(bytes: &[u8]) -> Result<Journal, Refuse> {
    if bytes.is_empty() || bytes.len() > MAX_JOURNAL_BYTES {
        return Err(Refuse::MalformedJournal);
    }
    let raw: RawJournal = serde_json::from_slice(bytes).map_err(|_| Refuse::MalformedJournal)?;
    if raw.version != JOURNAL_VERSION {
        return Err(Refuse::UnsupportedVersion);
    }
    let phase = Phase::from_name(&raw.phase).ok_or(Refuse::MalformedJournal)?;
    let journal = Journal {
        version: raw.version,
        account_record_id: raw.account_record_id,
        operation_id: raw.operation_id,
        from_generation: raw.from_generation,
        to_generation: raw.to_generation,
        phase,
        key_record_fingerprint: raw.key_record_fingerprint,
    };
    journal.validate()?;
    Ok(journal)
}

fn valid_operation(id: &str) -> bool {
    !id.is_empty()
        && id.len() <= MAX_OPERATION_BYTES
        && id != "."
        && id != ".."
        && id.chars().all(|c| c.is_ascii_alphanumeric() || matches!(c, '-' | '_' | '.'))
}

pub(crate) fn generation_dir(root: &Path, generation: &str) -> Result<PathBuf, Refuse> {
    if !storecrypt::valid_generation(generation) {
        return Err(Refuse::InvalidGeneration);
    }
    if generation == LEGACY_GENERATION {
        return Ok(root.to_path_buf());
    }
    Ok(root.join(GENERATIONS_DIR).join(generation))
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum Restart {
    Authoritative { generation: String },
    CleanupPending { generation: String, retired: String },
}

pub(crate) fn restart_action(
    journal: Option<&Journal>,
    marker_generation: &str,
) -> Result<Restart, Refuse> {
    if !storecrypt::valid_generation(marker_generation) {
        return Err(Refuse::InvalidGeneration);
    }
    let Some(journal) = journal else {
        return Ok(Restart::Authoritative { generation: marker_generation.to_owned() });
    };
    journal.validate()?;
    if journal.phase.activates() {
        if marker_generation != journal.from_generation
            && marker_generation != journal.to_generation
        {
            return Err(Refuse::InconsistentRouting);
        }
        return Ok(if journal.phase == Phase::CleanupPending {
            Restart::CleanupPending {
                generation: journal.to_generation.clone(),
                retired: journal.from_generation.clone(),
            }
        } else {
            Restart::Authoritative { generation: journal.to_generation.clone() }
        });
    }
    if marker_generation != journal.from_generation {
        return Err(Refuse::InconsistentRouting);
    }
    Ok(Restart::Authoritative { generation: journal.from_generation.clone() })
}

pub(crate) fn load_journal(root: &Path) -> Result<Option<Journal>, Refuse> {
    use std::io::Read;
    let path = root.join(JOURNAL_FILE);
    let mut file = match fs::File::open(&path) {
        Ok(file) => file,
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(None),
        Err(_) => return Err(Refuse::Io),
    };
    let mut bytes = Vec::new();
    std::io::Read::by_ref(&mut file)
        .take((MAX_JOURNAL_BYTES + 1) as u64)
        .read_to_end(&mut bytes)
        .map_err(|_| Refuse::Io)?;
    if bytes.len() > MAX_JOURNAL_BYTES {
        return Err(Refuse::MalformedJournal);
    }
    Ok(Some(parse_journal(&bytes)?))
}

fn sync_parent_dir(dir: &Path) -> Result<(), Refuse> {
    #[cfg(unix)]
    {
        if dir.as_os_str().is_empty() {
            return Ok(());
        }
        let parent = fs::File::open(dir).map_err(|_| Refuse::Io)?;
        parent.sync_all().map_err(|_| Refuse::Io)?;
    }
    #[cfg(not(unix))]
    let _ = dir;
    Ok(())
}

fn atomic_write(root: &Path, name: &str, bytes: &[u8]) -> Result<(), Refuse> {
    use std::sync::atomic::{AtomicU64, Ordering};
    static TMP_COUNTER: AtomicU64 = AtomicU64::new(0);
    let suffix = TMP_COUNTER.fetch_add(1, Ordering::Relaxed);
    let tmp_name = format!("{name}.tmp-{}-{suffix}", std::process::id());
    let tmp = root.join(&tmp_name);
    let _ = fs::remove_file(&tmp);
    let mut options = fs::OpenOptions::new();
    options.write(true).create_new(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.mode(0o600);
    }
    let mut file = match options.open(&tmp) {
        Ok(file) => file,
        Err(_) => {
            let _ = fs::remove_file(&tmp);
            return Err(Refuse::Io);
        }
    };
    if file.write_all(bytes).and_then(|_| file.sync_all()).is_err() {
        drop(file);
        let _ = fs::remove_file(&tmp);
        return Err(Refuse::Io);
    }
    drop(file);
    if fs::rename(&tmp, root.join(name)).is_err() {
        let _ = fs::remove_file(&tmp);
        return Err(Refuse::Io);
    }
    sync_parent_dir(root)
}

pub(crate) fn write_journal(root: &Path, journal: &Journal) -> Result<(), Refuse> {
    journal.validate()?;
    atomic_write(root, JOURNAL_FILE, &journal.to_json()?)
}

fn real_dir(path: &Path) -> bool {
    matches!(fs::symlink_metadata(path), Ok(m) if m.is_dir() && !m.file_type().is_symlink())
}

fn activation_preflight(
    root: &Path,
    journal: &Journal,
    report: &CopyReport,
    connection_keys: &BTreeMap<StoreKind, [u8; 32]>,
) -> Result<PathBuf, Refuse> {
    journal.validate()?;
    let destination = generation_dir(root, &journal.to_generation)
        .map_err(|_| Refuse::InconsistentRouting)?;
    if destination != root && !real_dir(&destination) {
        return Err(Refuse::InconsistentRouting);
    }
    let mut seen: Vec<StoreKind> = Vec::new();
    for item in &report.items {
        if let Some(kind) = item.kind {
            if seen.contains(&kind) {
                return Err(Refuse::InvalidField);
            }
            seen.push(kind);
        }
    }
    for kind in [StoreKind::State, StoreKind::EventCache, StoreKind::Crypto] {
        let present = report
            .items
            .iter()
            .filter(|item| item.kind == Some(kind) && item.mode == StoreMode::SqlcipherV4V1)
            .count();
        if present != 1 {
            return Err(Refuse::InvalidField);
        }
        if !connection_keys.contains_key(&kind) {
            return Err(Refuse::MissingKeyRecord);
        }
    }
    Ok(destination)
}

fn expected_marker(
    root: &Path,
    journal: &Journal,
    report: &CopyReport,
    connection_keys: &BTreeMap<StoreKind, [u8; 32]>,
    media_key: Option<&[u8; 32]>,
) -> Result<storecrypt::ProtectionMarker, Refuse> {
    let marker_path = root.join(storecrypt::MARKER_FILE);
    let mut marker = match read_marker(&marker_path)? {
        Some(marker) => marker,
        None => storecrypt::ProtectionMarker {
            account_record_id: journal.account_record_id.clone(),
            active_generation: journal.from_generation.clone(),
            layout_version: storecrypt::MARKER_VERSION,
            stores: BTreeMap::new(),
        },
    };
    if marker.account_record_id != journal.account_record_id {
        return Err(Refuse::InconsistentRouting);
    }
    let mut stores = BTreeMap::new();
    for item in &report.items {
        let Some(kind) = item.kind else { continue };
        let key_id = match item.mode {
            StoreMode::SqlcipherV4V1 => {
                let key = connection_keys.get(&kind).ok_or(Refuse::MissingKeyRecord)?;
                crate::mediastore::store_key_id(kind, key)
            }
            StoreMode::SdkValuesV1 if kind == StoreKind::Media => match media_key {
                Some(key) => crate::mediastore::key_id(key),
                None => continue,
            },
            StoreMode::Plain => continue,
            StoreMode::SdkValuesV1 => continue,
        };
        stores.insert(
            kind.name().to_owned(),
            storecrypt::StoreRecord { mode: item.mode, key_id: Some(key_id) },
        );
    }
    marker.active_generation = journal.to_generation.clone();
    marker.stores = stores;
    Ok(marker)
}

fn parsed_marker(dir: &Path) -> Result<Option<storecrypt::ProtectionMarker>, Refuse> {
    match fs::read(dir.join(storecrypt::MARKER_FILE)) {
        Ok(bytes) => Ok(Some(
            storecrypt::parse_marker(&bytes).map_err(marker_refuse)?,
        )),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(None),
        Err(_) => Err(Refuse::Io),
    }
}

fn switch_marker(
    root: &Path,
    journal: &Journal,
    report: &CopyReport,
    connection_keys: &BTreeMap<StoreKind, [u8; 32]>,
    media_key: Option<&[u8; 32]>,
) -> Result<(), Refuse> {
    let marker = expected_marker(root, journal, report, connection_keys, media_key)?;
    let json = marker.to_json_pretty().map_err(marker_refuse)?;
    atomic_write(root, storecrypt::MARKER_FILE, json.as_bytes())?;
    let destination = generation_dir(root, &journal.to_generation)
        .map_err(|_| Refuse::InconsistentRouting)?;
    if destination != root {
        if !real_dir(&destination) {
            return Err(Refuse::InconsistentRouting);
        }
        atomic_write(&destination, storecrypt::MARKER_FILE, json.as_bytes())?;
    }
    Ok(())
}

pub(crate) fn activate(
    root: &Path,
    journal: &mut Journal,
    operation_id: &str,
    report: &CopyReport,
    connection_keys: &BTreeMap<StoreKind, [u8; 32]>,
    media_key: Option<&[u8; 32]>,
) -> Result<Phase, Refuse> {
    if operation_id != journal.operation_id {
        return Err(Refuse::StaleOperation);
    }
    read_marker(&root.join(storecrypt::MARKER_FILE))?;
    let destination = activation_preflight(root, journal, report, connection_keys)?;
    if destination != root && destination.is_dir() {
        read_marker(&destination.join(storecrypt::MARKER_FILE))?;
    }
    journal.apply(operation_id, Event::Activated)?;
    write_journal(root, journal)?;
    switch_marker(root, journal, report, connection_keys, media_key)?;
    if destination != root {
        atomic_write(&destination, JOURNAL_FILE, &journal.to_json()?)?;
    }
    Ok(journal.phase)
}

pub(crate) fn reconcile_marker(
    root: &Path,
    journal: &Journal,
    report: &CopyReport,
    connection_keys: &BTreeMap<StoreKind, [u8; 32]>,
    media_key: Option<&[u8; 32]>,
) -> Result<bool, Refuse> {
    journal.validate()?;
    if !journal.phase.activates() {
        return Ok(false);
    }
    read_marker(&root.join(storecrypt::MARKER_FILE))?;
    let destination = activation_preflight(root, journal, report, connection_keys)?;
    let expected = expected_marker(root, journal, report, connection_keys, media_key)?;
    let json = expected.to_json_pretty().map_err(marker_refuse)?;
    if destination != root {
        read_marker(&destination.join(storecrypt::MARKER_FILE))?;
    }
    let mut wrote = false;
    if parsed_marker(root)? != Some(expected.clone()) {
        atomic_write(root, storecrypt::MARKER_FILE, json.as_bytes())?;
        wrote = true;
    }
    if destination != root {
        if parsed_marker(&destination)? != Some(expected) {
            atomic_write(&destination, storecrypt::MARKER_FILE, json.as_bytes())?;
            wrote = true;
        }
        if load_journal(&destination)? != Some(journal.clone()) {
            atomic_write(&destination, JOURNAL_FILE, &journal.to_json()?)?;
            wrote = true;
        }
    }
    Ok(wrote)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum CleanupOutcome {
    Removed,
    Partial,
    NoOp,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct CleanupReport {
    pub outcome: CleanupOutcome,
    pub removed: Vec<String>,
    pub remaining: Vec<String>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum CleanupRefuse {
    StaleOperation,
    WrongPhase,
    UnsafeTarget,
    Journal(Refuse),
}

fn safe_rel(rel: &str) -> bool {
    !rel.is_empty()
        && !rel.starts_with('/')
        && !rel.split('/').any(|part| part == ".." || part == ".")
        && !rel.contains('\\')
}

pub(crate) fn cleanup_retired(
    root: &Path,
    journal: &mut Journal,
    operation_id: &str,
    inventory_rels: &[String],
) -> Result<CleanupReport, CleanupRefuse> {
    if operation_id != journal.operation_id {
        return Err(CleanupRefuse::StaleOperation);
    }
    journal.validate().map_err(CleanupRefuse::Journal)?;
    if journal.from_generation == journal.to_generation {
        return Err(CleanupRefuse::UnsafeTarget);
    }
    if journal.phase == Phase::Complete {
        return Ok(CleanupReport {
            outcome: CleanupOutcome::NoOp,
            removed: Vec::new(),
            remaining: Vec::new(),
        });
    }
    if !journal.phase.activates() {
        return Err(CleanupRefuse::WrongPhase);
    }
    if let Ok(bytes) = fs::read(root.join(storecrypt::MARKER_FILE)) {
        if let Ok(marker) = storecrypt::parse_marker(&bytes) {
            if marker.account_record_id != journal.account_record_id {
                return Err(CleanupRefuse::UnsafeTarget);
            }
        }
    }
    for rel in inventory_rels {
        let final_component = rel.rsplit('/').next().unwrap_or(rel);
        let base = final_component.strip_suffix(".tmp").unwrap_or(final_component);
        if rel.starts_with(&format!("{GENERATIONS_DIR}/"))
            || base == storecrypt::MARKER_FILE
            || base == JOURNAL_FILE
        {
            return Err(CleanupRefuse::UnsafeTarget);
        }
    }
    let mut targets: Vec<PathBuf> = Vec::new();
    let mut labels: Vec<String> = Vec::new();
    if journal.from_generation == LEGACY_GENERATION {
        for rel in inventory_rels {
            if !safe_rel(rel) || rel == storecrypt::MARKER_FILE || rel == JOURNAL_FILE {
                return Err(CleanupRefuse::UnsafeTarget);
            }
            let parts: Vec<&str> = rel.split('/').collect();
            for end in 1..parts.len() {
                let intermediate = root.join(parts[..end].join("/"));
                if let Ok(metadata) = fs::symlink_metadata(&intermediate) {
                    if metadata.file_type().is_symlink() {
                        return Err(CleanupRefuse::UnsafeTarget);
                    }
                }
            }
            for suffix in ["", "-wal", "-shm", "-journal"] {
                let candidate = root.join(format!("{rel}{suffix}"));
                if candidate.symlink_metadata().is_ok() {
                    targets.push(candidate);
                    labels.push(format!("{rel}{suffix}"));
                }
            }
        }
    } else {
        let generations = root.join(GENERATIONS_DIR);
        if matches!(fs::symlink_metadata(&generations), Ok(m) if m.file_type().is_symlink()) {
            return Err(CleanupRefuse::UnsafeTarget);
        }
        let dir = generation_dir(root, &journal.from_generation)
            .map_err(|_| CleanupRefuse::UnsafeTarget)?;
        if dir == root || !real_dir(&dir) {
            return Err(CleanupRefuse::UnsafeTarget);
        }
        let mut stack = vec![dir];
        while let Some(current) = stack.pop() {
            for entry in fs::read_dir(&current).map_err(|_| CleanupRefuse::UnsafeTarget)? {
                let entry = entry.map_err(|_| CleanupRefuse::UnsafeTarget)?;
                let path = entry.path();
                let metadata = fs::symlink_metadata(&path)
                    .map_err(|_| CleanupRefuse::UnsafeTarget)?;
                if metadata.file_type().is_symlink() {
                    return Err(CleanupRefuse::UnsafeTarget);
                }
                if metadata.is_dir() {
                    stack.push(path);
                } else {
                    labels.push(
                        path.strip_prefix(root)
                            .map(|rel| rel.to_string_lossy().into_owned())
                            .unwrap_or_default(),
                    );
                    targets.push(path);
                }
            }
        }
    }
    let mut removed = Vec::new();
    let mut remaining = Vec::new();
    for (target, label) in targets.into_iter().zip(labels) {
        match fs::remove_file(&target) {
            Ok(()) => removed.push(label),
            Err(_) => remaining.push(label),
        }
    }
    let outcome = if !remaining.is_empty() {
        CleanupOutcome::Partial
    } else if removed.is_empty() {
        CleanupOutcome::NoOp
    } else {
        CleanupOutcome::Removed
    };
    if outcome == CleanupOutcome::Partial {
        if journal.phase == Phase::Activated {
            journal.apply(operation_id, Event::CleanupPending).map_err(CleanupRefuse::Journal)?;
            write_journal(root, journal).map_err(CleanupRefuse::Journal)?;
        }
        return Ok(CleanupReport { outcome, removed, remaining });
    }
    if journal.phase == Phase::Activated {
        journal.apply(operation_id, Event::CleanupPending).map_err(CleanupRefuse::Journal)?;
    }
    journal.apply(operation_id, Event::Complete).map_err(CleanupRefuse::Journal)?;
    write_journal(root, journal).map_err(CleanupRefuse::Journal)?;
    Ok(CleanupReport { outcome, removed, remaining })
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum WorkKind {
    Send,
    Upload,
    Export,
    Call,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum RefuseWork {
    Maintenance,
    LiveCall,
    AlreadyMaintenance,
    NotMaintenance,
}

#[derive(Default)]
pub(crate) struct MaintenanceAdmission {
    maintenance: bool,
    in_flight: Vec<(WorkKind, String)>,
}

impl MaintenanceAdmission {
    pub(crate) fn new() -> Self {
        Self::default()
    }

    pub(crate) fn maintenance(&self) -> bool {
        self.maintenance
    }

    pub(crate) fn active_call(&self) -> bool {
        self.in_flight.iter().any(|(kind, _)| *kind == WorkKind::Call)
    }

    pub(crate) fn begin(&mut self) -> Result<(), RefuseWork> {
        if self.maintenance {
            return Err(RefuseWork::AlreadyMaintenance);
        }
        if self.active_call() {
            return Err(RefuseWork::LiveCall);
        }
        self.maintenance = true;
        Ok(())
    }

    pub(crate) fn admit(&mut self, kind: WorkKind, token: &str) -> Result<(), RefuseWork> {
        if self.maintenance {
            return Err(RefuseWork::Maintenance);
        }
        self.in_flight.push((kind, token.to_owned()));
        Ok(())
    }

    pub(crate) fn settle(&mut self, kind: WorkKind, token: &str) -> bool {
        let Some(position) = self
            .in_flight
            .iter()
            .position(|(known_kind, known_token)| *known_kind == kind && known_token == token)
        else {
            return false;
        };
        self.in_flight.remove(position);
        true
    }

    pub(crate) fn unsettled(&self) -> &[(WorkKind, String)] {
        &self.in_flight
    }

    pub(crate) fn abort(&mut self) -> bool {
        let was = self.maintenance;
        self.maintenance = false;
        was
    }
}

#[derive(Debug, PartialEq, Eq)]
pub(crate) enum QuiesceRefuse {
    NotMaintenance,
    Unsettled,
    TimedOutNotClosed,
    ReserveRefused(u64),
    InvalidPath,
    NoOwnersRegistered,
}

pub(crate) fn quiesce_and_reserve(
    admission: &mut MaintenanceAdmission,
    store_path: &Path,
    owner_serial: u64,
    probes: &[Arc<crate::storeclose::StoreProbe>],
    budget: Duration,
) -> Result<crate::storeclose::Reservation, QuiesceRefuse> {
    if !admission.maintenance() {
        return Err(QuiesceRefuse::NotMaintenance);
    }
    if !admission.unsettled().is_empty() {
        admission.abort();
        return Err(QuiesceRefuse::Unsettled);
    }
    let id = crate::storeclose::path_id(store_path).map_err(|_| {
        admission.abort();
        QuiesceRefuse::InvalidPath
    })?;
    let registered = crate::storeclose::snapshot_registered(store_path);
    if registered.is_empty() && probes.is_empty() {
        admission.abort();
        return Err(QuiesceRefuse::NoOwnersRegistered);
    }
    let reservation = crate::storeclose::reserve(id, owner_serial).map_err(|holder| {
        admission.abort();
        QuiesceRefuse::ReserveRefused(holder)
    })?;
    let mut everyone: Vec<Arc<crate::storeclose::StoreProbe>> = registered;
    everyone.extend(probes.iter().cloned());
    let released = crate::storeclose::wait_released(
        &everyone,
        budget,
        crate::storeclose::RuntimeShutdown::Completed,
    );
    if !released.closed {
        drop(reservation);
        admission.abort();
        return Err(QuiesceRefuse::TimedOutNotClosed);
    }
    Ok(reservation)
}

/// One admission registry for an account store: keyed by store path, owner
/// serial and generation, so a stale generation's callbacks never settle
/// another generation's work.
#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub(crate) struct AccountKey {
    pub store_path: String,
    pub serial: u64,
    pub generation: u64,
}

#[derive(Default)]
pub(crate) struct RegistryEntry {
    pub admission: MaintenanceAdmission,
    pub reservation: Option<crate::storeclose::Reservation>,
}

fn admission_registry()
-> &'static std::sync::Mutex<std::collections::HashMap<AccountKey, RegistryEntry>> {
    static REGISTRY: std::sync::OnceLock<
        std::sync::Mutex<std::collections::HashMap<AccountKey, RegistryEntry>>,
    > = std::sync::OnceLock::new();
    REGISTRY.get_or_init(|| std::sync::Mutex::new(std::collections::HashMap::new()))
}

pub(crate) fn work_kind_from_code(code: i32) -> Option<WorkKind> {
    match code {
        0 => Some(WorkKind::Send),
        1 => Some(WorkKind::Upload),
        2 => Some(WorkKind::Export),
        3 => Some(WorkKind::Call),
        _ => None,
    }
}

pub(crate) fn registry_begin(key: &AccountKey, live_call: bool) -> Result<(), RefuseWork> {
    let mut map = admission_registry().lock().map_err(|_| RefuseWork::Maintenance)?;
    let entry = map.entry(key.clone()).or_default();
    if live_call || entry.admission.active_call() {
        return Err(RefuseWork::LiveCall);
    }
    entry.admission.begin()
}

pub(crate) fn registry_admit(
    key: &AccountKey,
    kind: WorkKind,
    token: &str,
) -> Result<(), RefuseWork> {
    let mut map = admission_registry().lock().map_err(|_| RefuseWork::Maintenance)?;
    let entry = map.entry(key.clone()).or_default();
    entry.admission.admit(kind, token)
}

pub(crate) fn registry_settle(key: &AccountKey, kind: WorkKind, token: &str) -> bool {
    let Ok(mut map) = admission_registry().lock() else {
        return false;
    };
    match map.get_mut(key) {
        Some(entry) => entry.admission.settle(kind, token),
        None => false,
    }
}

pub(crate) fn registry_abort(key: &AccountKey) -> bool {
    let Ok(mut map) = admission_registry().lock() else {
        return false;
    };
    match map.get_mut(key) {
        Some(entry) => {
            entry.reservation = None;
            entry.admission.abort()
        }
        None => false,
    }
}

pub(crate) fn registry_maintenance(key: &AccountKey) -> bool {
    let Ok(map) = admission_registry().lock() else {
        return false;
    };
    map.get(key).is_some_and(|entry| entry.admission.maintenance())
}

pub(crate) fn registry_unsettled_count(key: &AccountKey) -> usize {
    let Ok(map) = admission_registry().lock() else {
        return 0;
    };
    map.get(key).map_or(0, |entry| entry.admission.unsettled().len())
}

/// Quiesce through the registry entry: the stored admission decides, the
/// registered probes decide closure, and the reservation is kept on the
/// entry until abort/release. Every refusal aborts admission.
pub(crate) fn registry_quiesce_and_reserve(
    key: &AccountKey,
    store_path: &Path,
    budget: Duration,
) -> Result<(), QuiesceRefuse> {
    let mut map = match admission_registry().lock() {
        Ok(map) => map,
        Err(_) => return Err(QuiesceRefuse::InvalidPath),
    };
    let Some(entry) = map.get_mut(key) else {
        return Err(QuiesceRefuse::NotMaintenance);
    };
    let reservation = quiesce_and_reserve(
        &mut entry.admission,
        store_path,
        key.serial,
        &[],
        budget,
    )?;
    entry.reservation = Some(reservation);
    Ok(())
}

pub(crate) fn registry_release_reservation(key: &AccountKey) -> bool {
    let Ok(mut map) = admission_registry().lock() else {
        return false;
    };
    match map.get_mut(key) {
        Some(entry) => {
            let held = entry.reservation.is_some();
            entry.reservation = None;
            entry.admission.abort();
            held
        }
        None => false,
    }
}

const STATE_DB: &str = "matrix-sdk-state.sqlite3";
const CRYPTO_DB: &str = "matrix-sdk-crypto.sqlite3";
const MEDIA_DB: &str = "matrix-sdk-media.sqlite3";
const EVENT_CACHE_DB: &str = "matrix-sdk-event-cache.sqlite3";
const SEARCH_DB: &str = "lightning-search.sqlite3";
const MEDIA_FILES_DIR: &str = "lightning-media-files";
const SIDECAR_SUFFIXES: [&str; 3] = ["-wal", "-shm", "-journal"];
const SPACE_MARGIN: u64 = 4 * 1024 * 1024;

#[derive(Debug, PartialEq, Eq)]
pub(crate) enum CopyRefuse {
    UnknownOwnership(String),
    AmbiguousPlacement(String),
    UnclosedSource(String),
    DestinationExists,
    MissingKey(StoreKind),
    SourceMissing,
    Adapter(String),
    Io,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct CopiedItem {
    pub rel: String,
    pub kind: Option<StoreKind>,
    pub mode: StoreMode,
    pub bytes: u64,
    pub sha256: String,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct CopyReport {
    pub items: Vec<CopiedItem>,
    pub skipped: Vec<String>,
    pub required_bytes: u64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum CopyHow {
    Encrypted(StoreKind),
    Bytes(Option<StoreKind>),
    Skip(&'static str),
}

fn classify(rel: &str, name: &str) -> Result<CopyHow, CopyRefuse> {
    for (db, kind) in [
        (STATE_DB, StoreKind::State),
        (CRYPTO_DB, StoreKind::Crypto),
        (EVENT_CACHE_DB, StoreKind::EventCache),
        (SEARCH_DB, StoreKind::Search),
    ] {
        if name == db {
            return Ok(CopyHow::Encrypted(kind));
        }
    }
    if name == MEDIA_DB {
        return Ok(CopyHow::Bytes(Some(StoreKind::Media)));
    }
    if let Some(base) = SIDECAR_SUFFIXES.iter().find_map(|suffix| name.strip_suffix(suffix)) {
        if [STATE_DB, CRYPTO_DB, EVENT_CACHE_DB, SEARCH_DB, MEDIA_DB].contains(&base) {
            return Ok(CopyHow::Skip("sidecar"));
        }
    }
    if rel.starts_with(&format!("{MEDIA_FILES_DIR}/"))
        || rel.contains(&format!("/{MEDIA_FILES_DIR}/"))
    {
        if name.ends_with(".media") {
            return Ok(CopyHow::Bytes(None));
        }
        if name.ends_with(".partial") {
            return Ok(CopyHow::Skip("partial"));
        }
        return Err(CopyRefuse::UnknownOwnership(rel.to_owned()));
    }
    if matches!(
        name,
        "lightning-store-protection.json"
            | "lightning-store-migration.json"
            | "lightning-store-layout"
            | "lightning-search-rebuild.json"
            | "CACHEDIR.TAG"
    ) {
        return Ok(CopyHow::Skip("root-record"));
    }
    Err(CopyRefuse::UnknownOwnership(rel.to_owned()))
}

struct PlannedItem {
    rel: String,
    source: PathBuf,
    how: CopyHow,
    source_bytes: u64,
}

fn inventory(root: &Path) -> Result<Vec<PlannedItem>, CopyRefuse> {
    if !root.is_dir() {
        return Err(CopyRefuse::SourceMissing);
    }
    let mut items = Vec::new();
    let mut kinds: Vec<(StoreKind, String)> = Vec::new();
    let mut stack: Vec<(PathBuf, String)> = vec![(root.to_path_buf(), String::new())];
    while let Some((dir, prefix)) = stack.pop() {
        let entries = fs::read_dir(&dir).map_err(|_| CopyRefuse::Io)?;
        let mut entries: Vec<_> = entries.collect::<Result<_, _>>().map_err(|_| CopyRefuse::Io)?;
        entries.sort_by_key(|entry| entry.file_name());
        for entry in entries {
            let name = entry.file_name().to_string_lossy().into_owned();
            let rel = if prefix.is_empty() { name.clone() } else { format!("{prefix}/{name}") };
            let path = entry.path();
            let metadata = fs::symlink_metadata(&path).map_err(|_| CopyRefuse::Io)?;
            if metadata.file_type().is_symlink() {
                let _ = metadata;
                return Err(CopyRefuse::UnknownOwnership(rel));
            }
            if metadata.is_dir() {
                if rel == GENERATIONS_DIR {
                    continue;
                }
                if rel == MEDIA_FILES_DIR
                    || rel == "cache"
                    || rel.ends_with(&format!("/{MEDIA_FILES_DIR}"))
                    || prefix == MEDIA_FILES_DIR
                    || prefix.ends_with(&format!("/{MEDIA_FILES_DIR}"))
                {
                    stack.push((path, rel));
                    continue;
                }
                return Err(CopyRefuse::UnknownOwnership(rel));
            }
            if !metadata.is_file() {
                return Err(CopyRefuse::UnknownOwnership(rel));
            }
            let how = classify(&rel, &name)?;
            let base = SIDECAR_SUFFIXES
                .iter()
                .find_map(|suffix| name.strip_suffix(suffix).map(|base| (base, suffix)))
                .filter(|(base, _)| {
                    [STATE_DB, CRYPTO_DB, EVENT_CACHE_DB, SEARCH_DB, MEDIA_DB].contains(base)
                });
            if let Some((_, suffix)) = base {
                if metadata.len() > 0 && *suffix != "-shm" {
                    return Err(CopyRefuse::UnclosedSource(rel));
                }
                if metadata.len() > 0 {
                    return Err(CopyRefuse::UnclosedSource(rel));
                }
            }
            if let CopyHow::Encrypted(kind) | CopyHow::Bytes(Some(kind)) = how {
                if let Some((_, seen)) = kinds.iter().find(|(seen_kind, _)| *seen_kind == kind) {
                    let _ = seen;
                    return Err(CopyRefuse::AmbiguousPlacement(rel));
                }
                kinds.push((kind, rel.clone()));
            }
            items.push(PlannedItem {
                rel,
                source: path,
                how,
                source_bytes: metadata.len(),
            });
        }
    }
    items.sort_by(|a, b| a.rel.cmp(&b.rel));
    Ok(items)
}

fn digest_file(path: &Path) -> Result<(u64, String), CopyRefuse> {
    let bytes = fs::read(path).map_err(|_| CopyRefuse::Io)?;
    let digest = Sha256::digest(&bytes);
    Ok((
        bytes.len() as u64,
        digest.iter().map(|byte| format!("{byte:02x}")).collect(),
    ))
}

fn sync_file(path: &Path) -> Result<(), CopyRefuse> {
    fs::File::open(path).and_then(|file| file.sync_all()).map_err(|_| CopyRefuse::Io)
}

pub(crate) fn required_bytes(items: &[PlannedItem]) -> u64 {
    let source: u64 = items
        .iter()
        .filter(|item| !matches!(item.how, CopyHow::Skip(_)))
        .map(|item| item.source_bytes)
        .sum();
    source + source / 10 + SPACE_MARGIN
}

pub(crate) fn copy_generation(
    source_root: &Path,
    to_generation: &str,
    encrypted_keys: &BTreeMap<StoreKind, [u8; 32]>,
    expected_modes: &BTreeMap<StoreKind, StoreMode>,
) -> Result<CopyReport, CopyRefuse> {
    let destination_root = generation_dir(source_root, to_generation)
        .map_err(|_| CopyRefuse::UnknownOwnership(to_generation.to_owned()))?;
    if to_generation == LEGACY_GENERATION {
        return Err(CopyRefuse::UnknownOwnership(to_generation.to_owned()));
    }
    if fs::symlink_metadata(&destination_root).is_ok() {
        return Err(CopyRefuse::DestinationExists);
    }
    let items = inventory(source_root)?;
    for item in &items {
        if let CopyHow::Encrypted(kind) = item.how {
            if !encrypted_keys.contains_key(&kind) {
                return Err(CopyRefuse::MissingKey(kind));
            }
        }
    }
    let generations_dir = source_root.join(GENERATIONS_DIR);
    let made_generations = !generations_dir.exists();
    if made_generations {
        fs::create_dir(&generations_dir).map_err(|_| CopyRefuse::Io)?;
    }
    if fs::symlink_metadata(&destination_root).is_ok() {
        return Err(CopyRefuse::DestinationExists);
    }
    if let Err(error) = fs::create_dir(&destination_root) {
        if error.kind() == std::io::ErrorKind::AlreadyExists {
            return Err(CopyRefuse::DestinationExists);
        }
        return Err(CopyRefuse::Io);
    }
    let result = copy_items(
        source_root,
        &destination_root,
        &items,
        encrypted_keys,
        expected_modes,
    );
    if result.is_err() {
        let _ = fs::remove_dir_all(&destination_root);
        if made_generations {
            let _ = fs::remove_dir(&generations_dir);
        }
    }
    result
}

fn copy_items(
    source_root: &Path,
    destination_root: &Path,
    items: &[PlannedItem],
    encrypted_keys: &BTreeMap<StoreKind, [u8; 32]>,
    expected_modes: &BTreeMap<StoreKind, StoreMode>,
) -> Result<CopyReport, CopyRefuse> {
    let mut report = CopyReport {
        items: Vec::new(),
        skipped: Vec::new(),
        required_bytes: required_bytes(items),
    };
    for item in items {
        let destination = destination_root.join(&item.rel);
        match item.how {
            CopyHow::Skip(_) => report.skipped.push(item.rel.clone()),
            CopyHow::Encrypted(kind) => {
                if let Some(parent) = destination.parent() {
                    fs::create_dir_all(parent).map_err(|_| CopyRefuse::Io)?;
                }
                let key = encrypted_keys.get(&kind).copied().ok_or(CopyRefuse::MissingKey(kind))?;
                matrix_sdk_sqlite::copy_plain_database_to_encrypted(
                    &item.source,
                    &destination,
                    &matrix_sdk_sqlite::ConnectionKey::new(&key),
                )
                .map_err(|error| CopyRefuse::Adapter(error.to_string()))?;
                sync_file(&destination)?;
                let (bytes, sha256) = digest_file(&destination)?;
                report.items.push(CopiedItem {
                    rel: item.rel.clone(),
                    kind: Some(kind),
                    mode: expected_modes.get(&kind).copied().unwrap_or(StoreMode::SqlcipherV4V1),
                    bytes,
                    sha256,
                });
            }
            CopyHow::Bytes(kind) => {
                if let Some(parent) = destination.parent() {
                    fs::create_dir_all(parent).map_err(|_| CopyRefuse::Io)?;
                }
                fs::copy(&item.source, &destination).map_err(|_| CopyRefuse::Io)?;
                sync_file(&destination)?;
                let (bytes, sha256) = digest_file(&destination)?;
                let mode = kind
                    .and_then(|kind| expected_modes.get(&kind).copied())
                    .unwrap_or(StoreMode::Plain);
                report.items.push(CopiedItem {
                    rel: item.rel.clone(),
                    kind,
                    mode,
                    bytes,
                    sha256,
                });
            }
        }
        let _ = source_root;
    }
    Ok(report)
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum VerifyRefuse {
    MissingFile(String),
    DigestMismatch(String),
    AttachmentMismatch(String),
    PlaintextDestination(String),
    IntegrityFailed(String),
    SchemaObjectMismatch(String),
    SqlcipherUnavailable,
}

impl VerifyRefuse {
    pub(crate) fn category(&self) -> &'static str {
        match self {
            VerifyRefuse::MissingFile(_) => "missing_file",
            VerifyRefuse::DigestMismatch(_) => "digest_mismatch",
            VerifyRefuse::AttachmentMismatch(_) => "attachment_mismatch",
            VerifyRefuse::PlaintextDestination(_) => "plaintext_destination",
            VerifyRefuse::IntegrityFailed(_) => "integrity_failed",
            VerifyRefuse::SchemaObjectMismatch(_) => "schema_object_mismatch",
            VerifyRefuse::SqlcipherUnavailable => "sqlcipher_unavailable",
        }
    }
}

fn schema_objects(path: &Path, key: Option<&[u8; 32]>) -> Result<i64, VerifyRefuse> {
    let conn = rusqlite::Connection::open(path)
        .map_err(|_| VerifyRefuse::IntegrityFailed(path.to_string_lossy().into_owned()))?;
    if let Some(key) = key {
        let literal = key.iter().map(|byte| format!("{byte:02x}")).collect::<String>();
        conn.execute_batch(&format!("PRAGMA key = \"x'{literal}'\";"))
            .map_err(|_| VerifyRefuse::IntegrityFailed(path.to_string_lossy().into_owned()))?;
    }
    conn.query_row("SELECT count(*) FROM sqlite_master", [], |row| row.get(0))
        .map_err(|_| VerifyRefuse::IntegrityFailed(path.to_string_lossy().into_owned()))
}

pub(crate) fn verify_files(
    source_root: &Path,
    destination_root: &Path,
    report: &CopyReport,
    encrypted_keys: &BTreeMap<StoreKind, [u8; 32]>,
) -> Result<(), VerifyRefuse> {
    for item in &report.items {
        let destination = destination_root.join(&item.rel);
        if !destination.is_file() {
            return Err(VerifyRefuse::MissingFile(item.rel.clone()));
        }
        let (bytes, sha256) = digest_file(&destination).map_err(|_| VerifyRefuse::MissingFile(item.rel.clone()))?;
        if item.kind == Some(StoreKind::Media) || item.kind.is_none() {
            if sha256 != item.sha256 || bytes != item.bytes {
                return Err(VerifyRefuse::AttachmentMismatch(item.rel.clone()));
            }
            continue;
        }
        if sha256 != item.sha256 || bytes != item.bytes {
            return Err(VerifyRefuse::DigestMismatch(item.rel.clone()));
        }
        let Some(kind) = item.kind else { continue };
        if !cfg!(feature = "sqlcipher") {
            return Err(VerifyRefuse::SqlcipherUnavailable);
        }
        let header = fs::read(&destination).unwrap_or_default();
        if header.starts_with(b"SQLite format 3\0") {
            return Err(VerifyRefuse::PlaintextDestination(item.rel.clone()));
        }
        let Some(key) = encrypted_keys.get(&kind) else {
            return Err(VerifyRefuse::IntegrityFailed(item.rel.clone()));
        };
        let source = source_root.join(&item.rel);
        let expected = schema_objects(&source, None)
            .map_err(|_| VerifyRefuse::SchemaObjectMismatch(item.rel.clone()))?;
        let conn = rusqlite::Connection::open(&destination)
            .map_err(|_| VerifyRefuse::IntegrityFailed(item.rel.clone()))?;
        let literal = key.iter().map(|byte| format!("{byte:02x}")).collect::<String>();
        conn.execute_batch(&format!("PRAGMA key = \"x'{literal}'\";"))
            .map_err(|_| VerifyRefuse::IntegrityFailed(item.rel.clone()))?;
        let integrity: String = conn
            .query_row("PRAGMA integrity_check", [], |row| row.get(0))
            .map_err(|_| VerifyRefuse::IntegrityFailed(item.rel.clone()))?;
        if integrity != "ok" {
            return Err(VerifyRefuse::IntegrityFailed(item.rel.clone()));
        }
        let actual: i64 = conn
            .query_row("SELECT count(*) FROM sqlite_master", [], |row| row.get(0))
            .map_err(|_| VerifyRefuse::IntegrityFailed(item.rel.clone()))?;
        if actual != expected {
            return Err(VerifyRefuse::SchemaObjectMismatch(item.rel.clone()));
        }
    }
    Ok(())
}

pub(crate) fn verify_and_promote(
    journal: &mut Journal,
    operation_id: &str,
    source_root: &Path,
    destination_root: &Path,
    report: &CopyReport,
    encrypted_keys: &BTreeMap<StoreKind, [u8; 32]>,
) -> Result<Phase, Refuse> {
    verify_files(source_root, destination_root, report, encrypted_keys)
        .map_err(|_| Refuse::MalformedTransition)?;
    journal.apply(operation_id, Event::Verified)
}

#[cfg(test)]
mod tests {
    use super::*;

    use std::time::{SystemTime, UNIX_EPOCH};

    const FINGERPRINT: &str = "00112233445566778899aabbccddeeff";

    fn scratch(name: &str) -> PathBuf {
        let stamp = SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos();
        let dir = std::env::temp_dir()
            .join(format!("lightning-storemigrate-{name}-{}-{stamp}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn journal(phase: Phase, fingerprint: Option<&str>) -> Journal {
        Journal {
            version: JOURNAL_VERSION,
            account_record_id: "acct-1".to_owned(),
            operation_id: "op-1".to_owned(),
            from_generation: "gen-1".to_owned(),
            to_generation: "gen-2".to_owned(),
            phase,
            key_record_fingerprint: fingerprint.map(str::to_owned),
        }
    }

    #[test]
    fn transitions_are_linear_and_activate_needs_the_key_record() {
        let mut j = Journal::begin("acct-1", "op-1", "gen-1", "gen-2").unwrap();
        for event in [Event::Verified, Event::Activated, Event::CleanupPending, Event::Complete] {
            assert_eq!(j.clone().apply("op-1", event), Err(Refuse::MalformedTransition));
        }
        assert_eq!(j.apply("op-1", Event::Copied), Ok(Phase::Copied));
        assert_eq!(j.apply("op-1", Event::Copied), Err(Refuse::MalformedTransition));
        assert_eq!(j.apply("op-1", Event::Verified), Ok(Phase::Verified));
        assert_eq!(j.apply("op-1", Event::Activated), Err(Refuse::MissingKeyRecord));
        assert_eq!(j.phase, Phase::Verified);
        assert_eq!(
            j.apply("op-1", Event::RecordKeyFingerprint(FINGERPRINT.to_owned())),
            Ok(Phase::Verified)
        );
        assert_eq!(j.apply("op-1", Event::Activated), Ok(Phase::Activated));
        assert_eq!(
            j.apply("op-1", Event::RecordKeyFingerprint(FINGERPRINT.to_owned())),
            Err(Refuse::MalformedTransition)
        );
        assert_eq!(j.apply("op-1", Event::CleanupPending), Ok(Phase::CleanupPending));
        assert_eq!(j.apply("op-1", Event::Complete), Ok(Phase::Complete));
        assert_eq!(j.apply("op-1", Event::Complete), Err(Refuse::MalformedTransition));
    }

    #[test]
    fn stale_operation_and_bad_fingerprint_refuse() {
        let mut j = Journal::begin("acct-1", "op-1", "gen-1", "gen-2").unwrap();
        assert_eq!(j.apply("op-2", Event::Copied), Err(Refuse::StaleOperation));
        assert_eq!(j.phase, Phase::Planned);
        assert_eq!(
            j.apply("op-1", Event::RecordKeyFingerprint("../secret".to_owned())),
            Err(Refuse::MalformedTransition)
        );
        assert_eq!(j.key_record_fingerprint, None);
    }

    #[test]
    fn a_different_fingerprint_cannot_replace_the_recorded_one() {
        const OTHER: &str = "ffeeddccbbaa99887766554433221100";
        let mut j = Journal::begin("acct-1", "op-1", "gen-1", "gen-2").unwrap();
        assert_eq!(
            j.apply("op-1", Event::RecordKeyFingerprint(FINGERPRINT.to_owned())),
            Ok(Phase::Planned)
        );
        assert_eq!(j.apply("op-1", Event::Copied), Ok(Phase::Copied));
        assert_eq!(
            j.apply("op-1", Event::RecordKeyFingerprint(FINGERPRINT.to_owned())),
            Ok(Phase::Copied)
        );
        assert_eq!(j.apply("op-1", Event::Verified), Ok(Phase::Verified));
        assert_eq!(
            j.apply("op-1", Event::RecordKeyFingerprint(OTHER.to_owned())),
            Err(Refuse::MalformedTransition)
        );
        assert_eq!(j.key_record_fingerprint.as_deref(), Some(FINGERPRINT));
        assert_eq!(j.phase, Phase::Verified);
        assert_eq!(j.apply("op-1", Event::Activated), Ok(Phase::Activated));
    }

    #[test]
    fn every_phase_accepts_only_its_next_event() {
        const OTHER: &str = "ffeeddccbbaa99887766554433221100";
        let phases = [
            Phase::Planned,
            Phase::Copied,
            Phase::Verified,
            Phase::Activated,
            Phase::CleanupPending,
            Phase::Complete,
        ];
        let events = [
            Event::Copied,
            Event::Verified,
            Event::Activated,
            Event::CleanupPending,
            Event::Complete,
            Event::RecordKeyFingerprint(FINGERPRINT.to_owned()),
        ];
        for phase in phases {
            for event in &events {
                let base = journal(phase, Some(FINGERPRINT));
                let mut candidate = base.clone();
                let expected = match (phase, event) {
                    (Phase::Planned, Event::Copied) => Ok(Phase::Copied),
                    (Phase::Copied, Event::Verified) => Ok(Phase::Verified),
                    (Phase::Verified, Event::Activated) => Ok(Phase::Activated),
                    (Phase::Activated, Event::CleanupPending) => {
                        Ok(Phase::CleanupPending)
                    }
                    (Phase::CleanupPending, Event::Complete) => Ok(Phase::Complete),
                    (_, Event::RecordKeyFingerprint(_)) if phase < Phase::Activated => {
                        Ok(phase)
                    }
                    _ => Err(Refuse::MalformedTransition),
                };
                assert_eq!(candidate.apply("op-1", event.clone()), expected, "{phase:?} {event:?}");
                if expected.is_err() {
                    assert_eq!(candidate, base, "{phase:?} {event:?} refusal mutated");
                }
            }
        }
        let mut verified = journal(Phase::Verified, Some(FINGERPRINT));
        assert_eq!(verified.apply("op-2", Event::Activated), Err(Refuse::StaleOperation));
        assert_eq!(verified.phase, Phase::Verified);
        let mut planned = journal(Phase::Planned, Some(FINGERPRINT));
        assert_eq!(
            planned.apply("op-2", Event::RecordKeyFingerprint(OTHER.to_owned())),
            Err(Refuse::StaleOperation)
        );
    }

    #[test]
    fn restart_routing_is_deterministic_around_the_pointer_switch() {
        for phase in [Phase::Planned, Phase::Copied, Phase::Verified] {
            let j = journal(phase, Some(FINGERPRINT));
            assert_eq!(
                restart_action(Some(&j), "gen-1"),
                Ok(Restart::Authoritative { generation: "gen-1".to_owned() })
            );
            assert_eq!(restart_action(Some(&j), "gen-2"), Err(Refuse::InconsistentRouting));
            assert_eq!(restart_action(Some(&j), "gen-9"), Err(Refuse::InconsistentRouting));
        }
        for phase in [Phase::Activated, Phase::Complete] {
            let j = journal(phase, Some(FINGERPRINT));
            for marker in ["gen-1", "gen-2"] {
                assert_eq!(
                    restart_action(Some(&j), marker),
                    Ok(Restart::Authoritative { generation: "gen-2".to_owned() }),
                    "phase {phase:?} marker {marker}"
                );
            }
            assert_eq!(restart_action(Some(&j), "gen-9"), Err(Refuse::InconsistentRouting));
        }
        let j = journal(Phase::CleanupPending, Some(FINGERPRINT));
        assert_eq!(
            restart_action(Some(&j), "gen-1"),
            Ok(Restart::CleanupPending {
                generation: "gen-2".to_owned(),
                retired: "gen-1".to_owned()
            })
        );
        assert_eq!(
            restart_action(Some(&j), "gen-2"),
            Ok(Restart::CleanupPending {
                generation: "gen-2".to_owned(),
                retired: "gen-1".to_owned()
            })
        );
        assert_eq!(
            restart_action(None, "gen-1"),
            Ok(Restart::Authoritative { generation: "gen-1".to_owned() })
        );
        assert_eq!(restart_action(None, "../escape"), Err(Refuse::InvalidGeneration));
    }

    #[test]
    fn generation_dirs_stay_under_the_root() {
        let root = Path::new("/account");
        assert_eq!(generation_dir(root, "gen-1"), Ok(root.to_path_buf()));
        assert_eq!(
            generation_dir(root, "gen-2"),
            Ok(root.join("generations").join("gen-2"))
        );
        for hostile in [
            "../escape",
            "..",
            ".",
            "/abs",
            "gen/2",
            "gen\\2",
            "",
            "gen 2",
            "CON",
            "nul",
            "com1",
            "gen-2.",
            "...",
            "con.txt",
        ] {
            assert_eq!(generation_dir(root, hostile), Err(Refuse::InvalidGeneration), "{hostile:?}");
        }
    }

    #[test]
    fn malformed_and_future_journals_refuse_without_deleting_anything() {
        let dir = scratch("refusals");
        let cases: Vec<Vec<u8>> = vec![
            b"{".to_vec(),
            br#"{"version":2,"account_record_id":"a","operation_id":"op","from_generation":"gen-1","to_generation":"gen-2","phase":"planned"}"#.to_vec(),
            br#"{"version":1,"account_record_id":"a","operation_id":"op","from_generation":"../x","to_generation":"gen-2","phase":"planned"}"#.to_vec(),
            br#"{"version":1,"account_record_id":"a","operation_id":"op","from_generation":"gen-1","to_generation":"gen-1","phase":"planned"}"#.to_vec(),
            br#"{"version":1,"account_record_id":"a","operation_id":"op","from_generation":"gen-1","to_generation":"gen-2","phase":"activated"}"#.to_vec(),
            br#"{"version":1,"account_record_id":"a","operation_id":"op","from_generation":"gen-1","to_generation":"gen-2","phase":"planned","extra":1}"#.to_vec(),
        ];
        for bytes in &cases {
            assert!(parse_journal(bytes).is_err(), "{}", String::from_utf8_lossy(bytes));
        }
        fs::write(dir.join(JOURNAL_FILE), b"{").unwrap();
        assert_eq!(load_journal(&dir), Err(Refuse::MalformedJournal));
        assert!(dir.join(JOURNAL_FILE).exists(), "a refusal must not delete the journal");
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_written_journal_round_trips_and_survives_a_restart_read() {
        let dir = scratch("roundtrip");
        let mut j = Journal::begin("acct-1", "op-1", "gen-1", "gen-2").unwrap();
        j.apply("op-1", Event::RecordKeyFingerprint(FINGERPRINT.to_owned())).unwrap();
        j.apply("op-1", Event::Copied).unwrap();
        j.apply("op-1", Event::Verified).unwrap();
        write_journal(&dir, &j).unwrap();
        assert_eq!(load_journal(&dir), Ok(Some(j)));
        assert_eq!(load_journal(&dir).unwrap().unwrap().phase, Phase::Verified);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn an_oversize_journal_is_refused_without_touching_its_bytes() {
        let dir = scratch("oversize");
        let oversize = vec![b'{'; MAX_JOURNAL_BYTES + 1];
        fs::write(dir.join(JOURNAL_FILE), &oversize).unwrap();
        assert_eq!(load_journal(&dir), Err(Refuse::MalformedJournal));
        assert_eq!(fs::read(dir.join(JOURNAL_FILE)).unwrap(), oversize);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn write_journal_to_a_regular_file_fails_and_creates_nothing() {
        let dir = scratch("root-is-file");
        let root_file = dir.join("not-a-directory");
        fs::write(&root_file, b"keep").unwrap();
        let j = journal(Phase::Planned, Some(FINGERPRINT));
        assert_eq!(write_journal(&root_file, &j), Err(Refuse::Io));
        assert_eq!(fs::read(&root_file).unwrap(), b"keep");
        let mut names: Vec<String> = fs::read_dir(&dir)
            .unwrap()
            .map(|entry| entry.unwrap().file_name().to_string_lossy().into_owned())
            .collect();
        names.sort();
        assert_eq!(names, vec!["not-a-directory".to_owned()]);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_refused_apply_and_write_leave_the_journal_byte_identical() {
        let dir = scratch("refused-write");
        let mut j = Journal::begin("acct-1", "op-1", "gen-1", "gen-2").unwrap();
        j.apply("op-1", Event::RecordKeyFingerprint(FINGERPRINT.to_owned())).unwrap();
        write_journal(&dir, &j).unwrap();
        let before = fs::read(dir.join(JOURNAL_FILE)).unwrap();
        let mut refused = j.clone();
        assert_eq!(refused.apply("op-1", Event::Verified), Err(Refuse::MalformedTransition));
        assert_eq!(
            refused.apply(
                "op-1",
                Event::RecordKeyFingerprint("ffeeddccbbaa99887766554433221100".to_owned())
            ),
            Err(Refuse::MalformedTransition)
        );
        assert_eq!(
            write_journal(&dir, &journal(Phase::Activated, None)),
            Err(Refuse::MissingKeyRecord)
        );
        assert_eq!(fs::read(dir.join(JOURNAL_FILE)).unwrap(), before);
        assert_eq!(load_journal(&dir), Ok(Some(j)));
        let names: Vec<String> = fs::read_dir(&dir)
            .unwrap()
            .map(|entry| entry.unwrap().file_name().to_string_lossy().into_owned())
            .collect();
        assert_eq!(names, vec![JOURNAL_FILE.to_owned()]);
        let _ = fs::remove_dir_all(&dir);
    }

    fn tree_digest(root: &Path) -> String {
        fn walk(dir: &Path, base: &Path, out: &mut Vec<(String, Vec<u8>)>) {
            for entry in fs::read_dir(dir).unwrap() {
                let entry = entry.unwrap();
                let path = entry.path();
                if path.is_dir() {
                    walk(&path, base, out);
                } else {
                    out.push((
                        path.strip_prefix(base).unwrap().to_string_lossy().into_owned(),
                        fs::read(&path).unwrap(),
                    ));
                }
            }
        }
        let mut files = Vec::new();
        walk(root, root, &mut files);
        files.sort();
        let mut hasher = Sha256::new();
        for (rel, bytes) in files {
            hasher.update(rel.as_bytes());
            hasher.update(bytes);
        }
        hasher.finalize().iter().map(|byte| format!("{byte:02x}")).collect()
    }

    fn make_db(path: &Path, sentinel: &[u8]) {
        let conn = rusqlite::Connection::open(path).unwrap();
        conn.execute_batch("CREATE TABLE probe(v BLOB); PRAGMA user_version = 3;").unwrap();
        conn.execute("INSERT INTO probe VALUES(?1)", [sentinel]).unwrap();
    }

    fn key_hex(key: &[u8; 32]) -> String {
        format!("x'{}'", key.iter().map(|byte| format!("{byte:02x}")).collect::<String>())
    }

    #[test]
    fn a_closed_generation_copies_through_the_adapter_with_source_intact() {
        if !cfg!(feature = "sqlcipher") {
            return;
        }
        let root = scratch("copy-ok");
        let sentinel = b"COPY-SENTINEL-a1b2";
        make_db(&root.join(STATE_DB), sentinel);
        make_db(&root.join(CRYPTO_DB), sentinel);
        fs::write(root.join(MEDIA_DB), b"media-value-bytes").unwrap();
        fs::create_dir_all(root.join(MEDIA_FILES_DIR)).unwrap();
        fs::write(root.join(MEDIA_FILES_DIR).join("pending.media"), b"pending-attachment").unwrap();
        fs::write(root.join(storecrypt::MARKER_FILE), b"{}").unwrap();
        fs::write(root.join("matrix-sdk-state.sqlite3-wal"), b"").unwrap();
        let before = tree_digest(&root);
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::State, [0x51; 32]);
        keys.insert(StoreKind::Crypto, [0x52; 32]);
        let mut modes = BTreeMap::new();
        modes.insert(StoreKind::Media, StoreMode::SdkValuesV1);
        let report = copy_generation(&root, "gen-2", &keys, &modes).unwrap();

        let dest = root.join(GENERATIONS_DIR).join("gen-2");
        let dest_state = fs::read(dest.join(STATE_DB)).unwrap();
        assert!(!dest_state.starts_with(b"SQLite format 3\0"), "destination kept a plaintext header");
        assert!(!dest_state.windows(sentinel.len()).any(|w| w == sentinel));
        let conn = rusqlite::Connection::open(dest.join(STATE_DB)).unwrap();
        conn.execute_batch(&format!("PRAGMA key = \"{}\";", key_hex(&keys[&StoreKind::State]))).unwrap();
        let value: Vec<u8> = conn.query_row("SELECT v FROM probe", [], |row| row.get(0)).unwrap();
        assert_eq!(value, sentinel);
        let version: i64 = conn.query_row("PRAGMA user_version", [], |row| row.get(0)).unwrap();
        assert_eq!(version, 3);
        assert_eq!(fs::read(dest.join(MEDIA_DB)).unwrap(), b"media-value-bytes");
        assert_eq!(
            fs::read(dest.join(MEDIA_FILES_DIR).join("pending.media")).unwrap(),
            b"pending-attachment"
        );
        assert!(!dest.join(storecrypt::MARKER_FILE).exists());
        assert!(report.skipped.iter().any(|rel| rel == storecrypt::MARKER_FILE));
        for item in &report.items {
            let (bytes, sha256) = digest_file(&dest.join(&item.rel)).unwrap();
            assert_eq!((item.bytes, &item.sha256), (bytes, &sha256), "{}", item.rel);
        }
        assert!(report.items.iter().any(|item| item.kind == Some(StoreKind::Media)
            && item.mode == StoreMode::SdkValuesV1));
        let after_without_dest = {
            let copy = scratch("copy-ok-source-view");
            for entry in fs::read_dir(&root).unwrap() {
                let entry = entry.unwrap();
                if entry.file_name() != GENERATIONS_DIR {
                    let target = copy.join(entry.file_name());
                    if entry.path().is_dir() {
                        fs::create_dir_all(&target).unwrap();
                        for inner in fs::read_dir(entry.path()).unwrap() {
                            let inner = inner.unwrap();
                            fs::copy(inner.path(), target.join(inner.file_name())).unwrap();
                        }
                    } else {
                        fs::copy(entry.path(), &target).unwrap();
                    }
                }
            }
            tree_digest(&copy)
        };
        assert_eq!(before, after_without_dest, "the source changed during the copy");
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_failed_verification_never_promotes_the_journal() {
        if !cfg!(feature = "sqlcipher") {
            return;
        }
        let root = scratch("promote-refused");
        make_db(&root.join(CRYPTO_DB), b"ok");
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::Crypto, [0x52; 32]);
        let report = copy_generation(&root, "gen-2", &keys, &BTreeMap::new()).unwrap();
        let dest = root.join(GENERATIONS_DIR).join("gen-2");
        let mut journal = Journal::begin("acct-1", "op-1", "gen-1", "gen-2").unwrap();
        journal.apply("op-1", Event::Copied).unwrap();
        let damaged = dest.join(CRYPTO_DB);
        let mut bytes = fs::read(&damaged).unwrap();
        bytes[32] ^= 0xff;
        fs::write(&damaged, bytes).unwrap();
        assert!(verify_and_promote(&mut journal, "op-1", &root, &dest, &report, &keys).is_err());
        assert_eq!(journal.phase, Phase::Copied);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn an_unclosed_source_and_unknown_files_refuse_before_any_destination() {
        let root = scratch("copy-refusals");
        make_db(&root.join(STATE_DB), b"x");
        fs::write(root.join("matrix-sdk-state.sqlite3-wal"), b"uncheckpointed").unwrap();
        let before = tree_digest(&root);
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::State, [0x51; 32]);
        assert_eq!(
            copy_generation(&root, "gen-2", &keys, &BTreeMap::new()),
            Err(CopyRefuse::UnclosedSource("matrix-sdk-state.sqlite3-wal".to_owned()))
        );
        assert_eq!(tree_digest(&root), before);
        assert!(!root.join(GENERATIONS_DIR).join("gen-2").exists());

        fs::remove_file(root.join("matrix-sdk-state.sqlite3-wal")).unwrap();
        fs::write(root.join("mystery.bin"), b"?").unwrap();
        assert_eq!(
            copy_generation(&root, "gen-2", &keys, &BTreeMap::new()),
            Err(CopyRefuse::UnknownOwnership("mystery.bin".to_owned()))
        );
        assert!(!root.join(GENERATIONS_DIR).join("gen-2").exists());

        fs::remove_file(root.join("mystery.bin")).unwrap();
        let mut event_keys = BTreeMap::new();
        event_keys.insert(StoreKind::EventCache, [0x53; 32]);
        make_db(&root.join(EVENT_CACHE_DB), b"x");
        fs::create_dir_all(root.join("cache")).unwrap();
        make_db(&root.join("cache").join(EVENT_CACHE_DB), b"x");
        assert!(matches!(
            copy_generation(&root, "gen-2", &event_keys, &BTreeMap::new()),
            Err(CopyRefuse::AmbiguousPlacement(_))
        ));
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_missing_key_and_a_symlinked_destination_refuse_without_writing() {
        let root = scratch("copy-keys");
        make_db(&root.join(STATE_DB), b"x");
        assert_eq!(
            copy_generation(&root, "gen-2", &BTreeMap::new(), &BTreeMap::new()),
            Err(CopyRefuse::MissingKey(StoreKind::State))
        );
        assert!(!root.join(GENERATIONS_DIR).exists());

        let victim = scratch("copy-victim");
        fs::write(victim.join("keep.txt"), b"keep").unwrap();
        fs::create_dir_all(root.join(GENERATIONS_DIR)).unwrap();
        #[cfg(unix)]
        std::os::unix::fs::symlink(&victim, root.join(GENERATIONS_DIR).join("gen-2")).unwrap();
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::State, [0x51; 32]);
        assert_eq!(
            copy_generation(&root, "gen-2", &keys, &BTreeMap::new()),
            Err(CopyRefuse::DestinationExists)
        );
        assert_eq!(fs::read(victim.join("keep.txt")).unwrap(), b"keep");
        let _ = fs::remove_dir_all(&root);
        let _ = fs::remove_dir_all(&victim);
    }

    #[test]
    fn a_failed_copy_discards_only_its_owned_staging() {
        if !cfg!(feature = "sqlcipher") {
            return;
        }
        let root = scratch("copy-partial");
        make_db(&root.join(CRYPTO_DB), b"ok");
        fs::write(root.join(STATE_DB), b"not a database").unwrap();
        fs::create_dir_all(root.join(GENERATIONS_DIR)).unwrap();
        fs::write(root.join(GENERATIONS_DIR).join("keep.txt"), b"keep").unwrap();
        let source_before: Vec<u8> = fs::read(root.join(STATE_DB)).unwrap();
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::State, [0x51; 32]);
        keys.insert(StoreKind::Crypto, [0x52; 32]);
        assert!(copy_generation(&root, "gen-2", &keys, &BTreeMap::new()).is_err());
        assert!(!root.join(GENERATIONS_DIR).join("gen-2").exists(), "partial staging survives");
        assert_eq!(fs::read(root.join(GENERATIONS_DIR).join("keep.txt")).unwrap(), b"keep");
        assert_eq!(fs::read(root.join(STATE_DB)).unwrap(), source_before);
        let _ = fs::remove_dir_all(&root);
    }

    fn fingerprint_journal(phase: Phase) -> Journal {
        journal(phase, Some(FINGERPRINT))
    }

    fn activation_report() -> CopyReport {
        CopyReport {
            items: vec![
                CopiedItem {
                    rel: STATE_DB.to_owned(),
                    kind: Some(StoreKind::State),
                    mode: StoreMode::SqlcipherV4V1,
                    bytes: 10,
                    sha256: "0".repeat(64),
                },
                CopiedItem {
                    rel: EVENT_CACHE_DB.to_owned(),
                    kind: Some(StoreKind::EventCache),
                    mode: StoreMode::SqlcipherV4V1,
                    bytes: 10,
                    sha256: "3".repeat(64),
                },
                CopiedItem {
                    rel: CRYPTO_DB.to_owned(),
                    kind: Some(StoreKind::Crypto),
                    mode: StoreMode::SqlcipherV4V1,
                    bytes: 10,
                    sha256: "1".repeat(64),
                },
                CopiedItem {
                    rel: MEDIA_DB.to_owned(),
                    kind: Some(StoreKind::Media),
                    mode: StoreMode::SdkValuesV1,
                    bytes: 5,
                    sha256: "2".repeat(64),
                },
            ],
            skipped: vec![storecrypt::MARKER_FILE.to_owned()],
            required_bytes: 0,
        }
    }

    #[test]
    fn activation_switches_the_single_marker_after_the_journal_commit() {
        let root = scratch("activate");
        let dest = root.join(GENERATIONS_DIR).join("gen-2");
        fs::create_dir_all(&dest).unwrap();
        let old_marker = storecrypt::ProtectionMarker {
            account_record_id: "acct-1".to_owned(),
            active_generation: "gen-1".to_owned(),
            layout_version: storecrypt::MARKER_VERSION,
            stores: BTreeMap::new(),
        };
        fs::write(
            root.join(storecrypt::MARKER_FILE),
            old_marker.to_json_pretty().unwrap(),
        )
        .unwrap();
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::State, [0x71; 32]);
        keys.insert(StoreKind::Crypto, [0x72; 32]);
        keys.insert(StoreKind::EventCache, [0x74; 32]);
        let report = activation_report();
        let mut j = fingerprint_journal(Phase::Verified);
        assert_eq!(
            activate(&root, &mut j, "op-1", &report, &keys, Some(&[0x73; 32])),
            Ok(Phase::Activated)
        );
        let marker = storecrypt::parse_marker(
            &fs::read(root.join(storecrypt::MARKER_FILE)).unwrap(),
        )
        .unwrap();
        assert_eq!(marker.active_generation, "gen-2");
        assert_eq!(
            marker.record(StoreKind::State).map(|record| (record.mode, record.key_id.clone())),
            Some((
                StoreMode::SqlcipherV4V1,
                Some(crate::mediastore::store_key_id(StoreKind::State, &[0x71; 32]))
            ))
        );
        assert_eq!(
            marker.record(StoreKind::Media).map(|record| record.mode),
            Some(StoreMode::SdkValuesV1)
        );
        let dest_marker = storecrypt::parse_marker(
            &fs::read(dest.join(storecrypt::MARKER_FILE)).unwrap(),
        )
        .unwrap();
        assert_eq!(dest_marker, marker);
        assert_eq!(load_journal(&dest).unwrap().unwrap().phase, Phase::Activated);
        assert_eq!(
            restart_action(Some(&j), "gen-2"),
            Ok(Restart::Authoritative { generation: "gen-2".to_owned() })
        );
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_crash_after_the_journal_commit_reconciles_the_marker_once() {
        let root = scratch("activate-crash");
        let dest = root.join(GENERATIONS_DIR).join("gen-2");
        fs::create_dir_all(&dest).unwrap();
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::State, [0x71; 32]);
        keys.insert(StoreKind::Crypto, [0x72; 32]);
        keys.insert(StoreKind::EventCache, [0x74; 32]);
        let report = activation_report();
        let mut j = fingerprint_journal(Phase::Verified);
        j.apply("op-1", Event::Activated).unwrap();
        write_journal(&root, &j).unwrap();
        assert!(!root.join(storecrypt::MARKER_FILE).exists());
        assert!(reconcile_marker(&root, &j, &report, &keys, Some(&[0x73; 32])).unwrap());
        assert!(!reconcile_marker(&root, &j, &report, &keys, Some(&[0x73; 32])).unwrap());
        let marker = storecrypt::parse_marker(
            &fs::read(root.join(storecrypt::MARKER_FILE)).unwrap(),
        )
        .unwrap();
        assert_eq!(marker.active_generation, "gen-2");
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn corrupt_and_future_markers_refuse_typed_and_leave_marker_and_journal_untouched() {
        let cases: Vec<(Vec<u8>, Refuse)> = vec![
            (b"{".to_vec(), Refuse::MalformedMarker),
            (
                br#"{"account_record_id":"acct-1","active_generation":"gen-1","layout_version":99,"stores":{}}"#
                    .to_vec(),
                Refuse::UnsupportedVersion,
            ),
            (
                br#"{"account_record_id":"acct-1","active_generation":"../escape","layout_version":1,"stores":{}}"#
                    .to_vec(),
                Refuse::InvalidGeneration,
            ),
            (
                br#"{"account_record_id":"","active_generation":"gen-1","layout_version":1,"stores":{}}"#
                    .to_vec(),
                Refuse::InvalidField,
            ),
        ];
        let report = activation_report();
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::State, [0x71; 32]);
        keys.insert(StoreKind::Crypto, [0x72; 32]);
        for (bytes, expected) in &cases {
            let root = scratch("marker-typed-activate");
            let dest = root.join(GENERATIONS_DIR).join("gen-2");
            fs::create_dir_all(&dest).unwrap();
            fs::write(root.join(storecrypt::MARKER_FILE), bytes).unwrap();
            let mut j = fingerprint_journal(Phase::Verified);
            write_journal(&root, &j).unwrap();
            let journal_before = fs::read(root.join(JOURNAL_FILE)).unwrap();
            assert_eq!(
                activate(&root, &mut j, "op-1", &report, &keys, Some(&[0x73; 32])),
                Err(*expected),
                "{}",
                String::from_utf8_lossy(bytes)
            );
            assert_eq!(j.phase, Phase::Verified);
            assert_eq!(fs::read(root.join(storecrypt::MARKER_FILE)).unwrap(), *bytes);
            assert_eq!(fs::read(root.join(JOURNAL_FILE)).unwrap(), journal_before);
            let _ = fs::remove_dir_all(&root);

            let root = scratch("marker-typed-reconcile");
            let dest = root.join(GENERATIONS_DIR).join("gen-2");
            fs::create_dir_all(&dest).unwrap();
            fs::write(root.join(storecrypt::MARKER_FILE), bytes).unwrap();
            let j = fingerprint_journal(Phase::Activated);
            write_journal(&root, &j).unwrap();
            let journal_before = fs::read(root.join(JOURNAL_FILE)).unwrap();
            assert_eq!(
                reconcile_marker(&root, &j, &report, &keys, Some(&[0x73; 32])),
                Err(*expected),
                "{}",
                String::from_utf8_lossy(bytes)
            );
            assert_eq!(fs::read(root.join(storecrypt::MARKER_FILE)).unwrap(), *bytes);
            assert_eq!(fs::read(root.join(JOURNAL_FILE)).unwrap(), journal_before);
            let _ = fs::remove_dir_all(&root);
        }
    }

    #[test]
    fn cleanup_removes_only_the_inventoried_legacy_files() {
        let root = scratch("cleanup");
        let dest = root.join(GENERATIONS_DIR).join("gen-2");
        fs::create_dir_all(dest.join(MEDIA_FILES_DIR)).unwrap();
        fs::write(dest.join(STATE_DB), b"new").unwrap();
        fs::write(root.join(STATE_DB), b"old").unwrap();
        fs::write(root.join(format!("{STATE_DB}-wal")), b"old-wal").unwrap();
        let payload_rel = format!("{MEDIA_FILES_DIR}/pending.media");
        fs::create_dir_all(root.join(MEDIA_FILES_DIR)).unwrap();
        fs::write(root.join(&payload_rel), b"stale-payload").unwrap();
        fs::write(root.join(storecrypt::MARKER_FILE), b"{}").unwrap();
        let mut j = fingerprint_journal(Phase::Activated);
        write_journal(&root, &j).unwrap();
        assert_eq!(
            cleanup_retired(&root, &mut j, "op-999", &[STATE_DB.to_owned()]),
            Err(CleanupRefuse::StaleOperation)
        );
        assert!(root.join(STATE_DB).exists());
        assert_eq!(
            cleanup_retired(
                &root,
                &mut j,
                "op-1",
                &[STATE_DB.to_owned(), storecrypt::MARKER_FILE.to_owned()]
            ),
            Err(CleanupRefuse::UnsafeTarget)
        );
        let report = cleanup_retired(
            &root,
            &mut j,
            "op-1",
            &[STATE_DB.to_owned(), payload_rel.clone()],
        )
        .unwrap();
        assert_eq!(report.outcome, CleanupOutcome::Removed);
        assert_eq!(report.removed.len(), 3);
        assert!(!root.join(STATE_DB).exists());
        assert!(root.join(storecrypt::MARKER_FILE).exists());
        assert_eq!(fs::read(dest.join(STATE_DB)).unwrap(), b"new");
        assert_eq!(j.phase, Phase::Complete);
        let again = cleanup_retired(&root, &mut j, "op-1", &[STATE_DB.to_owned()]).unwrap();
        assert_eq!(again.outcome, CleanupOutcome::NoOp);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_partial_cleanup_stays_pending_with_the_exact_remainder() {
        let root = scratch("cleanup-partial");
        fs::write(root.join(STATE_DB), b"old").unwrap();
        fs::create_dir_all(root.join(format!("{STATE_DB}-wal"))).unwrap();
        let mut j = fingerprint_journal(Phase::Activated);
        let report =
            cleanup_retired(&root, &mut j, "op-1", &[STATE_DB.to_owned()]).unwrap();
        assert_eq!(report.outcome, CleanupOutcome::Partial);
        assert_eq!(report.remaining, vec![format!("{STATE_DB}-wal")]);
        assert_eq!(j.phase, Phase::CleanupPending);
        assert!(!root.join(STATE_DB).exists());
        let _ = fs::remove_dir_all(&root);
    }

    fn sweep_sentinel(root: &Path, sentinel: &[u8]) -> Vec<String> {
        let mut hits = Vec::new();
        let mut stack = vec![root.to_path_buf()];
        while let Some(dir) = stack.pop() {
            for entry in fs::read_dir(&dir).unwrap() {
                let entry = entry.unwrap();
                let path = entry.path();
                if path.is_dir() {
                    stack.push(path);
                } else if let Ok(bytes) = fs::read(&path) {
                    if bytes.windows(sentinel.len()).any(|window| window == sentinel) {
                        hits.push(
                            path.strip_prefix(root)
                                .unwrap()
                                .to_string_lossy()
                                .into_owned(),
                        );
                    }
                }
            }
        }
        hits.sort();
        hits
    }

    fn all_files(root: &Path, base: &Path) -> Vec<String> {
        let mut files = Vec::new();
        let mut stack = vec![root.to_path_buf()];
        while let Some(dir) = stack.pop() {
            for entry in fs::read_dir(&dir).unwrap() {
                let path = entry.unwrap().path();
                if path.is_dir() {
                    stack.push(path);
                } else {
                    files.push(
                        path.strip_prefix(base).unwrap().to_string_lossy().into_owned(),
                    );
                }
            }
        }
        files.sort();
        files
    }

    #[cfg(feature = "sqlcipher")]
    #[test]
    fn the_storage_tree_sentinel_sweep_leaves_only_the_documented_media_copy() {
        let account_root = scratch("sweep");
        let store = account_root.join("matrix-rust-sdk-store");
        fs::create_dir_all(&store).unwrap();
        let sentinel = b"STORAGE-TREE-SENTINEL-26c4";
        make_db(&store.join(STATE_DB), sentinel);
        make_db(&store.join(CRYPTO_DB), sentinel);
        make_db(&store.join(EVENT_CACHE_DB), sentinel);
        make_db(&store.join(SEARCH_DB), sentinel);
        let sealed: Vec<u8> = sentinel.iter().map(|byte| byte ^ 0xA5).collect();
        fs::write(store.join(MEDIA_DB), &sealed).unwrap();
        fs::create_dir_all(store.join(MEDIA_FILES_DIR)).unwrap();
        // Media files copy verbatim; this plaintext is the one hit cleanup must leave.
        fs::write(store.join(MEDIA_FILES_DIR).join("pending.media"), sentinel).unwrap();
        for db in [STATE_DB, CRYPTO_DB, EVENT_CACHE_DB, SEARCH_DB, MEDIA_DB] {
            for suffix in ["-wal", "-shm", "-journal"] {
                fs::write(store.join(format!("{db}{suffix}")), b"").unwrap();
            }
        }
        let binding = crate::secretenvelope::EnvelopeBinding::new(
            crate::secretenvelope::EnvelopePurpose::Vault,
            "acct-sweep",
        )
        .unwrap();
        let mut vault = Vec::new();
        crate::secretenvelope::encrypt(
            age::secrecy::SecretString::from("sweep-passphrase".to_owned()),
            &binding,
            sentinel.as_slice(),
            &mut vault,
        )
        .unwrap();
        fs::write(account_root.join("passphrase-vault.age"), &vault).unwrap();

        let mut initial = vec![
            format!("matrix-rust-sdk-store/{STATE_DB}"),
            format!("matrix-rust-sdk-store/{CRYPTO_DB}"),
            format!("matrix-rust-sdk-store/{EVENT_CACHE_DB}"),
            format!("matrix-rust-sdk-store/{SEARCH_DB}"),
            format!("matrix-rust-sdk-store/{MEDIA_FILES_DIR}/pending.media"),
        ];
        initial.sort();
        assert_eq!(sweep_sentinel(&account_root, sentinel), initial);

        let mut keys = BTreeMap::new();
        for kind in StoreKind::ALL {
            keys.insert(kind, [0x26; 32]);
        }
        let mut modes = BTreeMap::new();
        modes.insert(StoreKind::Media, StoreMode::SdkValuesV1);

        fs::write(store.join(format!("{STATE_DB}-wal")), sentinel).unwrap();
        assert_eq!(
            copy_generation(&store, "gen-2", &keys, &modes),
            Err(CopyRefuse::UnclosedSource(format!("{STATE_DB}-wal")))
        );
        assert!(!store.join(GENERATIONS_DIR).join("gen-2").exists());
        fs::write(store.join(format!("{STATE_DB}-wal")), b"").unwrap();

        let report = copy_generation(&store, "gen-2", &keys, &modes).unwrap();
        let dest = store.join(GENERATIONS_DIR).join("gen-2");
        assert_eq!(
            fs::read(dest.join(MEDIA_FILES_DIR).join("pending.media")).unwrap(),
            sentinel
        );
        assert!(!dest.join("passphrase-vault.age").exists());
        verify_files(&store, &dest, &report, &keys).unwrap();
        let mut journal = Journal::begin("acct-sweep", "op-1", "gen-1", "gen-2").unwrap();
        journal.apply("op-1", Event::RecordKeyFingerprint("0".repeat(32))).unwrap();
        journal.apply("op-1", Event::Copied).unwrap();
        journal.apply("op-1", Event::Verified).unwrap();
        activate(&store, &mut journal, "op-1", &report, &keys, Some(&[0x27; 32])).unwrap();
        let rels: Vec<String> = report.items.iter().map(|item| item.rel.clone()).collect();
        for rel in &rels {
            if rel.ends_with(".sqlite3") {
                for suffix in ["-wal", "-shm", "-journal"] {
                    fs::write(store.join(format!("{rel}{suffix}")), b"").unwrap();
                }
            }
        }
        let mut expected_removed: Vec<String> = Vec::new();
        for rel in &rels {
            for suffix in ["", "-wal", "-shm", "-journal"] {
                let label = format!("{rel}{suffix}");
                if fs::symlink_metadata(store.join(&label)).is_ok() {
                    expected_removed.push(label);
                }
            }
        }
        expected_removed.sort();
        assert_eq!(expected_removed.len(), 21, "every DB sidecar is inventoried");
        let cleanup = cleanup_retired(&store, &mut journal, "op-1", &rels).unwrap();
        assert_eq!(cleanup.outcome, CleanupOutcome::Removed);
        assert!(cleanup.remaining.is_empty());
        let mut removed = cleanup.removed.clone();
        removed.sort();
        assert_eq!(removed, expected_removed);
        for label in &expected_removed {
            assert!(fs::symlink_metadata(store.join(label)).is_err(), "{label}");
        }
        assert_eq!(
            fs::read(dest.join(MEDIA_FILES_DIR).join("pending.media")).unwrap(),
            sentinel
        );
        let dest_media_rel =
            format!("matrix-rust-sdk-store/{GENERATIONS_DIR}/gen-2/{MEDIA_FILES_DIR}/pending.media");
        assert_eq!(sweep_sentinel(&account_root, sentinel), vec![dest_media_rel.clone()]);

        let control_rel =
            format!("matrix-rust-sdk-store/{GENERATIONS_DIR}/gen-2/planted-control.txt");
        fs::write(dest.join("planted-control.txt"), sentinel).unwrap();
        let mut with_control = vec![dest_media_rel.clone(), control_rel];
        with_control.sort();
        assert_eq!(sweep_sentinel(&account_root, sentinel), with_control);
        fs::remove_file(dest.join("planted-control.txt")).unwrap();
        assert_eq!(sweep_sentinel(&account_root, sentinel), vec![dest_media_rel.clone()]);

        fs::write(dest.join("retired-sentinel.txt"), sentinel).unwrap();
        fs::write(dest.join(format!("{STATE_DB}-shm")), sentinel).unwrap();
        fs::write(dest.join(MEDIA_FILES_DIR).join("retired.media"), sentinel).unwrap();
        let mut planted = vec![
            dest_media_rel.clone(),
            format!("matrix-rust-sdk-store/{GENERATIONS_DIR}/gen-2/{MEDIA_FILES_DIR}/retired.media"),
            format!("matrix-rust-sdk-store/{GENERATIONS_DIR}/gen-2/{STATE_DB}-shm"),
            format!("matrix-rust-sdk-store/{GENERATIONS_DIR}/gen-2/retired-sentinel.txt"),
        ];
        planted.sort();
        assert_eq!(sweep_sentinel(&account_root, sentinel), planted);
        let retired_expected = all_files(&dest, &store);
        let mut retired_journal = Journal {
            version: JOURNAL_VERSION,
            account_record_id: "acct-sweep".to_owned(),
            operation_id: "op-2".to_owned(),
            from_generation: "gen-2".to_owned(),
            to_generation: "gen-3".to_owned(),
            phase: Phase::Activated,
            key_record_fingerprint: Some("0".repeat(32)),
        };
        write_journal(&store, &retired_journal).unwrap();
        let retired = cleanup_retired(&store, &mut retired_journal, "op-2", &[]).unwrap();
        assert_eq!(retired.outcome, CleanupOutcome::Removed);
        assert!(retired.remaining.is_empty());
        let mut retired_removed = retired.removed.clone();
        retired_removed.sort();
        assert_eq!(retired_removed, retired_expected);
        assert!(fs::symlink_metadata(dest.join("retired-sentinel.txt")).is_err());
        assert!(fs::symlink_metadata(dest.join(format!("{STATE_DB}-shm"))).is_err());
        assert!(fs::symlink_metadata(dest.join(MEDIA_FILES_DIR).join("retired.media")).is_err());
        assert!(all_files(&dest, &store).is_empty(), "retired generation keeps no files");
        assert_eq!(sweep_sentinel(&account_root, sentinel), Vec::<String>::new());
        let _ = fs::remove_dir_all(&account_root);
    }

    #[test]
    fn a_live_call_blocks_maintenance_without_enabling_it() {
        let key = AccountKey {
            store_path: format!("live-call-{}-{:?}", std::process::id(), std::thread::current().id()),
            serial: 91,
            generation: 7,
        };
        registry_admit(&key, WorkKind::Call, "call-1").unwrap();
        assert_eq!(registry_begin(&key, false), Err(RefuseWork::LiveCall));
        assert!(!registry_maintenance(&key), "a refused begin never enables maintenance");
        assert_eq!(registry_begin(&key, true), Err(RefuseWork::LiveCall));
        assert!(registry_settle(&key, WorkKind::Call, "call-1"));
        assert_eq!(registry_begin(&key, true), Err(RefuseWork::LiveCall));
        registry_begin(&key, false).unwrap();
        assert!(registry_maintenance(&key));
        assert_eq!(registry_admit(&key, WorkKind::Send, "txn-1"), Err(RefuseWork::Maintenance));
        assert_eq!(registry_begin(&key, false), Err(RefuseWork::AlreadyMaintenance));
        let stale = AccountKey { generation: 8, ..key.clone() };
        assert!(!registry_settle(&stale, WorkKind::Call, "call-1"));
        assert!(registry_abort(&key));
        assert!(!registry_maintenance(&key));
    }

    #[test]
    fn unsettled_work_blocks_quiesce_and_survives_an_aborted_migration() {
        let mut admission = MaintenanceAdmission::new();
        admission.admit(WorkKind::Send, "txn-1").unwrap();
        admission.admit(WorkKind::Upload, "upload-1").unwrap();
        admission.begin().unwrap();
        let dir = scratch("quiesce-unsettled");
        assert_eq!(
            admission.unsettled(),
            [(WorkKind::Send, "txn-1".to_owned()), (WorkKind::Upload, "upload-1".to_owned())].as_slice()
        );
        assert_eq!(
            quiesce_and_reserve(&mut admission, &dir, 51, &[], Duration::from_millis(10)).unwrap_err(),
            QuiesceRefuse::Unsettled
        );
        assert!(!admission.maintenance(), "an unsettled refusal restores ordinary admission");
        admission.admit(WorkKind::Send, "txn-2").unwrap();
        assert_eq!(admission.unsettled().len(), 3, "queued work stays owned, never discarded");
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_stale_settle_cannot_restart_work_during_maintenance() {
        let mut admission = MaintenanceAdmission::new();
        admission.admit(WorkKind::Send, "txn-1").unwrap();
        admission.begin().unwrap();
        assert!(!admission.settle(WorkKind::Send, "txn-ghost"));
        assert!(!admission.settle(WorkKind::Upload, "txn-1"));
        assert_eq!(admission.admit(WorkKind::Send, "txn-2"), Err(RefuseWork::Maintenance));
        assert!(admission.settle(WorkKind::Send, "txn-1"));
        assert_eq!(admission.admit(WorkKind::Send, "txn-2"), Err(RefuseWork::Maintenance));
    }

    #[test]
    fn quiesce_reserves_only_after_the_last_owner_releases() {
        let _labs = crate::labs::LABS_TEST_LOCK.lock().unwrap_or_else(|p| p.into_inner());
        let dir = scratch("quiesce-released");
        let store = Arc::new(());
        let mut probe = crate::storeclose::StoreProbe::default();
        probe.store("state", &store);
        let probes = [Arc::new(probe)];
        let mut admission = MaintenanceAdmission::new();
        admission.begin().unwrap();
        let dropper = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(30));
            drop(store);
        });
        let reservation = quiesce_and_reserve(
            &mut admission,
            &dir,
            61,
            &probes,
            Duration::from_secs(5),
        )
        .expect("a delayed release inside the budget closes the store");
        dropper.join().unwrap();
        let id = crate::storeclose::path_id(&dir).unwrap();
        assert_eq!(crate::storeclose::reserve(id.clone(), 62).unwrap_err(), 61);
        drop(reservation);
        assert!(crate::storeclose::reserve(id, 62).is_ok());
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_timed_out_quiesce_restores_admission_and_holds_no_reservation() {
        let _labs = crate::labs::LABS_TEST_LOCK.lock().unwrap_or_else(|p| p.into_inner());
        let dir = scratch("quiesce-timeout");
        let store = Arc::new(());
        let mut probe = crate::storeclose::StoreProbe::default();
        probe.store("crypto", &store);
        let probes = [Arc::new(probe)];
        let mut admission = MaintenanceAdmission::new();
        admission.admit(WorkKind::Send, "txn-1").unwrap();
        admission.settle(WorkKind::Send, "txn-1");
        admission.begin().unwrap();
        assert_eq!(
            quiesce_and_reserve(&mut admission, &dir, 71, &probes, Duration::from_millis(20)).unwrap_err(),
            QuiesceRefuse::TimedOutNotClosed
        );
        assert!(!admission.maintenance(), "ordinary admission is restored");
        admission.admit(WorkKind::Send, "txn-2").unwrap();
        drop(store);
        assert!(
            crate::storeclose::reserve(crate::storeclose::path_id(&dir).unwrap(), 72).is_ok(),
            "no reservation survives a refused quiesce"
        );
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn an_in_process_reservation_refuses_a_second_quiesce() {
        let _labs = crate::labs::LABS_TEST_LOCK.lock().unwrap_or_else(|p| p.into_inner());
        let dir = scratch("quiesce-second-client");
        let id = crate::storeclose::path_id(&dir).unwrap();
        let first = crate::storeclose::reserve(id.clone(), 81).unwrap();
        let mut probe = crate::storeclose::StoreProbe::default();
        probe.hold_reservation(first);
        let held_store = Arc::new(());
        probe.store("state", &held_store);
        crate::storeclose::register(&dir, probe);
        let mut admission = MaintenanceAdmission::new();
        admission.begin().unwrap();
        assert_eq!(
            quiesce_and_reserve(&mut admission, &dir, 82, &[], Duration::from_millis(10)).unwrap_err(),
            QuiesceRefuse::ReserveRefused(81)
        );
        assert!(!admission.maintenance());
        drop(held_store);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn an_empty_probe_list_cannot_bypass_a_live_registered_owner() {
        let _labs = crate::labs::LABS_TEST_LOCK.lock().unwrap_or_else(|p| p.into_inner());
        let dir = scratch("quiesce-empty-probes");
        let id = crate::storeclose::path_id(&dir).unwrap();
        let own = crate::storeclose::reserve(id.clone(), 93).unwrap();
        let mut probe = crate::storeclose::StoreProbe::default();
        probe.hold_reservation(own);
        let held_store = Arc::new(());
        probe.store("state", &held_store);
        crate::storeclose::register(&dir, probe);
        let mut admission = MaintenanceAdmission::new();
        admission.begin().unwrap();
        assert_eq!(
            quiesce_and_reserve(&mut admission, &dir, 93, &[], Duration::from_millis(20)).unwrap_err(),
            QuiesceRefuse::TimedOutNotClosed
        );
        assert!(!admission.maintenance(), "ordinary admission is restored");
        admission.admit(WorkKind::Send, "txn-after").unwrap();
        drop(held_store);
        assert!(
            crate::storeclose::reserve(id, 94).is_ok(),
            "the refused quiesce holds no reservation"
        );
        let _ = fs::remove_dir_all(&dir);
    }

    fn marker_text(generation: &str) -> String {
        storecrypt::ProtectionMarker {
            account_record_id: "acct-1".to_owned(),
            active_generation: generation.to_owned(),
            layout_version: storecrypt::MARKER_VERSION,
            stores: BTreeMap::new(),
        }
        .to_json_pretty()
        .unwrap()
    }

    #[test]
    fn crash_at_every_journal_phase_restarts_to_exactly_one_generation() {
        let cases: &[(Phase, Restart)] = &[
            (Phase::Planned, Restart::Authoritative { generation: "gen-1".to_owned() }),
            (Phase::Copied, Restart::Authoritative { generation: "gen-1".to_owned() }),
            (Phase::Verified, Restart::Authoritative { generation: "gen-1".to_owned() }),
            (Phase::Activated, Restart::Authoritative { generation: "gen-2".to_owned() }),
            (
                Phase::CleanupPending,
                Restart::CleanupPending {
                    generation: "gen-2".to_owned(),
                    retired: "gen-1".to_owned(),
                },
            ),
            (Phase::Complete, Restart::Authoritative { generation: "gen-2".to_owned() }),
        ];
        for (phase, expected) in cases {
            let root = scratch("phase-crash");
            let dest = root.join(GENERATIONS_DIR).join("gen-2");
            fs::create_dir_all(&dest).unwrap();
            fs::write(root.join(STATE_DB), b"old-state").unwrap();
            fs::write(dest.join(STATE_DB), b"new-state").unwrap();
            fs::write(root.join(storecrypt::MARKER_FILE), marker_text("gen-1")).unwrap();
            let j = fingerprint_journal(*phase);
            write_journal(&root, &j).unwrap();
            let marker_before = fs::read(root.join(storecrypt::MARKER_FILE)).unwrap();
            let loaded = load_journal(&root).unwrap();
            assert_eq!(loaded.as_ref().unwrap().phase, *phase, "{phase:?}");
            assert_eq!(
                restart_action(loaded.as_ref(), "gen-1"),
                Ok(expected.clone()),
                "{phase:?}"
            );
            if *phase < Phase::Activated {
                assert_eq!(
                    restart_action(loaded.as_ref(), "gen-2"),
                    Err(Refuse::InconsistentRouting),
                    "{phase:?} the new generation must not open early"
                );
                assert_eq!(
                    fs::read(root.join(STATE_DB)).unwrap(),
                    b"old-state",
                    "{phase:?} original bytes"
                );
            }
            assert_eq!(
                fs::read(root.join(storecrypt::MARKER_FILE)).unwrap(),
                marker_before,
                "{phase:?} classification writes nothing"
            );
            let _ = fs::remove_dir_all(&root);
        }
    }

    #[test]
    fn a_failed_marker_switch_after_the_commit_recovers_once_and_never_rolls_back() {
        let root = scratch("switch-crash");
        let dest = root.join(GENERATIONS_DIR).join("gen-2");
        fs::create_dir_all(&dest).unwrap();
        let marker_before = marker_text("gen-1");
        fs::write(root.join(storecrypt::MARKER_FILE), &marker_before).unwrap();
        let report = activation_report();
        let mut j = fingerprint_journal(Phase::Verified);
        write_journal(&root, &j).unwrap();
        assert_eq!(
            activate(&root, &mut j, "op-1", &report, &BTreeMap::new(), Some(&[0x73; 32])),
            Err(Refuse::MissingKeyRecord)
        );
        assert_eq!(
            fs::read_to_string(root.join(storecrypt::MARKER_FILE)).unwrap(),
            marker_before,
            "the refused activation leaves the old marker bytes alone"
        );
        assert_eq!(
            load_journal(&root).unwrap().unwrap().phase,
            Phase::Verified,
            "a preflight refusal never commits the journal"
        );
        j.apply("op-1", Event::Activated).unwrap();
        write_journal(&root, &j).unwrap();
        assert_eq!(
            fs::read_to_string(root.join(storecrypt::MARKER_FILE)).unwrap(),
            marker_before,
            "the crash between commit and switch leaves the old marker"
        );
        let loaded = load_journal(&root).unwrap().unwrap();
        assert_eq!(loaded.phase, Phase::Activated, "the journal commit won");
        assert_eq!(
            restart_action(Some(&loaded), "gen-1"),
            Ok(Restart::Authoritative { generation: "gen-2".to_owned() })
        );
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::State, [0x71; 32]);
        keys.insert(StoreKind::Crypto, [0x72; 32]);
        keys.insert(StoreKind::EventCache, [0x74; 32]);
        assert!(reconcile_marker(&root, &loaded, &report, &keys, Some(&[0x73; 32])).unwrap());
        fs::write(dest.join(STATE_DB), b"post-activation-write").unwrap();
        assert!(!reconcile_marker(&root, &loaded, &report, &keys, Some(&[0x73; 32])).unwrap());
        let marker = storecrypt::parse_marker(
            &fs::read(root.join(storecrypt::MARKER_FILE)).unwrap(),
        )
        .unwrap();
        assert_eq!(marker.active_generation, "gen-2");
        assert_eq!(
            fs::read(dest.join(STATE_DB)).unwrap(),
            b"post-activation-write",
            "new writes are never rewound to the stale generation"
        );
        let _ = fs::remove_dir_all(&root);
    }

    fn activation_keys() -> BTreeMap<StoreKind, [u8; 32]> {
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::State, [0x71; 32]);
        keys.insert(StoreKind::Crypto, [0x72; 32]);
        keys.insert(StoreKind::EventCache, [0x74; 32]);
        keys
    }

    fn verified_root(name: &str) -> (PathBuf, PathBuf, Journal, String) {
        let root = scratch(name);
        let dest = root.join(GENERATIONS_DIR).join("gen-2");
        fs::create_dir_all(&dest).unwrap();
        let marker_before = marker_text("gen-1");
        fs::write(root.join(storecrypt::MARKER_FILE), &marker_before).unwrap();
        let j = fingerprint_journal(Phase::Verified);
        write_journal(&root, &j).unwrap();
        (root, dest, j, marker_before)
    }

    #[test]
    fn activate_refuses_a_report_without_the_event_cache_before_any_write() {
        let (root, dest, mut j, marker_before) = verified_root("activate-no-event");
        let mut report = activation_report();
        report.items.retain(|item| item.kind != Some(StoreKind::EventCache));
        assert_eq!(
            activate(&root, &mut j, "op-1", &report, &activation_keys(), Some(&[0x73; 32])),
            Err(Refuse::InvalidField)
        );
        assert_eq!(load_journal(&root).unwrap().unwrap().phase, Phase::Verified);
        assert_eq!(fs::read_to_string(root.join(storecrypt::MARKER_FILE)).unwrap(), marker_before);
        assert!(!dest.join(storecrypt::MARKER_FILE).exists());
        assert!(!dest.join(JOURNAL_FILE).exists());
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn activate_refuses_a_missing_destination_before_any_write() {
        let root = scratch("activate-no-dest");
        let marker_before = marker_text("gen-1");
        fs::write(root.join(storecrypt::MARKER_FILE), &marker_before).unwrap();
        let mut j = fingerprint_journal(Phase::Verified);
        write_journal(&root, &j).unwrap();
        assert_eq!(
            activate(
                &root,
                &mut j,
                "op-1",
                &activation_report(),
                &activation_keys(),
                Some(&[0x73; 32])
            ),
            Err(Refuse::InconsistentRouting)
        );
        assert_eq!(load_journal(&root).unwrap().unwrap().phase, Phase::Verified);
        assert_eq!(fs::read_to_string(root.join(storecrypt::MARKER_FILE)).unwrap(), marker_before);
        assert!(!root.join(GENERATIONS_DIR).join("gen-2").exists());
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn activate_refuses_a_duplicate_state_item_before_any_write() {
        let (root, dest, mut j, marker_before) = verified_root("activate-duplicate");
        let mut report = activation_report();
        let duplicate = report.items[0].clone();
        report.items.push(duplicate);
        assert_eq!(
            activate(&root, &mut j, "op-1", &report, &activation_keys(), Some(&[0x73; 32])),
            Err(Refuse::InvalidField)
        );
        assert_eq!(load_journal(&root).unwrap().unwrap().phase, Phase::Verified);
        assert_eq!(fs::read_to_string(root.join(storecrypt::MARKER_FILE)).unwrap(), marker_before);
        assert!(!dest.join(storecrypt::MARKER_FILE).exists());
        assert!(!dest.join(JOURNAL_FILE).exists());
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn activate_refuses_a_missing_connection_key_before_any_write() {
        let (root, dest, mut j, marker_before) = verified_root("activate-missing-key");
        let mut keys = activation_keys();
        keys.remove(&StoreKind::EventCache);
        assert_eq!(
            activate(
                &root,
                &mut j,
                "op-1",
                &activation_report(),
                &keys,
                Some(&[0x73; 32])
            ),
            Err(Refuse::MissingKeyRecord)
        );
        assert_eq!(load_journal(&root).unwrap().unwrap().phase, Phase::Verified);
        assert_eq!(fs::read_to_string(root.join(storecrypt::MARKER_FILE)).unwrap(), marker_before);
        assert!(!dest.join(storecrypt::MARKER_FILE).exists());
        assert!(!dest.join(JOURNAL_FILE).exists());
        let _ = fs::remove_dir_all(&root);
    }

    fn activated_root(name: &str) -> (PathBuf, PathBuf, Journal, CopyReport, BTreeMap<StoreKind, [u8; 32]>) {
        let (root, dest, mut j, _marker_before) = verified_root(name);
        let report = activation_report();
        let keys = activation_keys();
        activate(&root, &mut j, "op-1", &report, &keys, Some(&[0x73; 32])).unwrap();
        (root, dest, j, report, keys)
    }

    #[test]
    fn reconcile_writes_a_missing_destination_journal_when_both_markers_match() {
        let (root, dest, journal, report, keys) = activated_root("reconcile-no-dest-journal");
        fs::remove_file(dest.join(JOURNAL_FILE)).unwrap();
        assert!(reconcile_marker(&root, &journal, &report, &keys, Some(&[0x73; 32])).unwrap());
        assert_eq!(load_journal(&dest).unwrap(), Some(journal.clone()));
        assert!(!reconcile_marker(&root, &journal, &report, &keys, Some(&[0x73; 32])).unwrap());
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn reconcile_updates_a_verified_destination_journal_to_the_activated_one() {
        let (root, dest, journal, report, keys) = activated_root("reconcile-verified-journal");
        let mut verified = journal.clone();
        verified.phase = Phase::Verified;
        write_journal(&dest, &verified).unwrap();
        assert!(reconcile_marker(&root, &journal, &report, &keys, Some(&[0x73; 32])).unwrap());
        assert_eq!(load_journal(&dest).unwrap(), Some(journal.clone()));
        assert!(!reconcile_marker(&root, &journal, &report, &keys, Some(&[0x73; 32])).unwrap());
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn reconcile_rewrites_a_destination_marker_with_wrong_store_records() {
        let (root, dest, journal, report, keys) = activated_root("reconcile-wrong-dest-marker");
        let root_marker_before = fs::read(root.join(storecrypt::MARKER_FILE)).unwrap();
        fs::write(dest.join(storecrypt::MARKER_FILE), marker_text("gen-2")).unwrap();
        assert!(reconcile_marker(&root, &journal, &report, &keys, Some(&[0x73; 32])).unwrap());
        let dest_marker =
            storecrypt::parse_marker(&fs::read(dest.join(storecrypt::MARKER_FILE)).unwrap()).unwrap();
        let root_marker =
            storecrypt::parse_marker(&fs::read(root.join(storecrypt::MARKER_FILE)).unwrap()).unwrap();
        assert_eq!(dest_marker, root_marker);
        assert_eq!(fs::read(root.join(storecrypt::MARKER_FILE)).unwrap(), root_marker_before);
        assert!(!reconcile_marker(&root, &journal, &report, &keys, Some(&[0x73; 32])).unwrap());
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn cleanup_refuses_an_inventory_pointing_at_the_active_generation() {
        let root = scratch("cleanup-active-target");
        let dest = root.join(GENERATIONS_DIR).join("gen-2");
        fs::create_dir_all(&dest).unwrap();
        fs::write(dest.join(STATE_DB), b"new").unwrap();
        fs::write(dest.join(JOURNAL_FILE), b"destination-journal").unwrap();
        fs::write(root.join(storecrypt::MARKER_FILE), b"{}").unwrap();
        let mut j = fingerprint_journal(Phase::Activated);
        write_journal(&root, &j).unwrap();
        assert_eq!(
            cleanup_retired(
                &root,
                &mut j,
                "op-1",
                &[format!("generations/gen-2/{STATE_DB}")]
            ),
            Err(CleanupRefuse::UnsafeTarget)
        );
        assert_eq!(fs::read(dest.join(STATE_DB)).unwrap(), b"new");
        assert_eq!(
            cleanup_retired(
                &root,
                &mut j,
                "op-1",
                &[format!("generations/gen-2/{JOURNAL_FILE}")]
            ),
            Err(CleanupRefuse::UnsafeTarget)
        );
        assert_eq!(fs::read(dest.join(JOURNAL_FILE)).unwrap(), b"destination-journal");
        assert_eq!(j.phase, Phase::Activated);
        let _ = fs::remove_dir_all(&root);
    }

    #[cfg(unix)]
    #[test]
    fn cleanup_refuses_a_legacy_target_through_a_symlinked_directory() {
        let root = scratch("cleanup-symlink-legacy");
        let victim = scratch("cleanup-symlink-victim");
        fs::write(victim.join("keep.db"), b"keep").unwrap();
        std::os::unix::fs::symlink(&victim, root.join("linkdir")).unwrap();
        let mut j = fingerprint_journal(Phase::Activated);
        write_journal(&root, &j).unwrap();
        assert_eq!(
            cleanup_retired(&root, &mut j, "op-1", &["linkdir/keep.db".to_owned()]),
            Err(CleanupRefuse::UnsafeTarget)
        );
        assert_eq!(fs::read(victim.join("keep.db")).unwrap(), b"keep");
        let _ = fs::remove_dir_all(&root);
        let _ = fs::remove_dir_all(&victim);
    }

    #[cfg(unix)]
    #[test]
    fn cleanup_refuses_a_non_legacy_retired_dir_replaced_by_a_symlink() {
        let root = scratch("cleanup-symlink-retired");
        let victim = scratch("cleanup-retired-victim");
        fs::write(victim.join("keep.txt"), b"keep").unwrap();
        fs::create_dir_all(root.join(GENERATIONS_DIR)).unwrap();
        std::os::unix::fs::symlink(&victim, root.join(GENERATIONS_DIR).join("gen-2")).unwrap();
        fs::write(root.join(storecrypt::MARKER_FILE), marker_text("gen-3")).unwrap();
        let mut j = Journal {
            version: JOURNAL_VERSION,
            account_record_id: "acct-1".to_owned(),
            operation_id: "op-1".to_owned(),
            from_generation: "gen-2".to_owned(),
            to_generation: "gen-3".to_owned(),
            phase: Phase::Activated,
            key_record_fingerprint: Some(FINGERPRINT.to_owned()),
        };
        write_journal(&root, &j).unwrap();
        assert_eq!(
            cleanup_retired(&root, &mut j, "op-1", &[]),
            Err(CleanupRefuse::UnsafeTarget)
        );
        assert_eq!(fs::read(victim.join("keep.txt")).unwrap(), b"keep");
        let _ = fs::remove_dir_all(&root);
        let _ = fs::remove_dir_all(&victim);
    }

    #[test]
    fn cleanup_refuses_when_the_root_marker_belongs_to_another_account() {
        let root = scratch("cleanup-foreign-marker");
        fs::write(root.join(STATE_DB), b"old").unwrap();
        let foreign = storecrypt::ProtectionMarker {
            account_record_id: "other-account".to_owned(),
            active_generation: "gen-2".to_owned(),
            layout_version: storecrypt::MARKER_VERSION,
            stores: BTreeMap::new(),
        };
        fs::write(
            root.join(storecrypt::MARKER_FILE),
            foreign.to_json_pretty().unwrap(),
        )
        .unwrap();
        let mut j = fingerprint_journal(Phase::Activated);
        write_journal(&root, &j).unwrap();
        assert_eq!(
            cleanup_retired(&root, &mut j, "op-1", &[STATE_DB.to_owned()]),
            Err(CleanupRefuse::UnsafeTarget)
        );
        assert_eq!(fs::read(root.join(STATE_DB)).unwrap(), b"old");
        assert_eq!(j.phase, Phase::Activated);
        let _ = fs::remove_dir_all(&root);
    }

    #[cfg(unix)]
    #[test]
    fn an_unwritable_destination_parent_fails_the_copy_without_touching_the_source() {
        use std::os::unix::fs::PermissionsExt;
        if !cfg!(feature = "sqlcipher") {
            return;
        }
        if let Ok(inner) = std::env::var("LIGHTNING_STOREMIGRATE_DENIED_ROOT") {
            let root = PathBuf::from(inner);
            let generations = root.join(GENERATIONS_DIR);
            assert!(
                fs::read_dir(&root).is_ok(),
                "inner cannot list {}",
                root.display()
            );
            assert!(fs::File::create(generations.join(".write-probe")).is_err());
            let before = tree_digest(&root);
            let mut keys = BTreeMap::new();
            keys.insert(StoreKind::State, [0x51; 32]);
            assert_eq!(
                copy_generation(&root, "gen-2", &keys, &BTreeMap::new()),
                Err(CopyRefuse::Io)
            );
            assert!(!generations.join("gen-2").exists());
            assert_eq!(tree_digest(&root), before, "the source generation is untouched");
            return;
        }
        let stamp = SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos();
        let root = Path::new("/tmp")
            .join(format!("lightning-storemigrate-copy-denied-{}-{stamp}", std::process::id()));
        fs::create_dir_all(&root).unwrap();
        make_db(&root.join(STATE_DB), b"sentinel");
        let generations = root.join(GENERATIONS_DIR);
        fs::create_dir_all(&generations).unwrap();
        let before = tree_digest(&root);
        fs::set_permissions(&generations, fs::Permissions::from_mode(0o555)).unwrap();
        let probe = generations.join(".write-probe");
        match fs::File::create(&probe) {
            Err(_) => {
                let mut keys = BTreeMap::new();
                keys.insert(StoreKind::State, [0x51; 32]);
                let result = copy_generation(&root, "gen-2", &keys, &BTreeMap::new());
                fs::set_permissions(&generations, fs::Permissions::from_mode(0o700)).unwrap();
                assert_eq!(result, Err(CopyRefuse::Io));
                assert!(!generations.join("gen-2").exists());
                assert_eq!(tree_digest(&root), before, "the source generation is untouched");
            }
            Ok(file) => {
                drop(file);
                let _ = fs::remove_file(&probe);
                fs::set_permissions(&root, fs::Permissions::from_mode(0o755)).unwrap();
                fs::set_permissions(root.join(STATE_DB), fs::Permissions::from_mode(0o644)).unwrap();
                use std::os::unix::process::CommandExt;
                use std::process::Stdio;
                let exact = format!(
                    "{}::an_unwritable_destination_parent_fails_the_copy_without_touching_the_source",
                    module_path!().split_once("::").expect("crate path").1
                );
                let stamp = SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos();
                let log_path = std::env::temp_dir().join(format!(
                    "lightning-storemigrate-denied-{}-{stamp}.log",
                    std::process::id()
                ));
                let log = fs::File::create(&log_path).unwrap();
                let mut command = std::process::Command::new(std::env::current_exe().unwrap());
                command
                    .args(["--exact", exact.as_str(), "--test-threads=1"])
                    .env("LIGHTNING_STOREMIGRATE_DENIED_ROOT", &root)
                    .stdout(Stdio::from(log.try_clone().unwrap()))
                    .stderr(Stdio::from(log));
                unsafe {
                    command.pre_exec(|| {
                        extern "C" {
                            fn setgroups(size: usize, groups: *const u32) -> i32;
                            fn setgid(gid: u32) -> i32;
                            fn setuid(uid: u32) -> i32;
                            fn getuid() -> u32;
                            fn getgid() -> u32;
                        }
                        let dropped = unsafe {
                            setgroups(0, std::ptr::null())
                                == 0
                                && setgid(65534) == 0
                                && setuid(65534) == 0
                                && getuid() == 65534
                                && getgid() == 65534
                        };
                        if dropped {
                            Ok(())
                        } else {
                            Err(std::io::Error::last_os_error())
                        }
                    });
                }
                let status = command.status().unwrap();
                let child_log = fs::read_to_string(&log_path).unwrap_or_default();
                let _ = fs::remove_file(&log_path);
                fs::set_permissions(&generations, fs::Permissions::from_mode(0o700)).unwrap();
                assert!(status.success(), "unprivileged child failed: {child_log}");
                assert!(!generations.join("gen-2").exists());
                assert_eq!(tree_digest(&root), before, "the source generation is untouched");
            }
        }
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_stale_destination_and_an_in_process_reservation_refuse_without_any_write() {
        let _labs = crate::labs::LABS_TEST_LOCK.lock().unwrap_or_else(|p| p.into_inner());
        let root = scratch("refuse-no-writes");
        make_db(&root.join(STATE_DB), b"sentinel");
        fs::write(root.join(storecrypt::MARKER_FILE), marker_text("gen-1")).unwrap();
        let dest = root.join(GENERATIONS_DIR).join("gen-2");
        fs::create_dir_all(&dest).unwrap();
        fs::write(dest.join("leftover"), b"leftover").unwrap();
        let before = tree_digest(&root);
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::State, [0x51; 32]);
        assert_eq!(
            copy_generation(&root, "gen-2", &keys, &BTreeMap::new()),
            Err(CopyRefuse::DestinationExists)
        );
        assert_eq!(tree_digest(&root), before);

        let id = crate::storeclose::path_id(&root).unwrap();
        let first = crate::storeclose::reserve(id.clone(), 91).unwrap();
        let mut probe = crate::storeclose::StoreProbe::default();
        probe.hold_reservation(first);
        let held_store = Arc::new(());
        probe.store("state", &held_store);
        crate::storeclose::register(&root, probe);
        let mut admission = MaintenanceAdmission::new();
        admission.begin().unwrap();
        assert_eq!(
            quiesce_and_reserve(&mut admission, &root, 92, &[], Duration::from_millis(10)).unwrap_err(),
            QuiesceRefuse::ReserveRefused(91)
        );
        assert_eq!(tree_digest(&root), before, "a refused reservation writes nothing");
        drop(held_store);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_cleanup_crash_restarts_into_cleanup_pending_on_disk() {
        let root = scratch("cleanup-crash");
        let dest = root.join(GENERATIONS_DIR).join("gen-2");
        fs::create_dir_all(&dest).unwrap();
        fs::write(dest.join(STATE_DB), b"new").unwrap();
        fs::write(root.join(STATE_DB), b"old").unwrap();
        fs::create_dir_all(root.join(format!("{STATE_DB}-wal"))).unwrap();
        let mut j = fingerprint_journal(Phase::Activated);
        write_journal(&root, &j).unwrap();
        let report = cleanup_retired(&root, &mut j, "op-1", &[STATE_DB.to_owned()]).unwrap();
        assert_eq!(report.outcome, CleanupOutcome::Partial);
        assert_eq!(report.remaining, vec![format!("{STATE_DB}-wal")]);
        assert_eq!(fs::read(dest.join(STATE_DB)).unwrap(), b"new");
        let loaded = load_journal(&root).unwrap().unwrap();
        assert_eq!(loaded.phase, Phase::CleanupPending, "restart re-reads the phase");
        assert_eq!(
            restart_action(Some(&loaded), "gen-1"),
            Ok(Restart::CleanupPending {
                generation: "gen-2".to_owned(),
                retired: "gen-1".to_owned()
            })
        );
        fs::remove_dir_all(root.join(format!("{STATE_DB}-wal"))).unwrap();
        let mut loaded = loaded;
        let report =
            cleanup_retired(&root, &mut loaded, "op-1", &[STATE_DB.to_owned()]).unwrap();
        assert_eq!(report.outcome, CleanupOutcome::NoOp);
        assert_eq!(load_journal(&root).unwrap().unwrap().phase, Phase::Complete);
        assert_eq!(fs::read(dest.join(STATE_DB)).unwrap(), b"new");
        let _ = fs::remove_dir_all(&root);
    }

    fn assert_restart_admits_exactly_one_queue_item() {
        let mut admission = MaintenanceAdmission::new();
        admission.admit(WorkKind::Send, "restart-1").unwrap();
        assert_eq!(admission.unsettled().len(), 1);
        assert!(admission.settle(WorkKind::Send, "restart-1"));
        admission.begin().unwrap();
        assert_eq!(admission.admit(WorkKind::Send, "restart-2"), Err(RefuseWork::Maintenance));
        assert!(admission.abort());
        admission.admit(WorkKind::Send, "restart-2").unwrap();
        assert_eq!(admission.unsettled().len(), 1);
    }

    fn run_crash_child(mode: &str, root: &Path) {
        use std::process::{Command, Stdio};
        let exact = format!(
            "{}::migration_crash_child_boundary",
            module_path!().split_once("::").expect("crate path").1
        );
        let stamp = SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos();
        let log_path = std::env::temp_dir().join(format!(
            "lightning-storemigrate-child-{mode}-{}-{stamp}.log",
            std::process::id()
        ));
        let log = fs::File::create(&log_path).unwrap();
        let status = Command::new(std::env::current_exe().unwrap())
            .args(["--exact", exact.as_str(), "--test-threads=1"])
            .env("LIGHTNING_STOREMIGRATE_CRASH_MODE", mode)
            .env("LIGHTNING_STOREMIGRATE_CRASH_ROOT", root)
            .stdout(Stdio::from(log.try_clone().unwrap()))
            .stderr(Stdio::from(log))
            .status()
            .unwrap();
        assert!(
            status.success(),
            "crash child {mode} failed: {}",
            fs::read_to_string(&log_path).unwrap_or_default()
        );
        let _ = fs::remove_file(&log_path);
    }

    #[test]
    fn migration_crash_child_boundary() {
        let Ok(mode) = std::env::var("LIGHTNING_STOREMIGRATE_CRASH_MODE") else { return };
        let root = PathBuf::from(std::env::var("LIGHTNING_STOREMIGRATE_CRASH_ROOT").unwrap());
        match mode.as_str() {
            "planned" => {
                let j = Journal::begin("acct-1", "op-1", "gen-1", "gen-2").unwrap();
                write_journal(&root, &j).unwrap();
            }
            "copied" | "verified" => {
                let mut j = Journal::begin("acct-1", "op-1", "gen-1", "gen-2").unwrap();
                j.apply("op-1", Event::RecordKeyFingerprint(FINGERPRINT.to_owned())).unwrap();
                j.apply("op-1", Event::Copied).unwrap();
                if mode == "verified" {
                    j.apply("op-1", Event::Verified).unwrap();
                }
                write_journal(&root, &j).unwrap();
            }
            "activated" => {
                let mut j = fingerprint_journal(Phase::Verified);
                j.apply("op-1", Event::Activated).unwrap();
                write_journal(&root, &j).unwrap();
            }
            "activate-switch-failure" => {
                let report = activation_report();
                let mut j = fingerprint_journal(Phase::Verified);
                j.apply("op-1", Event::Activated).unwrap();
                write_journal(&root, &j).unwrap();
                assert_eq!(
                    switch_marker(&root, &j, &report, &BTreeMap::new(), Some(&[0x73; 32])),
                    Err(Refuse::MissingKeyRecord)
                );
            }
            "copied-generation" => {
                let mut keys = BTreeMap::new();
                keys.insert(StoreKind::State, [0x51; 32]);
                copy_generation(&root, "gen-2", &keys, &BTreeMap::new()).unwrap();
                let mut j = Journal::begin("acct-1", "op-1", "gen-1", "gen-2").unwrap();
                j.apply("op-1", Event::RecordKeyFingerprint(FINGERPRINT.to_owned())).unwrap();
                j.apply("op-1", Event::Copied).unwrap();
                write_journal(&root, &j).unwrap();
            }
            "cleanup-partial" => {
                fs::create_dir_all(root.join(format!("{STATE_DB}-wal"))).unwrap();
                let mut j = fingerprint_journal(Phase::Activated);
                write_journal(&root, &j).unwrap();
                let report = cleanup_retired(&root, &mut j, "op-1", &[STATE_DB.to_owned()]).unwrap();
                assert_eq!(report.outcome, CleanupOutcome::Partial);
            }
            other => panic!("unknown crash child mode {other}"),
        }
        std::process::exit(0);
    }

    #[test]
    fn crash_child_processes_restart_at_every_boundary_to_one_generation() {
        let report = activation_report();
        let mut keys = BTreeMap::new();
        keys.insert(StoreKind::State, [0x71; 32]);
        keys.insert(StoreKind::Crypto, [0x72; 32]);
        keys.insert(StoreKind::EventCache, [0x74; 32]);
        let cases: &[(&str, Phase, bool)] = &[
            ("planned", Phase::Planned, false),
            ("copied", Phase::Copied, false),
            ("verified", Phase::Verified, false),
            ("activated", Phase::Activated, true),
            ("activate-switch-failure", Phase::Activated, true),
        ];
        for (mode, phase, activates) in cases {
            let root = scratch("crash-child");
            let dest = root.join(GENERATIONS_DIR).join("gen-2");
            fs::create_dir_all(&dest).unwrap();
            fs::write(root.join(STATE_DB), b"old-state").unwrap();
            fs::write(dest.join(STATE_DB), b"new-state").unwrap();
            let marker_before = marker_text("gen-1");
            fs::write(root.join(storecrypt::MARKER_FILE), &marker_before).unwrap();
            run_crash_child(mode, &root);
            let loaded = load_journal(&root).unwrap().unwrap();
            assert_eq!(loaded.phase, *phase, "{mode}");
            if *activates {
                assert_eq!(
                    fs::read_to_string(root.join(storecrypt::MARKER_FILE)).unwrap(),
                    marker_before,
                    "{mode} the switch did not happen in the child"
                );
                assert_eq!(
                    restart_action(Some(&loaded), "gen-1"),
                    Ok(Restart::Authoritative { generation: "gen-2".to_owned() }),
                    "{mode}"
                );
                assert!(reconcile_marker(&root, &loaded, &report, &keys, Some(&[0x73; 32])).unwrap(), "{mode}");
                assert!(!reconcile_marker(&root, &loaded, &report, &keys, Some(&[0x73; 32])).unwrap(), "{mode}");
                let marker = storecrypt::parse_marker(
                    &fs::read(root.join(storecrypt::MARKER_FILE)).unwrap(),
                )
                .unwrap();
                assert_eq!(marker.active_generation, "gen-2", "{mode}");
                fs::write(dest.join(STATE_DB), b"post-activation-write").unwrap();
                assert!(!reconcile_marker(&root, &loaded, &report, &keys, Some(&[0x73; 32])).unwrap(), "{mode}");
                assert_eq!(fs::read(dest.join(STATE_DB)).unwrap(), b"post-activation-write", "{mode}");
            } else {
                assert_eq!(
                    restart_action(Some(&loaded), "gen-1"),
                    Ok(Restart::Authoritative { generation: "gen-1".to_owned() }),
                    "{mode}"
                );
                assert_eq!(
                    restart_action(Some(&loaded), "gen-2"),
                    Err(Refuse::InconsistentRouting),
                    "{mode}"
                );
                assert!(!reconcile_marker(&root, &loaded, &report, &keys, Some(&[0x73; 32])).unwrap(), "{mode}");
                assert_eq!(
                    fs::read_to_string(root.join(storecrypt::MARKER_FILE)).unwrap(),
                    marker_before,
                    "{mode}"
                );
                assert_eq!(fs::read(root.join(STATE_DB)).unwrap(), b"old-state", "{mode}");
            }
            assert_restart_admits_exactly_one_queue_item();
            let _ = fs::remove_dir_all(&root);
        }

        if cfg!(feature = "sqlcipher") {
            let root = scratch("crash-child-copy");
            make_db(&root.join(STATE_DB), b"sentinel");
            let marker_before = marker_text("gen-1");
            fs::write(root.join(storecrypt::MARKER_FILE), &marker_before).unwrap();
            let source_before = fs::read(root.join(STATE_DB)).unwrap();
            run_crash_child("copied-generation", &root);
            let loaded = load_journal(&root).unwrap().unwrap();
            assert_eq!(loaded.phase, Phase::Copied);
            let dest_state = root.join(GENERATIONS_DIR).join("gen-2").join(STATE_DB);
            assert!(dest_state.exists());
            assert!(!fs::read(&dest_state).unwrap().starts_with(b"SQLite format 3\0"));
            assert_eq!(fs::read(root.join(STATE_DB)).unwrap(), source_before);
            assert_eq!(
                restart_action(Some(&loaded), "gen-1"),
                Ok(Restart::Authoritative { generation: "gen-1".to_owned() })
            );
            assert!(!reconcile_marker(&root, &loaded, &report, &keys, Some(&[0x73; 32])).unwrap());
            assert_eq!(
                fs::read_to_string(root.join(storecrypt::MARKER_FILE)).unwrap(),
                marker_before
            );
            assert_restart_admits_exactly_one_queue_item();
            let _ = fs::remove_dir_all(&root);
        }

        let root = scratch("crash-child-cleanup");
        let dest = root.join(GENERATIONS_DIR).join("gen-2");
        fs::create_dir_all(&dest).unwrap();
        fs::write(dest.join(STATE_DB), b"new").unwrap();
        fs::write(root.join(STATE_DB), b"old").unwrap();
        fs::write(root.join(storecrypt::MARKER_FILE), marker_text("gen-1")).unwrap();
        run_crash_child("cleanup-partial", &root);
        let mut loaded = load_journal(&root).unwrap().unwrap();
        assert_eq!(loaded.phase, Phase::CleanupPending);
        assert_eq!(
            restart_action(Some(&loaded), "gen-1"),
            Ok(Restart::CleanupPending {
                generation: "gen-2".to_owned(),
                retired: "gen-1".to_owned()
            })
        );
        assert!(reconcile_marker(&root, &loaded, &report, &keys, Some(&[0x73; 32])).unwrap());
        assert_eq!(fs::read(dest.join(STATE_DB)).unwrap(), b"new");
        fs::remove_dir_all(root.join(format!("{STATE_DB}-wal"))).unwrap();
        let report = cleanup_retired(&root, &mut loaded, "op-1", &[STATE_DB.to_owned()]).unwrap();
        assert_eq!(report.outcome, CleanupOutcome::NoOp);
        assert_eq!(load_journal(&root).unwrap().unwrap().phase, Phase::Complete);
        assert_eq!(fs::read(dest.join(STATE_DB)).unwrap(), b"new");
        assert_restart_admits_exactly_one_queue_item();
        let _ = fs::remove_dir_all(&root);
    }
}
