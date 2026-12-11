//! The migration journal: one durable record routing every coordinated
//! store to a single generation. The journal phase at or past Activated is
//! the commit point; the marker's `active_generation` is reconciled to it.
#![allow(dead_code)]

use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::Duration;

use serde::{Deserialize, Serialize};

use crate::storecrypt;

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

    fn activates(self) -> bool {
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
    UnsupportedVersion,
    InvalidField,
    InvalidGeneration,
    StaleOperation,
    MalformedTransition,
    MissingKeyRecord,
    InconsistentRouting,
    Io,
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
                self.key_record_fingerprint = Some(fingerprint);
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
    let path = root.join(JOURNAL_FILE);
    match fs::read(&path) {
        Ok(bytes) => Ok(Some(parse_journal(&bytes)?)),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(None),
        Err(_) => Err(Refuse::Io),
    }
}

pub(crate) fn write_journal(root: &Path, journal: &Journal) -> Result<(), Refuse> {
    journal.validate()?;
    let bytes = journal.to_json()?;
    let tmp = root.join(format!("{JOURNAL_FILE}.tmp"));
    {
        let mut file = fs::File::create(&tmp).map_err(|_| Refuse::Io)?;
        file.write_all(&bytes).map_err(|_| Refuse::Io)?;
        file.sync_all().map_err(|_| Refuse::Io)?;
    }
    let target = root.join(JOURNAL_FILE);
    fs::rename(&tmp, &target).map_err(|_| Refuse::Io)?;
    let parent = fs::File::open(root).map_err(|_| Refuse::Io)?;
    parent.sync_all().map_err(|_| Refuse::Io)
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
        return Err(QuiesceRefuse::Unsettled);
    }
    let released =
        crate::storeclose::wait_released(probes, budget, crate::storeclose::RuntimeShutdown::Completed);
    if !released.closed {
        admission.abort();
        return Err(QuiesceRefuse::TimedOutNotClosed);
    }
    let id = crate::storeclose::path_id(store_path).map_err(|_| {
        admission.abort();
        QuiesceRefuse::InvalidPath
    })?;
    crate::storeclose::reserve(id, owner_serial).map_err(|holder| {
        admission.abort();
        QuiesceRefuse::ReserveRefused(holder)
    })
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
        for hostile in ["../escape", "..", ".", "/abs", "gen/2", "gen\\2", "", "gen 2"] {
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
    fn a_live_call_blocks_maintenance_without_enabling_it() {
        let mut admission = MaintenanceAdmission::new();
        admission.admit(WorkKind::Call, "call-1").unwrap();
        assert_eq!(admission.begin(), Err(RefuseWork::LiveCall));
        assert!(!admission.maintenance());
        assert!(admission.settle(WorkKind::Call, "call-1"));
        admission.begin().unwrap();
        assert_eq!(admission.admit(WorkKind::Send, "txn-1"), Err(RefuseWork::Maintenance));
        assert_eq!(admission.begin(), Err(RefuseWork::AlreadyMaintenance));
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
            quiesce_and_reserve(&mut admission, &dir, 51, &[], Duration::from_millis(10)),
            Err(QuiesceRefuse::Unsettled)
        );
        assert!(admission.maintenance(), "an unsettled refusal keeps the wait explicit");
        assert!(admission.abort());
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
            quiesce_and_reserve(&mut admission, &dir, 71, &probes, Duration::from_millis(20)),
            Err(QuiesceRefuse::TimedOutNotClosed)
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
    fn a_concurrent_second_client_refuses_the_reservation() {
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
            quiesce_and_reserve(&mut admission, &dir, 82, &[], Duration::from_millis(10)),
            Err(QuiesceRefuse::ReserveRefused(81))
        );
        assert!(!admission.maintenance());
        drop(held_store);
        let _ = fs::remove_dir_all(&dir);
    }
}
