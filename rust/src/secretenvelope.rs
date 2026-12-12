//! Passphrase envelopes for the storage vault and the offline archive.
//!
//! The ciphertext is an ordinary age v1 file produced by the maintained `age`
//! crate; Lightning adds no KDF, AEAD or nonce scheme. The first decrypted line
//! binds the document to its purpose, envelope version and account record so a
//! vault and an archive can never be opened through each other's caller.

use std::io::{self, BufRead, BufReader, Read, Write};

use age::secrecy::SecretString;

/// Largest scrypt work factor accepted from an untrusted file. scrypt uses
/// `128 * 2^log_n * r` bytes with `r = 8`, so 18 is a 256 MiB scratch ceiling.
pub(crate) const MAX_WORK_FACTOR: u8 = 18;

/// Work factor Lightning writes. Below [`MAX_WORK_FACTOR`] so its own output is
/// always accepted; re-benchmark on the declared minimum machine before a bump.
const ENCRYPT_WORK_FACTOR: u8 = 17;

/// A header is a few newline-separated lines; anything larger is not a
/// passphrase age file we are willing to hand to the parser.
const MAX_HEADER_BYTES: usize = 16 * 1024;

const MAX_BINDING_LINE: usize = 200;
const MAX_ACCOUNT_ID: usize = 128;
const ENVELOPE_VERSION: u32 = 1;
const BINDING_PREFIX: &str = "lightning-secret-envelope/";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum EnvelopePurpose {
    Vault,
    Archive,
}

impl EnvelopePurpose {
    fn as_str(self) -> &'static str {
        match self {
            Self::Vault => "vault",
            Self::Archive => "archive",
        }
    }

    fn parse(value: &str) -> Option<Self> {
        match value {
            "vault" => Some(Self::Vault),
            "archive" => Some(Self::Archive),
            _ => None,
        }
    }
}

/// The binding stored inside the encrypted document and expected by the caller.
#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct EnvelopeBinding {
    pub(crate) purpose: EnvelopePurpose,
    pub(crate) account_record_id: String,
}

impl EnvelopeBinding {
    pub(crate) fn new(
        purpose: EnvelopePurpose,
        account_record_id: &str,
    ) -> Result<Self, EnvelopeError> {
        if !valid_account_id(account_record_id) {
            return Err(EnvelopeError::MalformedBinding);
        }
        Ok(Self {
            purpose,
            account_record_id: account_record_id.to_owned(),
        })
    }

    fn encode(&self) -> String {
        format!(
            "{BINDING_PREFIX}{ENVELOPE_VERSION} {} {}\n",
            self.purpose.as_str(),
            self.account_record_id
        )
    }

    fn parse(line: &[u8]) -> Result<Self, EnvelopeError> {
        let text = std::str::from_utf8(line).map_err(|_| EnvelopeError::MalformedBinding)?;
        let text = text
            .strip_suffix('\n')
            .ok_or(EnvelopeError::MalformedBinding)?;
        let rest = text
            .strip_prefix(BINDING_PREFIX)
            .ok_or(EnvelopeError::MalformedBinding)?;
        let mut parts = rest.split(' ');
        let version: u32 = parts
            .next()
            .ok_or(EnvelopeError::MalformedBinding)?
            .parse()
            .map_err(|_| EnvelopeError::MalformedBinding)?;
        if version != ENVELOPE_VERSION {
            return Err(EnvelopeError::UnsupportedVersion(version));
        }
        let purpose = parts
            .next()
            .and_then(EnvelopePurpose::parse)
            .ok_or(EnvelopeError::MalformedBinding)?;
        let account_record_id = parts.next().ok_or(EnvelopeError::MalformedBinding)?;
        if parts.next().is_some() || !valid_account_id(account_record_id) {
            return Err(EnvelopeError::MalformedBinding);
        }
        Ok(Self {
            purpose,
            account_record_id: account_record_id.to_owned(),
        })
    }
}

