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
        mpsc::{self, Receiver, RecvTimeoutError, Sender},
        Arc,
    },
    thread::{self, JoinHandle},
    time::Duration,
};

use automerge::{ActorId, ChangeHash};
use serde::{Deserialize, Serialize};

use crate::document::engine::{ConflictTombstone, DocumentEngine, IngestOutcome, RejectReason};

pub const PROTOCOL_VERSION: u32 = 1;
pub const MAX_HEADER_BYTES: usize = 16 * 1024;
pub const MAX_PAYLOAD_BYTES: usize = 64 * 1024;
/// A local splice must leave room for the change envelope beside its text.
const MAX_SPLICE_INSERT: usize = 32 * 1024;
const MAX_BATCH_CHANGES: usize = 8;
const MAX_BATCH_BYTES: usize = 32 * 1024;
const REPLAY_MAX_CHANGES: usize = 20_000;
const REPLAY_MAX_BYTES: usize = 4 * 1024 * 1024;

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
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    heads: Vec<String>,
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
            "view_heads" => self.handle_heads(&request),
            "restore_text" => self.handle_restore(&request),
            "close" => self.handle_close(&request),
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
        match engine.splice_utf16(index, delete, insert) {
            Ok(Some(change)) if change.bytes.len() <= MAX_PAYLOAD_BYTES => patch_response(
                request.id,
                request.generation,
                "open",
                "applied",
                &change.hash.to_string(),
                change.bytes,
            ),
            Ok(Some(_)) => {
                error_response(request.id, request.generation, WorkerError::PayloadTooLarge)
            }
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

    fn handle_restore(&mut self, request: &RequestHeader) -> (ResponseHeader, Vec<u8>) {
        let Some(engine) = self.engine.as_ref() else {
            return error_response(request.id, request.generation, WorkerError::NoDocument);
        };
        let heads = match hashes_from(&request.heads) {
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

struct ProcessTransport {
    program: PathBuf,
    args: Vec<OsString>,
    child: Option<Child>,
    requests: Option<Sender<Vec<u8>>>,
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
        let mut child = Command::new(&self.program)
            .args(&self.args)
            .env_clear()
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .map_err(|_| WorkerError::SpawnFailed)?;
        let Some(stdin) = child.stdin.take() else {
            let _ = child.kill();
            return Err(WorkerError::SpawnFailed);
        };
        let Some(stdout) = child.stdout.take() else {
            let _ = child.kill();
            return Err(WorkerError::SpawnFailed);
        };
        let Some(stderr) = child.stderr.take() else {
            let _ = child.kill();
            return Err(WorkerError::SpawnFailed);
        };
        let (request_tx, request_rx) = mpsc::channel::<Vec<u8>>();
        let (reply_tx, reply_rx) = mpsc::channel::<Result<(Vec<u8>, Vec<u8>), WorkerError>>();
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
        if request.send(frame).is_err() {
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
    last_failed_payload: Option<Vec<u8>>,
}

impl DocumentWorker {
    pub fn spawn(program: impl AsRef<OsStr>, generation: u64) -> Self {
        let transport =
            ProcessTransport::new(PathBuf::from(program.as_ref().to_os_string()), Vec::new());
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
        let (reply_bytes, reply_payload) =
            match self
                .transport
                .exchange(&header_bytes, payload, self.deadline)
            {
                Ok(frame) => frame,
                Err(error) => {
                    self.failed = Some(error);
                    return Err(error);
                }
            };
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
        let (reply, _) = self.send(&header, &[])?;
        if reply.state.as_deref() != Some("started") {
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

    fn release_error(&mut self, error: WorkerError, payload: &[u8]) -> WorkerError {
        if !error.is_payload_rejection() {
            self.last_failed_payload = Some(payload.to_vec());
        }
        error
    }

    pub fn open_init(
        &mut self,
        init: &[u8],
        init_actor: &ActorId,
        local_actor: &ActorId,
    ) -> Result<(), WorkerError> {
        let result = self.open_init_inner(init, init_actor, local_actor);
        if let Err(error) = result {
            return Err(self.release_error(error, init));
        }
        Ok(())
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
        let (reply, _) = self.send(&header, init)?;
        if reply.state.as_deref() != Some("open") {
            return Err(self.fail(WorkerError::MalformedReply));
        }
        Ok(())
    }

    pub fn apply_change(
        &mut self,
        change: &[u8],
        authenticated_actor: &ActorId,
    ) -> Result<ApplyResult, WorkerError> {
        let result = self.apply_change_inner(change, authenticated_actor, Vec::new());
        match result {
            Ok(result) => Ok(result),
            Err(error) => Err(self.release_error(error, change)),
        }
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
        let result = self.apply_change_inner(&payload, authenticated_actor, lengths);
        result.map_err(|error| self.release_error(error, &payload))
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
        let outcome = match reply.outcome.as_deref() {
            Some("applied") => ApplyOutcome::Applied,
            Some("duplicate") => ApplyOutcome::Duplicate,
            Some("unresolved") => ApplyOutcome::Unresolved,
            Some("conflicted") => ApplyOutcome::Conflicted,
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
        let result = self.splice_inner(index, delete, insert);
        match result {
            Ok(change) => Ok(change),
            Err(error) => Err(self.release_error(error, insert.as_bytes())),
        }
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
        match reply.outcome.as_deref() {
            Some("applied") => Ok(Some(payload)),
            Some("noop") => Ok(None),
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
        if reply.state.as_deref() != Some(body.state.as_str()) {
            return Err(self.fail(WorkerError::MalformedReply));
        }
        let state = match body.state.as_str() {
            "open" => DocumentState::Open,
            "conflicted" => DocumentState::Conflicted,
            _ => return Err(self.fail(WorkerError::MalformedReply)),
        };
        let mut heads = Vec::with_capacity(body.heads.len());
        for head in body.heads {
            match ChangeHash::from_str(&head) {
                Ok(head) => heads.push(head),
                Err(_) => return Err(self.fail(WorkerError::MalformedReply)),
            }
        }
        Ok(HeadsView { state, heads })
    }

    pub fn restore_text(&mut self, heads: &[ChangeHash]) -> Result<String, WorkerError> {
        self.ensure_started()?;
        let mut header = self.next_request("restore_text");
        header.heads = heads.iter().map(|hash| hash.to_string()).collect();
        let (reply, payload) = self.send(&header, &[])?;
        if reply.state.as_deref() != Some("open") {
            return Err(self.fail(WorkerError::MalformedReply));
        }
        match String::from_utf8(payload) {
            Ok(text) => Ok(text),
            Err(_) => Err(self.fail(WorkerError::MalformedReply)),
        }
    }

    pub fn close(&mut self) -> Result<(), WorkerError> {
        if !self.started || self.failed.is_some() {
            return Ok(());
        }
        let header = self.next_request("close");
        let (reply, _) = self.send(&header, &[])?;
        if reply.state.as_deref() != Some("closed") {
            return Err(self.fail(WorkerError::MalformedReply));
        }
        self.transport.terminate();
        self.started = false;
        self.failed = Some(WorkerError::Closed);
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
        if changes.len() > REPLAY_MAX_CHANGES {
            return Err(WorkerError::ReplayLimit);
        }
        let mut total = 0usize;
        for (_, change) in changes {
            total = total
                .checked_add(change.len())
                .ok_or(WorkerError::ReplayLimit)?;
        }
        if total > REPLAY_MAX_BYTES {
            return Err(WorkerError::ReplayLimit);
        }
        if let Some(failed) = &self.last_failed_payload {
            if failed.as_slice() == init {
                return Err(WorkerError::RepeatedPayload);
            }
            if changes.iter().any(|(_, change)| change == failed) {
                return Err(WorkerError::RepeatedPayload);
            }
        }
        self.transport.restart();
        self.started = false;
        self.failed = None;
        self.open_init(init, init_actor, local_actor)?;
        for (actor, change) in changes {
            self.apply_change(change, actor)?;
        }
        Ok(())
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
            worker.recover(&init, &creator, &local, &[]),
            Err(WorkerError::RepeatedPayload)
        );
        assert_eq!(worker.spawn_count(), 1);
    }
}
