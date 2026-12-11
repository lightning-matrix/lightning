//! Bounded, credential-free helper process for collaborative documents (D19).
//!
//! Untrusted Automerge decoding runs only in `lightning-doc-worker`. The
//! parent side here owns framing, deadlines, generation checks and replay of
//! SDK-owned accepted changes; it never decodes a CRDT payload itself.

use std::{
    ffi::{OsStr, OsString},
    fmt,
    io::{BufReader, BufWriter, ErrorKind, Read, Write},
    path::PathBuf,
    process::{Child, Command, Stdio},
    str::FromStr,
    sync::{
        atomic::{AtomicU64, Ordering},
        mpsc::{self, Receiver, RecvTimeoutError, SyncSender},
        Arc,
    },
    thread::{self, JoinHandle},
    time::{Duration, Instant},
};

use automerge::{ActorId, ChangeHash};
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};

use crate::document::engine::{ConflictTombstone, DocumentEngine, IngestOutcome, RejectReason};

pub const PROTOCOL_VERSION: u32 = 1;
pub const MAX_HEADER_BYTES: usize = 16 * 1024;
pub const MAX_PAYLOAD_BYTES: usize = 64 * 1024;
/// A local splice must leave room for the change envelope beside its text.
const MAX_SPLICE_INSERT: usize = 32 * 1024;
const MAX_BATCH_CHANGES: usize = 8;
const MAX_BATCH_BYTES: usize = 32 * 1024;
const MAX_EVENT_CHANGE_BYTES: usize = 32 * 1024;
const MAX_HEADS: usize = 256;
const MAX_PENDING_CHANGES: usize = 256;
const REPLAY_DEADLINE: Duration = Duration::from_secs(30);
const REPLAY_MAX_CHANGES: usize = 20_000;
const REPLAY_MAX_BYTES: usize = 4 * 1024 * 1024;

#[cfg(target_os = "linux")]
const PROCESS_ADDRESS_SPACE_LIMIT_BYTES: u64 = 256 * 1024 * 1024;
#[cfg(target_os = "linux")]
const PROCESS_CPU_LIMIT_SECONDS: u64 = 30;

/// Applied in the child before exec, so no frame can reach an unconstrained
/// helper.
#[cfg(target_os = "linux")]
fn apply_process_limits(command: &mut Command) {
    use std::io;
    use std::os::unix::process::CommandExt;

    #[cfg(target_pointer_width = "64")]
    type Rlim = u64;
    #[cfg(target_pointer_width = "32")]
    type Rlim = u32;

    #[repr(C)]
    struct RLimit {
        cur: Rlim,
        max: Rlim,
    }

    const RLIMIT_CPU: i32 = 0;
    const RLIMIT_AS: i32 = 9;

    extern "C" {
        fn setrlimit(resource: i32, limit: *const RLimit) -> i32;
    }

    // SAFETY: pre_exec runs post-fork; setrlimit is async-signal-safe and the
    // closure captures no pointers.
    unsafe {
        command.pre_exec(|| unsafe {
            let address = RLimit {
                cur: PROCESS_ADDRESS_SPACE_LIMIT_BYTES as Rlim,
                max: PROCESS_ADDRESS_SPACE_LIMIT_BYTES as Rlim,
            };
            if setrlimit(RLIMIT_AS, &address) != 0 {
                return Err(io::Error::last_os_error());
            }
            let cpu = RLimit {
                cur: PROCESS_CPU_LIMIT_SECONDS as Rlim,
                max: PROCESS_CPU_LIMIT_SECONDS as Rlim,
            };
            if setrlimit(RLIMIT_CPU, &cpu) != 0 {
                return Err(io::Error::last_os_error());
            }
            Ok(())
        });
    }
}

