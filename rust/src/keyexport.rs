use std::collections::HashSet;
use std::ffi::{c_void, OsString};
use std::io;
use std::os::raw::c_char;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};

use serde_json::json;

use crate::password::Secret;
use crate::rooms::require_client;
use crate::{bridge, cstr_arg, enqueue, ffi_string, RustClient, SESSION_THREAD_STACK_BYTES};

const PROGRESS_EVERY: usize = 500;

/// Completed export terminals keyed by op id. Process-wide so a retired
/// handle's writer can be cleaned up without the GUI lifecycle or its handle.
static EXPORT_TERMINALS: Mutex<Vec<(u64, String)>> = Mutex::new(Vec::new());

/// Captured before the SDK walk starts; a later selection change must not
/// widen what the running export writes.
#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum ExportScope {
    AllRooms,
    SelectedRooms(HashSet<String>),
}

impl ExportScope {
    fn selected(room_ids_json: &str) -> Result<Self, String> {
        let ids: Vec<String> =
            serde_json::from_str(room_ids_json).map_err(|_| "invalid_room_ids".to_owned())?;
        if ids.is_empty() {
            return Err("empty_selection".to_owned());
        }
        let mut rooms = HashSet::with_capacity(ids.len());
        for id in ids {
            let id = id.trim().to_owned();
            matrix_sdk::ruma::RoomId::parse(&id).map_err(|_| "invalid_room_ids".to_owned())?;
            rooms.insert(id);
        }
        Ok(Self::SelectedRooms(rooms))
    }

    fn includes(&self, room: &matrix_sdk::ruma::RoomId) -> bool {
        match self {
            Self::AllRooms => true,
            Self::SelectedRooms(rooms) => rooms.contains(room.as_str()),
        }
    }
}

struct ActiveGuard(Arc<AtomicBool>);

impl ActiveGuard {
    fn acquire(flag: &Arc<AtomicBool>) -> Option<Self> {
        flag.compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst)
            .ok()
            .map(|_| ActiveGuard(Arc::clone(flag)))
    }
}

impl Drop for ActiveGuard {
    fn drop(&mut self) {
        self.0.store(false, Ordering::SeqCst);
    }
}

/// Where the SDK writes. Cleaned up explicitly once the SDK has returned,
/// never on drop: a drop can happen while the SDK's blocking write still runs.
enum WriteTarget {
    Staging(PathBuf),
    Private(PrivateStage),
    Direct { created: bool },
}

/// Where an export is allowed to stage before publication.
enum Staging {
    /// Stand-alone exports: a private sibling file, with the old direct fallback.
    Fallback,
    /// Backup output: a caller-owned private directory; never the destination.
    Private(PathBuf),
    #[cfg(test)]
    Direct,
}

#[derive(Default)]
struct CancelGate {
    state: Mutex<CancelState>,
}

#[derive(Default)]
struct CancelState {
    cancelled: bool,
    publishing: bool,
}

impl CancelGate {
    fn cancel(&self) {
        let mut state = self.state.lock().unwrap_or_else(|err| err.into_inner());
        if !state.publishing {
            state.cancelled = true;
        }
    }

    fn claim_publish(&self) -> bool {
        let mut state = self.state.lock().unwrap_or_else(|err| err.into_inner());
        if state.cancelled {
            return false;
        }
        state.publishing = true;
        true
    }
}

struct StrictWaiter {
    gate: Arc<CancelGate>,
    task: tokio::task::JoinHandle<Result<usize, &'static str>>,
}

impl Drop for StrictWaiter {
    fn drop(&mut self) {
        self.gate.cancel();
    }
}

fn staging_path(target: &Path) -> Option<PathBuf> {
    let parent = target.parent()?;
    let name = target.file_name()?;
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let mut leaf = OsString::from(".");
    leaf.push(name);
    leaf.push(format!(".partial-{}-{}", std::process::id(), nanos));
    Some(parent.join(leaf))
}

#[cfg(target_os = "linux")]
fn staging_file_name(target: &Path) -> Result<OsString, &'static str> {
    let name = target.file_name().ok_or("invalid_path")?;
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let mut leaf = OsString::from(".");
    leaf.push(name);
    leaf.push(format!(".partial-{}-{}", std::process::id(), nanos));
    Ok(leaf)
}

#[cfg(target_os = "linux")]
extern "C" {
    fn geteuid() -> u32;
}

#[cfg(target_os = "linux")]
fn current_uid() -> u32 {
    // SAFETY: geteuid has no preconditions and only reads the caller's uid.
    unsafe { geteuid() }
}

#[cfg(target_os = "linux")]
fn fd_path(file: &std::fs::File) -> PathBuf {
    use std::os::unix::io::AsRawFd;
    PathBuf::from(format!("/proc/self/fd/{}", file.as_raw_fd()))
}

#[cfg(target_os = "linux")]
fn verify_ancestors(dir: &Path) -> Result<(), &'static str> {
    use std::os::unix::fs::{MetadataExt, PermissionsExt};
    use std::path::Component;
    if !dir.is_absolute() || dir.components().any(|part| part == Component::ParentDir) {
        return Err("invalid_path");
    }
    let uid = current_uid();
    let ancestors: Vec<_> = dir.ancestors().skip(1).collect();
    for path in ancestors.into_iter().rev() {
        let meta = std::fs::symlink_metadata(path).map_err(|err| io_category(&err))?;
        if !meta.file_type().is_dir() {
            return Err("invalid_path");
        }
        if meta.uid() != 0 && meta.uid() != uid {
            return Err("permission_denied");
        }
        let mode = meta.permissions().mode() & 0o777;
        let sticky = meta.permissions().mode() & 0o1000 != 0;
        if mode & 0o022 != 0 && !sticky {
            return Err("permission_denied");
        }
    }
    Ok(())
}

#[cfg(target_os = "linux")]
fn verify_private_dir(dir: &Path) -> Result<(u64, u64), &'static str> {
    use std::os::unix::fs::{MetadataExt, PermissionsExt};
    if !dir.is_absolute() {
        return Err("invalid_path");
    }
    let meta = std::fs::symlink_metadata(dir).map_err(|err| io_category(&err))?;
    if !meta.file_type().is_dir() || meta.uid() != current_uid() {
        return Err("permission_denied");
    }
    let mode = meta.permissions().mode() & 0o777;
    if mode != 0o700 {
        return Err("permission_denied");
    }
    Ok((meta.dev(), meta.ino()))
}

#[cfg(target_os = "linux")]
fn verify_dir_id(dir: &Path, expected: (u64, u64)) -> Result<(), &'static str> {
    if verify_private_dir(dir)? != expected {
        return Err("permission_denied");
    }
    Ok(())
}

#[cfg(target_os = "linux")]
fn verify_held_dir(dir: &std::fs::File, expected: (u64, u64)) -> Result<(), &'static str> {
    use std::os::unix::fs::{MetadataExt, PermissionsExt};
    let meta = dir.metadata().map_err(|err| io_category(&err))?;
    if !meta.file_type().is_dir()
        || meta.uid() != current_uid()
        || meta.permissions().mode() & 0o777 != 0o700
        || (meta.dev(), meta.ino()) != expected
    {
        return Err("permission_denied");
    }
    Ok(())
}

#[cfg(target_os = "linux")]
fn verify_entry(path: &Path, expected: (u64, u64)) -> Result<(), &'static str> {
    use std::os::unix::fs::{MetadataExt, PermissionsExt};
    let meta = std::fs::symlink_metadata(path).map_err(|err| io_category(&err))?;
    if !meta.file_type().is_file()
        || meta.uid() != current_uid()
        || meta.permissions().mode() & 0o777 != 0o600
        || (meta.dev(), meta.ino()) != expected
    {
        return Err("permission_denied");
    }
    Ok(())
}

#[cfg(target_os = "linux")]
fn verify_held_file(file: &std::fs::File, expected: (u64, u64)) -> Result<(), &'static str> {
    use std::os::unix::fs::{MetadataExt, PermissionsExt};
    let meta = file.metadata().map_err(|err| io_category(&err))?;
    if !meta.file_type().is_file()
        || meta.uid() != current_uid()
        || meta.permissions().mode() & 0o777 != 0o600
        || (meta.dev(), meta.ino()) != expected
    {
        return Err("permission_denied");
    }
    Ok(())
}

#[cfg(target_os = "linux")]
struct PrivateStage {
    dir_path: PathBuf,
    dir: std::fs::File,
    file: std::fs::File,
    file_name: OsString,
    dir_id: (u64, u64),
    file_id: (u64, u64),
}

#[cfg(not(target_os = "linux"))]
struct PrivateStage;

