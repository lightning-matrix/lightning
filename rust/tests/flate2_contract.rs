//! Existing gzip/deflate behaviour under the unified flate2 feature graph:
//! Automerge requests `zlib-rs`, while reqwest/DeepFilterNet request the default
//! `rust_backend`, so flate2's zlib-rs backend is the one that compiles here.
//! The reference streams below were produced by zlib, not by flate2.

use std::io::{Read, Write};

use flate2::read::{DeflateDecoder, GzDecoder, ZlibDecoder};
use flate2::write::{DeflateEncoder, GzEncoder, ZlibEncoder};
use flate2::Compression;

const TEXT: &[u8] = b"Hello, Lightning! gzip/deflate fixture, fixed reference bytes.\n";

const GZIP_TEXT: &[u8] = &[
    31, 139, 8, 0, 0, 0, 0, 0, 2, 255, 243, 72, 205, 201, 201, 215, 81, 240, 201, 76, 207, 40,
    201, 203, 204, 75, 87, 84, 72, 175, 202, 44, 208, 79, 73, 77, 203, 73, 44, 73, 85, 72, 203,
    172, 40, 41, 45, 74, 213, 1, 49, 82, 83, 20, 138, 82, 211, 82, 139, 82, 243, 146, 83, 21,
    146, 42, 75, 82, 139, 245, 184, 0, 41, 134, 3, 15, 63, 0, 0, 0,
];

const ZLIB_TEXT: &[u8] = &[
    120, 156, 243, 72, 205, 201, 201, 215, 81, 240, 201, 76, 207, 40, 201, 203, 204, 75, 87, 84,
    72, 175, 202, 44, 208, 79, 73, 77, 203, 73, 44, 73, 85, 72, 203, 172, 40, 41, 45, 74, 213,
    1, 49, 82, 83, 20, 138, 82, 211, 82, 139, 82, 243, 146, 83, 21, 146, 42, 75, 82, 139, 245,
    184, 0, 217, 19, 22, 181,
];

const DEFLATE_TEXT: &[u8] = &[
    243, 72, 205, 201, 201, 215, 81, 240, 201, 76, 207, 40, 201, 203, 204, 75, 87, 84, 72, 175,
    202, 44, 208, 79, 73, 77, 203, 73, 44, 73, 85, 72, 203, 172, 40, 41, 45, 74, 213, 1, 49, 82,
    83, 20, 138, 82, 211, 82, 139, 82, 243, 146, 83, 21, 146, 42, 75, 82, 139, 245, 184, 0,
];

fn decode<R: Read>(mut reader: R) -> Vec<u8> {
    let mut out = Vec::new();
    reader.read_to_end(&mut out).unwrap();
    out
}

#[test]
fn flate2_contract_reference_streams_decode() {
    assert_eq!(decode(GzDecoder::new(GZIP_TEXT)), TEXT);
    assert_eq!(decode(ZlibDecoder::new(ZLIB_TEXT)), TEXT);
    assert_eq!(decode(DeflateDecoder::new(DEFLATE_TEXT)), TEXT);
}

#[test]
fn flate2_contract_gzip_roundtrip_levels() {
    let payload = b"lightning gzip roundtrip ".repeat(4096);
    for level in [Compression::none(), Compression::fast(), Compression::default(), Compression::best()] {
        let mut encoder = GzEncoder::new(Vec::new(), level);
        encoder.write_all(&payload).unwrap();
        let encoded = encoder.finish().unwrap();
        assert_eq!(decode(GzDecoder::new(&encoded[..])), payload);
    }
}

#[test]
fn flate2_contract_zlib_and_deflate_roundtrip() {
    let payload = b"lightning deflate roundtrip ".repeat(4096);
    let mut encoder = ZlibEncoder::new(Vec::new(), Compression::default());
    encoder.write_all(&payload).unwrap();
    let encoded = encoder.finish().unwrap();
    assert_eq!(decode(ZlibDecoder::new(&encoded[..])), payload);

    let mut encoder = DeflateEncoder::new(Vec::new(), Compression::default());
    encoder.write_all(&payload).unwrap();
    let encoded = encoder.finish().unwrap();
    assert_eq!(decode(DeflateDecoder::new(&encoded[..])), payload);
}