#[cfg(not(target_os = "linux"))]
fn apply_process_limits(_command: &mut Command) {}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ApplyOutcome {
    Applied,
    Duplicate,
    Unresolved,
    Conflicted,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ApplyResult {
    pub outcome: ApplyOutcome,
    pub text: String,
    pub conflict: Option<ConflictTombstone>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DocumentState {
    Open,
    Conflicted,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HeadsView {
    pub state: DocumentState,
    pub heads: Vec<ChangeHash>,
    pub pending_changes: usize,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum WorkerError {
    Io,
    Truncated,
    HeaderTooLarge,
    PayloadTooLarge,
    BadHeader,
    WrongProtocol,
    UnknownOpcode,
    NotStarted,
    AlreadyStarted,
    AlreadyOpen,
    NoDocument,
    Closed,
    WrongGeneration,
    StaleRequest,
    DuplicateRequest,
    InvalidUtf8,
    SpawnFailed,
    HelperExited,
    HelperTimeout,
    MalformedReply,
    StaleReply,
    RepeatedPayload,
    ReplayLimit,
    ReplayIncomplete,
    Rejected(RejectReason),
}

impl WorkerError {
    /// Fixed wire category; never carries payload text or user content.
    pub fn category(self) -> &'static str {
        match self {
            Self::Io => "io",
            Self::Truncated => "truncated",
            Self::HeaderTooLarge => "header_too_large",
            Self::PayloadTooLarge => "payload_too_large",
            Self::BadHeader => "bad_header",
            Self::WrongProtocol => "wrong_protocol",
            Self::UnknownOpcode => "unknown_opcode",
            Self::NotStarted => "not_started",
            Self::AlreadyStarted => "already_started",
            Self::AlreadyOpen => "already_open",
            Self::NoDocument => "no_document",
            Self::Closed => "closed",
            Self::WrongGeneration => "wrong_generation",
            Self::StaleRequest => "stale_request",
            Self::DuplicateRequest => "duplicate_request",
            Self::InvalidUtf8 => "invalid_utf8",
            Self::SpawnFailed => "spawn_failed",
            Self::HelperExited => "helper_exited",
            Self::HelperTimeout => "helper_timeout",
            Self::MalformedReply => "malformed_reply",
            Self::StaleReply => "stale_reply",
            Self::RepeatedPayload => "repeated_payload",
            Self::ReplayLimit => "replay_limit",
            Self::ReplayIncomplete => "replay_incomplete",
            Self::Rejected(reason) => reject_category(reason),
        }
    }

    fn from_category(category: &str) -> Option<Self> {
        let error = match category {
            "io" => Self::Io,
            "truncated" => Self::Truncated,
            "header_too_large" => Self::HeaderTooLarge,
            "payload_too_large" => Self::PayloadTooLarge,
            "bad_header" => Self::BadHeader,
            "wrong_protocol" => Self::WrongProtocol,
            "unknown_opcode" => Self::UnknownOpcode,
            "not_started" => Self::NotStarted,
            "already_started" => Self::AlreadyStarted,
            "already_open" => Self::AlreadyOpen,
            "no_document" => Self::NoDocument,
            "closed" => Self::Closed,
            "wrong_generation" => Self::WrongGeneration,
            "stale_request" => Self::StaleRequest,
            "duplicate_request" => Self::DuplicateRequest,
            "invalid_utf8" => Self::InvalidUtf8,
            "spawn_failed" => Self::SpawnFailed,
            "helper_exited" => Self::HelperExited,
            "helper_timeout" => Self::HelperTimeout,
            "malformed_reply" => Self::MalformedReply,
            "stale_reply" => Self::StaleReply,
            "repeated_payload" => Self::RepeatedPayload,
            "replay_limit" => Self::ReplayLimit,
            "replay_incomplete" => Self::ReplayIncomplete,
            other => Self::Rejected(reject_from_category(other)?),
        };
        Some(error)
    }

    fn is_payload_rejection(self) -> bool {
        matches!(self, Self::Rejected(_) | Self::InvalidUtf8)
    }
}

fn reject_category(reason: RejectReason) -> &'static str {
    match reason {
        RejectReason::Malformed => "malformed",
        RejectReason::ActorMismatch => "actor_mismatch",
        RejectReason::WrongRoot => "wrong_root",
        RejectReason::NotTextOnly => "not_text_only",
        RejectReason::SequenceOutOfOrder => "sequence_out_of_order",
        RejectReason::InvalidIndex => "invalid_index",
        RejectReason::SurrogateSplit => "surrogate_split",
        RejectReason::LimitExceeded(limit) => match limit {
            crate::document::engine::LimitKind::RenderedText => "limit_rendered_text",
            crate::document::engine::LimitKind::ChangeBytes => "limit_change_bytes",
            crate::document::engine::LimitKind::Changes => "limit_changes",
            crate::document::engine::LimitKind::Actors => "limit_actors",
            crate::document::engine::LimitKind::Heads => "limit_heads",
            crate::document::engine::LimitKind::UnresolvedChanges => "limit_unresolved_changes",
            crate::document::engine::LimitKind::UnresolvedBytes => "limit_unresolved_bytes",
        },
        RejectReason::Conflicted => "conflicted",
        RejectReason::UnknownHead => "unknown_head",
    }
}

fn reject_from_category(category: &str) -> Option<RejectReason> {
    use crate::document::engine::LimitKind;
    let reason = match category {
        "malformed" => RejectReason::Malformed,
        "actor_mismatch" => RejectReason::ActorMismatch,
        "wrong_root" => RejectReason::WrongRoot,
        "not_text_only" => RejectReason::NotTextOnly,
        "sequence_out_of_order" => RejectReason::SequenceOutOfOrder,
        "invalid_index" => RejectReason::InvalidIndex,
        "surrogate_split" => RejectReason::SurrogateSplit,
        "limit_rendered_text" => RejectReason::LimitExceeded(LimitKind::RenderedText),
        "limit_change_bytes" => RejectReason::LimitExceeded(LimitKind::ChangeBytes),
        "limit_changes" => RejectReason::LimitExceeded(LimitKind::Changes),
        "limit_actors" => RejectReason::LimitExceeded(LimitKind::Actors),
        "limit_heads" => RejectReason::LimitExceeded(LimitKind::Heads),
        "limit_unresolved_changes" => RejectReason::LimitExceeded(LimitKind::UnresolvedChanges),
        "limit_unresolved_bytes" => RejectReason::LimitExceeded(LimitKind::UnresolvedBytes),
        "conflicted" => RejectReason::Conflicted,
        "unknown_head" => RejectReason::UnknownHead,
        _ => return None,
    };
    Some(reason)
}

impl fmt::Display for WorkerError {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        formatter.write_str(self.category())
    }
}

impl std::error::Error for WorkerError {}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
struct RequestHeader {
    v: u32,
    id: u64,
    generation: u64,
    op: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    init_actor: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    local_actor: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    change_actor: Option<String>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    change_lengths: Vec<usize>,
    #[serde(default)]
    index: u64,
    #[serde(default)]
    delete: u64,
}

#[derive(Debug, Serialize, Deserialize)]
struct ResponseHeader {
    v: u32,
    id: u64,
    generation: u64,
    kind: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    state: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    outcome: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    hash: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    reason: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    conflict: Option<ConflictHeader>,
}

#[derive(Debug, Serialize, Deserialize)]
struct ConflictHeader {
    actor: String,
    sequence: u64,
    hashes: [String; 2],
}

impl ConflictHeader {
    fn into_tombstone(self) -> Option<ConflictTombstone> {
        let [first, second] = self.hashes;
        let hashes = [ChangeHash::from_str(&first).ok()?, ChangeHash::from_str(&second).ok()?];
        if self.sequence == 0 || hashes[0] >= hashes[1] {
            return None;
        }
        Some(ConflictTombstone {
            actor: ActorId::from_str(&self.actor).ok()?,
            sequence: self.sequence,
            hashes,
        })
    }
}

#[derive(Debug, Serialize, Deserialize)]
struct HeadsBody {
    state: String,
    heads: Vec<String>,
    pending_changes: usize,
}

fn read_exact_or_eof<R: Read + ?Sized>(
    reader: &mut R,
    buf: &mut [u8],
) -> Result<bool, WorkerError> {
    let mut filled = 0;
    while filled < buf.len() {
        match reader.read(&mut buf[filled..]) {
            Ok(0) if filled == 0 => return Ok(false),
            Ok(0) => return Err(WorkerError::Truncated),
            Ok(read) => filled += read,
            Err(error) if error.kind() == ErrorKind::Interrupted => continue,
            Err(_) => return Err(WorkerError::Io),
        }
    }
    Ok(true)
}

/// Read one bounded frame. `Ok(None)` is a clean EOF between frames.
pub fn read_frame<R: Read + ?Sized>(
    reader: &mut R,
) -> Result<Option<(Vec<u8>, Vec<u8>)>, WorkerError> {
    let mut length = [0u8; 4];
    if !read_exact_or_eof(reader, &mut length)? {
        return Ok(None);
    }
    let header_len = u32::from_be_bytes(length) as usize;
    if header_len > MAX_HEADER_BYTES {
        return Err(WorkerError::HeaderTooLarge);
    }
    let mut header = vec![0u8; header_len];
    if !read_exact_or_eof(reader, &mut header)? {
        return Err(WorkerError::Truncated);
    }
    if !read_exact_or_eof(reader, &mut length)? {
        return Err(WorkerError::Truncated);
    }
    let payload_len = u32::from_be_bytes(length) as usize;
    if payload_len > MAX_PAYLOAD_BYTES {
        return Err(WorkerError::PayloadTooLarge);
    }
    let mut payload = vec![0u8; payload_len];
    if !read_exact_or_eof(reader, &mut payload)? {
        return Err(WorkerError::Truncated);
    }
    Ok(Some((header, payload)))
}

pub fn write_frame<W: Write + ?Sized>(
    writer: &mut W,
    header: &[u8],
    payload: &[u8],
) -> Result<(), WorkerError> {
    if header.len() > MAX_HEADER_BYTES {
        return Err(WorkerError::HeaderTooLarge);
    }
    if payload.len() > MAX_PAYLOAD_BYTES {
        return Err(WorkerError::PayloadTooLarge);
    }
    writer
        .write_all(&(header.len() as u32).to_be_bytes())
        .and_then(|_| writer.write_all(header))
        .and_then(|_| writer.write_all(&(payload.len() as u32).to_be_bytes()))
        .and_then(|_| writer.write_all(payload))
        .and_then(|_| writer.flush())
        .map_err(|_| WorkerError::Io)
}

fn encode_frame(header: &[u8], payload: &[u8]) -> Result<Vec<u8>, WorkerError> {
    let mut frame = Vec::with_capacity(8 + header.len() + payload.len());
    write_frame(&mut frame, header, payload)?;
    Ok(frame)
}

fn state_response(
    id: u64,
    generation: u64,
    state: &str,
    outcome: Option<&str>,
    payload: Vec<u8>,
) -> (ResponseHeader, Vec<u8>) {
    (
        ResponseHeader {
            v: PROTOCOL_VERSION,
            id,
            generation,
            kind: "state".into(),
            state: Some(state.into()),
            outcome: outcome.map(str::to_owned),
            hash: None,
            reason: None,
            conflict: None,
        },
        payload,
    )
}

fn patch_response(
    id: u64,
    generation: u64,
    state: &str,
    outcome: &str,
    hash: &str,
    payload: Vec<u8>,
) -> (ResponseHeader, Vec<u8>) {
    (
        ResponseHeader {
            v: PROTOCOL_VERSION,
            id,
            generation,
            kind: "patch".into(),
            state: Some(state.into()),
            outcome: Some(outcome.into()),
            hash: Some(hash.into()),
            reason: None,
            conflict: None,
        },
        payload,
    )
}

fn error_response(id: u64, generation: u64, error: WorkerError) -> (ResponseHeader, Vec<u8>) {
    (
        ResponseHeader {
            v: PROTOCOL_VERSION,
            id,
            generation,
            kind: "error".into(),
            state: None,
            outcome: None,
            hash: None,
            reason: Some(error.category().into()),
            conflict: None,
        },
        Vec::new(),
    )
}

fn encode_response(header: ResponseHeader, payload: Vec<u8>) -> (Vec<u8>, Vec<u8>) {
    let header = serde_json::to_vec(&header).unwrap_or_else(|_| b"{}".to_vec());
    (header, payload)
}

fn actor_from(value: &Option<String>) -> Result<ActorId, WorkerError> {
    let text = value.as_deref().ok_or(WorkerError::BadHeader)?;
    ActorId::from_str(text).map_err(|_| WorkerError::BadHeader)
}

fn hashes_from(values: &[String]) -> Result<Vec<ChangeHash>, WorkerError> {
    if values.len() > MAX_HEADS {
        return Err(WorkerError::BadHeader);
    }
    let mut hashes = Vec::with_capacity(values.len());
    for value in values {
        hashes.push(ChangeHash::from_str(value).map_err(|_| WorkerError::BadHeader)?);
    }
    Ok(hashes)
}

struct EngineHost {
    generation: Option<u64>,
    started: bool,
    engine: Option<DocumentEngine>,
    last_id: Option<u64>,
    closed: bool,
}

impl EngineHost {
    fn new() -> Self {
        Self {
            generation: None,
            started: false,
            engine: None,
            last_id: None,
            closed: false,
        }
    }

    fn handle_frame(&mut self, header: &[u8], payload: &[u8]) -> (Vec<u8>, Vec<u8>) {
        let request = match serde_json::from_slice::<RequestHeader>(header) {
            Ok(request) => request,
            Err(_) => {
                let response =
                    error_response(0, self.generation.unwrap_or(0), WorkerError::BadHeader);
                return encode_response(response.0, response.1);
            }
        };
        let (response, body) = self.handle(request, payload);
        encode_response(response, body)
    }

    fn handle(&mut self, request: RequestHeader, payload: &[u8]) -> (ResponseHeader, Vec<u8>) {
        let id = request.id;
        let generation = request.generation;
        if request.v != PROTOCOL_VERSION {
            return error_response(id, generation, WorkerError::WrongProtocol);
        }
        if !self.started {
            if request.op != "start" {
                return error_response(id, generation, WorkerError::NotStarted);
            }
            if id != 0 || !payload.is_empty() {
                return error_response(id, generation, WorkerError::BadHeader);
            }
            self.started = true;
            self.generation = Some(generation);
            self.last_id = Some(id);
            return state_response(id, generation, "started", None, Vec::new());
        }
        if request.op == "start" {
            return error_response(id, generation, WorkerError::AlreadyStarted);
        }
        if self.generation != Some(generation) {
            return error_response(id, generation, WorkerError::WrongGeneration);
        }
        if self.closed {
            return error_response(id, generation, WorkerError::Closed);
        }
        match self.last_id {
            Some(last) if id == last => {
                return error_response(id, generation, WorkerError::DuplicateRequest)
            }
            Some(last) if id < last => {
                return error_response(id, generation, WorkerError::StaleRequest)
            }
            _ => {}
        }
        self.last_id = Some(id);
        match request.op.as_str() {
            "open_init" => self.handle_open(&request, payload),
            "apply_change" | "apply_changes" => self.handle_apply(&request, payload),
            "splice_utf16" => self.handle_splice(&request, payload),
            "view_heads" if payload.is_empty() => self.handle_heads(&request),
            "restore_text" => self.handle_restore(&request, payload),
            "close" if payload.is_empty() => self.handle_close(&request),
            "view_heads" | "close" => error_response(id, generation, WorkerError::BadHeader),
            _ => error_response(id, generation, WorkerError::UnknownOpcode),
        }
    }

    fn handle_open(
        &mut self,
        request: &RequestHeader,
        payload: &[u8],
    ) -> (ResponseHeader, Vec<u8>) {
        if self.engine.is_some() {
            return error_response(request.id, request.generation, WorkerError::AlreadyOpen);
        }
        let init_actor = match actor_from(&request.init_actor) {
            Ok(actor) => actor,
            Err(error) => return error_response(request.id, request.generation, error),
        };
        let local_actor = match actor_from(&request.local_actor) {
            Ok(actor) => actor,
            Err(error) => return error_response(request.id, request.generation, error),
        };
        match DocumentEngine::open(payload, &init_actor, local_actor) {
            Ok(engine) => {
                self.engine = Some(engine);
                state_response(
                    request.id,
                    request.generation,
                    "open",
                    Some("opened"),
                    Vec::new(),
                )
            }
            Err(reason) => error_response(
                request.id,
                request.generation,
                WorkerError::Rejected(reason),
            ),
        }
    }

    fn handle_apply(
        &mut self,
        request: &RequestHeader,
        payload: &[u8],
    ) -> (ResponseHeader, Vec<u8>) {
        let Some(engine) = self.engine.as_mut() else {
            return error_response(request.id, request.generation, WorkerError::NoDocument);
        };
        let actor = match actor_from(&request.change_actor) {
            Ok(actor) => actor,
            Err(error) => return error_response(request.id, request.generation, error),
        };
        let outcome = if request.op == "apply_change" {
            engine.ingest(payload, &actor)
        } else {
            if request.change_lengths.is_empty() || request.change_lengths.len() > MAX_BATCH_CHANGES
                || payload.len() > MAX_BATCH_BYTES
            {
                return error_response(request.id, request.generation, WorkerError::BadHeader);
            }
            let mut remaining = payload;
            let mut changes = Vec::with_capacity(request.change_lengths.len());
            for &length in &request.change_lengths {
                let Some((change, rest)) = remaining.split_at_checked(length) else {
                    return error_response(request.id, request.generation, WorkerError::BadHeader);
                };
                changes.push(change);
                remaining = rest;
            }
            if !remaining.is_empty() {
                return error_response(request.id, request.generation, WorkerError::BadHeader);
            }
            engine.ingest_batch(changes, &actor)
        };
        match outcome {
            IngestOutcome::Applied { .. } => Self::text_state(request, engine, "applied"),
            IngestOutcome::Duplicate => Self::text_state(request, engine, "duplicate"),
            IngestOutcome::Unresolved { .. } => Self::text_state(request, engine, "unresolved"),
            IngestOutcome::Conflicted => {
                let mut reply = state_response(
                    request.id,
                    request.generation,
                    "conflicted",
                    Some("conflicted"),
                    Vec::new(),
                );
                let cause = engine.conflict().expect("conflict records its cause");
                reply.0.conflict = Some(ConflictHeader {
                    actor: cause.actor.to_hex_string(),
                    sequence: cause.sequence,
                    hashes: cause.hashes.map(|hash| hash.to_string()),
                });
                reply
            }
            IngestOutcome::Rejected(reason) => error_response(
                request.id,
                request.generation,
                WorkerError::Rejected(reason),
            ),
        }
    }

    fn text_state(
        request: &RequestHeader,
        engine: &DocumentEngine,
        outcome: &str,
    ) -> (ResponseHeader, Vec<u8>) {
        match engine.current_text() {
            Ok(text) => state_response(
                request.id,
                request.generation,
                "open",
                Some(outcome),
                text.into_bytes(),
            ),
            Err(reason) => error_response(
                request.id,
                request.generation,
                WorkerError::Rejected(reason),
            ),
        }
    }

    fn handle_splice(
        &mut self,
        request: &RequestHeader,
        payload: &[u8],
    ) -> (ResponseHeader, Vec<u8>) {
        let Some(engine) = self.engine.as_mut() else {
            return error_response(request.id, request.generation, WorkerError::NoDocument);
        };
        if payload.len() > MAX_SPLICE_INSERT {
            return error_response(
                request.id,
                request.generation,
                WorkerError::Rejected(RejectReason::LimitExceeded(
                    crate::document::engine::LimitKind::ChangeBytes,
                )),
            );
        }
        let Ok(insert) = std::str::from_utf8(payload) else {
            return error_response(request.id, request.generation, WorkerError::InvalidUtf8);
        };
        let Ok(index) = usize::try_from(request.index) else {
            return error_response(
                request.id,
                request.generation,
                WorkerError::Rejected(RejectReason::InvalidIndex),
            );
        };
        let Ok(delete) = usize::try_from(request.delete) else {
            return error_response(
                request.id,
                request.generation,
                WorkerError::Rejected(RejectReason::InvalidIndex),
            );
        };
        match engine.splice_utf16_with_change_limit(index, delete, insert, MAX_EVENT_CHANGE_BYTES) {
            Ok(Some(change)) => patch_response(
                request.id,
                request.generation,
                "open",
                "applied",
                &change.hash.to_string(),
                change.bytes,
            ),
            Ok(None) => state_response(
                request.id,
                request.generation,
                "open",
                Some("noop"),
                Vec::new(),
            ),
            Err(reason) => error_response(
                request.id,
                request.generation,
                WorkerError::Rejected(reason),
            ),
        }
    }

    fn handle_heads(&mut self, request: &RequestHeader) -> (ResponseHeader, Vec<u8>) {
        let Some(engine) = self.engine.as_ref() else {
            return error_response(request.id, request.generation, WorkerError::NoDocument);
        };
        let (state, heads) = if engine.state() == crate::document::engine::EngineState::Conflicted {
            ("conflicted", Vec::new())
        } else {
            match engine.heads() {
                Ok(heads) => ("open", heads),
                Err(reason) => {
                    return error_response(
                        request.id,
                        request.generation,
                        WorkerError::Rejected(reason),
                    )
                }
            }
        };
        let body = HeadsBody {
            state: state.into(),
            heads: heads.iter().map(|hash| hash.to_string()).collect(),
            pending_changes: engine.pending_changes(),
        };
        let payload = match serde_json::to_vec(&body) {
            Ok(payload) if payload.len() <= MAX_PAYLOAD_BYTES => payload,
            _ => {
                return error_response(request.id, request.generation, WorkerError::PayloadTooLarge)
            }
        };
        state_response(
            request.id,
            request.generation,
            state,
            Some("heads"),
            payload,
        )
    }

    fn handle_restore(
        &mut self,
        request: &RequestHeader,
        payload: &[u8],
    ) -> (ResponseHeader, Vec<u8>) {
        let Some(engine) = self.engine.as_ref() else {
            return error_response(request.id, request.generation, WorkerError::NoDocument);
        };
        let Ok(values) = serde_json::from_slice::<Vec<String>>(payload) else {
            return error_response(request.id, request.generation, WorkerError::BadHeader);
        };
        let heads = match hashes_from(&values) {
            Ok(heads) => heads,
            Err(error) => return error_response(request.id, request.generation, error),
        };
        match engine.text_at(&heads) {
            Ok(text) => state_response(
                request.id,
                request.generation,
                "open",
                Some("restored"),
                text.into_bytes(),
            ),
            Err(reason) => error_response(
                request.id,
                request.generation,
                WorkerError::Rejected(reason),
            ),
        }
    }

    fn handle_close(&mut self, request: &RequestHeader) -> (ResponseHeader, Vec<u8>) {
        self.engine = None;
        self.closed = true;
        state_response(
            request.id,
            request.generation,
            "closed",
            Some("closed"),
            Vec::new(),
        )
    }
}

/// Serve the helper protocol. The first frame must be `start`; no document
/// payload is parsed before it.
pub fn serve<R: Read, W: Write>(mut input: R, mut output: W) -> Result<(), WorkerError> {
    let mut host = EngineHost::new();
    loop {
        let (header, payload) = match read_frame(&mut input)? {
            Some(frame) => frame,
            None => return Ok(()),
        };
        let (header, payload) = host.handle_frame(&header, &payload);
        write_frame(&mut output, &header, &payload)?;
        if host.closed {
            return Ok(());
        }
    }
}

trait Transport: Send {
    fn exchange(
        &mut self,
        header: &[u8],
        payload: &[u8],
        deadline: Duration,
    ) -> Result<(Vec<u8>, Vec<u8>), WorkerError>;
    fn terminate(&mut self);
    fn restart(&mut self);
    fn stderr_bytes(&self) -> u64;
    fn spawn_count(&self) -> u32;
}

type AuthorizeChild = Box<dyn FnMut(&Child) -> Result<(), WorkerError> + Send>;

struct ProcessTransport {
    program: PathBuf,
    args: Vec<OsString>,
    authorize: Option<AuthorizeChild>,
    child: Option<Child>,
    requests: Option<SyncSender<Vec<u8>>>,
    replies: Option<Receiver<Result<(Vec<u8>, Vec<u8>), WorkerError>>>,
    writer: Option<JoinHandle<()>>,
    reader: Option<JoinHandle<()>>,
    stderr: Option<JoinHandle<()>>,
    stderr_bytes: Arc<AtomicU64>,
    spawns: u32,
}

impl ProcessTransport {
    fn new(program: PathBuf, args: Vec<OsString>) -> Self {
        Self {
            program,
            args,
            authorize: None,
            child: None,
            requests: None,
            replies: None,
            writer: None,
            reader: None,
            stderr: None,
            stderr_bytes: Arc::new(AtomicU64::new(0)),
            spawns: 0,
        }
    }

    fn spawn(&mut self) -> Result<(), WorkerError> {
        self.terminate();
        if self.authorize.is_some() && !self.program.is_absolute() {
            return Err(WorkerError::SpawnFailed);
        }
        let mut command = Command::new(&self.program);
        command
            .args(&self.args)
            .env_clear()
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());
        apply_process_limits(&mut command);
        let mut child = command.spawn().map_err(|_| WorkerError::SpawnFailed)?;
        if let Some(authorize) = self.authorize.as_mut() {
            if let Err(error) = authorize(&child) {
                let _ = child.kill();
                let _ = child.wait();
                return Err(error);
            }
        }
        let Some(stdin) = child.stdin.take() else {
            let _ = child.kill();
            let _ = child.wait();
            return Err(WorkerError::SpawnFailed);
        };
        let Some(stdout) = child.stdout.take() else {
            let _ = child.kill();
            let _ = child.wait();
            return Err(WorkerError::SpawnFailed);
        };
        let Some(stderr) = child.stderr.take() else {
            let _ = child.kill();
            let _ = child.wait();
            return Err(WorkerError::SpawnFailed);
        };
        let (request_tx, request_rx) = mpsc::sync_channel::<Vec<u8>>(1);
        let (reply_tx, reply_rx) = mpsc::sync_channel::<Result<(Vec<u8>, Vec<u8>), WorkerError>>(1);
        let writer_reply = reply_tx.clone();
        let writer = thread::spawn(move || {
            let mut output = BufWriter::new(stdin);
            for frame in request_rx {
                let written = output.write_all(&frame).and_then(|_| output.flush());
                if written.is_err() {
                    let _ = writer_reply.send(Err(WorkerError::HelperExited));
                    return;
                }
            }
        });
        let reader_reply = reply_tx.clone();
        let reader = thread::spawn(move || {
            let mut input = BufReader::new(stdout);
            loop {
                match read_frame(&mut input) {
                    Ok(Some((header, payload))) => {
                        if reader_reply.send(Ok((header, payload))).is_err() {
                            return;
                        }
                    }
                    Ok(None) => {
                        let _ = reader_reply.send(Err(WorkerError::HelperExited));
                        return;
                    }
                    Err(error) => {
                        let _ = reader_reply.send(Err(error));
                        return;
                    }
                }
            }
        });
        let counter = Arc::clone(&self.stderr_bytes);
        let stderr_reader = thread::spawn(move || {
            let mut input = BufReader::new(stderr);
            let mut buffer = [0u8; 4096];
            loop {
                match input.read(&mut buffer) {
                    Ok(0) => return,
                    Ok(read) => {
                        counter.fetch_add(read as u64, Ordering::Relaxed);
                    }
                    Err(error) if error.kind() == ErrorKind::Interrupted => continue,
                    Err(_) => return,
                }
            }
        });
        self.child = Some(child);
        self.requests = Some(request_tx);
        self.replies = Some(reply_rx);
        self.writer = Some(writer);
        self.reader = Some(reader);
        self.stderr = Some(stderr_reader);
        self.spawns = self.spawns.saturating_add(1);
        Ok(())
    }
}