#[cfg(target_os = "linux")]
impl PrivateStage {
    fn prepare<C>(target: &Path, dir: &Path, create: C) -> Result<Self, &'static str>
    where
        C: FnOnce(&Path) -> io::Result<()>,
    {
        use std::os::unix::fs::{MetadataExt, PermissionsExt};
        verify_ancestors(dir)?;
        let dir_id = verify_private_dir(dir)?;
        let dir_path = dir.to_path_buf();
        let dir = std::fs::File::open(&dir_path).map_err(|err| io_category(&err))?;
        verify_held_dir(&dir, dir_id)?;
        let file_name = staging_file_name(target)?;
        let file_path = fd_path(&dir).join(&file_name);
        create(&file_path).map_err(|err| io_category(&err))?;
        let meta = std::fs::symlink_metadata(&file_path).map_err(|err| io_category(&err))?;
        if !meta.file_type().is_file()
            || meta.uid() != current_uid()
            || meta.permissions().mode() & 0o777 != 0o600
        {
            return Err("permission_denied");
        }
        let file_id = (meta.dev(), meta.ino());
        let file = std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .open(&file_path)
            .map_err(|err| io_category(&err))?;
        verify_held_file(&file, file_id)?;
        verify_dir_id(&dir_path, dir_id)?;
        Ok(Self {
            dir_path,
            dir,
            file,
            file_name,
            dir_id,
            file_id,
        })
    }

    fn write_path(&self) -> PathBuf {
        fd_path(&self.file)
    }

    fn stage_path(&self) -> PathBuf {
        fd_path(&self.dir).join(&self.file_name)
    }

    fn verify(&self) -> Result<(), &'static str> {
        verify_ancestors(&self.dir_path)?;
        verify_dir_id(&self.dir_path, self.dir_id)?;
        verify_held_dir(&self.dir, self.dir_id)?;
        verify_held_file(&self.file, self.file_id)?;
        verify_entry(&self.stage_path(), self.file_id)?;
        Ok(())
    }

    fn discard(&self) {
        let stage_path = self.stage_path();
        if verify_entry(&stage_path, self.file_id).is_ok() {
            let _ = std::fs::remove_file(&stage_path);
        } else {
            let _ = self.file.set_len(0);
            let _ = self.file.sync_all();
        }
    }
}

#[cfg(not(target_os = "linux"))]
impl PrivateStage {
    fn prepare<C>(_target: &Path, _dir: &Path, _create: C) -> Result<Self, &'static str>
    where
        C: FnOnce(&Path) -> io::Result<()>,
    {
        Err("unsupported")
    }

    fn write_path(&self) -> PathBuf {
        PathBuf::new()
    }

    fn stage_path(&self) -> PathBuf {
        PathBuf::new()
    }

    fn verify(&self) -> Result<(), &'static str> {
        Err("unsupported")
    }

    fn discard(&self) {}
}

/// Create the staging file empty and private. `create_new` refuses an
/// existing path (including a planted symlink), so the SDK's `File::create`
/// later truncates a file this process created and owns.
fn create_private(path: &Path) -> io::Result<()> {
    let mut options = std::fs::OpenOptions::new();
    options.write(true).create_new(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.mode(0o600);
    }
    options.open(path).map(drop)
}

fn sync_file(path: &Path) {
    if let Ok(file) = std::fs::OpenOptions::new().write(true).open(path) {
        let _ = file.sync_all();
    }
}

fn sync_file_checked(path: &Path) -> Result<(), &'static str> {
    let file = std::fs::OpenOptions::new()
        .write(true)
        .open(path)
        .map_err(|err| io_category(&err))?;
    file.sync_all().map_err(|err| io_category(&err))
}

fn sync_parent(path: &Path) {
    #[cfg(unix)]
    if let Some(parent) = path.parent().filter(|p| !p.as_os_str().is_empty()) {
        if let Ok(dir) = std::fs::File::open(parent) {
            let _ = dir.sync_all();
        }
    }
    #[cfg(not(unix))]
    let _ = path;
}

fn create_staging<C>(target: &Path, create: C) -> Result<PathBuf, &'static str>
where
    C: FnOnce(&Path) -> io::Result<()>,
{
    let path = staging_path(target).ok_or("invalid_path")?;
    create(&path).map_err(|err| io_category(&err))?;
    Ok(path)
}

fn io_category(err: &io::Error) -> &'static str {
    use io::ErrorKind as K;
    match err.kind() {
        K::PermissionDenied | K::ReadOnlyFilesystem => "permission_denied",
        K::StorageFull | K::QuotaExceeded | K::FileTooLarge => "disk_full",
        K::NotFound | K::IsADirectory | K::NotADirectory | K::InvalidFilename => "invalid_path",
        _ => "write_failed",
    }
}

fn sdk_category(err: &matrix_sdk::Error) -> &'static str {
    match err {
        matrix_sdk::Error::Io(io) => io_category(io),
        matrix_sdk::Error::NoOlmMachine => "no_encryption",
        _ => "failed",
    }
}

async fn write_with_sdk(
    client: matrix_sdk::Client,
    path: PathBuf,
    passphrase: &str,
    scope: ExportScope,
    on_collected: impl Fn(usize) + Send + Sync,
) -> Result<usize, &'static str> {
    let collected = AtomicUsize::new(0);
    client
        .encryption()
        .export_room_keys(path, passphrase, |session| {
            if !scope.includes(session.room_id()) {
                return false;
            }
            let n = collected.fetch_add(1, Ordering::Relaxed) + 1;
            if n % PROGRESS_EVERY == 0 {
                on_collected(n);
            }
            true
        })
        .await
        .map(|()| collected.load(Ordering::Relaxed))
        .map_err(|err| sdk_category(&err))
}

fn precheck(target: &Path, passphrase: &str) -> Result<(), &'static str> {
    if passphrase.is_empty() {
        return Err("empty_passphrase");
    }
    if target.as_os_str().is_empty() || target.file_name().is_none() {
        return Err("invalid_path");
    }
    if std::fs::metadata(target)
        .map(|m| m.is_dir())
        .unwrap_or(false)
    {
        return Err("invalid_path");
    }
    match target.parent() {
        Some(parent) if parent.as_os_str().is_empty() || parent.is_dir() => Ok(()),
        _ => Err("invalid_path"),
    }
}

pub(crate) async fn export_to(
    client: &matrix_sdk::Client,
    target: &Path,
    passphrase: &str,
    on_collected: impl Fn(usize) + Send + Sync,
    keep: impl Fn() -> bool,
) -> Result<usize, &'static str> {
    export_with(
        client,
        target,
        passphrase,
        on_collected,
        keep,
        Staging::Fallback,
    )
    .await
}

pub(crate) async fn export_selected_to(
    client: &matrix_sdk::Client,
    target: &Path,
    passphrase: &str,
    scope: ExportScope,
    on_collected: impl Fn(usize) + Send + Sync,
    keep: impl Fn() -> bool,
) -> Result<usize, &'static str> {
    export_scoped_with(
        client,
        target,
        passphrase,
        &scope,
        on_collected,
        keep,
        Staging::Fallback,
    )
    .await
}

/// Backup output: `staging_dir` must be an owner-only directory on the target's
/// filesystem. Linux holds the staging file descriptor through the SDK reopen;
/// other platforms fail closed until a reviewed private-staging implementation.
#[allow(dead_code)]
pub(crate) async fn export_strict_to(
    client: &matrix_sdk::Client,
    target: &Path,
    staging_dir: &Path,
    passphrase: &str,
    on_collected: impl Fn(usize) + Send + Sync + 'static,
    keep: impl Fn() -> bool + Send + Sync + 'static,
) -> Result<usize, &'static str> {
    precheck(target, passphrase)?;
    let client = client.clone();
    let passphrase = Secret(passphrase.to_owned());
    let staging_dir = staging_dir.to_path_buf();
    export_strict_with(
        target.to_path_buf(),
        staging_dir,
        create_private,
        sync_file_checked,
        keep,
        move |path| async move {
            write_with_sdk(
                client,
                path,
                &passphrase.0,
                ExportScope::AllRooms,
                on_collected,
            )
            .await
        },
    )
    .await
}

#[allow(dead_code)]
pub(crate) async fn export_selected_strict_to(
    client: &matrix_sdk::Client,
    target: &Path,
    staging_dir: &Path,
    passphrase: &str,
    scope: ExportScope,
    on_collected: impl Fn(usize) + Send + Sync + 'static,
    keep: impl Fn() -> bool + Send + Sync + 'static,
) -> Result<usize, &'static str> {
    precheck(target, passphrase)?;
    let client = client.clone();
    let passphrase = Secret(passphrase.to_owned());
    let staging_dir = staging_dir.to_path_buf();
    export_strict_with(
        target.to_path_buf(),
        staging_dir,
        create_private,
        sync_file_checked,
        keep,
        move |path| async move {
            write_with_sdk(client, path, &passphrase.0, scope, on_collected).await
        },
    )
    .await
}

#[allow(dead_code)]
async fn export_with(
    client: &matrix_sdk::Client,
    target: &Path,
    passphrase: &str,
    on_collected: impl Fn(usize) + Send + Sync,
    keep: impl Fn() -> bool,
    staging: Staging,
) -> Result<usize, &'static str> {
    export_scoped_with(
        client,
        target,
        passphrase,
        &ExportScope::AllRooms,
        on_collected,
        keep,
        staging,
    )
    .await
}

async fn export_scoped_with(
    client: &matrix_sdk::Client,
    target: &Path,
    passphrase: &str,
    scope: &ExportScope,
    on_collected: impl Fn(usize) + Send + Sync,
    keep: impl Fn() -> bool,
    staging: Staging,
) -> Result<usize, &'static str> {
    precheck(target, passphrase)?;
    let scope = scope.clone();
    run_export(
        target,
        staging,
        create_private,
        keep,
        None,
        |path| {
            sync_file(path);
            Ok::<(), &'static str>(())
        },
        move |path| write_with_sdk(client.clone(), path, passphrase, scope, on_collected),
    )
    .await
}