fn valid_account_id(value: &str) -> bool {
    !value.is_empty()
        && value.len() <= MAX_ACCOUNT_ID
        && value.bytes().all(|byte| {
            byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_' | b'.' | b':' | b'@')
        })
}

#[derive(Debug)]
pub(crate) enum EnvelopeError {
    Io(io::Error),
    NotAnAgeFile,
    NotPassphraseEncrypted,
    WrongPassphrase,
    ExcessiveWork { required: u8, maximum: u8 },
    Tampered,
    Truncated,
    HeaderTooLarge,
    MalformedBinding,
    UnsupportedVersion(u32),
    BindingMismatch,
    Encrypt(age::EncryptError),
}

impl std::fmt::Display for EnvelopeError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::Io(error) => write!(f, "envelope I/O error: {error}"),
            Self::NotAnAgeFile => write!(f, "not an age file"),
            Self::NotPassphraseEncrypted => write!(f, "age file is not passphrase encrypted"),
            Self::WrongPassphrase => write!(f, "wrong passphrase"),
            Self::ExcessiveWork { required, maximum } => {
                write!(f, "scrypt work factor {required} exceeds {maximum}")
            }
            Self::Tampered => write!(f, "envelope authentication failed"),
            Self::Truncated => write!(f, "envelope is truncated"),
            Self::HeaderTooLarge => write!(f, "envelope header is too large"),
            Self::MalformedBinding => write!(f, "envelope binding is malformed"),
            Self::UnsupportedVersion(version) => {
                write!(f, "unsupported envelope version {version}")
            }
            Self::BindingMismatch => write!(f, "envelope binding does not match"),
            Self::Encrypt(error) => write!(f, "envelope encryption failed: {error}"),
        }
    }
}

impl std::error::Error for EnvelopeError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Self::Io(error) => Some(error),
            Self::Encrypt(error) => Some(error),
            _ => None,
        }
    }
}

impl From<io::Error> for EnvelopeError {
    fn from(error: io::Error) -> Self {
        Self::Io(error)
    }
}

/// A streaming age encryptor with the binding line already written; the
/// caller finishes it explicitly, so a dropped writer never authenticates.
pub(crate) struct EncryptStream<W: Write> {
    inner: age::stream::StreamWriter<W>,
}

impl<W: Write> Write for EncryptStream<W> {
    fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
        self.inner.write(buf)
    }

    fn flush(&mut self) -> io::Result<()> {
        self.inner.flush()
    }
}

impl<W: Write> EncryptStream<W> {
    pub(crate) fn finish(self) -> Result<W, EnvelopeError> {
        Ok(self.inner.finish()?)
    }
}

pub(crate) fn encrypt_stream<W: Write>(
    passphrase: SecretString,
    binding: &EnvelopeBinding,
    ciphertext: W,
) -> Result<EncryptStream<W>, EnvelopeError> {
    let mut recipient = age::scrypt::Recipient::new(passphrase);
    recipient.set_work_factor(ENCRYPT_WORK_FACTOR);
    let encryptor =
        age::Encryptor::with_recipients(std::iter::once(&recipient as &dyn age::Recipient))
            .map_err(EnvelopeError::Encrypt)?;
    let mut writer = EncryptStream {
        inner: encryptor.wrap_output(ciphertext)?,
    };
    writer.write_all(binding.encode().as_bytes())?;
    Ok(writer)
}

/// Encrypts `plaintext` to `ciphertext`, prefixing the authenticated payload
/// with the binding line. The age stream is finished before returning.
pub(crate) fn encrypt<R: Read, W: Write>(
    passphrase: SecretString,
    binding: &EnvelopeBinding,
    mut plaintext: R,
    ciphertext: W,
) -> Result<(), EnvelopeError> {
    let mut writer = encrypt_stream(passphrase, binding, ciphertext)?;
    io::copy(&mut plaintext, &mut writer)?;
    writer.finish()?;
    Ok(())
}