impl Transport for ProcessTransport {
    fn exchange(
        &mut self,
        header: &[u8],
        payload: &[u8],
        deadline: Duration,
    ) -> Result<(Vec<u8>, Vec<u8>), WorkerError> {
        let frame = encode_frame(header, payload)?;
        if self.child.is_none() {
            self.spawn()?;
        }
        let request = self.requests.as_ref().ok_or(WorkerError::HelperExited)?;
        if request.try_send(frame).is_err() {
            self.terminate();
            return Err(WorkerError::HelperExited);
        }
        let response = match self.replies.as_ref() {
            Some(replies) => replies.recv_timeout(deadline),
            None => Err(RecvTimeoutError::Disconnected),
        };
        match response {
            Ok(Ok(frame)) => Ok(frame),
            Ok(Err(error)) => {
                self.terminate();
                Err(error)
            }
            Err(RecvTimeoutError::Timeout) => {
                self.terminate();
                Err(WorkerError::HelperTimeout)
            }
            Err(RecvTimeoutError::Disconnected) => {
                self.terminate();
                Err(WorkerError::HelperExited)
            }
        }
    }

    fn terminate(&mut self) {
        if let Some(child) = self.child.as_mut() {
            let _ = child.kill();
            let _ = child.wait();
        }
        self.child = None;
        self.requests = None;
        self.replies = None;
        if let Some(writer) = self.writer.take() {
            let _ = writer.join();
        }
        if let Some(reader) = self.reader.take() {
            let _ = reader.join();
        }
        if let Some(stderr) = self.stderr.take() {
            let _ = stderr.join();
        }
    }

