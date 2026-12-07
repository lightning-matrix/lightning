//! Contract for the pinned Automerge version (D19 collaborative documents):
//! UTF-16 indices and cursors, individual change transport, and named
//! historical heads. A compile failure here means the pinned crate or feature
//! no longer supplies the public API the document helper is built on.

use std::str::FromStr;

use automerge::{
    transaction::Transactable, ActorId, AutoCommit, Change, ObjType, ReadDoc, TextEncoding, ROOT,
};

fn actor(id: &str) -> ActorId {
    ActorId::from_str(id).expect("hex test actor")
}

#[test]
fn automerge_contract_utf16_indices_and_cursors() {
    let mut doc = AutoCommit::new().with_actor(actor("616c696365"));
    assert_eq!(doc.text_encoding(), TextEncoding::Utf16CodeUnit);

    let text = doc.put_object(ROOT, "text", ObjType::Text).unwrap();
    // "a😀b" is four UTF-16 code units; the emoji alone occupies two.
    doc.splice_text(&text, 0, 0, "a😀b").unwrap();
    assert_eq!(doc.length(&text), 4);
    assert_eq!(doc.text(&text).unwrap(), "a😀b");

    // Index 3 falls between the emoji and "b" only under UTF-16 indexing.
    doc.splice_text(&text, 3, 0, "!").unwrap();
    assert_eq!(doc.text(&text).unwrap(), "a😀!b");
    let _ = doc.commit();

    let cursor = doc.get_cursor(&text, 1usize, None).unwrap();
    let mut remote = doc.fork().with_actor(actor("626f62"));
    remote.splice_text(&text, 0, 0, "X").unwrap();
    doc.merge(&mut remote).unwrap();
    assert_eq!(doc.text(&text).unwrap(), "Xa😀!b");
    assert_eq!(doc.get_cursor_position(&text, &cursor, None).unwrap(), 2);
}

#[test]
fn automerge_contract_two_replica_merge_and_named_heads() {
    let mut creator = AutoCommit::new().with_actor(actor("616c696365"));
    let text = creator.put_object(ROOT, "text", ObjType::Text).unwrap();

    // The initial document event is one change creating an empty text object.
    let init = creator.get_changes(&[]);
    assert_eq!(init.len(), 1);
    let mut initialized = AutoCommit::new();
    initialized.apply_changes(init).unwrap();
    assert_eq!(initialized.text(&text).unwrap(), "");

    creator.splice_text(&text, 0, 0, "hello").unwrap();
    let base = creator.get_heads();

    let mut replica = creator.fork().with_actor(actor("626f62"));
    replica.splice_text(&text, 0, 0, "say ").unwrap();

    creator.splice_text(&text, 5, 0, " world").unwrap();
    let creator_head = creator.get_heads();
    let replica_head = replica.get_heads();

    creator.merge(&mut replica).unwrap();
    assert_eq!(creator.text(&text).unwrap(), "say hello world");

    // Change hashes name historical states, exactly as document versions do.
    assert_eq!(creator.text_at(&text, &base).unwrap(), "hello");
    assert_eq!(creator.text_at(&text, &creator_head).unwrap(), "hello world");
    assert_eq!(creator.text_at(&text, &replica_head).unwrap(), "say hello");

    assert_eq!(creator.get_changes(&[]).len(), 4);
    for head in creator.get_heads() {
        let change = creator.get_change_by_hash(&head).unwrap();
        assert_eq!(change.hash(), head);
        assert!(change.seq() >= 1);
    }
    assert!(!creator.get_change_by_hash(&creator_head[0]).unwrap().deps().is_empty());
}

#[test]
fn automerge_contract_change_transport_roundtrip() {
    let mut creator = AutoCommit::new().with_actor(actor("616c696365"));
    let text = creator.put_object(ROOT, "text", ObjType::Text).unwrap();
    let _ = creator.commit();
    creator.splice_text(&text, 0, 0, "hello").unwrap();

    let changes = creator.get_changes(&[]);
    assert_eq!(changes.len(), 2);
    let mut replica = AutoCommit::new();
    replica.apply_changes(changes.clone()).unwrap();
    assert_eq!(replica.text(&text).unwrap(), "hello");

    let edit = changes
        .iter()
        .find(|change| !change.deps().is_empty())
        .unwrap()
        .clone();
    let decoded = Change::from_bytes(edit.raw_bytes().to_vec()).unwrap();
    assert_eq!(decoded.hash(), edit.hash());
    replica.apply_changes(vec![decoded]).unwrap();
    assert_eq!(replica.text(&text).unwrap(), "hello");

    let heads = replica.get_heads();
    assert_eq!(heads.len(), 1);
    let saved = replica.save();
    let mut loaded = AutoCommit::load(&saved).unwrap();
    assert_eq!(loaded.text(&text).unwrap(), "hello");
    assert_eq!(loaded.get_heads(), heads);
}
