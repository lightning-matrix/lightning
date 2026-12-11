
use serde_json::{json, Value};
use std::collections::HashMap;

#[derive(Debug, Clone, PartialEq)]
pub(crate) struct MediaEntry {
    pub event_id: String,
    pub sender: String,
    pub ts_ms: u64,
    pub kind: String,
    pub body: String,
    pub filename: String,
    pub mimetype: String,
    pub size: u64,
    pub width: u64,
    pub height: u64,
    pub duration_ms: u64,
    pub mxc: String,
    pub thumbnail_mxc: String,
    pub encrypted: bool,
    pub url: String,
    pub host: String,
    pub gif: bool,
    pub spoiler: bool,
    /// The bridge caches bytes per key, so an edited file needs a key of its own.
    pub media_key: String,
}

#[derive(Debug, Clone, PartialEq)]
pub(crate) struct MediaEdit {
    pub event_id: String,
    pub ts: u64,
    pub sender: String,
    pub new_content: Value,
    pub encrypted: bool,
}

/// Edits seen so far in a walk, by the id of the event they replace: the
/// newest per sender, since who may edit is known only once the original
/// arrives. A backward walk meets replacements before their original.
#[derive(Debug, Clone, Default)]
pub(crate) struct PendingEdits {
    by_target: HashMap<String, Vec<MediaEdit>>,
    held: usize,
}

#[cfg(test)]
impl PendingEdits {
    pub(crate) fn new() -> Self {
        Self::default()
    }
    pub(crate) fn len(&self) -> usize {
        self.held
    }
    pub(crate) fn is_empty(&self) -> bool {
        self.held == 0
    }
}

/// Candidates held across all targets; a new sender past it is refused.
pub(crate) const MAX_PENDING_EDITS: usize = 4096;

impl MediaEntry {
    pub(crate) fn to_json(&self) -> Value {
        json!({
            "event_id": self.event_id,
            "sender": self.sender,
            "ts_ms": self.ts_ms,
            "kind": self.kind,
            "body": self.body,
            "filename": self.filename,
            "mimetype": self.mimetype,
            "size": self.size,
            "width": self.width,
            "height": self.height,
            "duration_ms": self.duration_ms,
            "mxc": self.mxc,
            "thumbnail_mxc": self.thumbnail_mxc,
            "encrypted": self.encrypted,
            "media_key": self.media_key,
            "url": self.url,
            "host": self.host,
            "gif": self.gif,
            "spoiler": self.spoiler,
        })
    }
}

#[derive(Debug, Default, PartialEq)]
pub(crate) struct Scanned {
    pub entries: Vec<MediaEntry>,
    pub undecryptable: bool,
    /// An attachment's content with its winning edit applied: what to fetch.
    pub attachment: Option<Value>,
}

/// An `mxc://` URI and nothing else. `url` is remote text that becomes a
/// fetch; an http(s) value would be an unauthenticated download of someone
/// else's choosing, so non-mxc values are dropped.
fn mxc_only(value: Option<&Value>) -> String {
    value
        .and_then(|v| v.as_str())
        .filter(|s| s.starts_with("mxc://") && s.len() > "mxc://".len())
        .unwrap_or_default()
        .to_owned()
}

fn number(value: Option<&Value>, key: &str) -> u64 {
    value
        .and_then(|v| v.get(key))
        .and_then(|v| v.as_u64())
        .unwrap_or(0)
}

fn media_kind(msgtype: &str, content: &Value) -> Option<&'static str> {
    match msgtype {
        "m.image" => Some("image"),
        "m.video" => Some("video"),
        "m.audio" => {
            let voice = content.get("org.matrix.msc3245.voice").is_some()
                || content.get("m.voice").is_some();
            Some(if voice { "voice" } else { "audio" })
        }
        "m.file" => Some("file"),
        "m.sticker" => Some("sticker"),
        _ => None,
    }
}

pub(crate) const MAX_LINKS_PER_EVENT: usize = 16;
const MAX_URL_LEN: usize = 2048;

pub(crate) fn extract_urls(body: &str) -> Vec<String> {
    let mut found = Vec::new();
    let bytes = body.as_bytes();
    let mut i = 0usize;
    while i < bytes.len() && found.len() < MAX_LINKS_PER_EVENT {
        let rest = &body[i..];
        let start = match rest.find("http") {
            Some(p) => i + p,
            None => break,
        };
        let tail = &body[start..];
        if !(tail.starts_with("http://") || tail.starts_with("https://")) {
            i = start + 4;
            continue;
        }
        let end = tail
            .find(char::is_whitespace)
            .map(|p| start + p)
            .unwrap_or(body.len());
        let mut url = &body[start..end];
        if url.len() > MAX_URL_LEN {
            i = end;
            continue;
        }
        url = url.trim_end_matches(|c| matches!(c, '.' | ',' | ')' | ']' | '>' | '"' | '\'' | ';' | ':' | '!' | '?'));
        if url.len() > "https://".len() {
            let owned = url.to_owned();
            if !found.contains(&owned) {
                found.push(owned);
            }
        }
        i = end.max(start + 1);
    }
    found
}

pub(crate) fn host_of(url: &str) -> String {
    let after = match url.find("://") {
        Some(p) => &url[p + 3..],
        None => return String::new(),
    };
    let end = after
        .find(|c| matches!(c, '/' | '?' | '#'))
        .unwrap_or(after.len());
    let authority = &after[..end];
    // Strip userinfo, where lookalike hosts hide: "https://example.org@evil.test/"
    // is evil.test.
    let hostport = match authority.rfind('@') {
        Some(p) => &authority[p + 1..],
        None => authority,
    };
    let host = if hostport.starts_with('[') {
        match hostport.find(']') {
            Some(p) => &hostport[..=p],
            None => hostport,
        }
    } else {
        match hostport.rfind(':') {
            Some(p) => &hostport[..p],
            None => hostport,
        }
    };
    host.to_ascii_lowercase()
}