    fn restart(&mut self) {
        self.terminate();
    }

    fn stderr_bytes(&self) -> u64 {
        self.stderr_bytes.load(Ordering::Relaxed)
    }

    fn spawn_count(&self) -> u32 {
        self.spawns
    }
}

impl Drop for ProcessTransport {
    fn drop(&mut self) {
        self.terminate();
    }
}

pub struct DocumentWorker {
    transport: Box<dyn Transport>,
    generation: u64,
    deadline: Duration,
    next_id: u64,
    started: bool,
    failed: Option<WorkerError>,
    last_failed_payload: Option<[u8; 32]>,
    replay_deadline: Option<Instant>,
}

impl DocumentWorker {
    /// Use from the document coordinator's background thread. Authorization
    /// runs on every child before any protocol bytes can enter its stdin.
    pub fn spawn(
        program: impl AsRef<OsStr>,
        generation: u64,
        authorize: impl FnMut(&Child) -> Result<(), WorkerError> + Send + 'static,
    ) -> Self {
        let mut transport =
            ProcessTransport::new(PathBuf::from(program.as_ref()), Vec::new());
        transport.authorize = Some(Box::new(authorize));
        Self::with_transport(Box::new(transport), generation, Duration::from_secs(2))
    }

    fn with_transport(transport: Box<dyn Transport>, generation: u64, deadline: Duration) -> Self {
        Self {
            transport,
            generation,
            deadline,
            next_id: 1,
            started: false,
            failed: None,
            last_failed_payload: None,
            replay_deadline: None,
        }
    }