fn direct_target(target: &Path) -> (PathBuf, WriteTarget) {
    let created = create_private(target).is_ok();
    (target.to_path_buf(), WriteTarget::Direct { created })
}

async fn run_export<C, W, F, FL>(
    target: &Path,
    staging: Staging,
    create: C,
    keep: impl Fn() -> bool,
    cancel: Option<&CancelGate>,
    flush: FL,
    write: W,
) -> Result<usize, &'static str>
where
    C: FnOnce(&Path) -> io::Result<()>,
    W: FnOnce(PathBuf) -> F,
    F: std::future::Future<Output = Result<usize, &'static str>>,
    FL: FnOnce(&Path) -> Result<(), &'static str>,
{
    let (write_path, how) = match staging {
        Staging::Fallback => match create_staging(target, create).ok() {
            Some(path) => (path.clone(), WriteTarget::Staging(path)),
            None => direct_target(target),
        },
        Staging::Private(dir) => {
            let stage = PrivateStage::prepare(target, &dir, create)?;
            let write_path = stage.write_path();
            (write_path, WriteTarget::Private(stage))
        }
        #[cfg(test)]
        Staging::Direct => direct_target(target),
    };

    let result = write(write_path).await;
    match (result, how) {
        (Ok(exported), WriteTarget::Private(stage)) => {
            publish_strict(target, stage, exported, keep, cancel, flush)
        }
        (Ok(exported), WriteTarget::Staging(path)) => {
            if !keep() {
                let _ = std::fs::remove_file(&path);
                return Err("cancelled");
            }
            if let Err(category) = flush(&path) {
                let _ = std::fs::remove_file(&path);
                return Err(category);
            }
            if let Err(err) = std::fs::rename(&path, target) {
                let _ = std::fs::remove_file(&path);
                return Err(io_category(&err));
            }
            sync_parent(target);
            Ok(exported)
        }
        (Ok(exported), WriteTarget::Direct { created }) => {
            if !keep() {
                if created {
                    let _ = std::fs::remove_file(target);
                }
                return Err("cancelled");
            }
            sync_file(target);
            Ok(exported)
        }
        (Err(category), WriteTarget::Private(stage)) => {
            stage.discard();
            Err(category)
        }
        (Err(category), WriteTarget::Staging(path)) => {
            let _ = std::fs::remove_file(&path);
            Err(category)
        }
        (Err(category), WriteTarget::Direct { created: true }) => {
            let _ = std::fs::remove_file(target);
            Err(category)
        }
        (Err(category), WriteTarget::Direct { created: false }) => {
            Err(if matches!(category, "write_failed" | "disk_full") {
                "partial_file"
            } else {
                category
            })
        }
    }
}

fn publish_strict<FL>(
    target: &Path,
    stage: PrivateStage,
    exported: usize,
    keep: impl Fn() -> bool,
    cancel: Option<&CancelGate>,
    flush: FL,
) -> Result<usize, &'static str>
where
    FL: FnOnce(&Path) -> Result<(), &'static str>,
{
    let write_path = stage.write_path();
    if let Err(category) = stage.verify() {
        stage.discard();
        return Err(category);
    }
    if let Err(category) = flush(&write_path) {
        stage.discard();
        return Err(category);
    }
    if let Err(category) = stage.verify() {
        stage.discard();
        return Err(category);
    }
    if !keep() || cancel.map_or(false, |gate| !gate.claim_publish()) {
        stage.discard();
        return Err("cancelled");
    }
    let stage_path = stage.stage_path();
    if let Err(err) = std::fs::rename(&stage_path, target) {
        stage.discard();
        return Err(io_category(&err));
    }
    sync_parent(target);
    Ok(exported)
}

fn spawn_strict<K, W, F, FL, C>(
    runtime: &tokio::runtime::Handle,
    target: PathBuf,
    staging_dir: PathBuf,
    create: C,
    flush: FL,
    keep: K,
    cancel: Arc<CancelGate>,
    write: W,
) -> tokio::task::JoinHandle<Result<usize, &'static str>>
where
    C: FnOnce(&Path) -> io::Result<()> + Send + 'static,
    FL: FnOnce(&Path) -> Result<(), &'static str> + Send + 'static,
    K: Fn() -> bool + Send + Sync + 'static,
    W: FnOnce(PathBuf) -> F + Send + 'static,
    F: std::future::Future<Output = Result<usize, &'static str>> + Send + 'static,
{
    runtime.spawn(async move {
        run_export(
            &target,
            Staging::Private(staging_dir),
            create,
            keep,
            Some(&cancel),
            flush,
            write,
        )
        .await
    })
}

/// The strict writer owns staging until the SDK writer has joined, even when the
/// awaited caller is cancelled; a dropped waiter also cancels publication.
async fn export_strict_with<K, W, F, FL, C>(
    target: PathBuf,
    staging_dir: PathBuf,
    create: C,
    flush: FL,
    keep: K,
    write: W,
) -> Result<usize, &'static str>
where
    C: FnOnce(&Path) -> io::Result<()> + Send + 'static,
    FL: FnOnce(&Path) -> Result<(), &'static str> + Send + 'static,
    K: Fn() -> bool + Send + Sync + 'static,
    W: FnOnce(PathBuf) -> F + Send + 'static,
    F: std::future::Future<Output = Result<usize, &'static str>> + Send + 'static,
{
    let gate = Arc::new(CancelGate::default());
    let mut waiter = StrictWaiter {
        gate: Arc::clone(&gate),
        task: spawn_strict(
            &tokio::runtime::Handle::current(),
            target,
            staging_dir,
            create,
            flush,
            keep,
            gate,
            write,
        ),
    };
    std::future::poll_fn(|cx| std::future::Future::poll(std::pin::Pin::new(&mut waiter.task), cx))
        .await
        .unwrap_or(Err("write_failed"))
}

type BoxedExportFuture =
    std::pin::Pin<Box<dyn std::future::Future<Output = Result<usize, &'static str>> + Send>>;
type ExportWrite = Box<dyn FnOnce(PathBuf) -> BoxedExportFuture + Send>;
type Collected = Box<dyn Fn(usize) + Send + Sync>;

fn sdk_write(
    client: matrix_sdk::Client,
    passphrase: Secret,
    scope: ExportScope,
    on_collected: Collected,
) -> ExportWrite {
    Box::new(move |path| {
        Box::pin(
            async move { write_with_sdk(client, path, &passphrase.0, scope, on_collected).await },
        )
    })
}