/// Decrypts `ciphertext` into `plaintext` only if the embedded binding matches
/// `expected`. The final age chunk must authenticate; a missing one is
/// [`EnvelopeError::Truncated`].
pub(crate) fn decrypt<R: Read, W: Write>(
    passphrase: SecretString,
    expected: &EnvelopeBinding,
    ciphertext: R,
    mut plaintext: W,
) -> Result<(), EnvelopeError> {
    let mut reader = BufReader::new(ciphertext);
    let header = read_bounded_header(&mut reader)?;
    let decryptor =
        age::Decryptor::new(io::Cursor::new(header).chain(reader)).map_err(map_decrypt_error)?;
    if !decryptor.is_scrypt() {
        return Err(EnvelopeError::NotPassphraseEncrypted);
    }
    let mut identity = age::scrypt::Identity::new(passphrase);
    identity.set_max_work_factor(MAX_WORK_FACTOR);
    let stream = decryptor
        .decrypt(std::iter::once(&identity as &dyn age::Identity))
        .map_err(map_decrypt_error)?;
    let mut stream = BufReader::new(stream);
    let found = EnvelopeBinding::parse(&read_binding_line(&mut stream)?)?;
    if found.purpose != expected.purpose || found.account_record_id != expected.account_record_id {
        return Err(EnvelopeError::BindingMismatch);
    }
    io::copy(&mut stream, &mut plaintext).map_err(map_stream_error)?;
    Ok(())
}

fn read_bounded_header<R: Read>(reader: &mut BufReader<R>) -> Result<Vec<u8>, EnvelopeError> {
    let mut header = Vec::new();
    let mut limited = reader.by_ref().take((MAX_HEADER_BYTES + 1) as u64);
    let mut first = true;
    loop {
        let mut line = Vec::new();
        let read = limited.read_until(b'\n', &mut line)?;
        if read == 0 {
            return Err(if first {
                EnvelopeError::NotAnAgeFile
            } else {
                EnvelopeError::Truncated
            });
        }
        if first {
            if !line.starts_with(b"age-encryption.org/") {
                return Err(EnvelopeError::NotAnAgeFile);
            }
            first = false;
        }
        header.extend_from_slice(&line);
        if header.len() > MAX_HEADER_BYTES {
            return Err(EnvelopeError::HeaderTooLarge);
        }
        if line.starts_with(b"---") {
            return Ok(header);
        }
    }
}

fn read_binding_line<R: BufRead>(reader: &mut R) -> Result<Vec<u8>, EnvelopeError> {
    let mut line = Vec::new();
    loop {
        let mut byte = [0u8; 1];
        match reader.read(&mut byte) {
            Ok(0) => return Err(EnvelopeError::Truncated),
            Ok(_) => {
                line.push(byte[0]);
                if byte[0] == b'\n' {
                    return Ok(line);
                }
                if line.len() >= MAX_BINDING_LINE {
                    return Err(EnvelopeError::MalformedBinding);
                }
            }
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) => return Err(map_stream_error(error)),
        }
    }
}

fn map_stream_error(error: io::Error) -> EnvelopeError {
    match error.kind() {
        io::ErrorKind::UnexpectedEof => EnvelopeError::Truncated,
        io::ErrorKind::InvalidData => EnvelopeError::Tampered,
        _ => EnvelopeError::Io(error),
    }
}