    #[cfg(test)]
    fn set_deadline(&mut self, deadline: Duration) {
        self.deadline = deadline;
    }

    pub fn spawn_count(&self) -> u32 {
        self.transport.spawn_count()
    }

    pub fn stderr_bytes(&self) -> u64 {
        self.transport.stderr_bytes()
    }

    fn fail(&mut self, error: WorkerError) -> WorkerError {
        self.transport.terminate();
        self.started = false;
        self.failed = Some(error);
        error
    }

    fn send(
        &mut self,
        header: &RequestHeader,
        payload: &[u8],
    ) -> Result<(ResponseHeader, Vec<u8>), WorkerError> {
        if let Some(error) = self.failed {
            return Err(error);
        }
        let header_bytes = match serde_json::to_vec(header) {
            Ok(bytes) => bytes,
            Err(_) => return Err(self.fail(WorkerError::BadHeader)),
        };
        let deadline = self.replay_deadline.map_or(self.deadline, |end| {
            self.deadline.min(end.saturating_duration_since(Instant::now()))
        });
        if deadline.is_zero() {
            return Err(self.fail(WorkerError::HelperTimeout));
        }
        let (reply_bytes, reply_payload) =
            match self.transport.exchange(&header_bytes, payload, deadline) {
                Ok(frame) => frame,
                Err(error) => {
                    return Err(self.fail(error));
                }
            };
        if reply_bytes.len() > MAX_HEADER_BYTES || reply_payload.len() > MAX_PAYLOAD_BYTES {
            return Err(self.fail(WorkerError::MalformedReply));
        }
        let reply: ResponseHeader = match serde_json::from_slice(&reply_bytes) {
            Ok(reply) => reply,
            Err(_) => return Err(self.fail(WorkerError::MalformedReply)),
        };
        if reply.v != PROTOCOL_VERSION {
            return Err(self.fail(WorkerError::WrongProtocol));
        }
        if reply.id != header.id {
            return Err(self.fail(WorkerError::StaleReply));
        }
        if reply.generation != header.generation {
            return Err(self.fail(WorkerError::WrongGeneration));
        }
        if reply.kind == "error" {
            if !reply_payload.is_empty() {
                return Err(self.fail(WorkerError::MalformedReply));
            }
            let error = reply
                .reason
                .as_deref()
                .and_then(WorkerError::from_category)
                .unwrap_or(WorkerError::MalformedReply);
            if error.is_payload_rejection() {
                return Err(error);
            }
            return Err(self.fail(error));
        }
        if reply.kind != "state" && reply.kind != "patch" {
            return Err(self.fail(WorkerError::MalformedReply));
        }
        Ok((reply, reply_payload))
    }

    fn ensure_started(&mut self) -> Result<(), WorkerError> {
        if self.started {
            return Ok(());
        }
        let header = RequestHeader {
            v: PROTOCOL_VERSION,
            id: 0,
            generation: self.generation,
            op: "start".into(),
            ..RequestHeader::default()
        };
        let (reply, payload) = match self.send(&header, &[]) {
            Ok(reply) => reply,
            Err(error) if error.is_payload_rejection() => {
                return Err(self.fail(WorkerError::MalformedReply));
            }
            Err(error) => return Err(error),
        };
        if reply.kind != "state"
            || reply.state.as_deref() != Some("started")
            || reply.outcome.is_some()
            || !payload.is_empty()
        {
            return Err(self.fail(WorkerError::MalformedReply));
        }
        self.started = true;
        Ok(())
    }

    fn next_request(&mut self, op: &str) -> RequestHeader {
        let id = self.next_id;
        self.next_id = self.next_id.saturating_add(1);
        RequestHeader {
            v: PROTOCOL_VERSION,
            id,
            generation: self.generation,
            op: op.into(),
            ..RequestHeader::default()
        }
    }

    fn record_failed_payload(&mut self, was_failed: bool, payload: &[u8]) {
        if !was_failed && self.failed.is_some() {
            self.last_failed_payload = Some(Sha256::digest(payload).into());
        }
    }

    pub fn open_init(
        &mut self,
        init: &[u8],
        init_actor: &ActorId,
        local_actor: &ActorId,
    ) -> Result<(), WorkerError> {
        if init.len() > MAX_PAYLOAD_BYTES {
            return Err(WorkerError::PayloadTooLarge);
        }
        let was_failed = self.failed.is_some();
        let result = self.open_init_inner(init, init_actor, local_actor);
        self.record_failed_payload(was_failed, init);
        result
    }

    fn open_init_inner(
        &mut self,
        init: &[u8],
        init_actor: &ActorId,
        local_actor: &ActorId,
    ) -> Result<(), WorkerError> {
        self.ensure_started()?;
        let mut header = self.next_request("open_init");
        header.init_actor = Some(init_actor.to_hex_string());
        header.local_actor = Some(local_actor.to_hex_string());
        let (reply, payload) = self.send(&header, init)?;
        if reply.kind != "state" || reply.state.as_deref() != Some("open")
            || reply.outcome.as_deref() != Some("opened") || !payload.is_empty()
        {
            return Err(self.fail(WorkerError::MalformedReply));
        }
        Ok(())
    }

    pub fn apply_change(
        &mut self,
        change: &[u8],
        authenticated_actor: &ActorId,
    ) -> Result<ApplyResult, WorkerError> {
        if change.len() > MAX_PAYLOAD_BYTES {
            return Err(WorkerError::PayloadTooLarge);
        }
        let was_failed = self.failed.is_some();
        let result = self.apply_change_inner(change, authenticated_actor, Vec::new());
        self.record_failed_payload(was_failed, change);
        result
    }

    pub fn apply_changes(
        &mut self,
        changes: &[Vec<u8>],
        authenticated_actor: &ActorId,
    ) -> Result<ApplyResult, WorkerError> {
        if changes.is_empty() || changes.len() > MAX_BATCH_CHANGES {
            return Err(WorkerError::Rejected(RejectReason::Malformed));
        }
        let lengths: Vec<_> = changes.iter().map(Vec::len).collect();
        let mut payload = Vec::new();
        for change in changes {
            if change.len() > MAX_BATCH_BYTES - payload.len() {
                return Err(WorkerError::PayloadTooLarge);
            }
            payload.extend_from_slice(change);
        }
        let was_failed = self.failed.is_some();
        let result = self.apply_change_inner(&payload, authenticated_actor, lengths);
        self.record_failed_payload(was_failed, &payload);
        result
    }

    fn apply_change_inner(
        &mut self,
        change: &[u8],
        authenticated_actor: &ActorId,
        lengths: Vec<usize>,
    ) -> Result<ApplyResult, WorkerError> {
        self.ensure_started()?;
        let op = if lengths.is_empty() { "apply_change" } else { "apply_changes" };
        let mut header = self.next_request(op);
        header.change_lengths = lengths;
        header.change_actor = Some(authenticated_actor.to_hex_string());
        let (reply, payload) = self.send(&header, change)?;
        let outcome = match (reply.kind.as_str(), reply.state.as_deref(), reply.outcome.as_deref()) {
            ("state", Some("open"), Some("applied")) => ApplyOutcome::Applied,
            ("state", Some("open"), Some("duplicate")) => ApplyOutcome::Duplicate,
            ("state", Some("open"), Some("unresolved")) => ApplyOutcome::Unresolved,
            ("state", Some("conflicted"), Some("conflicted")) if payload.is_empty() => {
                ApplyOutcome::Conflicted
            }
            _ => return Err(self.fail(WorkerError::MalformedReply)),
        };
        let text = match String::from_utf8(payload) {
            Ok(text) => text,
            Err(_) => return Err(self.fail(WorkerError::MalformedReply)),
        };
        let conflict = match (outcome, reply.conflict) {
            (ApplyOutcome::Conflicted, Some(cause)) => {
                let Some(cause) = cause.into_tombstone() else {
                    return Err(self.fail(WorkerError::MalformedReply));
                };
                Some(cause)
            }
            (ApplyOutcome::Conflicted, None) | (_, Some(_)) => {
                return Err(self.fail(WorkerError::MalformedReply));
            }
            (_, None) => None,
        };
        Ok(ApplyResult { outcome, text, conflict })
    }

    pub fn splice_utf16(
        &mut self,
        index: usize,
        delete: usize,
        insert: &str,
    ) -> Result<Option<Vec<u8>>, WorkerError> {
        if insert.len() > MAX_SPLICE_INSERT {
            return Err(WorkerError::Rejected(RejectReason::LimitExceeded(
                crate::document::engine::LimitKind::ChangeBytes,
            )));
        }
        let was_failed = self.failed.is_some();
        let result = self.splice_inner(index, delete, insert);
        self.record_failed_payload(was_failed, insert.as_bytes());
        result
    }

