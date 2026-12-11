//! Journalled generation migration: one marker pointer activates, cleanup is explicit.
//! Failpoint returns simulate a crashed process; restart state is re-read from disk.
#![allow(dead_code)]

use std::fs;
use std::io::{self, Read, Write};
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};

use crate::storecrypt::{
    parse_marker, plan_open, valid_generation, DiskState, KeyCustody, MarkerState, OpenPlan,
    ProtectionMarker, Refuse, StoreKind, MARKER_FILE,
};

pub(crate) const JOURNAL_FILE: &str = "lightning-store-migration.json";
const JOURNAL_VERSION: u32 = 1;
const LOCK_DIR: &str = "lightning-store-migration.lockd";

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Serialize, Deserialize)]
pub(crate) enum Phase {
    #[serde(rename = "planned")]
    Planned,
    #[serde(rename = "copied")]
    Copied,
    #[serde(rename = "verified")]
    Verified,
    #[serde(rename = "activated")]
    Activated,
    #[serde(rename = "cleanup-pending")]
    CleanupPending,
    #[serde(rename = "complete")]
    Complete,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum FailPoint {
    AfterKeySave,
    AfterProviderPointer,
    AfterJournalPlanned,
    AfterCopy,
    AfterJournalCopied,
    AfterVerify,
    AfterJournalVerified,
    AfterActivation,
    AfterJournalActivated,
    AfterJournalCleanupPending,
    DuringCleanup,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum CopyFault {
    DiskFull,
    PermissionDenied,
}

#[derive(Clone, Copy, Default)]
pub(crate) struct Faults {
    pub at: Option<FailPoint>,
    pub copy: Option<CopyFault>,
}

#[derive(Debug)]
pub(crate) enum Error {
    Injected(FailPoint),
    CopyFault(CopyFault),
    Contended,
    InvalidGeneration(String),
    InvalidField,
    JournalMalformed,
    UnsupportedVersion,
    JournalExists,
    NoJournal,
    Symlink(PathBuf),
    UnexpectedType(PathBuf),
    StaleDestination(PathBuf),
    NotActive { generation: String, active: String },
    KeyRefused(StoreKind),
    VerifyMismatch(PathBuf),
    RollbackForbidden,
    ConfirmationMismatch,
    CleanupNotReady(Option<Phase>),
    Marker(Refuse),
    Io(io::Error),
}

impl PartialEq for Error {
    fn eq(&self, other: &Self) -> bool {
        match (self, other) {
            (Error::Io(a), Error::Io(b)) => a.kind() == b.kind(),
            (Error::Injected(a), Error::Injected(b)) => a == b,
            (Error::CopyFault(a), Error::CopyFault(b)) => a == b,
            (Error::Contended, Error::Contended)
            | (Error::InvalidField, Error::InvalidField)
            | (Error::JournalMalformed, Error::JournalMalformed)
            | (Error::UnsupportedVersion, Error::UnsupportedVersion)
            | (Error::JournalExists, Error::JournalExists)
            | (Error::NoJournal, Error::NoJournal)
            | (Error::RollbackForbidden, Error::RollbackForbidden)
            | (Error::ConfirmationMismatch, Error::ConfirmationMismatch) => true,
            (Error::InvalidGeneration(a), Error::InvalidGeneration(b)) => a == b,
            (Error::Symlink(a), Error::Symlink(b)) => a == b,
            (Error::UnexpectedType(a), Error::UnexpectedType(b)) => a == b,
            (Error::StaleDestination(a), Error::StaleDestination(b)) => a == b,
            (
                Error::NotActive { generation: ga, active: aa },
                Error::NotActive { generation: gb, active: ab },
            ) => ga == gb && aa == ab,
            (Error::KeyRefused(a), Error::KeyRefused(b)) => a == b,
            (Error::VerifyMismatch(a), Error::VerifyMismatch(b)) => a == b,
            (Error::CleanupNotReady(a), Error::CleanupNotReady(b)) => a == b,
            (Error::Marker(a), Error::Marker(b)) => a == b,
            _ => false,
        }
    }
}

impl From<io::Error> for Error {
    fn from(error: io::Error) -> Self {
        Error::Io(error)
    }
}

impl From<Refuse> for Error {
    fn from(refuse: Refuse) -> Self {
        Error::Marker(refuse)
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct Journal {
    pub version: u32,
    pub account_record_id: String,
    pub old_generation: String,
    pub new_generation: String,
    pub phase: Phase,
}

impl Journal {
    fn new(marker: &ProtectionMarker, new_generation: &str, phase: Phase) -> Self {
        Journal {
            version: JOURNAL_VERSION,
            account_record_id: marker.account_record_id.clone(),
            old_generation: marker.active_generation.clone(),
            new_generation: new_generation.to_owned(),
            phase,
        }
    }

    fn with_phase(&self, phase: Phase) -> Journal {
        Journal { phase, ..self.clone() }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct Recovery {
    pub active_generation: String,
    pub phase: Option<Phase>,
    pub may_run: Vec<String>,
    pub retired_generation: Option<String>,
    pub discardable_generation: Option<String>,
    pub cleanup_remaining: Vec<String>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct CleanupReport {
    pub confirmed_generation: String,
    pub was_present: bool,
    pub removed: Vec<String>,
    pub remaining: Vec<String>,
    pub complete: bool,
}

pub(crate) struct LockGuard {
    dir: PathBuf,
}

impl Drop for LockGuard {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.dir);
    }
}

pub(crate) fn try_lock(root: &Path) -> Result<LockGuard, Error> {
    let dir = root.join(LOCK_DIR);
    match fs::create_dir(&dir) {
        Ok(()) => Ok(LockGuard { dir }),
        Err(error) if error.kind() == io::ErrorKind::AlreadyExists => Err(Error::Contended),
        Err(error) => Err(Error::Io(error)),
    }
}

fn check(faults: Faults, point: FailPoint) -> Result<(), Error> {
    if faults.at == Some(point) {
        Err(Error::Injected(point))
    } else {
        Ok(())
    }
}

#[cfg(unix)]
fn sync_dir(path: &Path) -> Result<(), Error> {
    fs::File::open(path)?.sync_all()?;
    Ok(())
}

#[cfg(not(unix))]
fn sync_dir(_path: &Path) -> Result<(), Error> {
    Ok(())
}

fn sync_file(path: &Path) -> Result<(), Error> {
    fs::File::open(path)?.sync_all()?;
    Ok(())
}

fn write_atomic(root: &Path, name: &str, bytes: &[u8]) -> Result<(), Error> {
    let tmp = root.join(format!("{name}.tmp-{}", std::process::id()));
    {
        let mut file = fs::File::create(&tmp)?;
        file.write_all(bytes)?;
        file.sync_all()?;
    }
    #[cfg(windows)]
    let _ = fs::remove_file(root.join(name));
    fs::rename(&tmp, root.join(name))?;
    sync_dir(root)
}

fn read_marker(root: &Path) -> Result<ProtectionMarker, Error> {
    let bytes = fs::read(root.join(MARKER_FILE))?;
    Ok(parse_marker(&bytes)?)
}

fn write_marker(root: &Path, marker: &ProtectionMarker) -> Result<(), Error> {
    let text = marker.to_json_pretty()?;
    write_atomic(root, MARKER_FILE, text.as_bytes())
}

fn write_journal(root: &Path, journal: &Journal) -> Result<(), Error> {
    let text = serde_json::to_string_pretty(journal)
        .map_err(|error| Error::Io(io::Error::new(io::ErrorKind::InvalidData, error)))?;
    write_atomic(root, JOURNAL_FILE, text.as_bytes())
}

fn read_journal(root: &Path) -> Result<Option<Journal>, Error> {
    let bytes = match fs::read(root.join(JOURNAL_FILE)) {
        Ok(bytes) => bytes,
        Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(error) => return Err(Error::Io(error)),
    };
    let journal: Journal =
        serde_json::from_slice(&bytes).map_err(|_| Error::JournalMalformed)?;
    if journal.version != JOURNAL_VERSION {
        return Err(Error::UnsupportedVersion);
    }
    if journal.account_record_id.is_empty()
        || journal.account_record_id.chars().any(char::is_control)
        || !valid_generation(&journal.old_generation)
        || !valid_generation(&journal.new_generation)
        || journal.old_generation == journal.new_generation
    {
        return Err(Error::InvalidField);
    }
    Ok(Some(journal))
}

fn effective_phase(marker: &ProtectionMarker, journal: &Journal) -> Phase {
    if marker.active_generation == journal.new_generation && journal.phase < Phase::Activated {
        Phase::Activated
    } else {
        journal.phase
    }
}

fn inventory_paths(dir: &Path) -> Result<Vec<String>, Error> {
    fn walk(base: &Path, dir: &Path, out: &mut Vec<String>) -> Result<(), Error> {
        let mut entries: Vec<PathBuf> =
            fs::read_dir(dir)?.map(|entry| Ok(entry?.path())).collect::<Result<_, Error>>()?;
        entries.sort();
        for path in entries {
            let kind = path.symlink_metadata()?.file_type();
            if kind.is_symlink() {
                return Err(Error::Symlink(path));
            }
            let relative = path
                .strip_prefix(base)
                .map_err(|_| Error::InvalidField)?
                .to_string_lossy()
                .replace('\\', "/");
            if kind.is_dir() {
                walk(base, &path, out)?;
            } else if kind.is_file() {
                out.push(relative);
            } else {
                return Err(Error::UnexpectedType(path));
            }
        }
        Ok(())
    }
    if !dir.exists() {
        return Ok(Vec::new());
    }
    let mut out = Vec::new();
    walk(dir, dir, &mut out)?;
    out.sort();
    Ok(out)
}

fn bytes_equal(first: &Path, second: &Path) -> Result<bool, Error> {
    let mut a = fs::File::open(first)?;
    let mut b = fs::File::open(second)?;
    let mut buf_a = [0u8; 8192];
    let mut buf_b = [0u8; 8192];
    loop {
        let read_a = a.read(&mut buf_a)?;
        let read_b = b.read(&mut buf_b)?;
        if read_a != read_b || buf_a[..read_a] != buf_b[..read_b] {
            return Ok(false);
        }
        if read_a == 0 {
            return Ok(true);
        }
    }
}

fn verify_inventory(source: &Path, destination: &Path) -> Result<(), Error> {
    let expected = inventory_paths(source)?;
    if expected != inventory_paths(destination)? {
        return Err(Error::VerifyMismatch(destination.to_path_buf()));
    }
    for relative in expected {
        if !bytes_equal(&source.join(&relative), &destination.join(&relative))? {
            return Err(Error::VerifyMismatch(destination.join(&relative)));
        }
    }
    Ok(())
}

fn copy_tree(source: &Path, destination: &Path, faults: Faults) -> Result<(), Error> {
    fn copy_into(source: &Path, destination: &Path, faults: Faults) -> Result<(), Error> {
        fs::create_dir_all(destination)?;
        let mut entries: Vec<PathBuf> =
            fs::read_dir(source)?.map(|entry| Ok(entry?.path())).collect::<Result<_, Error>>()?;
        entries.sort();
        for path in entries {
            let kind = path.symlink_metadata()?.file_type();
            if kind.is_symlink() {
                return Err(Error::Symlink(path));
            }
            let target = destination.join(path.file_name().expect("entry name"));
            if kind.is_dir() {
                copy_into(&path, &target, faults)?;
                sync_dir(&target)?;
            } else if kind.is_file() {
                if let Some(fault) = faults.copy {
                    fs::write(&target, b"partial")?;
                    sync_file(&target)?;
                    return Err(Error::CopyFault(fault));
                }
                fs::copy(&path, &target)?;
                sync_file(&target)?;
            } else {
                return Err(Error::UnexpectedType(path));
            }
        }
        Ok(())
    }
    copy_into(source, destination, faults)?;
    sync_dir(destination)
}

fn preflight_keys(
    marker: &ProtectionMarker,
    custody: &dyn Fn(StoreKind) -> KeyCustody,
) -> Result<(), Error> {
    for kind in StoreKind::ALL {
        if marker.record(kind).is_none() {
            continue;
        }
        match plan_open(MarkerState::Present(marker), kind, &custody(kind), DiskState::Database) {
            OpenPlan::OpenPlain | OpenPlan::OpenSdkKeyed | OpenPlan::OpenFileKeyed => {}
            _ => return Err(Error::KeyRefused(kind)),
        }
    }
    Ok(())
}

pub(crate) fn run_migration<K, P>(
    root: &Path,
    new_generation: &str,
    faults: Faults,
    custody: &dyn Fn(StoreKind) -> KeyCustody,
    mut key_save: K,
    mut provider_pointer: P,
) -> Result<Phase, Error>
where
    K: FnMut(&Path) -> Result<(), Error>,
    P: FnMut(&Path) -> Result<(), Error>,
{
    if !valid_generation(new_generation) {
        return Err(Error::InvalidGeneration(new_generation.to_owned()));
    }
    let _lock = try_lock(root)?;
    let marker = read_marker(root)?;
    let old_generation = marker.active_generation.clone();
    if new_generation == old_generation {
        return Err(Error::InvalidGeneration(new_generation.to_owned()));
    }
    if read_journal(root)?.is_some() {
        return Err(Error::JournalExists);
    }
    preflight_keys(&marker, custody)?;
    let source = root.join(&old_generation);
    let destination = root.join(new_generation);
    let _ = inventory_paths(&source)?;
    if source.symlink_metadata().is_err() {
        return Err(Error::StaleDestination(source));
    }
    if destination.symlink_metadata().is_ok() {
        return Err(Error::StaleDestination(destination));
    }

    key_save(root)?;
    check(faults, FailPoint::AfterKeySave)?;
    provider_pointer(root)?;
    check(faults, FailPoint::AfterProviderPointer)?;

    let journal = Journal::new(&marker, new_generation, Phase::Planned);
    write_journal(root, &journal)?;
    check(faults, FailPoint::AfterJournalPlanned)?;

    copy_tree(&source, &destination, faults)?;
    check(faults, FailPoint::AfterCopy)?;
    write_journal(root, &journal.with_phase(Phase::Copied))?;
    check(faults, FailPoint::AfterJournalCopied)?;

    verify_inventory(&source, &destination)?;
    check(faults, FailPoint::AfterVerify)?;
    write_journal(root, &journal.with_phase(Phase::Verified))?;
    check(faults, FailPoint::AfterJournalVerified)?;

    let mut activated = marker.clone();
    activated.active_generation = new_generation.to_owned();
    write_marker(root, &activated)?;
    check(faults, FailPoint::AfterActivation)?;

    write_journal(root, &journal.with_phase(Phase::Activated))?;
    check(faults, FailPoint::AfterJournalActivated)?;
    write_journal(root, &journal.with_phase(Phase::CleanupPending))?;
    check(faults, FailPoint::AfterJournalCleanupPending)?;
    Ok(Phase::CleanupPending)
}

pub(crate) fn classify(root: &Path) -> Result<Recovery, Error> {
    let marker = read_marker(root)?;
    let active = marker.active_generation.clone();
    let may_run = vec![active.clone()];
    let Some(journal) = read_journal(root)? else {
        return Ok(Recovery {
            active_generation: active,
            phase: None,
            may_run,
            retired_generation: None,
            discardable_generation: None,
            cleanup_remaining: Vec::new(),
        });
    };
    if journal.account_record_id != marker.account_record_id {
        return Err(Error::InvalidField);
    }
    let phase = effective_phase(&marker, &journal);
    let renamed_to_new = active == journal.new_generation && phase >= Phase::Activated;
    let still_on_old = active == journal.old_generation && phase < Phase::Activated;
    let cleanup_remaining = if renamed_to_new {
        inventory_paths(&root.join(&journal.old_generation))?
    } else {
        Vec::new()
    };
    Ok(Recovery {
        active_generation: active,
        phase: Some(phase),
        may_run,
        retired_generation: renamed_to_new.then(|| journal.old_generation.clone()),
        discardable_generation: still_on_old.then(|| journal.new_generation.clone()),
        cleanup_remaining,
    })
}

pub(crate) fn assert_may_open(root: &Path, generation: &str) -> Result<(), Error> {
    if !valid_generation(generation) {
        return Err(Error::InvalidGeneration(generation.to_owned()));
    }
    let marker = read_marker(root)?;
    if marker.active_generation == generation {
        Ok(())
    } else {
        Err(Error::NotActive {
            generation: generation.to_owned(),
            active: marker.active_generation,
        })
    }
}

pub(crate) fn rollback_unactivated(root: &Path) -> Result<(), Error> {
    let _lock = try_lock(root)?;
    let marker = read_marker(root)?;
    let journal = read_journal(root)?.ok_or(Error::NoJournal)?;
    if effective_phase(&marker, &journal) >= Phase::Activated
        || marker.active_generation != journal.old_generation
    {
        return Err(Error::RollbackForbidden);
    }
    let destination = root.join(&journal.new_generation);
    if destination.symlink_metadata().is_ok() {
        if destination.symlink_metadata()?.file_type().is_symlink() {
            return Err(Error::Symlink(destination));
        }
        fs::remove_dir_all(&destination)?;
    }
    fs::remove_file(root.join(JOURNAL_FILE))?;
    sync_dir(root)
}

pub(crate) fn cleanup_retired(
    root: &Path,
    confirmation: &str,
    faults: Faults,
) -> Result<CleanupReport, Error> {
    let _lock = try_lock(root)?;
    let marker = read_marker(root)?;
    let journal = read_journal(root)?.ok_or(Error::NoJournal)?;
    let phase = effective_phase(&marker, &journal);
    if phase < Phase::Activated || marker.active_generation != journal.new_generation {
        return Err(Error::CleanupNotReady(Some(phase)));
    }
    if confirmation != journal.old_generation {
        return Err(Error::ConfirmationMismatch);
    }
    let target = root.join(&journal.old_generation);
    let present = match target.symlink_metadata() {
        Ok(metadata) if metadata.file_type().is_symlink() => {
            return Err(Error::Symlink(target));
        }
        Ok(_) => true,
        Err(error) if error.kind() == io::ErrorKind::NotFound => false,
        Err(error) => return Err(Error::Io(error)),
    };
    if !present {
        write_journal(root, &journal.with_phase(Phase::Complete))?;
        return Ok(CleanupReport {
            confirmed_generation: confirmation.to_owned(),
            was_present: false,
            removed: Vec::new(),
            remaining: Vec::new(),
            complete: true,
        });
    }
    let mut removed = Vec::new();
    let mut entries: Vec<PathBuf> =
        fs::read_dir(&target)?.map(|entry| Ok(entry?.path())).collect::<Result<_, Error>>()?;
    entries.sort();
    for path in &entries {
        let kind = path.symlink_metadata()?.file_type();
        if kind.is_symlink() {
            return Err(Error::Symlink(path.clone()));
        }
        let name = path
            .file_name()
            .expect("entry name")
            .to_string_lossy()
            .into_owned();
        if kind.is_dir() {
            fs::remove_dir_all(path)?;
        } else {
            fs::remove_file(path)?;
        }
        removed.push(name);
        if faults.at == Some(FailPoint::DuringCleanup) {
            return Err(Error::Injected(FailPoint::DuringCleanup));
        }
    }
    fs::remove_dir(&target)?;
    sync_dir(root)?;
    write_journal(root, &journal.with_phase(Phase::Complete))?;
    Ok(CleanupReport {
        confirmed_generation: confirmation.to_owned(),
        was_present: true,
        removed,
        remaining: Vec::new(),
        complete: true,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::storecrypt::{StoreMode, StoreRecord};
    use std::collections::BTreeMap;
    use std::sync::atomic::{AtomicU64, Ordering};

    const OLD: &str = "gen-old";
    const NEW: &str = "gen-new";
    const KEY_A: &str = "00112233445566778899aabbccddeeff";
    static COUNTER: AtomicU64 = AtomicU64::new(0);

    fn temp_root() -> PathBuf {
        let serial = COUNTER.fetch_add(1, Ordering::Relaxed);
        let nanos = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .expect("clock after the epoch")
            .as_nanos();
        std::env::temp_dir().join(format!(
            "lightning-storemigrate-{}-{nanos}-{serial}",
            std::process::id()
        ))
    }

    fn plain_marker() -> ProtectionMarker {
        let mut stores = BTreeMap::new();
        stores.insert(
            StoreKind::State.name().to_owned(),
            StoreRecord { mode: StoreMode::Plain, key_id: None },
        );
        stores.insert(
            StoreKind::Crypto.name().to_owned(),
            StoreRecord { mode: StoreMode::Plain, key_id: None },
        );
        ProtectionMarker {
            account_record_id: "acct-1".to_owned(),
            active_generation: OLD.to_owned(),
            layout_version: 1,
            stores,
        }
    }

    fn keyed_marker() -> ProtectionMarker {
        let mut marker = plain_marker();
        marker.stores.insert(
            StoreKind::State.name().to_owned(),
            StoreRecord {
                mode: StoreMode::SdkValuesV1,
                key_id: Some(KEY_A.to_owned()),
            },
        );
        marker
    }

    fn snapshot(dir: &Path) -> BTreeMap<String, Vec<u8>> {
        let mut out = BTreeMap::new();
        fn walk(base: &Path, dir: &Path, out: &mut BTreeMap<String, Vec<u8>>) {
            for entry in fs::read_dir(dir).unwrap() {
                let path = entry.unwrap().path();
                if path.is_dir() {
                    walk(base, &path, out);
                } else {
                    let relative = path
                        .strip_prefix(base)
                        .unwrap()
                        .to_string_lossy()
                        .replace('\\', "/");
                    out.insert(relative, fs::read(&path).unwrap());
                }
            }
        }
        walk(dir, dir, &mut out);
        out
    }

    fn fixture(marker: ProtectionMarker) -> PathBuf {
        let root = temp_root();
        let old = root.join(OLD);
        fs::create_dir_all(old.join("sub")).unwrap();
        fs::write(old.join("state.db"), b"STATE-1").unwrap();
        fs::write(old.join("crypto.db"), b"CRYPTO-1").unwrap();
        fs::write(old.join("queue.log"), b"QUEUE-OLD").unwrap();
        fs::write(old.join("sub/nested.bin"), b"NESTED").unwrap();
        fs::write(root.join(MARKER_FILE), marker.to_json_pretty().unwrap()).unwrap();
        root
    }

    fn absent_custody(_kind: StoreKind) -> KeyCustody {
        KeyCustody::AbsentConfirmed
    }

    fn run_ok(root: &Path) -> Result<Phase, Error> {
        run_migration(
            root,
            NEW,
            Faults::default(),
            &absent_custody,
            |_| Ok(()),
            |_| Ok(()),
        )
    }

    #[test]
    fn every_failpoint_restarts_to_exactly_one_active_generation() {
        let cases: &[(FailPoint, &str, Option<Phase>)] = &[
            (FailPoint::AfterKeySave, OLD, None),
            (FailPoint::AfterProviderPointer, OLD, None),
            (FailPoint::AfterJournalPlanned, OLD, Some(Phase::Planned)),
            (FailPoint::AfterCopy, OLD, Some(Phase::Planned)),
            (FailPoint::AfterJournalCopied, OLD, Some(Phase::Copied)),
            (FailPoint::AfterVerify, OLD, Some(Phase::Copied)),
            (FailPoint::AfterJournalVerified, OLD, Some(Phase::Verified)),
            (FailPoint::AfterActivation, NEW, Some(Phase::Activated)),
            (FailPoint::AfterJournalActivated, NEW, Some(Phase::Activated)),
            (
                FailPoint::AfterJournalCleanupPending,
                NEW,
                Some(Phase::CleanupPending),
            ),
        ];
        for (point, expected_active, expected_phase) in cases {
            let root = fixture(plain_marker());
            let before = snapshot(&root.join(OLD));
            let result = run_migration(
                &root,
                NEW,
                Faults { at: Some(*point), ..Faults::default() },
                &absent_custody,
                |_| Ok(()),
                |_| Ok(()),
            );
            assert_eq!(result.unwrap_err(), Error::Injected(*point), "{point:?}");
            let recovery = classify(&root).unwrap();
            assert_eq!(recovery.active_generation, *expected_active, "{point:?}");
            assert_eq!(recovery.phase, *expected_phase, "{point:?}");
            assert_eq!(recovery.may_run, vec![expected_active.to_owned()], "{point:?}");
            assert!(assert_may_open(&root, expected_active).is_ok(), "{point:?}");
            let inactive = if *expected_active == OLD { NEW } else { OLD };
            assert!(
                matches!(assert_may_open(&root, inactive), Err(Error::NotActive { .. })),
                "{point:?} inactive generation must not open"
            );
            if *expected_active == OLD {
                assert_eq!(snapshot(&root.join(OLD)), before, "{point:?} original bytes");
                assert_eq!(recovery.retired_generation, None, "{point:?}");
                if expected_phase.is_some() {
                    assert_eq!(
                        recovery.discardable_generation.as_deref(),
                        Some(NEW),
                        "{point:?}"
                    );
                }
            } else {
                assert_eq!(
                    recovery.retired_generation.as_deref(),
                    Some(OLD),
                    "{point:?}"
                );
                assert!(!recovery.cleanup_remaining.is_empty(), "{point:?}");
                assert_eq!(snapshot(&root.join(OLD)), before, "{point:?} retained rollback");
                assert!(
                    matches!(rollback_unactivated(&root), Err(Error::RollbackForbidden)),
                    "{point:?} post-activation rollback"
                );
            }
            fs::remove_dir_all(&root).unwrap();
        }
    }

    #[test]
    fn a_completed_migration_copies_every_byte_and_activates_once() {
        let root = fixture(plain_marker());
        let before = snapshot(&root.join(OLD));
        assert_eq!(run_ok(&root).unwrap(), Phase::CleanupPending);
        assert_eq!(snapshot(&root.join(NEW)), before);
        let recovery = classify(&root).unwrap();
        assert_eq!(recovery.active_generation, NEW);
        assert_eq!(recovery.may_run, vec![NEW.to_owned()]);
        assert_eq!(recovery.retired_generation.as_deref(), Some(OLD));
        assert_eq!(recovery.cleanup_remaining.len(), before.len());
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn preactivation_copy_faults_leave_the_original_and_allow_a_retry() {
        for fault in [CopyFault::DiskFull, CopyFault::PermissionDenied] {
            let root = fixture(plain_marker());
            let before = snapshot(&root.join(OLD));
            let result = run_migration(
                &root,
                NEW,
                Faults { copy: Some(fault), ..Faults::default() },
                &absent_custody,
                |_| Ok(()),
                |_| Ok(()),
            );
            assert_eq!(result.unwrap_err(), Error::CopyFault(fault), "{fault:?}");
            assert_eq!(snapshot(&root.join(OLD)), before, "{fault:?}");
            let recovery = classify(&root).unwrap();
            assert_eq!(recovery.active_generation, OLD, "{fault:?}");
            assert_eq!(recovery.phase, Some(Phase::Planned), "{fault:?}");
            assert_eq!(recovery.discardable_generation.as_deref(), Some(NEW), "{fault:?}");
            rollback_unactivated(&root).unwrap();
            assert!(root.join(NEW).symlink_metadata().is_err(), "{fault:?} discarded");
            assert_eq!(run_ok(&root).unwrap(), Phase::CleanupPending, "{fault:?} retry");
            assert_eq!(classify(&root).unwrap().active_generation, NEW, "{fault:?}");
            fs::remove_dir_all(&root).unwrap();
        }
    }

    #[test]
    fn cleanup_needs_the_recorded_confirmation_and_reports_absence_honestly() {
        let root = fixture(plain_marker());
        run_ok(&root).unwrap();
        let before = snapshot(&root.join(OLD));
        assert_eq!(
            cleanup_retired(&root, NEW, Faults::default()).unwrap_err(),
            Error::ConfirmationMismatch
        );
        assert_eq!(snapshot(&root.join(OLD)), before);
        let report = cleanup_retired(&root, OLD, Faults::default()).unwrap();
        assert!(report.was_present && report.complete);
        assert_eq!(report.remaining, Vec::<String>::new());
        assert!(!report.removed.is_empty());
        assert!(root.join(OLD).symlink_metadata().is_err());
        assert_eq!(classify(&root).unwrap().phase, Some(Phase::Complete));
        let again = cleanup_retired(&root, OLD, Faults::default()).unwrap();
        assert!(!again.was_present && again.removed.is_empty() && again.complete);
        assert_eq!(classify(&root).unwrap().active_generation, NEW);
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn a_cleanup_crash_leaves_cleanup_pending_with_the_remaining_inventory() {
        let root = fixture(plain_marker());
        run_ok(&root).unwrap();
        let result = cleanup_retired(
            &root,
            OLD,
            Faults { at: Some(FailPoint::DuringCleanup), ..Faults::default() },
        );
        assert_eq!(result.unwrap_err(), Error::Injected(FailPoint::DuringCleanup));
        let recovery = classify(&root).unwrap();
        assert_eq!(recovery.phase, Some(Phase::CleanupPending));
        assert_eq!(recovery.active_generation, NEW);
        assert!(!recovery.cleanup_remaining.is_empty());
        let report = cleanup_retired(&root, OLD, Faults::default()).unwrap();
        assert!(report.complete);
        assert_eq!(classify(&root).unwrap().cleanup_remaining, Vec::<String>::new());
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn postactivation_writes_are_never_rolled_back_to_the_stale_generation() {
        let root = fixture(plain_marker());
        run_ok(&root).unwrap();
        fs::write(root.join(NEW).join("state.db"), b"STATE-NEW-WRITE").unwrap();
        assert_eq!(rollback_unactivated(&root).unwrap_err(), Error::RollbackForbidden);
        assert_eq!(classify(&root).unwrap().active_generation, NEW);
        assert_eq!(fs::read(root.join(NEW).join("state.db")).unwrap(), b"STATE-NEW-WRITE");
        assert!(matches!(
            assert_may_open(&root, OLD),
            Err(Error::NotActive { .. })
        ));
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn locked_corrupt_or_mismatched_keys_abort_before_any_write() {
        let custodies: Vec<(&str, KeyCustody)> = vec![
            ("locked", KeyCustody::Locked),
            ("unreadable", KeyCustody::Unreadable),
            ("absent", KeyCustody::AbsentConfirmed),
            ("corrupt", KeyCustody::Corrupt),
            ("unsupported", KeyCustody::Unsupported),
            (
                "mismatched",
                KeyCustody::Present { key_id: "f".repeat(32) },
            ),
        ];
        for (label, custody_value) in custodies {
            let root = fixture(keyed_marker());
            let before_marker = fs::read(root.join(MARKER_FILE)).unwrap();
            let before = snapshot(&root.join(OLD));
            let custody = |kind: StoreKind| {
                if kind == StoreKind::State {
                    custody_value.clone()
                } else {
                    KeyCustody::Present { key_id: KEY_A.to_owned() }
                }
            };
            let result = run_migration(
                &root,
                NEW,
                Faults::default(),
                &custody,
                |_| Ok(()),
                |_| Ok(()),
            );
            assert_eq!(
                result.unwrap_err(),
                Error::KeyRefused(StoreKind::State),
                "{label}"
            );
            assert_eq!(fs::read(root.join(MARKER_FILE)).unwrap(), before_marker, "{label}");
            assert_eq!(snapshot(&root.join(OLD)), before, "{label}");
            assert!(root.join(JOURNAL_FILE).symlink_metadata().is_err(), "{label}");
            assert!(root.join(NEW).symlink_metadata().is_err(), "{label}");
            fs::remove_dir_all(&root).unwrap();
        }
        let root = fixture(keyed_marker());
        let custody = |_kind: StoreKind| KeyCustody::Present { key_id: KEY_A.to_owned() };
        assert_eq!(
            run_migration(&root, NEW, Faults::default(), &custody, |_| Ok(()), |_| Ok(()))
                .unwrap(),
            Phase::CleanupPending
        );
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn a_failed_key_readback_aborts_before_the_journal() {
        let root = fixture(plain_marker());
        let result = run_migration(
            &root,
            NEW,
            Faults::default(),
            &absent_custody,
            |_| Err(Error::Io(io::Error::new(io::ErrorKind::InvalidData, "readback"))),
            |_| Ok(()),
        );
        assert!(matches!(result.unwrap_err(), Error::Io(_)));
        assert!(root.join(JOURNAL_FILE).symlink_metadata().is_err());
        assert_eq!(classify(&root).unwrap().active_generation, OLD);
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn a_second_owner_is_contended_without_touching_bytes() {
        let root = fixture(plain_marker());
        let before_marker = fs::read(root.join(MARKER_FILE)).unwrap();
        let before = snapshot(&root.join(OLD));
        let _guard = try_lock(&root).unwrap();
        assert_eq!(run_ok(&root).unwrap_err(), Error::Contended);
        assert_eq!(fs::read(root.join(MARKER_FILE)).unwrap(), before_marker);
        assert_eq!(snapshot(&root.join(OLD)), before);
        drop(_guard);
        assert_eq!(run_ok(&root).unwrap(), Phase::CleanupPending);
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn a_stale_destination_is_refused_before_copying() {
        let root = fixture(plain_marker());
        fs::create_dir_all(root.join(NEW)).unwrap();
        fs::write(root.join(NEW).join("leftover"), b"LEFTOVER").unwrap();
        assert!(matches!(
            run_ok(&root).unwrap_err(),
            Error::StaleDestination(_)
        ));
        assert_eq!(fs::read(root.join(NEW).join("leftover")).unwrap(), b"LEFTOVER");
        assert_eq!(classify(&root).unwrap().active_generation, OLD);
        assert!(root.join(JOURNAL_FILE).symlink_metadata().is_err());
        fs::remove_dir_all(&root).unwrap();
    }

    #[cfg(unix)]
    #[test]
    fn symlink_substitution_in_source_or_destination_is_refused() {
        let root = fixture(plain_marker());
        std::os::unix::fs::symlink("state.db", root.join(OLD).join("link.db")).unwrap();
        assert!(matches!(run_ok(&root).unwrap_err(), Error::Symlink(_)));
        assert_eq!(classify(&root).unwrap().active_generation, OLD);
        assert!(root.join(JOURNAL_FILE).symlink_metadata().is_err());
        fs::remove_dir_all(&root).unwrap();

        let root = fixture(plain_marker());
        let elsewhere = temp_root();
        fs::create_dir_all(&elsewhere).unwrap();
        fs::write(elsewhere.join("victim"), b"VICTIM").unwrap();
        std::os::unix::fs::symlink(&elsewhere, root.join(NEW)).unwrap();
        assert!(matches!(
            run_ok(&root).unwrap_err(),
            Error::StaleDestination(_)
        ));
        assert_eq!(fs::read(elsewhere.join("victim")).unwrap(), b"VICTIM");
        assert_eq!(classify(&root).unwrap().active_generation, OLD);
        fs::remove_dir_all(&root).unwrap();
        fs::remove_dir_all(&elsewhere).unwrap();
    }

    #[test]
    fn a_malformed_journal_refuses_classification_without_touching_the_marker() {
        let root = fixture(plain_marker());
        fs::write(root.join(JOURNAL_FILE), b"{not json").unwrap();
        let before = fs::read(root.join(MARKER_FILE)).unwrap();
        assert_eq!(classify(&root).unwrap_err(), Error::JournalMalformed);
        assert_eq!(fs::read(root.join(MARKER_FILE)).unwrap(), before);
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn a_hostile_new_generation_is_refused_before_any_write() {
        let root = fixture(plain_marker());
        for hostile in ["../escape", "a/b", "..", ""] {
            assert_eq!(
                run_migration(
                    &root,
                    hostile,
                    Faults::default(),
                    &absent_custody,
                    |_| Ok(()),
                    |_| Ok(()),
                )
                .unwrap_err(),
                Error::InvalidGeneration(hostile.to_owned())
            );
        }
        assert_eq!(classify(&root).unwrap().active_generation, OLD);
        assert!(root.join(JOURNAL_FILE).symlink_metadata().is_err());
        fs::remove_dir_all(&root).unwrap();
    }
}
