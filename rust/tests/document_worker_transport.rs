//! Linux qualification of the real helper process spawned by the transport.

#[cfg(target_os = "linux")]
mod linux {
    use std::os::unix::fs::PermissionsExt;

    use matrix_client_rust::document::worker::{DocumentWorker, WorkerError};

    #[test]
    fn doc_worker_transport_child_is_limited_before_start() {
        let helper = env!("CARGO_BIN_EXE_lightning-doc-worker");
        let directory = std::env::temp_dir().join(format!(
            "lightning-doc-worker-limits-{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&directory);
        std::fs::create_dir_all(&directory).unwrap();

        let limits = directory.join("limits.txt");
        let script = directory.join("measure.sh");
        std::fs::write(
            &script,
            format!(
                "#!/bin/sh\nulimit -v > '{}'\nulimit -t >> '{}'\nexec '{}'\n",
                limits.display(),
                limits.display(),
                helper
            ),
        )
        .unwrap();
        std::fs::set_permissions(&script, std::fs::Permissions::from_mode(0o700)).unwrap();

        let mut worker = DocumentWorker::spawn(script.as_os_str(), 11, |_| Ok(()));
        assert_eq!(worker.view_heads(), Err(WorkerError::NoDocument));

        let text = std::fs::read_to_string(&limits).unwrap();
        let mut lines = text.lines().map(str::trim);
        assert_eq!(lines.next(), Some("262144"), "{text}");
        assert_eq!(lines.next(), Some("30"), "{text}");

        drop(worker);
        let _ = std::fs::remove_dir_all(&directory);
    }
}