    fn splice_inner(
        &mut self,
        index: usize,
        delete: usize,
        insert: &str,
    ) -> Result<Option<Vec<u8>>, WorkerError> {
        self.ensure_started()?;
        let mut header = self.next_request("splice_utf16");
        header.index = index as u64;
        header.delete = delete as u64;
        let (reply, payload) = self.send(&header, insert.as_bytes())?;
        match (reply.kind.as_str(), reply.state.as_deref(), reply.outcome.as_deref()) {
            ("patch", Some("open"), Some("applied"))
                if !payload.is_empty() && payload.len() <= MAX_EVENT_CHANGE_BYTES
                    && reply.hash.as_deref().is_some_and(|hash| ChangeHash::from_str(hash).is_ok()) =>
            {
                Ok(Some(payload))
            }
            ("state", Some("open"), Some("noop")) if payload.is_empty() => Ok(None),
            _ => Err(self.fail(WorkerError::MalformedReply)),
        }
    }

    pub fn view_heads(&mut self) -> Result<HeadsView, WorkerError> {
        self.ensure_started()?;
        let header = self.next_request("view_heads");
        let (reply, payload) = self.send(&header, &[])?;
        let body: HeadsBody = match serde_json::from_slice(&payload) {
            Ok(body) => body,
            Err(_) => return Err(self.fail(WorkerError::MalformedReply)),
        };
        if reply.kind != "state" || reply.outcome.as_deref() != Some("heads")
            || reply.state.as_deref() != Some(body.state.as_str())
            || body.heads.len() > MAX_HEADS || body.pending_changes > MAX_PENDING_CHANGES
        {
            return Err(self.fail(WorkerError::MalformedReply));
        }
        let state = match body.state.as_str() {
            "open" => DocumentState::Open,
            "conflicted" if body.heads.is_empty() && body.pending_changes == 0 => {
                DocumentState::Conflicted
            }
            _ => return Err(self.fail(WorkerError::MalformedReply)),
        };
        let mut heads = Vec::with_capacity(body.heads.len());
        for head in body.heads {
            match ChangeHash::from_str(&head) {
                Ok(head) => heads.push(head),
                Err(_) => return Err(self.fail(WorkerError::MalformedReply)),
            }
        }
        Ok(HeadsView {
            state,
            heads,
            pending_changes: body.pending_changes,
        })
    }

    pub fn restore_text(&mut self, heads: &[ChangeHash]) -> Result<String, WorkerError> {
        if heads.len() > MAX_HEADS {
            return Err(WorkerError::Rejected(RejectReason::LimitExceeded(
                crate::document::engine::LimitKind::Heads,
            )));
        }
        let values: Vec<_> = heads.iter().map(|hash| hash.to_string()).collect();
        let encoded = serde_json::to_vec(&values).map_err(|_| WorkerError::BadHeader)?;
        self.ensure_started()?;
        let header = self.next_request("restore_text");
        let (reply, payload) = self.send(&header, &encoded)?;
        if reply.kind != "state" || reply.state.as_deref() != Some("open")
            || reply.outcome.as_deref() != Some("restored")
        {
            return Err(self.fail(WorkerError::MalformedReply));
        }
        match String::from_utf8(payload) {
            Ok(text) => Ok(text),
            Err(_) => Err(self.fail(WorkerError::MalformedReply)),
        }
    }

    pub fn close(&mut self) -> Result<(), WorkerError> {
        if self.started && self.failed.is_none() {
            let header = self.next_request("close");
            let (reply, payload) = self.send(&header, &[])?;
            if reply.kind != "state" || reply.state.as_deref() != Some("closed")
                || reply.outcome.as_deref() != Some("closed") || !payload.is_empty()
            {
                return Err(self.fail(WorkerError::MalformedReply));
            }
        }
        self.fail(WorkerError::Closed);
        Ok(())
    }

    /// Rebuild a failed helper only from caller-supplied SDK-owned history.
    pub fn recover(
        &mut self,
        init: &[u8],
        init_actor: &ActorId,
        local_actor: &ActorId,
        changes: &[(ActorId, Vec<u8>)],
    ) -> Result<(), WorkerError> {
        if self.failed == Some(WorkerError::Closed) {
            return Err(WorkerError::Closed);
        }
        if changes.len() >= REPLAY_MAX_CHANGES || init.len() > MAX_PAYLOAD_BYTES {
            return Err(WorkerError::ReplayLimit);
        }
        let mut total = init.len();
        for (_, change) in changes {
            if change.len() > MAX_PAYLOAD_BYTES {
                return Err(WorkerError::ReplayLimit);
            }
            total = total
                .checked_add(change.len())
                .ok_or(WorkerError::ReplayLimit)?;
        }
        if total > REPLAY_MAX_BYTES {
            return Err(WorkerError::ReplayLimit);
        }
        if let Some(failed) = self.last_failed_payload {
            let is_failed = |payload: &[u8]| -> bool {
                let digest: [u8; 32] = Sha256::digest(payload).into();
                digest == failed
            };
            if is_failed(init) || changes.iter().any(|(_, change)| is_failed(change)) {
                return Err(WorkerError::RepeatedPayload);
            }
        }
        self.transport.restart();
        self.started = false;
        self.failed = None;
        self.replay_deadline = Some(Instant::now() + REPLAY_DEADLINE);
        let result = (|| {
            self.open_init(init, init_actor, local_actor)?;
            for (actor, change) in changes {
                if self.apply_change(change, actor)?.outcome == ApplyOutcome::Conflicted {
                    return Ok(());
                }
            }
            if self.view_heads()?.pending_changes != 0 {
                return Err(WorkerError::ReplayIncomplete);
            }
            Ok(())
        })();
        self.replay_deadline = None;
        result.map_err(|error| self.fail(error))
    }
}

impl Drop for DocumentWorker {
    fn drop(&mut self) {
        self.transport.terminate();
    }
}

#[cfg(test)]
pub(crate) fn in_memory(generation: u64) -> DocumentWorker {
    DocumentWorker::with_transport(
        Box::new(MemoryTransport::new()),
        generation,
        Duration::from_millis(200),
    )
}

#[cfg(test)]
struct MemoryTransport {
    host: Option<EngineHost>,
    spawns: u32,
}

#[cfg(test)]
impl MemoryTransport {
    fn new() -> Self {
        Self {
            host: None,
            spawns: 0,
        }
    }
}

#[cfg(test)]
impl Transport for MemoryTransport {
    fn exchange(
        &mut self,
        header: &[u8],
        payload: &[u8],
        _deadline: Duration,
    ) -> Result<(Vec<u8>, Vec<u8>), WorkerError> {
        if self.host.is_none() {
            self.host = Some(EngineHost::new());
            self.spawns = self.spawns.saturating_add(1);
        }
        Ok(self
            .host
            .as_mut()
            .expect("host")
            .handle_frame(header, payload))
    }

    fn terminate(&mut self) {
        self.host = None;
    }

    fn restart(&mut self) {
        self.host = None;
    }

    fn stderr_bytes(&self) -> u64 {
        0
    }

    fn spawn_count(&self) -> u32 {
        self.spawns
    }
}

#[cfg(test)]
mod tests {
    use std::{
        ffi::OsString,
        io::{Cursor, Read},
        path::PathBuf,
        time::Duration,
    };

    use automerge::{transaction::Transactable, AutoCommit, ObjType, ROOT};

    use super::*;
    use crate::document::engine::DocumentEngine;

    struct ChunkedReader {
        data: Vec<u8>,
        position: usize,
        chunk: usize,
    }

    impl Read for ChunkedReader {
        fn read(&mut self, buffer: &mut [u8]) -> std::io::Result<usize> {
            if self.position == self.data.len() {
                return Ok(0);
            }
            let length = buffer
                .len()
                .min(self.chunk)
                .min(self.data.len() - self.position);
            buffer[..length].copy_from_slice(&self.data[self.position..self.position + length]);
            self.position += length;
            Ok(length)
        }
    }

    fn actor(hex: &str) -> ActorId {
        ActorId::from_str(hex).expect("hex actor")
    }

    fn init_bytes(creator: &ActorId) -> Vec<u8> {
        let mut document = AutoCommit::new().with_actor(creator.clone());
        document.put_object(ROOT, "text", ObjType::Text).unwrap();
        let hash = document.commit().expect("init change");
        document
            .get_change_by_hash(&hash)
            .expect("init bytes")
            .raw_bytes()
            .to_vec()
    }

    fn start_header(generation: u64) -> RequestHeader {
        RequestHeader {
            v: PROTOCOL_VERSION,
            id: 0,
            generation,
            op: "start".into(),
            ..RequestHeader::default()
        }
    }

