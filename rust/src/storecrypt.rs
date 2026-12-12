//! The protection marker and the pure per-store open plan. The marker is
//! routing metadata, never proof of authenticity; nothing here touches the
//! filesystem or opens a database.
#![allow(dead_code)]

use std::collections::BTreeMap;

use serde::{Deserialize, Serialize};

pub(crate) const MARKER_FILE: &str = "lightning-store-protection.json";
pub(crate) const MARKER_VERSION: u32 = 1;

const MAX_MARKER_BYTES: usize = 64 * 1024;
const MAX_ACCOUNT_ID_BYTES: usize = 128;
const MAX_GENERATION_BYTES: usize = 64;
const KEY_ID_HEX_LEN: usize = 32;

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub(crate) enum StoreKind {
    State,
    EventCache,
    Crypto,
    Media,
    Search,
}

impl StoreKind {
    pub(crate) const ALL: [StoreKind; 5] = [
        StoreKind::State,
        StoreKind::EventCache,
        StoreKind::Crypto,
        StoreKind::Media,
        StoreKind::Search,
    ];

    pub(crate) fn name(self) -> &'static str {
        match self {
            StoreKind::State => "state",
            StoreKind::EventCache => "event_cache",
            StoreKind::Crypto => "crypto",
            StoreKind::Media => "media",
            StoreKind::Search => "search",
        }
    }

    fn from_name(name: &str) -> Option<Self> {
        Self::ALL.into_iter().find(|kind| kind.name() == name)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub(crate) enum StoreMode {
    #[serde(rename = "plain")]
    Plain,
    #[serde(rename = "sdk-values-v1")]
    SdkValuesV1,
    #[serde(rename = "sqlcipher-v4-v1")]
    SqlcipherV4V1,
}

impl StoreMode {
    pub(crate) fn name(self) -> &'static str {
        match self {
            StoreMode::Plain => "plain",
            StoreMode::SdkValuesV1 => "sdk-values-v1",
            StoreMode::SqlcipherV4V1 => "sqlcipher-v4-v1",
        }
    }

    fn from_name(name: &str) -> Option<Self> {
        [StoreMode::Plain, StoreMode::SdkValuesV1, StoreMode::SqlcipherV4V1]
            .into_iter()
            .find(|mode| mode.name() == name)
    }

    fn needs_key(self) -> bool {
        !matches!(self, StoreMode::Plain)
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct StoreRecord {
    pub mode: StoreMode,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub key_id: Option<String>,
}

impl StoreRecord {
    fn validate(&self) -> Result<(), Refuse> {
        if self.mode.needs_key() {
            match self.key_id.as_deref() {
                Some(key_id) if valid_key_id(key_id) => Ok(()),
                _ => Err(Refuse::InvalidField),
            }
        } else if self.key_id.is_some() {
            Err(Refuse::InvalidField)
        } else {
            Ok(())
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct ProtectionMarker {
    pub account_record_id: String,
    pub active_generation: String,
    pub layout_version: u32,
    pub stores: BTreeMap<String, StoreRecord>,
}

impl ProtectionMarker {
    pub(crate) fn record(&self, kind: StoreKind) -> Option<&StoreRecord> {
        self.stores.get(kind.name())
    }

    pub(crate) fn to_json_pretty(&self) -> Result<String, Refuse> {
        self.validate()?;
        serde_json::to_string_pretty(self).map_err(|_| Refuse::MalformedMarker)
    }

    fn validate(&self) -> Result<(), Refuse> {
        if self.layout_version != MARKER_VERSION {
            return Err(Refuse::UnsupportedVersion);
        }
        if !valid_account_id(&self.account_record_id) {
            return Err(Refuse::InvalidField);
        }
        if !valid_generation(&self.active_generation) {
            return Err(Refuse::InvalidGeneration);
        }
        if self.stores.len() > StoreKind::ALL.len() {
            return Err(Refuse::UnknownStore);
        }
        for (name, record) in &self.stores {
            if StoreKind::from_name(name).is_none() {
                return Err(Refuse::UnknownStore);
            }
            record.validate()?;
        }
        Ok(())
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct RawMarker {
    account_record_id: String,
    active_generation: String,
    layout_version: u32,
    stores: BTreeMap<String, RawStore>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct RawStore {
    mode: String,
    #[serde(default)]
    key_id: Option<String>,
}

pub(crate) fn parse_marker(bytes: &[u8]) -> Result<ProtectionMarker, Refuse> {
    if bytes.is_empty() || bytes.len() > MAX_MARKER_BYTES {
        return Err(Refuse::MalformedMarker);
    }
    let raw: RawMarker = serde_json::from_slice(bytes).map_err(|_| Refuse::MalformedMarker)?;
    if raw.layout_version != MARKER_VERSION {
        return Err(Refuse::UnsupportedVersion);
    }
    if !valid_account_id(&raw.account_record_id) {
        return Err(Refuse::InvalidField);
    }
    if !valid_generation(&raw.active_generation) {
        return Err(Refuse::InvalidGeneration);
    }
    if raw.stores.len() > StoreKind::ALL.len() {
        return Err(Refuse::UnknownStore);
    }
    let mut stores = BTreeMap::new();
    for (name, raw_store) in raw.stores {
        let kind = StoreKind::from_name(&name).ok_or(Refuse::UnknownStore)?;
        let mode = StoreMode::from_name(&raw_store.mode).ok_or(Refuse::UnsupportedMode)?;
        let record = StoreRecord { mode, key_id: raw_store.key_id };
        record.validate()?;
        stores.insert(kind.name().to_owned(), record);
    }
    Ok(ProtectionMarker {
        account_record_id: raw.account_record_id,
        active_generation: raw.active_generation,
        layout_version: raw.layout_version,
        stores,
    })
}

pub(crate) fn valid_account_id(id: &str) -> bool {
    !id.is_empty() && id.len() <= MAX_ACCOUNT_ID_BYTES && !id.chars().any(char::is_control)
}

pub(crate) fn valid_generation(name: &str) -> bool {
    if name.is_empty()
        || name.len() > MAX_GENERATION_BYTES
        || name == "."
        || name == ".."
        || name.ends_with('.')
        || name.contains('/')
        || name.contains('\\')
        || !name
            .chars()
            .all(|c| c.is_ascii_alphanumeric() || matches!(c, '-' | '_' | '.'))
    {
        return false;
    }
    let stem = name.split('.').next().unwrap_or(name);
    let upper = stem.to_ascii_uppercase();
    if matches!(upper.as_str(), "CON" | "PRN" | "AUX" | "NUL") {
        return false;
    }
    let bytes = upper.as_bytes();
    !(bytes.len() == 4
        && (bytes.starts_with(b"COM") || bytes.starts_with(b"LPT"))
        && (b'1'..=b'9').contains(&bytes[3]))
}

pub(crate) fn valid_key_id(key_id: &str) -> bool {
    key_id.len() == KEY_ID_HEX_LEN
        && key_id
            .bytes()
            .all(|byte| byte.is_ascii_digit() || (b'a'..=b'f').contains(&byte))
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum DiskState {
    Empty,
    Database,
    DatabaseWithWal,
    SidecarOnly,
}

impl DiskState {
    pub(crate) fn is_empty(self) -> bool {
        matches!(self, DiskState::Empty)
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum KeyCustody {
    Present { key_id: String },
    AbsentConfirmed,
    Locked,
    Unreadable,
    Corrupt,
    Unsupported,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum MarkerState<'a> {
    Absent,
    Present(&'a ProtectionMarker),
    Refuse(Refuse),
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Refuse {
    MalformedMarker,
    UnsupportedVersion,
    UnsupportedMode,
    UnknownStore,
    InvalidGeneration,
    InvalidField,
    KeyUnavailable,
    KeyCorrupt,
    KeyUnsupported,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum OpenPlan {
    OpenPlain,
    OpenSdkKeyed,
    OpenFileKeyed,
    CreateFresh,
    NeedsInspection,
    Refuse(Refuse),
}

pub(crate) fn plan_open(
    marker: MarkerState<'_>,
    kind: StoreKind,
    key: &KeyCustody,
    disk: DiskState,
) -> OpenPlan {
    let record = match marker {
        MarkerState::Absent => None,
        MarkerState::Present(marker) => marker.record(kind),
        MarkerState::Refuse(cause) => return OpenPlan::Refuse(cause),
    };
    let Some(record) = record else {
        return if disk.is_empty() && *key == KeyCustody::AbsentConfirmed {
            OpenPlan::CreateFresh
        } else {
            OpenPlan::NeedsInspection
        };
    };
    match record.mode {
        StoreMode::Plain => {
            if disk.is_empty() {
                OpenPlan::NeedsInspection
            } else {
                OpenPlan::OpenPlain
            }
        }
        StoreMode::SdkValuesV1 | StoreMode::SqlcipherV4V1 => {
            let open = if record.mode == StoreMode::SdkValuesV1 {
                OpenPlan::OpenSdkKeyed
            } else {
                OpenPlan::OpenFileKeyed
            };
            match key {
                KeyCustody::Present { key_id } => {
                    if disk.is_empty() || record.key_id.as_deref() != Some(key_id.as_str()) {
                        OpenPlan::NeedsInspection
                    } else {
                        open
                    }
                }
                KeyCustody::AbsentConfirmed | KeyCustody::Locked | KeyCustody::Unreadable => {
                    OpenPlan::Refuse(Refuse::KeyUnavailable)
                }
                KeyCustody::Corrupt => OpenPlan::Refuse(Refuse::KeyCorrupt),
                KeyCustody::Unsupported => OpenPlan::Refuse(Refuse::KeyUnsupported),
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    use std::fs;
    use std::path::PathBuf;

    const KEY_A: &str = "00112233445566778899aabbccddeeff";
    const KEY_B: &str = "ffeeddccbbaa99887766554433221100";

    fn marker(records: &[(StoreKind, StoreMode, Option<&str>)]) -> ProtectionMarker {
        let mut stores = BTreeMap::new();
        for (kind, mode, key_id) in records {
            stores.insert(
                kind.name().to_owned(),
                StoreRecord { mode: *mode, key_id: key_id.map(str::to_owned) },
            );
        }
        ProtectionMarker {
            account_record_id: "acct-1".to_owned(),
            active_generation: "gen-1".to_owned(),
            layout_version: MARKER_VERSION,
            stores,
        }
    }

    fn marker_for(kind: StoreKind, mode: StoreMode) -> ProtectionMarker {
        let key_id = if mode.needs_key() { Some(KEY_A) } else { None };
        marker(&[(kind, mode, key_id)])
    }

    fn all_modes() -> [StoreMode; 3] {
        [StoreMode::Plain, StoreMode::SdkValuesV1, StoreMode::SqlcipherV4V1]
    }

    fn all_disks() -> [DiskState; 4] {
        [
            DiskState::Empty,
            DiskState::Database,
            DiskState::DatabaseWithWal,
            DiskState::SidecarOnly,
        ]
    }

    fn non_empty_disks() -> [DiskState; 3] {
        [DiskState::Database, DiskState::DatabaseWithWal, DiskState::SidecarOnly]
    }

    fn all_keys() -> [KeyCustody; 7] {
        [
            KeyCustody::Present { key_id: KEY_A.to_owned() },
            KeyCustody::Present { key_id: KEY_B.to_owned() },
            KeyCustody::AbsentConfirmed,
            KeyCustody::Locked,
            KeyCustody::Unreadable,
            KeyCustody::Corrupt,
            KeyCustody::Unsupported,
        ]
    }

    fn parse(text: &str) -> Result<ProtectionMarker, Refuse> {
        parse_marker(text.as_bytes())
    }

    fn valid_text() -> String {
        format!(
            r#"{{"account_record_id":"acct-1","active_generation":"gen-1","layout_version":1,"stores":{{"state":{{"mode":"sdk-values-v1","key_id":"{KEY_A}"}}}}}}"#
        )
    }

    #[test]
    fn only_empty_unowned_stores_with_confirmed_key_absence_are_fresh() {
        let without_record = marker(&[]);
        let refuse = MarkerState::Refuse(Refuse::MalformedMarker);
        for kind in StoreKind::ALL {
            for mode in all_modes() {
                let present = marker_for(kind, mode);
                let states = [
                    MarkerState::Absent,
                    MarkerState::Present(&without_record),
                    MarkerState::Present(&present),
                    refuse,
                ];
                for state in states {
                    for key in all_keys() {
                        for disk in all_disks() {
                            let unowned = match state {
                                MarkerState::Absent => true,
                                MarkerState::Present(marker) => marker.record(kind).is_none(),
                                MarkerState::Refuse(_) => false,
                            };
                            assert_eq!(
                                plan_open(state, kind, &key, disk) == OpenPlan::CreateFresh,
                                unowned && key == KeyCustody::AbsentConfirmed && disk.is_empty(),
                                "{state:?} {kind:?} {mode:?} {key:?} {disk:?}"
                            );
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn an_existing_store_never_chooses_create_fresh() {
        let without_record = marker(&[]);
        for kind in StoreKind::ALL {
            for mode in all_modes() {
                let present = marker_for(kind, mode);
                let states = [
                    MarkerState::Absent,
                    MarkerState::Present(&without_record),
                    MarkerState::Present(&present),
                    MarkerState::Refuse(Refuse::MalformedMarker),
                ];
                for state in states {
                    for key in all_keys() {
                        for disk in non_empty_disks() {
                            assert_ne!(
                                plan_open(state, kind, &key, disk),
                                OpenPlan::CreateFresh,
                                "{kind:?} {mode:?} {key:?} {disk:?}"
                            );
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn a_missing_marker_beside_main_or_sidecar_bytes_needs_inspection() {
        for kind in StoreKind::ALL {
            for key in all_keys() {
                for disk in non_empty_disks() {
                    assert_eq!(
                        plan_open(MarkerState::Absent, kind, &key, disk),
                        OpenPlan::NeedsInspection,
                        "{kind:?} {key:?} {disk:?}"
                    );
                }
            }
        }
    }

    #[test]
    fn a_missing_marker_on_an_empty_store_may_create_fresh() {
        for kind in StoreKind::ALL {
            for key in all_keys() {
                assert_eq!(
                    plan_open(MarkerState::Absent, kind, &key, DiskState::Empty),
                    if key == KeyCustody::AbsentConfirmed {
                        OpenPlan::CreateFresh
                    } else {
                        OpenPlan::NeedsInspection
                    },
                    "{kind:?} {key:?}"
                );
            }
        }
    }

    #[test]
    fn a_plain_store_opens_without_any_key() {
        for kind in StoreKind::ALL {
            let present = marker_for(kind, StoreMode::Plain);
            for key in all_keys() {
                for disk in non_empty_disks() {
                    assert_eq!(
                        plan_open(MarkerState::Present(&present), kind, &key, disk),
                        OpenPlan::OpenPlain,
                        "{kind:?} {key:?} {disk:?}"
                    );
                }
                assert_eq!(
                    plan_open(MarkerState::Present(&present), kind, &key, DiskState::Empty),
                    OpenPlan::NeedsInspection,
                    "{kind:?} {key:?}"
                );
            }
        }
    }

    #[test]
    fn a_keyed_store_opens_only_with_its_recorded_key() {
        for kind in StoreKind::ALL {
            for (mode, open) in [
                (StoreMode::SdkValuesV1, OpenPlan::OpenSdkKeyed),
                (StoreMode::SqlcipherV4V1, OpenPlan::OpenFileKeyed),
            ] {
                let present = marker_for(kind, mode);
                let matching = KeyCustody::Present { key_id: KEY_A.to_owned() };
                assert_eq!(
                    plan_open(MarkerState::Present(&present), kind, &matching, DiskState::Empty),
                    OpenPlan::NeedsInspection
                );
                for disk in non_empty_disks() {
                    assert_eq!(
                        plan_open(MarkerState::Present(&present), kind, &matching, disk),
                        open,
                        "{kind:?} {mode:?} {disk:?}"
                    );
                    assert_eq!(
                        plan_open(
                            MarkerState::Present(&present),
                            kind,
                            &KeyCustody::Present { key_id: KEY_B.to_owned() },
                            disk
                        ),
                        OpenPlan::NeedsInspection,
                        "a mismatched key id is inspection, not a new store"
                    );
                    assert_eq!(
                        plan_open(MarkerState::Present(&present), kind, &KeyCustody::AbsentConfirmed, disk),
                        OpenPlan::Refuse(Refuse::KeyUnavailable)
                    );
                    assert_eq!(
                        plan_open(MarkerState::Present(&present), kind, &KeyCustody::Locked, disk),
                        OpenPlan::Refuse(Refuse::KeyUnavailable)
                    );
                    assert_eq!(
                        plan_open(MarkerState::Present(&present), kind, &KeyCustody::Unreadable, disk),
                        OpenPlan::Refuse(Refuse::KeyUnavailable)
                    );
                    assert_eq!(
                        plan_open(MarkerState::Present(&present), kind, &KeyCustody::Corrupt, disk),
                        OpenPlan::Refuse(Refuse::KeyCorrupt)
                    );
                    assert_eq!(
                        plan_open(MarkerState::Present(&present), kind, &KeyCustody::Unsupported, disk),
                        OpenPlan::Refuse(Refuse::KeyUnsupported)
                    );
                }
                for key in [
                    KeyCustody::Locked,
                    KeyCustody::Unreadable,
                    KeyCustody::Corrupt,
                    KeyCustody::Unsupported,
                ] {
                    assert_ne!(
                        plan_open(MarkerState::Present(&present), kind, &key, DiskState::Empty),
                        OpenPlan::CreateFresh,
                        "a key that cannot be used cannot create a protected store"
                    );
                }
                assert_eq!(
                    plan_open(
                        MarkerState::Present(&present),
                        kind,
                        &KeyCustody::AbsentConfirmed,
                        DiskState::Empty
                    ),
                    OpenPlan::Refuse(Refuse::KeyUnavailable)
                );
            }
        }
    }

    #[test]
    fn a_valid_marker_is_routing_metadata_not_proof_of_the_key() {
        let present = marker_for(StoreKind::State, StoreMode::SdkValuesV1);
        assert_eq!(
            plan_open(
                MarkerState::Present(&present),
                StoreKind::State,
                &KeyCustody::Present { key_id: KEY_B.to_owned() },
                DiskState::Database
            ),
            OpenPlan::NeedsInspection
        );
        assert_eq!(
            plan_open(
                MarkerState::Present(&present),
                StoreKind::State,
                &KeyCustody::AbsentConfirmed,
                DiskState::Database
            ),
            OpenPlan::Refuse(Refuse::KeyUnavailable)
        );
    }

    #[test]
    fn a_marker_without_a_record_requires_a_confirmed_miss_to_create() {
        let without_record = marker(&[]);
        for kind in StoreKind::ALL {
            assert_eq!(
                plan_open(
                    MarkerState::Present(&without_record),
                    kind,
                    &KeyCustody::AbsentConfirmed,
                    DiskState::Empty
                ),
                OpenPlan::CreateFresh
            );
            for disk in non_empty_disks() {
                assert_eq!(
                    plan_open(
                        MarkerState::Present(&without_record),
                        kind,
                        &KeyCustody::Present { key_id: KEY_A.to_owned() },
                        disk
                    ),
                    OpenPlan::NeedsInspection
                );
            }
        }
    }

    #[test]
    fn a_marker_that_fails_validation_refuses_before_the_disk_is_consulted() {
        let cause = Refuse::MalformedMarker;
        for kind in StoreKind::ALL {
            for key in all_keys() {
                for disk in all_disks() {
                    assert_eq!(
                        plan_open(MarkerState::Refuse(cause), kind, &key, disk),
                        OpenPlan::Refuse(cause)
                    );
                }
            }
        }
    }

    #[test]
    fn the_marker_round_trips_every_known_kind_and_mode() {
        for kind in StoreKind::ALL {
            for mode in all_modes() {
                let marker = marker_for(kind, mode);
                let text = marker.to_json_pretty().expect("a valid marker serialises");
                assert_eq!(parse_marker(text.as_bytes()), Ok(marker), "{kind:?} {mode:?}");
            }
        }
    }

    #[test]
    fn a_marker_rejects_unknown_versions_modes_and_store_kinds() {
        assert_eq!(
            parse(
                r#"{"account_record_id":"a","active_generation":"g","layout_version":2,"stores":{}}"#
            ),
            Err(Refuse::UnsupportedVersion)
        );
        assert_eq!(
            parse(
                r#"{"account_record_id":"a","active_generation":"g","layout_version":1,"stores":{"state":{"mode":"plain-v2"}}}"#
            ),
            Err(Refuse::UnsupportedMode)
        );
        assert_eq!(
            parse(
                r#"{"account_record_id":"a","active_generation":"g","layout_version":1,"stores":{"database":{"mode":"plain"}}}"#
            ),
            Err(Refuse::UnknownStore)
        );
        assert_eq!(
            parse(
                r#"{"account_record_id":"a","active_generation":"g","layout_version":1,"stores":{"state":{"mode":"plain"}},"extra":1}"#
            ),
            Err(Refuse::MalformedMarker)
        );
        assert_eq!(parse("{"), Err(Refuse::MalformedMarker));
        assert_eq!(parse(""), Err(Refuse::MalformedMarker));
        assert_eq!(
            parse_marker(&vec![b'{'; MAX_MARKER_BYTES + 1]),
            Err(Refuse::MalformedMarker)
        );
    }

    #[test]
    fn a_marker_rejects_a_hostile_generation() {
        let hostile = ["../generation", "..", ".", "/absolute", "gen/other", "gen\\other", ""];
        for generation in hostile {
            let quoted = serde_json::to_string(generation).unwrap();
            let text = format!(
                r#"{{"account_record_id":"a","active_generation":{quoted},"layout_version":1,"stores":{{}}}}"#
            );
            assert_eq!(parse(&text), Err(Refuse::InvalidGeneration), "{generation:?}");
            assert!(!valid_generation(generation), "{generation:?}");
        }
        assert!(!valid_generation(&"g".repeat(MAX_GENERATION_BYTES + 1)));
        assert!(valid_generation(&"g".repeat(MAX_GENERATION_BYTES)));
        for good in ["gen-1", "gen.1", "_g", "g"] {
            assert!(valid_generation(good), "{good:?}");
        }
    }

    #[test]
    fn a_marker_rejects_unbounded_fields_and_key_id_mismatches() {
        let long_id = "a".repeat(MAX_ACCOUNT_ID_BYTES + 1);
        let text = format!(
            r#"{{"account_record_id":"{long_id}","active_generation":"g","layout_version":1,"stores":{{}}}}"#
        );
        assert_eq!(parse(&text), Err(Refuse::InvalidField));

        let cases = [
            format!(
                r#"{{"account_record_id":"a","active_generation":"g","layout_version":1,"stores":{{"state":{{"mode":"sdk-values-v1"}}}}}}"#
            ),
            format!(
                r#"{{"account_record_id":"a","active_generation":"g","layout_version":1,"stores":{{"state":{{"mode":"plain","key_id":"{KEY_A}"}}}}}}"#
            ),
            format!(
                r#"{{"account_record_id":"a","active_generation":"g","layout_version":1,"stores":{{"state":{{"mode":"sdk-values-v1","key_id":"{}"}}}}}}"#,
                "A".repeat(32)
            ),
            format!(
                r#"{{"account_record_id":"a","active_generation":"g","layout_version":1,"stores":{{"state":{{"mode":"sdk-values-v1","key_id":"{}"}}}}}}"#,
                "a".repeat(31)
            ),
        ];
        for case in cases {
            assert_eq!(parse(&case), Err(Refuse::InvalidField), "{case}");
        }
        assert!(parse(&valid_text()).is_ok());
    }

    #[test]
    fn refusals_leave_the_fixture_bytes_alone() {
        let root = temp_root();
        fs::create_dir_all(&root).unwrap();
        let marker_path = root.join(MARKER_FILE);
        let database = root.join("matrix-sdk-state.sqlite3");
        let wal = root.join("matrix-sdk-state.sqlite3-wal");
        let marker_bytes = valid_text().into_bytes();
        fs::write(&marker_path, &marker_bytes).unwrap();
        fs::write(&database, b"database bytes").unwrap();
        fs::write(&wal, b"wal bytes").unwrap();
        let paths = [&marker_path, &database, &wal];
        let before: Vec<Vec<u8>> = paths.iter().map(|path| fs::read(path).unwrap()).collect();

        let bad = parse_marker(b"{").unwrap_err();
        let valid = parse_marker(&marker_bytes).unwrap();
        for kind in StoreKind::ALL {
            for key in all_keys() {
                for disk in all_disks() {
                    let _ = plan_open(MarkerState::Refuse(bad), kind, &key, disk);
                    let _ = plan_open(MarkerState::Present(&valid), kind, &key, disk);
                    let _ = plan_open(MarkerState::Absent, kind, &key, disk);
                }
            }
        }
        let after: Vec<Vec<u8>> = paths.iter().map(|path| fs::read(path).unwrap()).collect();
        assert_eq!(before, after);
        fs::remove_dir_all(&root).unwrap();
    }

    fn temp_root() -> PathBuf {
        let nanos = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .expect("clock after the epoch")
            .as_nanos();
        std::env::temp_dir().join(format!(
            "lightning-storecrypt-{}-{nanos}",
            std::process::id()
        ))
    }
}