/// Runs the writer on the handle's runtime. Used for the stand-alone export
/// paths; backup output uses `spawn_detached_export` so it survives teardown.
fn spawn_export<H, P, K, D>(
    runtime: &tokio::runtime::Handle,
    client: matrix_sdk::Client,
    target: PathBuf,
    passphrase: Secret,
    scope: ExportScope,
    hold: H,
    on_collected: P,
    keep: K,
    on_done: D,
) -> tokio::task::JoinHandle<()>
where
    H: Send + 'static,
    P: Fn(usize) + Send + Sync + 'static,
    K: Fn() -> bool + Send + Sync + 'static,
    D: FnOnce(Result<usize, &'static str>) + Send + 'static,
{
    let write = sdk_write(client, passphrase, scope, Box::new(on_collected));
    spawn_export_with_write(
        runtime,
        target,
        Staging::Fallback,
        hold,
        keep,
        write,
        on_done,
    )
}

fn spawn_export_with_write<H, K, D>(
    runtime: &tokio::runtime::Handle,
    target: PathBuf,
    staging: Staging,
    hold: H,
    keep: K,
    write: ExportWrite,
    on_done: D,
) -> tokio::task::JoinHandle<()>
where
    H: Send + 'static,
    K: Fn() -> bool + Send + Sync + 'static,
    D: FnOnce(Result<usize, &'static str>) + Send + 'static,
{
    runtime.spawn(async move {
        let outcome = run_export(
            &target,
            staging,
            create_private,
            keep,
            None,
            |path| {
                sync_file(path);
                Ok::<(), &'static str>(())
            },
            write,
        )
        .await;
        on_done(outcome);
        drop(hold);
    })
}

/// The strict writer owns a thread and runtime of its own, so retiring the
/// GUI handle cannot cancel it mid-write. The terminal is published only after
/// the writer has returned, and staging lives until then.
fn spawn_detached_export<H, K, D>(
    target: PathBuf,
    staging_dir: PathBuf,
    hold: H,
    keep: K,
    write: ExportWrite,
    on_done: D,
) -> Result<(), String>
where
    H: Send + 'static,
    K: Fn() -> bool + Send + Sync + 'static,
    D: FnOnce(Result<usize, &'static str>) + Send + 'static,
{
    std::thread::Builder::new()
        .name("lightning-keyexport".to_owned())
        .stack_size(SESSION_THREAD_STACK_BYTES)
        .spawn(move || {
            let outcome = match tokio::runtime::Builder::new_multi_thread()
                .worker_threads(2)
                .enable_all()
                .build()
            {
                Ok(runtime) => runtime.block_on(run_export(
                    &target,
                    Staging::Private(staging_dir),
                    create_private,
                    keep,
                    None,
                    sync_file_checked,
                    write,
                )),
                Err(_) => Err("write_failed"),
            };
            on_done(outcome);
            drop(hold);
        })
        .map(|_| ())
        .map_err(|_| "write_failed".to_owned())
}

fn progress_event(op_id: u64, lifecycle: u64, collected: usize) -> serde_json::Value {
    json!({
        "type": "room_key_export_progress",
        "op_id": op_id,
        "lifecycle": lifecycle,
        "collected": collected,
    })
}

fn result_event(
    op_id: u64,
    lifecycle: u64,
    outcome: Result<usize, &'static str>,
) -> serde_json::Value {
    let (exported, category) = match outcome {
        Ok(n) => (n, ""),
        Err(category) => (0, category),
    };
    json!({
        "type": "room_key_export_result",
        "op_id": op_id,
        "lifecycle": lifecycle,
        "ok": category.is_empty(),
        "exported": exported,
        "category": category,
    })
}

fn start_export(
    handle: &RustClient,
    target: PathBuf,
    passphrase: Secret,
    op_id: u64,
) -> Result<(), String> {
    start_export_scoped(
        handle,
        target,
        passphrase,
        op_id,
        ExportScope::AllRooms,
        Staging::Fallback,
    )
}

fn start_export_scoped(
    handle: &RustClient,
    target: PathBuf,
    passphrase: Secret,
    op_id: u64,
    scope: ExportScope,
    staging: Staging,
) -> Result<(), String> {
    start_export_scoped_with(handle, target, passphrase, op_id, scope, staging, sdk_write)
}

fn start_export_scoped_with<M>(
    handle: &RustClient,
    target: PathBuf,
    passphrase: Secret,
    op_id: u64,
    scope: ExportScope,
    staging: Staging,
    make_write: M,
) -> Result<(), String>
where
    M: FnOnce(matrix_sdk::Client, Secret, ExportScope, Collected) -> ExportWrite + Send + 'static,
{
    precheck(&target, &passphrase.0).map_err(str::to_owned)?;
    let client = require_client(handle).map_err(|_| "not_signed_in".to_owned())?;
    let guard =
        ActiveGuard::acquire(&handle.export_active).ok_or_else(|| "already_running".to_owned())?;
    let events = Arc::clone(&handle.events);
    let progress_events = Arc::clone(&events);
    let timelines = Arc::clone(&handle.timelines);
    let keep_timelines = Arc::clone(&timelines);
    let lifecycle = timelines.lifecycle();
    let on_collected: Collected =
        Box::new(move |n| enqueue(&progress_events, progress_event(op_id, lifecycle, n)));
    let keep = move || keep_timelines.lifecycle_current(lifecycle);
    let done_events = Arc::clone(&events);
    let done_timelines = Arc::clone(&timelines);
    let on_done = move |outcome: Result<usize, &'static str>| {
        let event = result_event(op_id, lifecycle, outcome);
        if let Ok(mut map) = EXPORT_TERMINALS.lock() {
            map.retain(|(id, _)| *id != op_id);
            map.push((op_id, event.to_string()));
        }
        if done_timelines.lifecycle_current(lifecycle) {
            enqueue(&done_events, event);
        }
    };
    match staging {
        Staging::Private(dir) => {
            let write = make_write(client, passphrase, scope, on_collected);
            spawn_detached_export(target, dir, guard, keep, write, on_done)
        }
        other => {
            let write = make_write(client, passphrase, scope, on_collected);
            let export = spawn_export_with_write(
                handle.runtime.handle(),
                target,
                other,
                guard,
                keep,
                write,
                on_done,
            );
            handle.spawn_room_action(async move {
                let _ = export.await;
            });
            Ok(())
        }
    }
}
#[no_mangle]
pub unsafe extern "C" fn mx_rust_export_room_keys(
    ptr: *mut c_void,
    file_path: *const c_char,
    passphrase: *const c_char,
    op_id: u64,
) -> *mut c_char {
    ffi_string(|| {
        let passphrase = Secret(unsafe { cstr_arg(passphrase) }?);
        let handle = unsafe { bridge(ptr)? };
        let file_path = unsafe { cstr_arg(file_path) }?;
        start_export(handle, PathBuf::from(file_path), passphrase, op_id).map(|_| String::new())
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_export_room_keys_strict(
    ptr: *mut c_void,
    file_path: *const c_char,
    staging_dir: *const c_char,
    passphrase: *const c_char,
    op_id: u64,
) -> *mut c_char {
    ffi_string(|| {
        let passphrase = Secret(unsafe { cstr_arg(passphrase) }?);
        let handle = unsafe { bridge(ptr)? };
        let file_path = unsafe { cstr_arg(file_path) }?;
        let staging_dir = unsafe { cstr_arg(staging_dir) }?;
        start_export_scoped(
            handle,
            PathBuf::from(file_path),
            passphrase,
            op_id,
            ExportScope::AllRooms,
            Staging::Private(PathBuf::from(staging_dir)),
        )
        .map(|_| String::new())
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_export_room_keys_scoped_strict(
    ptr: *mut c_void,
    file_path: *const c_char,
    staging_dir: *const c_char,
    passphrase: *const c_char,
    room_ids_json: *const c_char,
    op_id: u64,
) -> *mut c_char {
    ffi_string(|| {
        let passphrase = Secret(unsafe { cstr_arg(passphrase) }?);
        let handle = unsafe { bridge(ptr)? };
        let file_path = unsafe { cstr_arg(file_path) }?;
        let staging_dir = unsafe { cstr_arg(staging_dir) }?;
        let room_ids = unsafe { cstr_arg(room_ids_json) }?;
        let scope = ExportScope::selected(&room_ids)?;
        start_export_scoped(
            handle,
            PathBuf::from(file_path),
            passphrase,
            op_id,
            scope,
            Staging::Private(PathBuf::from(staging_dir)),
        )
        .map(|_| String::new())
    })
}

#[no_mangle]
pub unsafe extern "C" fn mx_rust_export_room_keys_scoped(
    ptr: *mut c_void,
    file_path: *const c_char,
    passphrase: *const c_char,
    room_ids_json: *const c_char,
    op_id: u64,
) -> *mut c_char {
    ffi_string(|| {
        let passphrase = Secret(unsafe { cstr_arg(passphrase) }?);
        let handle = unsafe { bridge(ptr)? };
        let file_path = unsafe { cstr_arg(file_path) }?;
        let room_ids = unsafe { cstr_arg(room_ids_json) }?;
        let scope = ExportScope::selected(&room_ids)?;
        start_export_scoped(
            handle,
            PathBuf::from(file_path),
            passphrase,
            op_id,
            scope,
            Staging::Fallback,
        )
        .map(|_| String::new())
    })
}

/// Removes and returns a completed export terminal for `op_id`, independent of
/// the GUI lifecycle and its handle. Empty means the writer has not stopped yet.
#[no_mangle]
pub unsafe extern "C" fn mx_rust_take_export_terminal(op_id: u64) -> *mut c_char {
    ffi_string(|| {
        let text = EXPORT_TERMINALS
            .lock()
            .ok()
            .and_then(|mut map| {
                map.iter()
                    .position(|(id, _)| *id == op_id)
                    .map(|pos| map.remove(pos).1)
            })
            .unwrap_or_default();
        Ok(text)
    })
}

#[cfg(test)]
mod tests {
    use std::sync::Mutex;

    use matrix_sdk::{
        authentication::matrix::MatrixSession,
        ruma::{
            events::AnyMessageLikeEventContent, room_id, serde::Raw, OwnedDeviceId, OwnedUserId,
        },
        store::RoomLoadSettings,
        Client, SessionMeta, SessionTokens,
    };
    use matrix_sdk_base::crypto::{
        types::events::room::encrypted::EncryptedEvent, DecryptionSettings, EncryptionSettings,
        TrustRequirement,
    };

    use super::*;

    struct Scratch(PathBuf);

    impl Scratch {
        fn new(tag: &str) -> Self {
            let nanos = std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos();
            let dir = std::env::temp_dir().join(format!(
                "lightning-keyexport-{tag}-{}-{nanos}",
                std::process::id()
            ));
            std::fs::create_dir_all(&dir).expect("scratch dir");
            #[cfg(unix)]
            {
                use std::os::unix::fs::PermissionsExt;
                std::fs::set_permissions(&dir, std::fs::Permissions::from_mode(0o700))
                    .expect("private scratch dir");
            }
            Scratch(dir)
        }
    }

    impl Drop for Scratch {
        fn drop(&mut self) {
            let _ = std::fs::remove_dir_all(&self.0);
        }
    }

    async fn client_on_store(store: &Path, device: &str) -> Client {
        let client = Client::builder()
            .homeserver_url("http://127.0.0.1:9")
            .sqlite_store(store, None)
            .build()
            .await
            .expect("client");
        let session = MatrixSession {
            meta: SessionMeta {
                user_id: OwnedUserId::try_from("@me:example.org").expect("user id"),
                device_id: OwnedDeviceId::from(device),
            },
            tokens: SessionTokens {
                access_token: "test-token".to_owned(),
                refresh_token: None,
            },
        };
        client
            .matrix_auth()
            .restore_session(session, RoomLoadSettings::default())
            .await
            .expect("restore");
        client
    }

    async fn encrypted_message(
        client: &Client,
        room: &matrix_sdk::ruma::RoomId,
        body: &str,
    ) -> (Raw<EncryptedEvent>, String) {
        let machine = client.olm_machine_for_testing().await;
        let machine = machine.as_ref().expect("olm machine");
        machine
            .share_room_key(room, std::iter::empty(), EncryptionSettings::default())
            .await
            .expect("session created");
        let content: Raw<AnyMessageLikeEventContent> =
            Raw::from_json_string(json!({ "msgtype": "m.text", "body": body }).to_string())
                .expect("content");
        let encrypted = machine
            .encrypt_room_event_raw(room, "m.room.message", &content)
            .await
            .expect("encrypted");
        let session_id = encrypted
            .encryption_info
            .session_id()
            .expect("megolm session id")
            .to_owned();
        let event = json!({
            "type": "m.room.encrypted",
            "event_id": "$exported:example.org",
            "sender": "@me:example.org",
            "origin_server_ts": 1_700_000_000_000u64,
            "room_id": room.as_str(),
            "content": encrypted.content,
        });
        (
            Raw::from_json_string(event.to_string()).expect("event"),
            session_id,
        )
    }

    fn decryption_settings() -> DecryptionSettings {
        DecryptionSettings {
            sender_device_trust_requirement: TrustRequirement::Untrusted,
        }
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn an_export_imports_into_a_fresh_store_and_decrypts_the_same_messages() {
        let scratch = Scratch::new("roundtrip");
        let room = room_id!("!keys:example.org");
        let source = client_on_store(&scratch.0.join("source"), "SOURCE").await;
        let (event, session_id) = encrypted_message(&source, room, "kept secret").await;

        let file = scratch.0.join("keys.txt");
        let seen = Arc::new(Mutex::new(Vec::new()));
        let seen_in = Arc::clone(&seen);
        let exported = export_to(
            &source,
            &file,
            "correct horse battery staple",
            move |n| seen_in.lock().unwrap().push(n),
            || true,
        )
        .await
        .expect("export");
        assert_eq!(exported, 1, "the one session this store holds");

        let text = std::fs::read_to_string(&file).expect("export written");
        assert!(text.starts_with("-----BEGIN MEGOLM SESSION DATA-----"));
        assert!(text
            .trim_end()
            .ends_with("-----END MEGOLM SESSION DATA-----"));
        assert!(!text.contains(&session_id));
        assert!(!text.contains(room.as_str()));
        let leftovers: Vec<_> = std::fs::read_dir(&scratch.0)
            .unwrap()
            .filter_map(|e| e.ok())
            .map(|e| e.file_name().to_string_lossy().into_owned())
            .filter(|name| name.contains(".partial-"))
            .collect();
        assert!(
            leftovers.is_empty(),
            "staging file left behind: {leftovers:?}"
        );

        let target = client_on_store(&scratch.0.join("target"), "TARGET").await;
        {
            let machine = target.olm_machine_for_testing().await;
            let machine = machine.as_ref().expect("olm machine");
            assert!(
                machine
                    .decrypt_room_event(&event, room, &decryption_settings())
                    .await
                    .is_err(),
                "the fresh store must not be able to decrypt before the import"
            );
        }
        let import = target
            .encryption()
            .import_room_keys(file.clone(), "correct horse battery staple")
            .await
            .expect("import");
        assert_eq!((import.imported_count, import.total_count), (1, 1));
        let imported_sessions: Vec<String> = import
            .keys
            .get(room)
            .map(|by_sender| by_sender.values().flatten().cloned().collect())
            .unwrap_or_default();
        assert_eq!(imported_sessions, vec![session_id]);

        let machine = target.olm_machine_for_testing().await;
        let machine = machine.as_ref().expect("olm machine");
        let decrypted = machine
            .decrypt_room_event(&event, room, &decryption_settings())
            .await
            .expect("decrypts after the import");
        let plain = decrypted.event.json().get().to_owned();
        assert!(plain.contains("kept secret"), "same message, same key");
    }

    #[cfg(unix)]
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn the_export_file_is_private_and_a_wrong_passphrase_cannot_read_it() {
        use std::os::unix::fs::PermissionsExt;
        let scratch = Scratch::new("private");
        let room = room_id!("!keys:example.org");
        let source = client_on_store(&scratch.0.join("source"), "SOURCE").await;
        encrypted_message(&source, room, "x").await;
        let file = scratch.0.join("keys.txt");
        export_to(&source, &file, "right", |_| {}, || true)
            .await
            .expect("export");
        let mode = std::fs::metadata(&file).unwrap().permissions().mode() & 0o777;
        assert_eq!(mode, 0o600, "owner-only, whatever the umask");

        let target = client_on_store(&scratch.0.join("target"), "TARGET").await;
        assert!(target
            .encryption()
            .import_room_keys(file, "wrong")
            .await
            .is_err());
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn an_existing_file_is_replaced_whole_or_not_at_all() {
        let scratch = Scratch::new("replace");
        let source = client_on_store(&scratch.0.join("source"), "SOURCE").await;
        encrypted_message(&source, room_id!("!a:example.org"), "x").await;
        let file = scratch.0.join("keys.txt");
        std::fs::write(&file, "previous export").unwrap();

        assert_eq!(
            export_to(&source, &file, "", |_| {}, || true).await,
            Err("empty_passphrase")
        );
        assert_eq!(std::fs::read_to_string(&file).unwrap(), "previous export");

        export_to(&source, &file, "pass", |_| {}, || true)
            .await
            .expect("export");
        assert!(std::fs::read_to_string(&file)
            .unwrap()
            .starts_with("-----BEGIN MEGOLM SESSION DATA-----"));
    }

    #[test]
    fn refusals_need_no_session_and_name_their_reason() {
        let scratch = Scratch::new("refuse");
        let file = scratch.0.join("keys.txt");
        assert_eq!(precheck(&file, ""), Err("empty_passphrase"));
        assert_eq!(precheck(Path::new(""), "p"), Err("invalid_path"));
        assert_eq!(
            precheck(&scratch.0, "p"),
            Err("invalid_path"),
            "a directory"
        );
        assert_eq!(
            precheck(&scratch.0.join("missing").join("keys.txt"), "p"),
            Err("invalid_path"),
            "a parent that does not exist"
        );
        assert_eq!(precheck(&file, "p"), Ok(()));
    }

    fn partial_files(dir: &Path) -> Vec<String> {
        std::fs::read_dir(dir)
            .unwrap()
            .filter_map(|e| e.ok())
            .map(|e| e.file_name().to_string_lossy().into_owned())
            .filter(|name| name.contains(".partial-"))
            .collect()
    }

    fn digest(path: &Path) -> u64 {
        use std::hash::{Hash, Hasher};
        let bytes = std::fs::read(path).unwrap();
        let mut hasher = std::collections::hash_map::DefaultHasher::new();
        bytes.hash(&mut hasher);
        hasher.finish()
    }

    #[cfg(target_os = "linux")]
    fn private_staging_dir(scratch: &Scratch) -> PathBuf {
        use std::os::unix::fs::PermissionsExt;
        let dir = scratch.0.join("stage");
        std::fs::create_dir(&dir).unwrap();
        std::fs::set_permissions(&dir, std::fs::Permissions::from_mode(0o700)).unwrap();
        dir
    }

    #[cfg(target_os = "linux")]
    fn strict_owner(
        target: PathBuf,
        stage_dir: PathBuf,
        wanted: Arc<AtomicBool>,
        flush: impl FnOnce(&Path) -> Result<(), &'static str> + Send + 'static,
        started: tokio::sync::oneshot::Sender<()>,
        release: tokio::sync::oneshot::Receiver<()>,
    ) -> impl std::future::Future<Output = Result<usize, &'static str>> + Send {
        export_strict_with(
            target,
            stage_dir,
            create_private,
            flush,
            move || wanted.load(Ordering::SeqCst),
            |path| async move {
                std::fs::write(&path, "staged export").unwrap();
                let _ = started.send(());
                let _ = release.await;
                Ok::<usize, &'static str>(1)
            },
        )
    }

    #[cfg(target_os = "linux")]
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_strict_export_that_cannot_stage_leaves_an_existing_target_alone() {
        let scratch = Scratch::new("strict-refuse");
        let target = scratch.0.join("keys.txt");
        std::fs::write(&target, "previous export").unwrap();
        let before = digest(&target);
        let stage_dir = private_staging_dir(&scratch);
        let writer_ran = Arc::new(AtomicBool::new(false));
        let writer_ran_in = Arc::clone(&writer_ran);

        let outcome = run_export(
            &target,
            Staging::Private(stage_dir.clone()),
            |_| Err(io::Error::from(io::ErrorKind::PermissionDenied)),
            || true,
            None,
            |_| Ok::<(), &'static str>(()),
            move |_| {
                writer_ran_in.store(true, Ordering::SeqCst);
                async { Ok::<usize, &'static str>(1) }
            },
        )
        .await;

        assert_eq!(outcome, Err("permission_denied"));
        assert!(
            !writer_ran.load(Ordering::SeqCst),
            "the SDK writer must not start without private staging"
        );
        assert_eq!(digest(&target), before);
        assert_eq!(std::fs::read_to_string(&target).unwrap(), "previous export");
        assert!(partial_files(&stage_dir).is_empty());
    }

    #[cfg(target_os = "linux")]
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_strict_export_refuses_an_unprotected_stage_before_the_writer_runs() {
        use std::os::unix::fs::PermissionsExt;
        let scratch = Scratch::new("strict-unprotected");
        let target = scratch.0.join("keys.txt");
        std::fs::write(&target, "previous export").unwrap();
        let before = digest(&target);
        let stage_dir = scratch.0.join("stage");
        std::fs::create_dir(&stage_dir).unwrap();
        std::fs::set_permissions(&stage_dir, std::fs::Permissions::from_mode(0o755)).unwrap();
        let created = Arc::new(AtomicBool::new(false));
        let created_in = Arc::clone(&created);
        let writer_ran = Arc::new(AtomicBool::new(false));
        let writer_ran_in = Arc::clone(&writer_ran);

        let outcome = run_export(
            &target,
            Staging::Private(stage_dir.clone()),
            move |_| {
                created_in.store(true, Ordering::SeqCst);
                Err(io::Error::from(io::ErrorKind::PermissionDenied))
            },
            || true,
            None,
            |_| Ok::<(), &'static str>(()),
            move |_| {
                writer_ran_in.store(true, Ordering::SeqCst);
                async { Ok::<usize, &'static str>(1) }
            },
        )
        .await;

        assert_eq!(outcome, Err("permission_denied"));
        assert!(
            !created.load(Ordering::SeqCst),
            "the stage file is never created"
        );
        assert!(!writer_ran.load(Ordering::SeqCst));
        assert_eq!(digest(&target), before);
        assert!(partial_files(&stage_dir).is_empty());
    }

    #[cfg(target_os = "linux")]
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_strict_export_refuses_a_substituted_stage_before_the_writer_runs() {
        let scratch = Scratch::new("strict-substituted");
        let target = scratch.0.join("keys.txt");
        std::fs::write(&target, "previous export").unwrap();
        let before = digest(&target);
        let stage_dir = private_staging_dir(&scratch);
        let writer_ran = Arc::new(AtomicBool::new(false));
        let writer_ran_in = Arc::clone(&writer_ran);

        let outcome = run_export(
            &target,
            Staging::Private(stage_dir.clone()),
            |path| std::os::unix::fs::symlink("planted", path),
            || true,
            None,
            |_| Ok::<(), &'static str>(()),
            move |_| {
                writer_ran_in.store(true, Ordering::SeqCst);
                async { Ok::<usize, &'static str>(1) }
            },
        )
        .await;

        assert_eq!(outcome, Err("permission_denied"));
        assert!(!writer_ran.load(Ordering::SeqCst));
        assert_eq!(digest(&target), before);
        let entries = partial_files(&stage_dir);
        assert_eq!(entries.len(), 1, "the unowned planted link is preserved");
        assert!(std::fs::symlink_metadata(stage_dir.join(&entries[0]))
            .unwrap()
            .file_type()
            .is_symlink());
    }

    #[cfg(target_os = "linux")]
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_replaced_stage_entry_never_receives_key_output_or_publication() {
        let scratch = Scratch::new("strict-replaced");
        let target = scratch.0.join("keys.txt");
        std::fs::write(&target, "previous export").unwrap();
        let before = digest(&target);
        let stage_dir = private_staging_dir(&scratch);
        let stage_file = Arc::new(Mutex::new(None::<PathBuf>));
        let stage_file_in = Arc::clone(&stage_file);
        let stage_file_writer = Arc::clone(&stage_file);
        let stage_dir_in = stage_dir.clone();

        let outcome = export_strict_with(
            target.clone(),
            stage_dir.clone(),
            move |path: &Path| {
                *stage_file_in.lock().unwrap() =
                    Some(stage_dir_in.join(path.file_name().unwrap()));
                create_private(path)
            },
            |_| Ok::<(), &'static str>(()),
            || true,
            move |write_path| {
                let stage = stage_file_writer
                    .lock()
                    .unwrap()
                    .clone()
                    .expect("stage path");
                std::fs::remove_file(&stage).unwrap();
                std::fs::write(&stage, "replacement entry").unwrap();
                std::fs::write(&write_path, "key output").unwrap();
                async { Ok::<usize, &'static str>(1) }
            },
        )
        .await;

        assert_eq!(outcome, Err("permission_denied"));
        assert_eq!(digest(&target), before);
        assert_eq!(std::fs::read_to_string(&target).unwrap(), "previous export");
        let stage = stage_file.lock().unwrap().clone().unwrap();
        assert_eq!(
            std::fs::read_to_string(&stage).unwrap(),
            "replacement entry"
        );
        assert!(!std::fs::read_to_string(&stage)
            .unwrap()
            .contains("key output"));
        assert_eq!(
            partial_files(&stage_dir).len(),
            1,
            "only the replacement entry remains"
        );
        assert!(stage_dir.exists());
    }

    #[cfg(target_os = "linux")]
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_strict_export_publishes_through_the_held_stage() {
        let scratch = Scratch::new("strict-publish");
        let target = scratch.0.join("keys.txt");
        std::fs::write(&target, "previous export").unwrap();
        let stage_dir = private_staging_dir(&scratch);

        let outcome = export_strict_with(
            target.clone(),
            stage_dir.clone(),
            create_private,
            |_| Ok::<(), &'static str>(()),
            || true,
            |write_path| async move {
                std::fs::write(&write_path, "published keys").unwrap();
                Ok::<usize, &'static str>(1)
            },
        )
        .await;

        assert_eq!(outcome, Ok(1));
        assert_eq!(std::fs::read_to_string(&target).unwrap(), "published keys");
        assert!(partial_files(&stage_dir).is_empty());
        assert!(stage_dir.exists());
    }

    #[cfg(not(target_os = "linux"))]
    #[test]
    fn strict_staging_fails_closed_without_platform_acl_verification() {
        let scratch = Scratch::new("strict-unsupported");
        let target = scratch.0.join("keys.txt");
        let stage_dir = scratch.0.join("stage");
        std::fs::create_dir(&stage_dir).unwrap();
        assert_eq!(
            PrivateStage::prepare(&target, &stage_dir, create_private).map(|_| ()),
            Err("unsupported")
        );
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_stand_alone_export_still_writes_directly_when_staging_cannot_be_created() {
        let scratch = Scratch::new("fallback");
        let target = scratch.0.join("keys.txt");
        std::fs::write(&target, "previous export").unwrap();

        let outcome = run_export(
            &target,
            Staging::Fallback,
            |_| Err(io::Error::from(io::ErrorKind::PermissionDenied)),
            || true,
            None,
            |_| Ok::<(), &'static str>(()),
            |path| async move {
                std::fs::write(&path, "fresh export").unwrap();
                Ok::<usize, &'static str>(1)
            },
        )
        .await;

        assert_eq!(outcome, Ok(1));
        assert_eq!(std::fs::read_to_string(&target).unwrap(), "fresh export");
        assert!(partial_files(&scratch.0).is_empty());
    }

    #[cfg(target_os = "linux")]
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn cancellation_keeps_staging_until_the_writer_stops_then_removes_it() {
        let scratch = Scratch::new("slow-cancel");
        let target = scratch.0.join("keys.txt");
        std::fs::write(&target, "previous export").unwrap();
        let before = digest(&target);
        let stage_dir = private_staging_dir(&scratch);
        let wanted = Arc::new(AtomicBool::new(true));
        let (started_tx, started_rx) = tokio::sync::oneshot::channel();
        let (release_tx, release_rx) = tokio::sync::oneshot::channel();

        let waiter = tokio::spawn(strict_owner(
            target.clone(),
            stage_dir.clone(),
            Arc::clone(&wanted),
            |_| Ok::<(), &'static str>(()),
            started_tx,
            release_rx,
        ));

        started_rx.await.expect("the writer has started");
        assert!(wanted.load(Ordering::SeqCst), "wanted is true at the start");
        assert_eq!(digest(&target), before);
        assert_eq!(
            partial_files(&stage_dir).len(),
            1,
            "staging must persist while the writer owns it"
        );

        wanted.store(false, Ordering::SeqCst);
        assert_eq!(
            partial_files(&stage_dir).len(),
            1,
            "a cancelled waiter must not delete staging under the writer"
        );
        release_tx.send(()).unwrap();
        assert_eq!(waiter.await.unwrap(), Err("cancelled"));
        assert_eq!(digest(&target), before);
        assert!(
            partial_files(&stage_dir).is_empty(),
            "staging is removed once the writer has returned"
        );
        assert!(
            stage_dir.exists(),
            "the caller-owned staging directory is kept"
        );
    }

    #[cfg(target_os = "linux")]
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn an_aborted_waiter_leaves_the_strict_writer_owner_to_clean_up() {
        let scratch = Scratch::new("abort-strict");
        let target = scratch.0.join("keys.txt");
        std::fs::write(&target, "previous export").unwrap();
        let before = digest(&target);
        let stage_dir = private_staging_dir(&scratch);
        let wanted = Arc::new(AtomicBool::new(true));
        let (started_tx, started_rx) = tokio::sync::oneshot::channel();
        let (release_tx, release_rx) = tokio::sync::oneshot::channel();

        let waiter = tokio::spawn(strict_owner(
            target.clone(),
            stage_dir.clone(),
            Arc::clone(&wanted),
            |_| Ok::<(), &'static str>(()),
            started_tx,
            release_rx,
        ));
        started_rx.await.expect("the writer has started");
        assert_eq!(digest(&target), before);
        assert_eq!(partial_files(&stage_dir).len(), 1);

        waiter.abort();
        let _ = waiter.await;
        assert!(
            wanted.load(Ordering::SeqCst),
            "the external lifecycle predicate is untouched"
        );
        assert_eq!(
            partial_files(&stage_dir).len(),
            1,
            "the detached owner still holds staging after the waiter is aborted"
        );
        assert_eq!(digest(&target), before);

        release_tx.send(()).unwrap();
        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(10);
        while !partial_files(&stage_dir).is_empty() {
            assert!(
                std::time::Instant::now() < deadline,
                "the detached owner did not remove staging after the writer exited"
            );
            tokio::time::sleep(std::time::Duration::from_millis(10)).await;
        }
        assert_eq!(
            digest(&target),
            before,
            "a cancelled export never publishes"
        );
    }

    #[cfg(target_os = "linux")]
    #[tokio::test(flavor = "multi_thread", worker_threads = 4)]
    async fn an_aborted_waiter_during_flush_cancels_publication() {
        let scratch = Scratch::new("abort-flush");
        let target = scratch.0.join("keys.txt");
        std::fs::write(&target, "previous export").unwrap();
        let before = digest(&target);
        let stage_dir = private_staging_dir(&scratch);
        let wanted = Arc::new(AtomicBool::new(true));
        let barrier = Arc::new(std::sync::Barrier::new(2));
        let flush_barrier = Arc::clone(&barrier);
        let (flush_started_tx, flush_started_rx) = tokio::sync::oneshot::channel();

        let waiter = tokio::spawn(export_strict_with(
            target.clone(),
            stage_dir.clone(),
            create_private,
            move |_path: &Path| {
                let _ = flush_started_tx.send(());
                flush_barrier.wait();
                Ok(())
            },
            {
                let wanted = Arc::clone(&wanted);
                move || wanted.load(Ordering::SeqCst)
            },
            |path| async move {
                std::fs::write(&path, "staged export").unwrap();
                Ok::<usize, &'static str>(1)
            },
        ));

        flush_started_rx.await.expect("the flush has started");
        assert!(wanted.load(Ordering::SeqCst), "external keep is still true");
        assert_eq!(partial_files(&stage_dir).len(), 1);
        assert_eq!(digest(&target), before);

        waiter.abort();
        let _ = waiter.await;
        assert!(wanted.load(Ordering::SeqCst));
        barrier.wait();

        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(10);
        while !partial_files(&stage_dir).is_empty() {
            assert!(
                std::time::Instant::now() < deadline,
                "staging was not removed after the held flush"
            );
            tokio::time::sleep(std::time::Duration::from_millis(10)).await;
        }
        assert_eq!(digest(&target), before, "a dropped waiter never publishes");
    }

    #[cfg(target_os = "linux")]
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_strict_flush_error_removes_staging_without_publishing() {
        let scratch = Scratch::new("strict-flush-error");
        let target = scratch.0.join("keys.txt");
        std::fs::write(&target, "previous export").unwrap();
        let before = digest(&target);
        let stage_dir = private_staging_dir(&scratch);

        let outcome = export_strict_with(
            target.clone(),
            stage_dir.clone(),
            create_private,
            |_| Err("disk_full"),
            || true,
            |path| async move {
                std::fs::write(&path, "staged export").unwrap();
                Ok::<usize, &'static str>(1)
            },
        )
        .await;

        assert_eq!(outcome, Err("disk_full"));
        assert_eq!(digest(&target), before);
        assert_eq!(std::fs::read_to_string(&target).unwrap(), "previous export");
        assert!(partial_files(&stage_dir).is_empty());
        assert!(stage_dir.exists(), "only owned staging is removed");
    }

    fn take_export_terminal(op_id: u64) -> String {
        let ptr = unsafe { mx_rust_take_export_terminal(op_id) };
        if ptr.is_null() {
            return String::new();
        }
        let text = unsafe { std::ffi::CStr::from_ptr(ptr) }
            .to_string_lossy()
            .into_owned();
        unsafe { crate::mx_rust_free_cstring(ptr) };
        text
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn a_retired_handle_writer_publishes_one_terminal_after_it_stops() {
        let scratch = Scratch::new("retired-writer");
        let stage_dir = private_staging_dir(&scratch);
        let target = scratch.0.join("keys.txt");
        std::fs::write(&target, "previous export").unwrap();

        let store = scratch.0.join("store");
        let client = {
            let runtime = tokio::runtime::Builder::new_current_thread()
                .enable_all()
                .build()
                .expect("client runtime");
            runtime.block_on(client_on_store(&store, "RETIRED"))
        };
        let handle = Box::new(RustClient::new(store.clone()).expect("handle"));
        *handle.client.lock().unwrap() = Some(client.clone());
        {
            // The writer's Client clone is what keeps this owner's store open.
            let mut probe = crate::storeclose::StoreProbe::default();
            probe.set_owner(Some(&*handle as *const RustClient as usize));
            probe.attach_client(&client);
            crate::storeclose::register(&store, probe);
        }
        drop(client);
        let token = handle.serial;

        let op_id = 9_300_017;
        let (started_tx, started_rx) = std::sync::mpsc::channel();
        let (release_tx, release_rx) = tokio::sync::oneshot::channel::<()>();
        start_export_scoped_with(
            &handle,
            target.clone(),
            Secret("pass".to_owned()),
            op_id,
            ExportScope::AllRooms,
            Staging::Private(stage_dir.clone()),
            move |client, _secret, _scope, _collected| {
                Box::new(move |path| {
                    Box::pin(async move {
                        // The writer holds the client and parks on the async
                        // runtime, so a runtime shutdown really drops it.
                        let _client = client;
                        std::fs::write(&path, "staged export").expect("stage write");
                        let _ = started_tx.send(());
                        let _ = release_rx.await;
                        Ok::<usize, &'static str>(1)
                    })
                })
            },
        )
        .expect("export started");

        started_rx
            .recv_timeout(std::time::Duration::from_secs(10))
            .expect("the held writer has started");
        assert_eq!(partial_files(&stage_dir).len(), 1);
        assert_eq!(std::fs::read_to_string(&target).unwrap(), "previous export");

        // Retiring the handle shuts its own runtime down. The writer owns a
        // different thread and runtime, so it keeps running past the bounded
        // store wait, and its store ownership stays unresolved until the
        // probes actually die.
        let released = crate::retire_bridge_tagged(handle, Some(token));
        assert!(!released.closed);
        assert!(
            released.waited_ms >= crate::RETIRE_STORE_RELEASE_WAIT_MS,
            "the retire wait must be bounded and past its budget: {released:?}"
        );
        assert!(take_export_terminal(op_id).is_empty());
        assert_eq!(
            partial_files(&stage_dir).len(),
            1,
            "staging survives the retired handle"
        );
        assert_eq!(
            crate::storeclose::release_state(token),
            0,
            "the owner stays held while its writer runs"
        );
        assert_eq!(
            crate::storeclose::any_held_path(&store),
            1,
            "deletion stays blocked while the store is held"
        );

        let _ = release_tx.send(());
        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(10);
        let terminal = loop {
            let terminal = take_export_terminal(op_id);
            if !terminal.is_empty() {
                break terminal;
            }
            assert!(
                std::time::Instant::now() < deadline,
                "no terminal after the writer stopped"
            );
            std::thread::sleep(std::time::Duration::from_millis(10));
        };
        // The retiring handle bumped the lifecycle, so the writer must not
        // publish; it still has to report and clean its own staging.
        assert!(terminal.contains("\"ok\":false"), "{terminal}");
        assert!(
            terminal.contains("\"category\":\"cancelled\""),
            "{terminal}"
        );
        assert_eq!(std::fs::read_to_string(&target).unwrap(), "previous export");
        assert!(partial_files(&stage_dir).is_empty());
        assert!(
            take_export_terminal(op_id).is_empty(),
            "the terminal is durable and taken exactly once"
        );

        // Only the actual probe death releases the owner record; the terminal
        // above is never used as the proof.
        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(10);
        loop {
            match crate::storeclose::release_state(token) {
                1 => break,
                0 => {}
                other => panic!("unexpected release state {other}"),
            }
            assert!(
                std::time::Instant::now() < deadline,
                "the owner record was never released after the store closed"
            );
            std::thread::sleep(std::time::Duration::from_millis(10));
        }
        assert_eq!(crate::storeclose::release_state(token), -1);
        assert_eq!(
            crate::storeclose::any_held_path(&store),
            0,
            "authorized deletion can proceed after the real close"
        );
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn aborting_the_awaiting_task_never_cancels_the_export_or_its_cleanup() {
        let scratch = Scratch::new("abort");
        let source = client_on_store(&scratch.0.join("source"), "SOURCE").await;
        encrypted_message(&source, room_id!("!a:example.org"), "x").await;
        let file = scratch.0.join("keys.txt");

        let (done_tx, done_rx) = tokio::sync::oneshot::channel();
        let export = spawn_export(
            &tokio::runtime::Handle::current(),
            source.clone(),
            file.clone(),
            Secret("pass".to_owned()),
            ExportScope::AllRooms,
            (),
            |_| {},
            || true,
            move |outcome| {
                let _ = done_tx.send(outcome);
            },
        );
        let awaiting = tokio::spawn(async move {
            let _ = export.await;
        });
        awaiting.abort();
        let outcome = tokio::time::timeout(std::time::Duration::from_secs(60), done_rx)
            .await
            .expect("the export finishes although its awaiting task was aborted")
            .expect("outcome delivered");
        assert_eq!(outcome, Ok(1));
        assert!(std::fs::read_to_string(&file)
            .unwrap()
            .starts_with("-----BEGIN MEGOLM SESSION DATA-----"));
        assert!(
            partial_files(&scratch.0).is_empty(),
            "{:?}",
            partial_files(&scratch.0)
        );
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mode = std::fs::metadata(&file).unwrap().permissions().mode() & 0o777;
            assert_eq!(mode, 0o600);
        }
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn an_export_whose_session_ended_leaves_no_file() {
        let scratch = Scratch::new("ended");
        let source = client_on_store(&scratch.0.join("source"), "SOURCE").await;
        encrypted_message(&source, room_id!("!a:example.org"), "x").await;
        let file = scratch.0.join("keys.txt");
        assert_eq!(
            export_to(&source, &file, "pass", |_| {}, || false).await,
            Err("cancelled")
        );
        assert!(!file.exists());
        assert!(partial_files(&scratch.0).is_empty());

        std::fs::write(&file, "previous export").unwrap();
        assert_eq!(
            export_to(&source, &file, "pass", |_| {}, || false).await,
            Err("cancelled")
        );
        assert_eq!(std::fs::read_to_string(&file).unwrap(), "previous export");
        assert!(partial_files(&scratch.0).is_empty());
    }

    #[cfg(unix)]
    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_direct_write_creates_the_target_private() {
        use std::os::unix::fs::PermissionsExt;
        let scratch = Scratch::new("direct");
        let source = client_on_store(&scratch.0.join("source"), "SOURCE").await;
        encrypted_message(&source, room_id!("!a:example.org"), "x").await;
        let file = scratch.0.join("keys.txt");
        let exported = export_with(&source, &file, "pass", |_| {}, || true, Staging::Direct)
            .await
            .expect("export");
        assert_eq!(exported, 1);
        let mode = std::fs::metadata(&file).unwrap().permissions().mode() & 0o777;
        assert_eq!(mode, 0o600);
        assert!(std::fs::read_to_string(&file)
            .unwrap()
            .starts_with("-----BEGIN MEGOLM SESSION DATA-----"));
    }

    #[test]
    fn a_staging_file_is_hidden_beside_the_target_and_never_the_target() {
        let target = Path::new("/home/u/keys.txt");
        let staged = staging_path(target).unwrap();
        assert_eq!(staged.parent(), target.parent());
        let leaf = staged.file_name().unwrap().to_string_lossy().into_owned();
        assert!(leaf.starts_with(".keys.txt.partial-"), "{leaf}");
        assert_ne!(staged, target);
    }

    #[test]
    fn io_errors_map_to_categories_the_ui_can_explain() {
        use io::ErrorKind as K;
        assert_eq!(
            io_category(&io::Error::from(K::PermissionDenied)),
            "permission_denied"
        );
        assert_eq!(io_category(&io::Error::from(K::StorageFull)), "disk_full");
        assert_eq!(io_category(&io::Error::from(K::NotFound)), "invalid_path");
        assert_eq!(
            io_category(&io::Error::from(K::Interrupted)),
            "write_failed"
        );
    }

    #[test]
    fn events_carry_counts_and_a_category_only() {
        let progress = progress_event(7, 3, 1000).to_string();
        let done = result_event(7, 3, Ok(1234)).to_string();
        let failed = result_event(7, 3, Err("disk_full")).to_string();
        for event in [&progress, &done, &failed] {
            let value: serde_json::Value = serde_json::from_str(event).unwrap();
            let keys: Vec<&str> = value
                .as_object()
                .unwrap()
                .keys()
                .map(String::as_str)
                .collect();
            for key in keys {
                assert!(
                    [
                        "type",
                        "op_id",
                        "lifecycle",
                        "collected",
                        "ok",
                        "exported",
                        "category"
                    ]
                    .contains(&key),
                    "unexpected field {key} in {event}"
                );
            }
        }
        assert!(done.contains("\"exported\":1234") && done.contains("\"ok\":true"));
        assert!(failed.contains("\"category\":\"disk_full\"") && failed.contains("\"ok\":false"));
    }

    #[test]
    fn an_empty_or_malformed_selection_is_refused_rather_than_exporting_all() {
        assert_eq!(
            ExportScope::selected("[]"),
            Err("empty_selection".to_owned())
        );
        assert_eq!(
            ExportScope::selected("not json"),
            Err("invalid_room_ids".to_owned())
        );
        assert_eq!(
            ExportScope::selected(r#"["not-a-room"]"#),
            Err("invalid_room_ids".to_owned())
        );
        let duplicated =
            ExportScope::selected(r#"["!a:example.org","!a:example.org"]"#).expect("deduplicated");
        assert_eq!(
            duplicated,
            ExportScope::SelectedRooms(std::collections::HashSet::from([
                "!a:example.org".to_owned()
            ]))
        );
        assert!(duplicated.includes(room_id!("!a:example.org")));
        assert!(!duplicated.includes(room_id!("!b:example.org")));
        assert!(ExportScope::AllRooms.includes(room_id!("!b:example.org")));
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_selected_export_contains_only_the_chosen_rooms() {
        let scratch = Scratch::new("selected");
        let source = client_on_store(&scratch.0.join("source"), "SOURCE").await;
        let room_a = room_id!("!a:example.org");
        let room_b = room_id!("!b:example.org");
        let (event_a, session_a) = encrypted_message(&source, room_a, "in A").await;
        let (event_b, _) = encrypted_message(&source, room_b, "in B").await;

        let file = scratch.0.join("keys.txt");
        let scope = ExportScope::selected(r#"["!a:example.org"]"#).expect("scope");
        let exported = export_selected_to(&source, &file, "pass", scope, |_| {}, || true)
            .await
            .expect("export");
        assert_eq!(exported, 1, "only A's session is selected");

        let target = client_on_store(&scratch.0.join("target"), "TARGET").await;
        let import = target
            .encryption()
            .import_room_keys(file, "pass")
            .await
            .expect("import");
        assert_eq!((import.imported_count, import.total_count), (1, 1));
        assert_eq!(import.keys.keys().collect::<Vec<_>>(), vec![room_a]);
        let sessions: Vec<String> = import
            .keys
            .get(room_a)
            .map(|by_sender| by_sender.values().flatten().cloned().collect())
            .unwrap_or_default();
        assert_eq!(sessions, vec![session_a]);

        let machine = target.olm_machine_for_testing().await;
        let machine = machine.as_ref().expect("olm machine");
        let decrypted = machine
            .decrypt_room_event(&event_a, room_a, &decryption_settings())
            .await
            .expect("A decrypts");
        assert!(decrypted.event.json().get().contains("in A"));
        assert!(
            machine
                .decrypt_room_event(&event_b, room_b, &decryption_settings())
                .await
                .is_err(),
            "B's session was not exported"
        );
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_duplicate_key_import_reports_zero_new_keys_from_the_export()
    {
        let scratch = Scratch::new("duplicate-import");
        let room = room_id!("!duplicate:example.org");
        let source = client_on_store(&scratch.0.join("source"), "SOURCE").await;
        encrypted_message(&source, room, "x").await;
        let file = scratch.0.join("keys.txt");
        export_to(&source, &file, "pass", |_| {}, || true)
            .await
            .expect("export");

        let target = client_on_store(&scratch.0.join("target"), "TARGET").await;
        let first = target
            .encryption()
            .import_room_keys(file.clone(), "pass")
            .await
            .expect("first import");
        assert_eq!((first.imported_count, first.total_count), (1, 1));
        let duplicate = target
            .encryption()
            .import_room_keys(file, "pass")
            .await
            .expect("duplicate import");
        assert_eq!(
            (duplicate.imported_count, duplicate.total_count),
            (0, 1),
            "a duplicate reports the SDK's zero new keys out of the export's total"
        );
    }

    #[tokio::test(flavor = "multi_thread", worker_threads = 2)]
    async fn a_selection_change_after_start_cannot_broaden_the_export() {
        let scratch = Scratch::new("captured");
        let source = client_on_store(&scratch.0.join("source"), "SOURCE").await;
        let room_a = room_id!("!a:example.org");
        let room_b = room_id!("!b:example.org");
        encrypted_message(&source, room_a, "in A").await;
        encrypted_message(&source, room_b, "in B").await;

        let mut wanted = std::collections::HashSet::from(["!a:example.org".to_owned()]);
        let scope = ExportScope::SelectedRooms(wanted.clone());
        let file = scratch.0.join("keys.txt");
        let export = export_selected_to(&source, &file, "pass", scope, |_| {}, || true);
        wanted.insert("!b:example.org".to_owned());
        let exported = export.await.expect("export");
        assert!(wanted.contains("!b:example.org"), "the live set changed");
        assert_eq!(exported, 1, "the scope was captured before the walk");

        let target = client_on_store(&scratch.0.join("target"), "TARGET").await;
        let import = target
            .encryption()
            .import_room_keys(file, "pass")
            .await
            .expect("import");
        assert_eq!(import.keys.keys().collect::<Vec<_>>(), vec![room_a]);
    }
}