    fn open_header(id: u64, generation: u64, creator: &ActorId) -> RequestHeader {
        RequestHeader {
            v: PROTOCOL_VERSION,
            id,
            generation,
            op: "open_init".into(),
            init_actor: Some(creator.to_hex_string()),
            local_actor: Some(creator.to_hex_string()),
            ..RequestHeader::default()
        }
    }

    fn response(bytes: &[u8]) -> ResponseHeader {
        serde_json::from_slice(bytes).expect("response header")
    }

    fn encoded_frame(header: &[u8], payload: &[u8]) -> Vec<u8> {
        encode_frame(header, payload).expect("frame")
    }

    fn worker(transport: Box<dyn Transport>, generation: u64) -> DocumentWorker {
        DocumentWorker::with_transport(transport, generation, Duration::from_millis(200))
    }

    #[test]
    fn doc_worker_split_frames_read_when_complete() {
        let header = br#"{"v":1}"#;
        let payload = b"payload";
        let frame = encoded_frame(header, payload);
        let mut reader = ChunkedReader {
            data: frame,
            position: 0,
            chunk: 1,
        };
        let read = read_frame(&mut reader).expect("frame").expect("some");
        assert_eq!(read.0, header);
        assert_eq!(read.1, payload);
        assert!(read_frame(&mut reader).expect("clean eof").is_none());
    }