#[cfg(test)]
pub(crate) fn stored_media_from_event(value: &Value) -> Option<crate::timeline::StoredMedia> {
    stored_media_from_content(value.get("content")?)
}

pub(crate) fn stored_media_from_content(content: &Value) -> Option<crate::timeline::StoredMedia> {
    use matrix_sdk::ruma::events::room::{EncryptedFile, MediaSource};
    use matrix_sdk::ruma::OwnedMxcUri;
    fn source_of(container: &Value, file_key: &str, url_key: &str) -> Option<MediaSource> {
        if let Some(file) = container.get(file_key).filter(|f| f.is_object()) {
            return serde_json::from_value::<EncryptedFile>(file.clone())
                .ok()
                .map(|f| MediaSource::Encrypted(Box::new(f)));
        }
        container
            .get(url_key)
            .and_then(|u| u.as_str())
            .filter(|u| u.starts_with("mxc://") && u.len() > "mxc://".len())
            .map(|u| MediaSource::Plain(OwnedMxcUri::from(u)))
    }
    let source = source_of(content, "file", "url")?;
    let info = content.get("info");
    let thumbnail = info.and_then(|i| source_of(i, "thumbnail_file", "thumbnail_url"));
    let filename = content
        .get("filename")
        .or_else(|| content.get("body"))
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_owned();
    let mimetype = info
        .and_then(|i| i.get("mimetype"))
        .and_then(|v| v.as_str())
        .map(str::to_owned);
    let declared_size = info.and_then(|i| i.get("size")).and_then(|v| v.as_u64());
    Some(crate::timeline::StoredMedia { source, thumbnail, filename, mimetype, declared_size })
}

fn is_gif(kind: &str, mimetype: &str, info: Option<&Value>) -> bool {
    if kind != "image" && kind != "video" {
        return false;
    }
    let mime = mimetype.trim().to_ascii_lowercase();
    mime == "image/gif"
        || mime.starts_with("image/gif;")
        || info
            .and_then(|i| i.get("fi.mau.gif"))
            .and_then(|v| v.as_bool())
            .unwrap_or(false)
}

#[cfg(test)]
pub(crate) fn classify(value: &Value) -> Scanned {
    classify_with_edits(value, false, &mut PendingEdits::new())
}

