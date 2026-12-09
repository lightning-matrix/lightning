//! Credential-free bounded CRDT helper process (D19).

#[cfg(not(test))]
#[path = "../document/mod.rs"]
mod document;

#[cfg(not(test))]
fn main() {
    std::panic::set_hook(Box::new(|_| {}));
    let stdin = std::io::stdin();
    let stdout = std::io::stdout();
    if document::worker::serve(stdin.lock(), stdout.lock()).is_err() {
        std::process::exit(1);
    }
}