    #[test]
    fn doc_worker_eof_mid_frame_is_truncated() {
        let frame = encoded_frame(br#"{"v":1}"#, b"payload");
        let mut truncated = frame.clone();
        truncated.pop();
        let mut reader = Cursor::new(truncated);
        assert_eq!(read_frame(&mut reader), Err(WorkerError::Truncated));

        let mut header_only = Cursor::new(frame[..6].to_vec());
        assert_eq!(read_frame(&mut header_only), Err(WorkerError::Truncated));
    }

    #[test]
    fn doc_worker_oversized_lengths_rejected_before_body() {
        let mut header = Cursor::new((MAX_HEADER_BYTES as u32 + 1).to_be_bytes().to_vec());
        assert_eq!(read_frame(&mut header), Err(WorkerError::HeaderTooLarge));

        let mut payload = Vec::new();
        payload.extend_from_slice(&2u32.to_be_bytes());
        payload.extend_from_slice(b"{}");
        payload.extend_from_slice(&(MAX_PAYLOAD_BYTES as u32 + 1).to_be_bytes());
        assert_eq!(
            read_frame(&mut Cursor::new(payload)),
            Err(WorkerError::PayloadTooLarge)
        );

        assert_eq!(write_frame(&mut Vec::new(), &[0; 1], &[0; 1]), Ok(()));
        assert_eq!(
            write_frame(&mut Vec::new(), &vec![0; MAX_HEADER_BYTES + 1], &[]),
            Err(WorkerError::HeaderTooLarge)
        );
    }

    #[test]
    fn doc_worker_unknown_opcode_returns_fixed_error() {
        let mut host = EngineHost::new();
        let (header, _) = host.handle_frame(&serde_json::to_vec(&start_header(4)).unwrap(), &[]);
        assert_eq!(response(&header).state.as_deref(), Some("started"));

        let unknown = RequestHeader {
            v: PROTOCOL_VERSION,
            id: 1,
            generation: 4,
            op: "delete_everything".into(),
            ..RequestHeader::default()
        };
        let (header, payload) = host.handle_frame(&serde_json::to_vec(&unknown).unwrap(), &[]);
        let reply = response(&header);
        assert_eq!(reply.kind, "error");
        assert_eq!(reply.reason.as_deref(), Some("unknown_opcode"));
        assert!(payload.is_empty());
    }

    #[test]
    fn doc_worker_duplicate_and_stale_requests_rejected() {
        let creator = actor("41");
        let init = init_bytes(&creator);
        let mut host = EngineHost::new();
        let (header, _) = host.handle_frame(&serde_json::to_vec(&start_header(2)).unwrap(), &[]);
        assert_eq!(response(&header).state.as_deref(), Some("started"));

        let open = open_header(1, 2, &creator);
        let (header, _) = host.handle_frame(&serde_json::to_vec(&open).unwrap(), &init);
        assert_eq!(response(&header).state.as_deref(), Some("open"));

        let duplicate = open.clone();
        let (header, _) = host.handle_frame(&serde_json::to_vec(&duplicate).unwrap(), &init);
        assert_eq!(
            response(&header).reason.as_deref(),
            Some("duplicate_request")
        );

        let mut stale = open_header(0, 2, &creator);
        stale.id = 0;
        let (header, _) = host.handle_frame(&serde_json::to_vec(&stale).unwrap(), &init);
        assert_eq!(response(&header).reason.as_deref(), Some("stale_request"));

        let mut wrong_generation = open_header(2, 3, &creator);
        wrong_generation.id = 2;
        let (header, _) = host.handle_frame(&serde_json::to_vec(&wrong_generation).unwrap(), &init);
        assert_eq!(
            response(&header).reason.as_deref(),
            Some("wrong_generation")
        );
    }

    #[test]
    fn doc_worker_commands_round_trip() {
        let creator = actor("42");
        let local = actor("43");
        let remote = actor("44");
        let init = init_bytes(&creator);
        let mut worker = worker(Box::new(MemoryTransport::new()), 7);
        worker.open_init(&init, &creator, &local).expect("open");

        let opened = worker.view_heads().expect("heads");
        assert_eq!(opened.state, DocumentState::Open);
        assert_eq!(opened.heads.len(), 1);

        let local_change = worker
            .splice_utf16(0, 0, "hello")
            .expect("splice")
            .expect("change");
        let after_local = worker.view_heads().expect("heads");
        assert_eq!(after_local.heads.len(), 1);

        let mut other = DocumentEngine::open(&init, &creator, remote.clone()).unwrap();
        let remote_change = other.splice_utf16(0, 0, ">").unwrap().unwrap().bytes;
        let applied = worker.apply_change(&remote_change, &remote).expect("apply");
        assert_eq!(applied.outcome, ApplyOutcome::Applied);
        assert!(applied.text.contains('>'));

        let duplicate = worker
            .apply_change(&local_change, &local)
            .expect("duplicate");
        assert_eq!(duplicate.outcome, ApplyOutcome::Duplicate);

        let restored = worker.restore_text(&opened.heads).expect("restore");
        assert_eq!(restored, "");

        worker.close().expect("close");
        assert_eq!(worker.view_heads(), Err(WorkerError::Closed));
    }

    #[test]
    #[test]
    fn document_events_worker_rejects_the_whole_malformed_batch() {
        let creator = actor("45");
        let remote = actor("46");
        let init = init_bytes(&creator);
        let mut worker = worker(Box::new(MemoryTransport::new()), 7);
        worker.open_init(&init, &creator, &creator).unwrap();
        let before = worker.view_heads().unwrap();
        let mut other = DocumentEngine::open(&init, &creator, remote.clone()).unwrap();
        let first = other.splice_utf16(0, 0, "first").unwrap().unwrap().bytes;
        let second = other.splice_utf16(5, 0, "second").unwrap().unwrap().bytes;
        assert_eq!(worker.apply_changes(&[first.clone(), vec![1, 2, 3]], &remote),
            Err(WorkerError::Rejected(RejectReason::Malformed)));
        assert_eq!(worker.view_heads().unwrap(), before);
        assert_eq!(worker.apply_changes(&[first, second], &remote).unwrap().text, "firstsecond");
    }

    #[test]
    fn document_events_worker_reports_exact_conflicting_hashes() {
        let creator = actor("45");
        let remote = actor("46");
        let init = init_bytes(&creator);
        let mut worker = worker(Box::new(MemoryTransport::new()), 7);
        worker.open_init(&init, &creator, &creator).unwrap();
        let mut left = DocumentEngine::open(&init, &creator, remote.clone()).unwrap();
        let mut right = DocumentEngine::open(&init, &creator, remote.clone()).unwrap();
        let first = left.splice_utf16(0, 0, "left").unwrap().unwrap();
        let later = left.splice_utf16(4, 0, "later").unwrap().unwrap();
        let competing = right.splice_utf16(0, 0, "right").unwrap().unwrap();
        let mut hashes = [first.hash, competing.hash];
        hashes.sort_unstable();
        assert_eq!(worker.apply_changes(&[first.bytes, later.bytes], &remote).unwrap().outcome,
            ApplyOutcome::Applied);
        let result = worker.apply_changes(&[competing.bytes], &remote).unwrap();
        assert_eq!(result.outcome, ApplyOutcome::Conflicted);
        assert!(result.text.is_empty());
        assert_eq!(result.conflict, Some(ConflictTombstone { actor: remote, sequence: 1, hashes }));
    }

    #[test]
    fn doc_worker_oversized_splice_does_not_change_the_document() {
        let creator = actor("50");
        let init = init_bytes(&creator);
        let mut worker = worker(Box::new(MemoryTransport::new()), 1);
        worker.open_init(&init, &creator, &creator).unwrap();
        let before = worker.view_heads().unwrap();

        let insert = "x".repeat(MAX_SPLICE_INSERT);
        assert_eq!(
            worker.splice_utf16(0, 0, &insert),
            Err(WorkerError::Rejected(RejectReason::LimitExceeded(
                crate::document::engine::LimitKind::ChangeBytes,
            )))
        );
        assert_eq!(worker.view_heads().unwrap(), before);
        assert_eq!(worker.restore_text(&before.heads).unwrap(), "");
    }

    #[test]
    fn doc_worker_incomplete_replay_keeps_partial_state_unavailable() {
        let creator = actor("51");
        let local = actor("52");
        let init = init_bytes(&creator);
        let mut author = DocumentEngine::open(&init, &creator, local.clone()).unwrap();
        let first = author.splice_utf16(0, 0, "a").unwrap().unwrap().bytes;
        let second = author.splice_utf16(1, 0, "b").unwrap().unwrap().bytes;
        let mut reader = worker(Box::new(MemoryTransport::new()), 1);

        assert_eq!(
            reader.recover(&init, &creator, &local, &[(local.clone(), second.clone())]),
            Err(WorkerError::ReplayIncomplete)
        );
        assert_eq!(reader.view_heads(), Err(WorkerError::ReplayIncomplete));
        reader
            .recover(
                &init,
                &creator,
                &local,
                &[(local.clone(), second), (local.clone(), first)],
            )
            .unwrap();
        assert_eq!(reader.view_heads().unwrap().pending_changes, 0);
    }

    #[test]
    fn doc_worker_recover_replays_sdk_history() {
        let creator = actor("45");
        let local = actor("46");
        let init = init_bytes(&creator);
        let mut first = worker(Box::new(MemoryTransport::new()), 1);
        first.open_init(&init, &creator, &local).unwrap();
        let change = first.splice_utf16(0, 0, "history").unwrap().unwrap();
        let heads = first.view_heads().unwrap().heads;

        let mut second = worker(Box::new(MemoryTransport::new()), 1);
        second
            .recover(&init, &creator, &local, &[(local.clone(), change)])
            .unwrap();
        assert_eq!(second.view_heads().unwrap().heads, heads);
        assert_eq!(second.spawn_count(), 1);
    }

    #[test]
    fn doc_worker_stale_reply_terminates_worker() {
        struct StaleTransport;
        impl Transport for StaleTransport {
            fn exchange(
                &mut self,
                _header: &[u8],
                _payload: &[u8],
                _deadline: Duration,
            ) -> Result<(Vec<u8>, Vec<u8>), WorkerError> {
                let reply = ResponseHeader {
                    v: PROTOCOL_VERSION,
                    id: 999,
                    generation: 1,
                    kind: "state".into(),
                    state: Some("started".into()),
                    outcome: None,
                    hash: None,
                    reason: None,
                    conflict: None,
                };
                Ok((serde_json::to_vec(&reply).unwrap(), Vec::new()))
            }
            fn terminate(&mut self) {}
            fn restart(&mut self) {}
            fn stderr_bytes(&self) -> u64 {
                0
            }
            fn spawn_count(&self) -> u32 {
                1
            }
        }

        let creator = actor("47");
        let mut worker = worker(Box::new(StaleTransport), 1);
        assert_eq!(
            worker.open_init(&[], &creator, &creator),
            Err(WorkerError::StaleReply)
        );
        assert_eq!(
            worker.open_init(&[], &creator, &creator),
            Err(WorkerError::StaleReply)
        );
    }

    #[test]
    fn doc_worker_rejects_non_admitting_start_replies_before_payload() {
        struct BadStartTransport {
            kind: &'static str,
            payload: Vec<u8>,
            exchanges: Arc<AtomicU64>,
            terminations: Arc<AtomicU64>,
        }

        impl Transport for BadStartTransport {
            fn exchange(
                &mut self,
                _header: &[u8],
                payload: &[u8],
                _deadline: Duration,
            ) -> Result<(Vec<u8>, Vec<u8>), WorkerError> {
                assert!(
                    payload.is_empty(),
                    "document payload reached an unadmitted helper"
                );
                self.exchanges.fetch_add(1, Ordering::Relaxed);
                let reply = ResponseHeader {
                    v: PROTOCOL_VERSION,
                    id: 0,
                    generation: 1,
                    kind: self.kind.into(),
                    state: Some("started".into()),
                    outcome: None,
                    hash: None,
                    reason: Some("malformed".into()),
                    conflict: None,
                };
                Ok((serde_json::to_vec(&reply).unwrap(), self.payload.clone()))
            }
            fn terminate(&mut self) {
                self.terminations.fetch_add(1, Ordering::Relaxed);
            }
            fn restart(&mut self) {}
            fn stderr_bytes(&self) -> u64 {
                0
            }
            fn spawn_count(&self) -> u32 {
                1
            }
        }

        for (kind, payload) in [
            ("state", vec![1]),
            ("patch", Vec::new()),
            ("error", Vec::new()),
        ] {
            let exchanges = Arc::new(AtomicU64::new(0));
            let terminations = Arc::new(AtomicU64::new(0));
            let mut worker = worker(
                Box::new(BadStartTransport {
                    kind,
                    payload,
                    exchanges: Arc::clone(&exchanges),
                    terminations: Arc::clone(&terminations),
                }),
                1,
            );
            let creator = actor("47");
            for _ in 0..2 {
                assert_eq!(
                    worker.open_init(b"document", &creator, &creator),
                    Err(WorkerError::MalformedReply)
                );
            }
            assert_eq!(exchanges.load(Ordering::Relaxed), 1);
            assert_eq!(terminations.load(Ordering::Relaxed), 1);
        }
    }

    #[cfg(unix)]
    fn shell_worker(script: &str) -> DocumentWorker {
        let shell = find_tool("sh")
            .or_else(|| {
                ["/bin/sh", "/usr/bin/sh", "/run/current-system/sw/bin/sh"]
                    .iter()
                    .copied()
                    .map(PathBuf::from)
                    .find(|path| path.is_file())
            })
            .unwrap_or_else(|| PathBuf::from("sh"));
        let transport =
            ProcessTransport::new(shell, vec![OsString::from("-c"), OsString::from(script)]);
        let mut worker = worker(Box::new(transport), 1);
        worker.set_deadline(Duration::from_millis(250));
        worker
    }

    #[cfg(unix)]
    fn find_tool(name: &str) -> Option<PathBuf> {
        let path = std::env::var_os("PATH")?;
        for directory in std::env::split_paths(&path) {
            let candidate = directory.join(name);
            if candidate.is_file() {
                return Some(candidate);
            }
        }
        None
    }

    #[cfg(unix)]
    #[test]
    fn doc_worker_hang_terminated_within_deadline() {
        let creator = actor("48");
        let mut worker = shell_worker("while :; do :; done");
        let started = std::time::Instant::now();
        assert_eq!(
            worker.open_init(&[], &creator, &creator),
            Err(WorkerError::HelperTimeout)
        );
        assert!(started.elapsed() < Duration::from_secs(2));
        assert_eq!(worker.spawn_count(), 1);
    }

    #[cfg(unix)]
    #[test]
    fn doc_worker_crash_does_not_respawn_same_payload() {
        let creator = actor("49");
        let mut worker = shell_worker("exit 1");
        assert_eq!(
            worker.open_init(&[], &creator, &creator),
            Err(WorkerError::HelperExited)
        );
        assert_eq!(worker.spawn_count(), 1);
        assert_eq!(
            worker.open_init(&[], &creator, &creator),
            Err(WorkerError::HelperExited)
        );
        assert_eq!(worker.spawn_count(), 1);
    }

    #[cfg(unix)]
    #[test]
    fn doc_worker_stderr_flood_is_discarded() {
        let creator = actor("4a");
        let mut worker = shell_worker("while :; do printf X >&2; done");
        assert_eq!(
            worker.open_init(&[], &creator, &creator),
            Err(WorkerError::HelperTimeout)
        );
        assert!(worker.stderr_bytes() > 0);
    }

    #[cfg(unix)]
    #[test]
    fn doc_worker_repeated_failed_payload_is_not_retried() {
        let creator = actor("4b");
        let local = actor("4c");
        let init = init_bytes(&creator);
        let mut worker = shell_worker("while :; do :; done");
        assert_eq!(
            worker.open_init(&init, &creator, &local),
            Err(WorkerError::HelperTimeout)
        );
        assert_eq!(
            worker.open_init(b"different", &creator, &local),
            Err(WorkerError::HelperTimeout)
        );
        assert_eq!(
            worker.recover(&init, &creator, &local, &[]),
            Err(WorkerError::RepeatedPayload)
        );
        assert_eq!(worker.spawn_count(), 1);
    }
}