/// `encrypted`: whether this event arrived encrypted.
pub(crate) fn classify_with_edits(value: &Value, encrypted: bool, edits: &mut PendingEdits) -> Scanned {
    let mut out = Scanned::default();
    // The marker, not empty content: a server that redacts without stripping
    // the body is still serving a deleted message.
    if value
        .get("unsigned")
        .and_then(|unsigned| unsigned.get("redacted_because"))
        .is_some()
    {
        return out;
    }
    let type_str = value.get("type").and_then(|v| v.as_str()).unwrap_or("");
    if type_str == "m.room.encrypted" {
        out.undecryptable = true;
        return out;
    }
    if (type_str != "m.room.message" && type_str != "m.sticker") || value.get("state_key").is_some() {
        return out;
    }
    let event_id = value
        .get("event_id")
        .and_then(|v| v.as_str())
        .unwrap_or_default()
        .to_owned();
    if event_id.is_empty() {
        return out;
    }
    let sender = value
        .get("sender")
        .and_then(|v| v.as_str())
        .unwrap_or_default()
        .to_owned();
    let ts_ms = value
        .get("origin_server_ts")
        .and_then(|v| v.as_u64())
        .unwrap_or(0);
    let Some(content) = value.get("content") else {
        return out;
    };
    if content.as_object().map(|o| o.is_empty()).unwrap_or(true) {
        return out;
    }
    if type_str == "m.room.message" && crate::replacement::is_replacement(value) {
        let Some(r) = crate::replacement::parse(value)
            .filter(|r| crate::replacement::complete_message(r.new_content))
        else {
            return out;
        };
        let candidate = MediaEdit {
            event_id: r.event_id.to_owned(),
            ts: r.ts,
            sender: r.sender.to_owned(),
            new_content: r.new_content.clone(),
            encrypted,
        };
        let full = edits.held >= MAX_PENDING_EDITS;
        if full && !edits.by_target.contains_key(r.target) {
            return out;
        }
        let list = edits.by_target.entry(r.target.to_owned()).or_default();
        if let Some(held) = list.iter_mut().find(|e| e.sender == candidate.sender) {
            if crate::replacement::supersedes(
                (candidate.ts, candidate.event_id.as_str()),
                (held.ts, held.event_id.as_str()),
            ) {
                *held = candidate;
            }
        } else if !full {
            list.push(candidate);
            edits.held += 1;
        }
        return out;
    }
    let edit = edits.by_target.remove(&event_id).and_then(|list| {
        edits.held -= list.len();
        list.into_iter().find(|e| {
            crate::replacement::may_replace(&e.sender, "m.room.message", &sender, type_str)
                && crate::replacement::encryption_permits(e.encrypted, encrypted)
        })
    });
    let original_spoiler = crate::spoiler::spoiler_of(content).is_some();
    let media_key = match &edit {
        Some(e) => format!("{event_id}#edit:{}", e.event_id),
        None => event_id.clone(),
    };
    let projected = edit.map(|e| crate::replacement::project(content, &e.new_content));
    let content = projected.as_ref().unwrap_or(content);
    let msgtype = if type_str == "m.sticker" {
        "m.sticker"
    } else {
        content
            .get("msgtype")
            .and_then(|v| v.as_str())
            .unwrap_or("m.text")
    };
    let raw_body = content
        .get("body")
        .and_then(|v| v.as_str())
        .unwrap_or_default();
    let body = if matches!(msgtype, "m.text" | "m.notice" | "m.emote") {
        crate::timeline::strip_reply_fallback(raw_body).to_owned()
    } else {
        raw_body.to_owned()
    };

    if let Some(kind) = media_kind(msgtype, content) {
        let info = content.get("info");
        // Encrypted attachments carry keys under `file` and no plain `url`.
        let file = content.get("file");
        let encrypted = file.is_some();
        let mxc = if encrypted {
            mxc_only(file.and_then(|f| f.get("url")))
        } else {
            mxc_only(content.get("url"))
        };
        let thumbnail_mxc = {
            let plain = info.and_then(|i| i.get("thumbnail_url"));
            let enc = info
                .and_then(|i| i.get("thumbnail_file"))
                .and_then(|f| f.get("url"));
            let from_enc = mxc_only(enc);
            if from_enc.is_empty() { mxc_only(plain) } else { from_enc }
        };
        if mxc.is_empty() {
            return out;
        }
        let filename = content
            .get("filename")
            .and_then(|v| v.as_str())
            .unwrap_or(&body)
            .to_owned();
        let mimetype = info
            .and_then(|i| i.get("mimetype"))
            .and_then(|v| v.as_str())
            .unwrap_or_default()
            .to_owned();
        let gif = is_gif(kind, &mimetype, info);
        let spoiler = original_spoiler || crate::spoiler::spoiler_of(content).is_some();
        out.attachment = Some(content.clone());
        out.entries.push(MediaEntry {
            spoiler,
            media_key,
            event_id,
            sender,
            ts_ms,
            kind: kind.to_owned(),
            body,
            filename,
            mimetype,
            gif,
            size: number(info, "size"),
            width: number(info, "w"),
            height: number(info, "h"),
            duration_ms: number(info, "duration"),
            mxc,
            thumbnail_mxc,
            encrypted,
            url: String::new(),
            host: String::new(),
        });
        return out;
    }

    for url in extract_urls(&body) {
        let host = host_of(&url);
        out.entries.push(MediaEntry {
            event_id: event_id.clone(),
            sender: sender.clone(),
            ts_ms,
            kind: "link".to_owned(),
            body: body.clone(),
            filename: String::new(),
            mimetype: String::new(),
            size: 0,
            width: 0,
            height: 0,
            duration_ms: 0,
            mxc: String::new(),
            thumbnail_mxc: String::new(),
            encrypted: false,
            host,
            url,
            gif: false,
            spoiler: false,
            media_key: event_id.clone(),
        });
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn image_event(encrypted: bool) -> Value {
        let mut content = json!({
            "msgtype": "m.image",
            "body": "holiday.png",
            "info": { "mimetype": "image/png", "size": 1234, "w": 800, "h": 600 },
        });
        if encrypted {
            content["file"] = json!({ "url": "mxc://example.org/enc" });
            content["info"]["thumbnail_file"] =
                json!({ "url": "mxc://example.org/encthumb" });
        } else {
            content["url"] = json!("mxc://example.org/plain");
            content["info"]["thumbnail_url"] = json!("mxc://example.org/thumb");
        }
        json!({
            "type": "m.room.message",
            "event_id": "$1",
            "sender": "@a:example.org",
            "origin_server_ts": 1_000u64,
            "content": content,
        })
    }

    #[test]
    fn media_history_matches_derived_fixtures() {
        use crate::derived_fixtures::{scenarios, Projection, ORIGINAL, OTHER_ROOM, ROOM};

        for case in scenarios() {
            let mut entries = Vec::new();
            for room in [ROOM, OTHER_ROOM] {
                let mut edits = PendingEdits::default();
                for (event, encrypted) in case.history(room) {
                    let found = classify_with_edits(event, encrypted, &mut edits);
                    assert!(!found.undecryptable, "{}", case.name);
                    if let Some(attachment) = found.attachment {
                        assert_eq!(Some(&attachment), case.content_for(Projection::Media), "{}", case.name);
                    }
                    entries.extend(found.entries);
                }
            }

            let want = case.content_for(Projection::Media);
            assert_eq!(entries.len(), usize::from(want.is_some()), "{}", case.name);
            if let Some(content) = want {
                let entry = &entries[0];
                let body = content["body"].as_str().unwrap();
                assert_eq!(entry.event_id, ORIGINAL, "{}", case.name);
                assert_eq!(entry.body, body, "{}", case.name);
                if let Some(mxc) = content["url"].as_str() {
                    assert_eq!(entry.mxc, mxc, "{}", case.name);
                    assert_eq!(entry.filename, content["filename"].as_str().unwrap_or(body), "{}", case.name);
                    assert_eq!(entry.thumbnail_mxc, content["info"]["thumbnail_url"].as_str().unwrap_or(""), "{}", case.name);
                } else {
                    assert_eq!(entry.kind, "link", "{}", case.name);
                    assert_eq!(entry.url, body, "{}", case.name);
                }
            }
        }
    }

    #[test]
    fn pagination_fixtures_match_the_media_history_scan() {
        use crate::derived_fixtures::pagination;
        use crate::roomexport::{PageEnd, Pager};

        for case in pagination() {
            let mut pager = Pager::default();
            let mut edits = PendingEdits::default();
            let mut from: Option<String> = None;
            let mut ids = Vec::new();
            let mut last = PageEnd::More;
            for page in &case.pages {
                for event in &page.events {
                    let found = classify_with_edits(event, false, &mut edits);
                    ids.extend(found.entries.into_iter().map(|entry| entry.event_id));
                }
                last = pager.after_page(from.as_deref(), page.end.as_deref(), page.events.len());
                from = page.end.clone();
                if last != PageEnd::More {
                    break;
                }
            }
            assert_eq!(last.as_str(), case.expected.pager.as_str(), "{}", case.name);
            assert_eq!(ids, case.expected.media_rows, "{}", case.name);
        }
    }

    #[test]
    fn a_spoiler_attachment_carries_the_marker_and_an_edit_cannot_drop_it() {
        let mut event = image_event(false);
        assert!(!classify(&event).entries[0].spoiler);
        event["content"][crate::spoiler::UNSTABLE_SPOILER] = json!(true);
        let entry = &classify(&event).entries[0];
        assert!(entry.spoiler);
        assert_eq!(entry.to_json()["spoiler"], true);
        let mut edits = PendingEdits::new();
        let edit = json!({
            "type": "m.room.message", "event_id": "$e", "sender": event["sender"].clone(),
            "content": {
                "body": "* new", "msgtype": "m.image",
                "m.new_content": { "body": "new", "msgtype": "m.image", "url": "mxc://example.org/plain" },
                "m.relates_to": { "rel_type": "m.replace", "event_id": event["event_id"].clone() }
            }
        });
        classify_with_edits(&edit, false, &mut edits);
        assert!(classify_with_edits(&event, false, &mut edits).entries[0].spoiler);
        let mut plain = image_event(false);
        let mut edits = PendingEdits::new();
        let mut marking = edit.clone();
        marking["content"]["m.new_content"][crate::spoiler::STABLE_SPOILER] = json!({});
        marking["sender"] = plain["sender"].clone();
        classify_with_edits(&marking, false, &mut edits);
        plain["event_id"] = event["event_id"].clone();
        assert!(classify_with_edits(&plain, false, &mut edits).entries[0].spoiler);
    }

    #[test]
    fn an_encrypted_attachment_is_found_exactly_like_a_plain_one() {
        for encrypted in [false, true] {
            let scanned = classify(&image_event(encrypted));
            assert_eq!(scanned.entries.len(), 1, "encrypted={encrypted}");
            let entry = &scanned.entries[0];
            assert_eq!(entry.kind, "image");
            assert_eq!(entry.encrypted, encrypted);
            assert!(entry.mxc.starts_with("mxc://"));
            assert!(entry.thumbnail_mxc.starts_with("mxc://"));
            assert_eq!(entry.width, 800);
            assert_eq!(entry.size, 1234);
        }
    }

    #[test]
    fn an_unreadable_event_is_counted_rather_than_skipped_silently() {
        let scanned = classify(&json!({
            "type": "m.room.encrypted",
            "event_id": "$2",
            "sender": "@a:example.org",
            "content": { "algorithm": "m.megolm.v1.aes-sha2" },
        }));
        assert!(scanned.undecryptable);
        assert!(scanned.entries.is_empty());
    }

    #[test]
    fn a_redacted_attachment_is_not_a_broken_thumbnail() {
        let scanned = classify(&json!({
            "type": "m.room.message",
            "event_id": "$3",
            "sender": "@a:example.org",
            "content": {},
        }));
        assert!(scanned.entries.is_empty());
        assert!(!scanned.undecryptable);
    }

    #[test]
    fn a_redaction_marker_hides_a_body_a_server_left_in_place() {
        let mut image = image_event(false);
        image["unsigned"] = json!({"redacted_because": {
            "type": "m.room.redaction", "event_id": "$r", "sender": "@a:example.org",
            "origin_server_ts": 2, "content": {"redacts": "$1"},
        }});
        let scanned = classify(&image);
        assert!(scanned.entries.is_empty());
        assert_eq!(scanned.attachment, None);

        let mut text = image_event(false);
        text["content"] = json!({"msgtype": "m.text", "body": "see https://fixture.invalid/leak"});
        text["unsigned"] = image["unsigned"].clone();
        assert!(classify(&text).entries.is_empty());
    }

    #[test]
    fn a_reply_fallback_does_not_add_quoted_links_to_media_history() {
        let event = json!({
            "type": "m.room.message",
            "event_id": "$reply",
            "sender": "@a:example.org",
            "origin_server_ts": 3,
            "content": {
                "msgtype": "m.text",
                "body": "> <@ann:example.org> quoted https://fixture.invalid/quoted\n\nanswer https://fixture.invalid/actual",
                "m.relates_to": {"m.in_reply_to": {"event_id": "$parent"}},
            },
        });
        let scanned = classify(&event);
        assert_eq!(scanned.entries.len(), 1);
        assert_eq!(scanned.entries[0].url, "https://fixture.invalid/actual");
        assert_eq!(scanned.entries[0].body, "answer https://fixture.invalid/actual");

        let mut quote_only = event;
        quote_only["content"]["body"] =
            json!("> <@ann:example.org> only https://fixture.invalid/quoted\n\n");
        assert!(classify(&quote_only).entries.is_empty());
    }

    fn edit_event(id: &str, target: &str, sender: &str, new_body: &str) -> Value {
        json!({
            "type": "m.room.message",
            "event_id": id,
            "sender": sender,
            "origin_server_ts": 2_000u64,
            "content": {
                "msgtype": "m.text",
                "body": format!("* {new_body}"),
                "m.new_content": { "msgtype": "m.text", "body": new_body },
                "m.relates_to": { "rel_type": "m.replace", "event_id": target },
            },
        })
    }

    #[test]
    fn an_edited_link_message_shows_its_current_links_once() {
        let original = json!({
            "type": "m.room.message", "event_id": "$o", "sender": "@a:example.org",
            "origin_server_ts": 1_000u64,
            "content": { "msgtype": "m.text", "body": "see https://old.example/a" },
        });
        let mut edits = PendingEdits::new();
        let e = classify_with_edits(
            &edit_event("$e", "$o", "@a:example.org", "see https://new.example/b"),
            false,
            &mut edits,
        );
        assert!(e.entries.is_empty(), "an edit is never a row of its own");
        let o = classify_with_edits(&original, false, &mut edits);
        assert_eq!(o.entries.len(), 1);
        assert_eq!(o.entries[0].event_id, "$o");
        assert_eq!(o.entries[0].url, "https://new.example/b");
        assert_eq!(o.entries[0].body, "see https://new.example/b");
        assert!(edits.is_empty(), "applied edits are forgotten");
    }

    #[test]
    fn an_edit_that_removes_the_link_removes_the_row() {
        let original = json!({
            "type": "m.room.message", "event_id": "$o", "sender": "@a:example.org",
            "origin_server_ts": 1_000u64,
            "content": { "msgtype": "m.text", "body": "see https://old.example/a" },
        });
        let mut edits = PendingEdits::new();
        classify_with_edits(&edit_event("$e", "$o", "@a:example.org", "no link now"), false, &mut edits);
        assert!(classify_with_edits(&original, false, &mut edits).entries.is_empty());
    }

    #[test]
    fn an_edited_caption_replaces_the_caption_and_keeps_the_file_name() {
        let mut edits = PendingEdits::new();
        classify_with_edits(&caption_edit("$e", "@a:example.org", 2_000, "new caption"), false, &mut edits);
        let scanned = classify_with_edits(&image_event(false), false, &mut edits);
        assert_eq!(scanned.entries.len(), 1, "one row, not two");
        assert_eq!(scanned.entries[0].body, "new caption");
        assert_eq!(scanned.entries[0].filename, "holiday.png");
        assert_eq!(scanned.entries[0].mxc, "mxc://example.org/plain");
    }

    #[test]
    fn only_the_original_senders_edit_counts_and_the_newest_wins() {
        let mut edits = PendingEdits::new();
        classify_with_edits(&caption_edit("$e2", "@a:example.org", 3_000, "second"), false, &mut edits);
        classify_with_edits(&caption_edit("$e1", "@a:example.org", 2_000, "first"), false, &mut edits);
        let scanned = classify_with_edits(&image_event(false), false, &mut edits);
        assert_eq!(scanned.entries[0].body, "second");

        let mut edits = PendingEdits::new();
        classify_with_edits(&caption_edit("$x", "@mallory:example.org", 3_000, "hijacked"), false, &mut edits);
        let scanned = classify_with_edits(&image_event(false), false, &mut edits);
        assert_eq!(scanned.entries[0].body, "holiday.png");
    }

    #[test]
    fn pending_edits_are_bounded() {
        let mut edits = PendingEdits::new();
        for i in 0..(MAX_PENDING_EDITS + 50) {
            classify_with_edits(
                &edit_event(&format!("$e{i}"), &format!("$t{i}"), "@a:example.org", "x"),
                false,
                &mut edits,
            );
        }
        assert_eq!(edits.len(), MAX_PENDING_EDITS);
    }

    #[test]
    fn gifs_are_flagged_by_mimetype_or_the_bridge_flag() {
        let mut gif = image_event(false);
        gif["content"]["info"]["mimetype"] = json!("image/gif");
        let e = &classify(&gif).entries[0];
        assert_eq!(e.kind, "image");
        assert!(e.gif);
        assert!(!classify(&image_event(false)).entries[0].gif);

        let mut video = image_event(false);
        video["content"]["msgtype"] = json!("m.video");
        video["content"]["info"] = json!({ "mimetype": "video/mp4", "fi.mau.gif": true });
        let e = &classify(&video).entries[0];
        assert_eq!(e.kind, "video");
        assert!(e.gif);
        video["content"]["info"] = json!({ "mimetype": "video/mp4" });
        assert!(!classify(&video).entries[0].gif);
    }

    fn caption_edit(id: &str, sender: &str, ts: u64, caption: &str) -> Value {
        let mut edit = edit_event(id, "$1", sender, caption);
        edit["origin_server_ts"] = json!(ts);
        edit["content"]["msgtype"] = json!("m.image");
        edit["content"]["m.new_content"]["msgtype"] = json!("m.image");
        edit["content"]["m.new_content"]["url"] = json!("mxc://example.org/plain");
        edit["content"]["m.new_content"]["filename"] = json!("holiday.png");
        edit
    }

    fn caption_after(walk: &[Value]) -> String {
        let mut edits = PendingEdits::new();
        for edit in walk {
            assert!(classify_with_edits(edit, false, &mut edits).entries.is_empty());
        }
        classify_with_edits(&image_event(false), false, &mut edits).entries[0].body.clone()
    }

    #[test]
    fn a_strangers_edit_never_displaces_the_owners_correction() {
        let owner = caption_edit("$own", "@a:example.org", 2_500, "corrected caption");
        let newer_stranger = caption_edit("$x2", "@mallory:example.org", 3_000, "hijacked");
        let older_stranger = caption_edit("$x1", "@mallory:example.org", 2_100, "hijacked");
        assert_eq!(caption_after(&[newer_stranger.clone(), owner.clone()]), "corrected caption");
        assert_eq!(caption_after(&[owner.clone(), older_stranger.clone()]), "corrected caption");
        assert_eq!(caption_after(&[newer_stranger, owner, older_stranger]), "corrected caption");
    }

    #[test]
    fn the_newest_edit_wins_whatever_order_the_walk_meets_them_in() {
        let first = caption_edit("$e1", "@a:example.org", 2_000, "first caption");
        let second = caption_edit("$e2", "@a:example.org", 3_000, "second caption");
        assert_eq!(caption_after(&[first.clone(), second.clone()]), "second caption");
        assert_eq!(caption_after(&[second, first]), "second caption");
    }

    #[test]
    fn a_plaintext_edit_cannot_rewrite_an_encrypted_caption() {
        let edit = caption_edit("$e", "@a:example.org", 2_500, "forged caption");
        let mut edits = PendingEdits::new();
        classify_with_edits(&edit, false, &mut edits);
        assert_eq!(classify_with_edits(&image_event(true), true, &mut edits).entries[0].body, "holiday.png");
        let mut edits = PendingEdits::new();
        classify_with_edits(&edit, true, &mut edits);
        assert_eq!(classify_with_edits(&image_event(true), true, &mut edits).entries[0].body, "forged caption");
    }

    #[test]
    fn pending_candidates_are_bounded_across_events_and_a_held_sender_never_grows_them() {
        let mut edits = PendingEdits::new();
        for i in 0..MAX_PENDING_EDITS {
            let target = format!("$t{}", i / 2);
            let mut edit = edit_event(&format!("$e{i}"), &target, &format!("@u{}:example.org", i % 2), "x");
            edit["origin_server_ts"] = json!(1_000u64);
            classify_with_edits(&edit, false, &mut edits);
        }
        assert_eq!(edits.len(), MAX_PENDING_EDITS);
        let newer = edit_event("$z", "$t0", "@u0:example.org", "newer");
        classify_with_edits(&newer, false, &mut edits);
        assert_eq!(edits.len(), MAX_PENDING_EDITS);
        classify_with_edits(&edit_event("$n", "$t0", "@u9:example.org", "y"), false, &mut edits);
        assert_eq!(edits.len(), MAX_PENDING_EDITS, "a new sender past the cap was held");
        assert_eq!(edits.by_target["$t0"].iter().find(|e| e.sender == "@u0:example.org").unwrap().new_content["body"], "newer");
    }

    #[test]
    fn a_message_edit_cannot_rewrite_a_sticker() {
        let sticker = json!({
            "type": "m.sticker", "event_id": "$s", "sender": "@a:example.org",
            "origin_server_ts": 3u64,
            "content": { "body": "waving cat", "url": "mxc://example.org/cat" },
        });
        let mut edits = PendingEdits::new();
        classify_with_edits(&edit_event("$e", "$s", "@a:example.org", "rewritten"), false, &mut edits);
        assert_eq!(classify_with_edits(&sticker, false, &mut edits).entries[0].body, "waving cat");
    }

    #[test]
    fn a_sticker_event_is_its_own_kind_and_registers_for_fetching() {
        let sticker = json!({
            "type": "m.sticker", "event_id": "$s", "sender": "@a:example.org",
            "origin_server_ts": 3u64,
            "content": { "body": "waving cat", "url": "mxc://example.org/cat",
                          "info": { "mimetype": "image/webp", "w": 128, "h": 128, "size": 900 } },
        });
        let scanned = classify(&sticker);
        assert_eq!(scanned.entries.len(), 1);
        assert_eq!(scanned.entries[0].kind, "sticker");
        assert_eq!(scanned.entries[0].mxc, "mxc://example.org/cat");
        assert!(!scanned.entries[0].gif);
        assert!(stored_media_from_event(&sticker).is_some());
        let mut bad = sticker.clone();
        bad["content"]["url"] = json!("https://evil.test/x.png");
        assert!(classify(&bad).entries.is_empty());
    }

    #[test]
    fn a_non_mxc_url_is_refused_rather_than_fetched() {
        for hostile in [
            json!("https://evil.test/pixel.png"),
            json!("http://127.0.0.1/admin"),
            json!("javascript:alert(1)"),
            json!("mxc://"),
            json!(""),
            json!(42),
        ] {
            let mut event = image_event(false);
            event["content"]["url"] = hostile.clone();
            assert!(
                classify(&event).entries.is_empty(),
                "{hostile:?} must not become a media row"
            );
        }
    }

    #[test]
    fn a_voice_message_is_its_own_kind() {
        let mut event = image_event(false);
        event["content"] = json!({
            "msgtype": "m.audio",
            "body": "voice.ogg",
            "url": "mxc://example.org/voice",
            "org.matrix.msc3245.voice": {},
            "info": { "mimetype": "audio/ogg", "duration": 4200 },
        });
        let scanned = classify(&event);
        assert_eq!(scanned.entries[0].kind, "voice");
        assert_eq!(scanned.entries[0].duration_ms, 4200);

        event["content"].as_object_mut().unwrap().remove("org.matrix.msc3245.voice");
        assert_eq!(classify(&event).entries[0].kind, "audio");
    }

    #[test]
    fn links_come_out_of_ordinary_message_bodies() {
        let event = json!({
            "type": "m.room.message",
            "event_id": "$4",
            "sender": "@a:example.org",
            "origin_server_ts": 5u64,
            "content": {
                "msgtype": "m.text",
                "body": "see https://example.org/a and http://b.example:8443/x?q=1.",
            },
        });
        let scanned = classify(&event);
        assert_eq!(scanned.entries.len(), 2);
        assert!(scanned.entries.iter().all(|e| e.kind == "link"));
        assert_eq!(scanned.entries[0].url, "https://example.org/a");
        assert_eq!(scanned.entries[0].host, "example.org");
        assert_eq!(scanned.entries[1].url, "http://b.example:8443/x?q=1");
        assert_eq!(scanned.entries[1].host, "b.example");
    }

    #[test]
    fn userinfo_cannot_disguise_the_host() {
        assert_eq!(host_of("https://example.org@evil.test/path"), "evil.test");
        assert_eq!(host_of("https://user:pw@evil.test:8443/"), "evil.test");
        assert_eq!(host_of("https://[2001:db8::1]:8443/x"), "[2001:db8::1]");
        assert_eq!(host_of("https://EXAMPLE.org/"), "example.org");
        assert_eq!(host_of("not a url"), "");
    }

    #[test]
    fn link_extraction_is_bounded_per_event() {
        let body = "https://a.example/x ".repeat(1_000);
        let urls = extract_urls(&body);
        assert!(urls.len() <= MAX_LINKS_PER_EVENT);
        assert_eq!(urls.len(), 1);

        let varied: String = (0..1_000)
            .map(|i| format!("https://h{i}.example/ "))
            .collect();
        assert_eq!(extract_urls(&varied).len(), MAX_LINKS_PER_EVENT);

        assert!(extract_urls(&"http".repeat(10_000)).is_empty());
    }

    #[test]
    fn an_edit_that_swaps_the_file_shows_and_registers_the_new_one() {
        let mut edit = caption_edit("$e", "@a:example.org", 2_000, "new picture");
        edit["content"]["m.new_content"]["url"] = json!("mxc://example.org/other");
        edit["content"]["m.new_content"]["info"] = json!({ "mimetype": "image/jpeg", "size": 77 });
        let mut edits = PendingEdits::new();
        classify_with_edits(&edit, false, &mut edits);
        let scanned = classify_with_edits(&image_event(false), false, &mut edits);
        assert_eq!(scanned.entries.len(), 1);
        assert_eq!(scanned.entries[0].mxc, "mxc://example.org/other");
        assert_eq!((scanned.entries[0].mimetype.as_str(), scanned.entries[0].size), ("image/jpeg", 77));
        let media = stored_media_from_content(scanned.attachment.as_ref().unwrap()).unwrap();
        assert!(matches!(&media.source,
            matrix_sdk::ruma::events::room::MediaSource::Plain(uri) if uri.as_str() == "mxc://example.org/other"));
    }

    #[test]
    fn a_swapped_file_is_not_asked_for_under_the_key_holding_the_originals_bytes() {
        // The timeline and the media bridge cache the original under its event id.
        let mut edit = caption_edit("$e", "@a:example.org", 2_000, "new picture");
        edit["content"]["m.new_content"]["url"] = json!("mxc://example.org/other");
        let mut edits = PendingEdits::new();
        classify_with_edits(&edit, false, &mut edits);
        let edited = classify_with_edits(&image_event(false), false, &mut edits);
        let key = edited.entries[0].to_json()["media_key"].as_str().unwrap().to_owned();
        assert_ne!(key, "$1");
        assert_eq!(edited.entries[0].to_json()["event_id"], "$1");

        let unedited = classify_with_edits(&image_event(false), false, &mut PendingEdits::new());
        assert_eq!(unedited.entries[0].to_json()["media_key"], "$1");
    }

    #[test]
    fn an_edit_from_a_file_to_text_removes_the_attachment() {
        let mut edits = PendingEdits::new();
        classify_with_edits(&edit_event("$e", "$1", "@a:example.org", "no picture after all"), false, &mut edits);
        let scanned = classify_with_edits(&image_event(false), false, &mut edits);
        assert!(scanned.entries.is_empty());
        assert!(scanned.attachment.is_none());
    }

    #[test]
    fn eight_strangers_cannot_crowd_out_the_owners_caption() {
        let mut walk: Vec<Value> = (0..8)
            .map(|i| caption_edit(&format!("$x{i}"), &format!("@m{i}:example.org"), 5_000, "hijacked"))
            .collect();
        walk.push(caption_edit("$own", "@a:example.org", 2_000, "corrected caption"));
        assert_eq!(caption_after(&walk), "corrected caption");
    }

    #[test]
    fn a_caption_and_a_filename_are_both_kept() {
        let mut event = image_event(false);
        event["content"]["body"] = json!("look at this");
        event["content"]["filename"] = json!("holiday.png");
        let scanned = classify(&event);
        assert_eq!(scanned.entries[0].body, "look at this");
        assert_eq!(scanned.entries[0].filename, "holiday.png");
    }

    #[test]
    fn an_encrypted_attachment_registers_its_key_material_and_its_thumbnail() {
        use matrix_sdk::ruma::events::room::MediaSource;
        let value = serde_json::json!({
            "type": "m.room.message", "event_id": "$enc", "sender": "@a:x",
            "content": {
                "msgtype": "m.image", "body": "pins.png",
                "file": { "url": "mxc://example.org/enc", "key": { "kty": "oct", "key_ops": ["encrypt","decrypt"], "alg": "A256CTR", "k": "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "ext": true }, "iv": "AAAAAAAAAAAAAAAAAAAAAA", "hashes": { "sha256": "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" }, "v": "v2" },
                "info": { "mimetype": "image/png", "size": 1234,
                          "thumbnail_file": { "url": "mxc://example.org/encthumb", "key": { "kty": "oct", "key_ops": ["encrypt","decrypt"], "alg": "A256CTR", "k": "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "ext": true }, "iv": "AAAAAAAAAAAAAAAAAAAAAA", "hashes": { "sha256": "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" }, "v": "v2" } }
            }
        });
        let media = stored_media_from_event(&value).expect("an image registers");
        assert!(matches!(media.source, MediaSource::Encrypted(_)), "the key material must travel");
        assert!(matches!(media.thumbnail, Some(MediaSource::Encrypted(_))));
        assert_eq!(media.filename, "pins.png");
        assert_eq!(media.mimetype.as_deref(), Some("image/png"));
        assert_eq!(media.declared_size, Some(1234));
    }

    #[test]
    fn a_plain_attachment_registers_plain_sources_and_text_registers_nothing() {
        use matrix_sdk::ruma::events::room::MediaSource;
        let plain = serde_json::json!({ "event_id": "$p", "content": {
            "msgtype": "m.image", "body": "a.png", "url": "mxc://example.org/plain",
            "info": { "thumbnail_url": "mxc://example.org/plainthumb" } } });
        let media = stored_media_from_event(&plain).expect("registers");
        assert!(matches!(media.source, MediaSource::Plain(_)));
        assert!(matches!(media.thumbnail, Some(MediaSource::Plain(_))));
        let text = serde_json::json!({ "event_id": "$t", "content": { "msgtype": "m.text", "body": "hi" } });
        assert!(stored_media_from_event(&text).is_none());
        let bogus = serde_json::json!({ "event_id": "$b", "content": { "msgtype": "m.image", "body": "x", "url": "https://not-mxc/" } });
        assert!(stored_media_from_event(&bogus).is_none(), "only mxc sources register");
    }
}

#[derive(Debug, Default, Clone)]
pub(crate) struct Cursor {
    pub token: Option<String>,
    pub exhausted: bool,
    pub scanned_total: u64,
    pub undecryptable_total: u64,
    pub pending_edits: PendingEdits,
    pub pager: crate::roomexport::Pager,
}

/// A retry walks the page its predecessor started from, not the cursor it
/// advanced. A ticket that names no held start is refused, never treated as
/// the current cursor.
pub(crate) fn start_cursor(
    current: Cursor,
    previous: Option<(u64, Cursor)>,
    replay_op: u64,
) -> Option<Cursor> {
    if replay_op == 0 {
        return Some(current);
    }
    previous
        .filter(|(op, _)| *op == replay_op)
        .map(|(_, cursor)| cursor)
}

/// One room's backward walk: its cursor, the accepted request that owns it and
/// the start a retry of that request repeats. Ownership is scoped to the
/// account lifecycle that admitted the request.
#[derive(Debug, Clone, Default)]
pub(crate) struct Walk {
    pub cursor: Cursor,
    pub owner: Option<(u64, u64)>,
    pub start: Option<(u64, Cursor)>,
}

impl Walk {
    /// Admit `op_id` as the walk's owner and return where it pages from.
    /// Admission refuses without touching the walk when a nonzero replay
    /// ticket does not match the held start.
    pub(crate) fn admit(
        &mut self,
        op_id: u64,
        lifecycle: u64,
        restart: bool,
        replay_op: u64,
    ) -> Result<Cursor, String> {
        let current = match self.owner {
            Some((_, admitted)) if admitted != lifecycle => Walk::default(),
            _ => self.clone(),
        };
        let start = if restart {
            Cursor::default()
        } else {
            start_cursor(current.cursor.clone(), current.start.clone(), replay_op)
                .ok_or_else(|| {
                    "the media history replay ticket has no matching page".to_owned()
                })?
        };
        *self = Walk {
            cursor: if restart { Cursor::default() } else { current.cursor },
            owner: Some((op_id, lifecycle)),
            start: Some((op_id, start.clone())),
        };
        Ok(start)
    }

    /// Move the cursor only while `op_id` still owns the walk. A superseded
    /// worker still settles its terminal, but it cannot move or consume a page.
    pub(crate) fn commit(&mut self, op_id: u64, lifecycle: u64, cursor: Cursor) -> bool {
        if self.owner != Some((op_id, lifecycle)) {
            return false;
        }
        self.cursor = cursor;
        true
    }
}

#[cfg(test)]
mod replay_tests {
    use super::*;

    fn cursor(token: &str) -> Cursor {
        Cursor { token: Some(token.to_owned()), ..Cursor::default() }
    }

    #[test]
    fn a_retry_walks_the_page_its_predecessor_started_from() {
        let current = cursor("page-3");
        let previous = Some((41, cursor("page-2")));
        assert_eq!(
            start_cursor(current.clone(), previous.clone(), 41).and_then(|c| c.token),
            Some("page-2".to_owned()),
        );
        assert_eq!(
            start_cursor(current.clone(), previous.clone(), 0).and_then(|c| c.token),
            Some("page-3".to_owned()),
        );
        assert!(start_cursor(current, previous, 42).is_none());
    }
}

#[cfg(test)]
mod walk_tests {
    use super::*;

    fn cursor_at(token: &str, scanned: u64) -> Cursor {
        Cursor {
            token: Some(token.to_owned()),
            scanned_total: scanned,
            ..Cursor::default()
        }
    }

    fn snapshot(walk: &Walk) -> (Option<(u64, u64)>, Option<(u64, Option<String>)>, Option<String>, u64) {
        (
            walk.owner,
            walk.start.as_ref().map(|(op, cursor)| (*op, cursor.token.clone())),
            walk.cursor.token.clone(),
            walk.cursor.scanned_total,
        )
    }

    #[test]
    fn a_superseded_worker_cannot_move_the_cursor() {
        let mut walk = Walk::default();
        // A starts at the live edge; the caller stops waiting before its answer.
        let a = walk.admit(1, 7, false, 0).expect("A admitted");
        assert_eq!((a.token.as_deref(), a.scanned_total), (None, 0));
        // B replays the page A started from.
        let b = walk.admit(2, 7, false, 1).expect("B admitted");
        assert_eq!((b.token.as_deref(), b.scanned_total), (None, 0));
        assert!(walk.commit(2, 7, cursor_at("page-2", 60)));
        // C continues from B's successor.
        let c = walk.admit(3, 7, false, 0).expect("C admitted");
        assert_eq!((c.token.as_deref(), c.scanned_total), (Some("page-2"), 60));
        assert!(walk.commit(3, 7, cursor_at("page-3", 120)));
        // A finishes last: its terminal settles, its page must not move the walk.
        assert!(!walk.commit(1, 7, cursor_at("a-page", 1)));
        // The next read uses C's successor and counters.
        let next = walk.admit(4, 7, false, 0).expect("next admitted");
        assert_eq!((next.token.as_deref(), next.scanned_total), (Some("page-3"), 120));
    }

    #[test]
    fn a_refused_replay_leaves_the_walk_intact() {
        let mut walk = Walk::default();
        walk.admit(1, 7, false, 0).expect("A admitted");
        assert!(walk.commit(1, 7, cursor_at("page-2", 60)));
        let before = snapshot(&walk);
        let refused = walk.admit(2, 7, false, 99);
        assert!(refused.is_err(), "an unmatched replay ticket must be refused");
        assert_eq!(snapshot(&walk), before);
        // The held ticket still replays A's page afterwards.
        let retry = walk.admit(3, 7, false, 1).expect("retry admitted");
        assert_eq!((retry.token.as_deref(), retry.scanned_total), (None, 0));
    }

    #[test]
    fn replay_state_does_not_cross_an_account_lifecycle() {
        let mut walk = Walk::default();
        walk.admit(1, 7, false, 0).expect("A admitted");
        assert!(walk.commit(1, 7, cursor_at("page-2", 60)));
        assert!(walk.admit(2, 8, false, 1).is_err(), "an old lifecycle ticket is refused");
        let start = walk.admit(3, 8, false, 0).expect("fresh lifecycle admitted");
        assert_eq!((start.token.as_deref(), start.scanned_total), (None, 0));
    }
}