fn map_decrypt_error(error: age::DecryptError) -> EnvelopeError {
    match error {
        age::DecryptError::ExcessiveWork { required, .. } => EnvelopeError::ExcessiveWork {
            required,
            maximum: MAX_WORK_FACTOR,
        },
        age::DecryptError::NoMatchingKeys
        | age::DecryptError::KeyDecryptionFailed
        | age::DecryptError::DecryptionFailed => EnvelopeError::WrongPassphrase,
        age::DecryptError::InvalidMac => EnvelopeError::Tampered,
        age::DecryptError::InvalidHeader | age::DecryptError::UnknownFormat => {
            EnvelopeError::NotAnAgeFile
        }
        age::DecryptError::Io(error) => map_stream_error(error),
        _ => EnvelopeError::Tampered,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const PASSPHRASE: &str = "lightning-envelope-test-passphrase";
    const OTHER_PASSPHRASE: &str = "lightning-envelope-other-passphrase";
    const FIXTURE_PASSPHRASE: &str = "test-envelope-passphrase";
    const ACCOUNT: &str = "acct-fixture-0001";
    const PAYLOAD: &[u8] = b"envelope payload with a 64 KiB boundary below\n";

    fn secret(passphrase: &str) -> SecretString {
        SecretString::from(passphrase.to_owned())
    }

    fn binding(purpose: EnvelopePurpose, account: &str) -> EnvelopeBinding {
        EnvelopeBinding::new(purpose, account).expect("valid binding")
    }

    fn encrypt_bytes(passphrase: &str, binding: &EnvelopeBinding) -> Vec<u8> {
        let mut ciphertext = Vec::new();
        encrypt(secret(passphrase), binding, PAYLOAD, &mut ciphertext).expect("encrypt");
        ciphertext
    }

    fn decrypt_bytes(
        passphrase: &str,
        expected: &EnvelopeBinding,
        ciphertext: &[u8],
    ) -> Result<Vec<u8>, EnvelopeError> {
        let mut plaintext = Vec::new();
        decrypt(secret(passphrase), expected, ciphertext, &mut plaintext)?;
        Ok(plaintext)
    }

    #[test]
    fn round_trip_returns_payload() {
        let vault = binding(EnvelopePurpose::Vault, ACCOUNT);
        let ciphertext = encrypt_bytes(PASSPHRASE, &vault);
        assert_eq!(
            decrypt_bytes(PASSPHRASE, &vault, &ciphertext).unwrap(),
            PAYLOAD
        );
    }

    #[test]
    fn wrong_passphrase_is_rejected() {
        let vault = binding(EnvelopePurpose::Vault, ACCOUNT);
        let ciphertext = encrypt_bytes(PASSPHRASE, &vault);
        assert!(matches!(
            decrypt_bytes(OTHER_PASSPHRASE, &vault, &ciphertext),
            Err(EnvelopeError::WrongPassphrase)
        ));
    }

    #[test]
    fn bit_flip_is_rejected() {
        let vault = binding(EnvelopePurpose::Vault, ACCOUNT);
        let mut ciphertext = encrypt_bytes(PASSPHRASE, &vault);
        let last = ciphertext.len() - 20;
        ciphertext[last] ^= 0x01;
        assert!(matches!(
            decrypt_bytes(PASSPHRASE, &vault, &ciphertext),
            Err(EnvelopeError::Tampered)
        ));
    }

    #[test]
    fn truncated_final_block_is_rejected() {
        let vault = binding(EnvelopePurpose::Vault, ACCOUNT);
        let mut ciphertext = encrypt_bytes(PASSPHRASE, &vault);
        ciphertext.truncate(ciphertext.len() - 1);
        assert!(matches!(
            decrypt_bytes(PASSPHRASE, &vault, &ciphertext),
            Err(EnvelopeError::Tampered)
        ));
    }

    #[test]
    fn excessive_scrypt_work_is_rejected() {
        let vault = binding(EnvelopePurpose::Vault, ACCOUNT);
        let mut ciphertext = encrypt_bytes(PASSPHRASE, &vault);
        let marker = b" 17\n";
        let position = ciphertext
            .windows(marker.len())
            .position(|window| window == marker)
            .expect("written work factor in header");
        ciphertext[position + 1..position + 3].copy_from_slice(b"19");
        assert!(matches!(
            decrypt_bytes(PASSPHRASE, &vault, &ciphertext),
            Err(EnvelopeError::ExcessiveWork {
                required: 19,
                maximum: MAX_WORK_FACTOR
            })
        ));
    }

    #[test]
    fn purpose_and_account_are_bound() {
        let vault = binding(EnvelopePurpose::Vault, ACCOUNT);
        let archive = binding(EnvelopePurpose::Archive, ACCOUNT);
        let other_account = binding(EnvelopePurpose::Vault, "acct-fixture-0002");
        let ciphertext = encrypt_bytes(PASSPHRASE, &vault);
        assert!(matches!(
            decrypt_bytes(PASSPHRASE, &archive, &ciphertext),
            Err(EnvelopeError::BindingMismatch)
        ));
        assert!(matches!(
            decrypt_bytes(PASSPHRASE, &other_account, &ciphertext),
            Err(EnvelopeError::BindingMismatch)
        ));
    }

    #[test]
    fn vault_and_archive_passphrases_do_not_interchange() {
        let vault = binding(EnvelopePurpose::Vault, ACCOUNT);
        let archive = binding(EnvelopePurpose::Archive, ACCOUNT);
        let ciphertext = encrypt_bytes(PASSPHRASE, &archive);
        assert!(matches!(
            decrypt_bytes(OTHER_PASSPHRASE, &archive, &ciphertext),
            Err(EnvelopeError::WrongPassphrase)
        ));
        let vault_ciphertext = encrypt_bytes(PASSPHRASE, &vault);
        assert!(matches!(
            decrypt_bytes(OTHER_PASSPHRASE, &vault, &vault_ciphertext),
            Err(EnvelopeError::WrongPassphrase)
        ));
    }

    #[test]
    fn oversized_header_is_rejected_before_parsing() {
        let mut ciphertext = b"age-encryption.org/v1\n".to_vec();
        ciphertext.extend(std::iter::repeat(b'a').take(MAX_HEADER_BYTES));
        let vault = binding(EnvelopePurpose::Vault, ACCOUNT);
        assert!(matches!(
            decrypt_bytes(PASSPHRASE, &vault, &ciphertext),
            Err(EnvelopeError::HeaderTooLarge)
        ));
    }

    #[test]
    fn non_age_input_is_rejected() {
        let vault = binding(EnvelopePurpose::Vault, ACCOUNT);
        assert!(matches!(
            decrypt_bytes(PASSPHRASE, &vault, b"definitely not an age file\n"),
            Err(EnvelopeError::NotAnAgeFile)
        ));
    }

    /// Fixture produced by the official Go implementation:
    /// `age v1.3.2` (age-v1.3.2-linux-amd64.tar.gz, sha256
    /// `cbe24006683f8eb669266162894b9a522a1af52f2665fbc63a4bb032ed26ac10`),
    /// scrypt work factor 18, passphrase [`FIXTURE_PASSPHRASE`], SHA-256
    /// `a207677eff254408b8c3f6deefbf96a0ceba2be6fd3aa070dba8c9c1e9638aa4`.
    const OFFICIAL_AGE_FIXTURE: &[u8] = include_bytes!("testdata/age-v1.3.2-scrypt.age");

    #[test]
    fn official_age_cli_fixture_decrypts() {
        let vault = binding(EnvelopePurpose::Vault, ACCOUNT);
        assert_eq!(
            decrypt_bytes(FIXTURE_PASSPHRASE, &vault, OFFICIAL_AGE_FIXTURE).unwrap(),
            b"fixture-payload-from-age-v1.3.2\n"
        );
        assert!(decrypt_bytes(OTHER_PASSPHRASE, &vault, OFFICIAL_AGE_FIXTURE).is_err());
    }

    #[test]
    fn written_work_factor_is_within_the_decryption_ceiling() {
        assert!(ENCRYPT_WORK_FACTOR <= MAX_WORK_FACTOR);
    }
}
