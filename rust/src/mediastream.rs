//! The download behind a press on play or a save: the same media request as
//! mediafetch.rs, read chunk by chunk, so it can report how far it is and give
//! up only when nothing arrives any more.

use std::borrow::Cow;
use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Duration;

use matrix_sdk::{
    ruma::{
        api::{
            auth_scheme::SendAccessToken,
            client::{account::whoami, authenticated_media, media},
            error::ErrorKind,
            IncomingResponseExt, Metadata, OutgoingRequestExt, SupportedVersions,
        },
        exports::http,
        MxcUri,
    },
    Client, HttpError,
};
use tokio::time::{timeout_at, Instant};

const MAX_REDIRECTS: usize = 5;
const MAX_ERROR_BODY: usize = 64 * 1024;
const ERROR_BODY_TIMEOUT: Duration = Duration::from_secs(10);
/// A declared length is the server's word, so it never reserves more than this.
const MAX_RESERVE: usize = 16 * 1024 * 1024;

#[derive(Debug, Clone, Copy)]
pub(crate) struct Limits {
    /// Until the first byte: a homeserver fetching a remote file is silent.
    pub first_byte: Duration,
    /// Between two chunks after that.
    pub stall: Duration,
    pub overall: Duration,
    pub cap: u64,
}

impl Limits {
    pub(crate) fn for_user() -> Self {
        Self {
            first_byte: Duration::from_secs(120),
            stall: Duration::from_secs(60),
            overall: Duration::from_secs(60 * 60),
            // The larger of the two classes that share one download; the
            // smaller one is applied per waiter (mediafetch::follow).
            cap: crate::rooms::media_size_cap(2),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum StreamError {
    Stalled,
    TooLong,
    TooLarge,
    Redirected,
    NoRoute,
}

impl StreamError {
    pub(crate) fn category(self) -> &'static str {
        match self {
            StreamError::Stalled | StreamError::TooLong => "timeout",
            StreamError::TooLarge => "too_large",
            StreamError::Redirected => "blocked",
            StreamError::NoRoute => "network",
        }
    }
}

impl std::fmt::Display for StreamError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(match self {
            StreamError::Stalled => "the download stalled",
            StreamError::TooLong => "the download took too long",
            StreamError::TooLarge => "the file is too large",
            StreamError::Redirected => "the server redirected the download elsewhere",
            StreamError::NoRoute => "no usable network route",
        })
    }
}

impl std::error::Error for StreamError {}

impl From<StreamError> for matrix_sdk::Error {
    fn from(err: StreamError) -> Self {
        matrix_sdk::Error::UnknownError(Box::new(err))
    }
}

pub(crate) fn stream_error(err: &matrix_sdk::Error) -> Option<StreamError> {
    match err {
        matrix_sdk::Error::UnknownError(inner) => inner.downcast_ref::<StreamError>().copied(),
        _ => None,
    }
}

/// Bytes so far and the announced length (0 while unknown).
#[derive(Debug, Default)]
pub(crate) struct Progress {
    received: AtomicU64,
    total: AtomicU64,
}

impl Progress {
    fn begin(&self, total: Option<u64>) {
        self.received.store(0, Ordering::Relaxed);
        self.total.store(total.unwrap_or(0), Ordering::Relaxed);
    }

    fn advance(&self, received: u64) {
        self.received.store(received, Ordering::Relaxed);
    }

    pub(crate) fn exceeds(&self, cap: u64) -> bool {
        self.received.load(Ordering::Relaxed) > cap || self.total.load(Ordering::Relaxed) > cap
    }

    /// `declared` is the sender's word; it is dropped once it proves wrong.
    pub(crate) fn snapshot(&self, declared: Option<u64>) -> (u64, u64) {
        let received = self.received.load(Ordering::Relaxed);
        let announced = self.total.load(Ordering::Relaxed);
        let total = if announced > 0 { announced } else { declared.unwrap_or(0) };
        (received, if total >= received { total } else { 0 })
    }
}

fn http_client(
    store_path: &Path,
    homeserver: &url::Url,
) -> Result<(reqwest::Client, bool), StreamError> {
    let configured = crate::route::client_for_builder(store_path)
        .map_err(|_| StreamError::NoRoute)?;
    let proxy_resolves = configured.is_some()
        || ["HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY", "http_proxy", "https_proxy", "all_proxy"]
            .iter()
            .any(|name| std::env::var_os(name).is_some());
    let client = build_client(configured.unwrap_or_else(direct_builder), homeserver)?;
    Ok((client, proxy_resolves))
}

fn direct_builder() -> reqwest::ClientBuilder {
    reqwest::Client::builder()
        .user_agent(crate::USER_AGENT)
        .min_tls_version(reqwest::tls::Version::TLS_1_2)
}

fn build_client(
    builder: reqwest::ClientBuilder,
    homeserver: &url::Url,
) -> Result<reqwest::Client, StreamError> {
    builder
        .https_only(homeserver.scheme() == "https")
        .redirect(reqwest::redirect::Policy::none())
        .referer(false)
        .build()
        .map_err(|_| StreamError::NoRoute)
}

async fn redirect_target(
    current: &url::Url,
    location: &str,
    homeserver: &url::Url,
    proxy_resolves: bool,
    first_by: Instant,
) -> Result<(url::Url, Option<reqwest::Client>), StreamError> {
    let mut next = current.join(location).map_err(|_| StreamError::Redirected)?;
    next.set_fragment(None);
    if !matches!(next.scheme(), "http" | "https")
        || (current.scheme() == "https" && next.scheme() != "https")
        || (homeserver.scheme() == "https" && next.scheme() != "https")
        || !next.username().is_empty()
        || next.password().is_some()
    {
        return Err(StreamError::Redirected);
    }
    if next.origin() == homeserver.origin() {
        return Ok((next, None));
    }
    let is_name = matches!(next.host(), Some(url::Host::Domain(_)));
    if is_name && proxy_resolves {
        // A proxy can resolve the hostname again and bypass the address pin.
        return Err(StreamError::Redirected);
    }
    let address = timeout_at(first_by, crate::rooms::public_media_address(&next))
        .await
        .map_err(|_| StreamError::Stalled)?
        .map_err(|failure| match failure {
            "dns_failure" => StreamError::NoRoute,
            _ => StreamError::Redirected,
        })?;
    let pinned = is_name.then(|| (next.host_str().expect("checked host"), address));
    let http = pinned.map(|(host, address)| {
        build_client(direct_builder().no_proxy().resolve(host, address), homeserver)
    }).transpose()?;
    Ok((next, http))
}

fn media_request(
    client: &Client,
    uri: &MxcUri,
    authenticated: bool,
    versions: &SupportedVersions,
) -> matrix_sdk::Result<reqwest::Request> {
    let homeserver = client.homeserver();
    let request = if authenticated {
        let token = client.access_token().ok_or(matrix_sdk::Error::AuthenticationRequired)?;
        authenticated_media::get_content::v1::Request::from_uri(uri)?
            .try_into_http_request::<Vec<u8>>(
                homeserver.as_str(),
                SendAccessToken::IfRequired(&token),
                Cow::Borrowed(versions),
            )
            .map_err(HttpError::IntoHttp)?
    } else {
        #[allow(deprecated)]
        let request = media::get_content::v3::Request::from_url(uri)?;
        request
            .try_into_http_request::<Vec<u8>>(
                homeserver.as_str(),
                SendAccessToken::None,
                Cow::Borrowed(versions),
            )
            .map_err(HttpError::IntoHttp)?
    };
    let mut request = reqwest::Request::try_from(request)?;
    if request.url().origin() != homeserver.origin() {
        return Err(StreamError::Redirected.into());
    }
    // Sensitive values are left out of reqwest's debug output.
    if let Some(value) = request.headers_mut().get_mut(reqwest::header::AUTHORIZATION) {
        value.set_sensitive(true);
    }
    Ok(request)
}

/// The file as the server stores it: still encrypted for an encrypted source.
pub(crate) async fn download(
    client: &Client,
    store_path: &Path,
    uri: &MxcUri,
    limits: Limits,
    progress: &Progress,
) -> matrix_sdk::Result<Vec<u8>> {
    tokio::time::timeout(limits.overall, attempt(client, store_path, uri, limits, progress))
        .await
        .unwrap_or_else(|_| Err(StreamError::TooLong.into()))
}

async fn attempt(
    client: &Client,
    store_path: &Path,
    uri: &MxcUri,
    limits: Limits,
    progress: &Progress,
) -> matrix_sdk::Result<Vec<u8>> {
    // One wait for everything before the first byte, or the parts would add up
    // past MediaBridge's watchdog.
    let first_by = Instant::now() + limits.first_byte;
    let homeserver = client.homeserver();
    let (http, proxy_resolves) = http_client(store_path, &homeserver)?;
    let versions = timeout_at(first_by, client.supported_versions())
        .await
        .map_err(|_| StreamError::Stalled)??;
    let authenticated = authenticated_media::get_content::v1::Request::PATH_BUILDER
        .is_supported(&versions);

    let request = media_request(client, uri, authenticated, &versions)?;
    let (response, stayed_home) =
        open(&http, request, proxy_resolves, &homeserver, first_by, limits).await?;
    match receive(response, first_by, limits, progress).await {
        Err(err)
            if authenticated && stayed_home
                && matches!(err.client_api_error_kind(), Some(ErrorKind::UnknownToken(_))) =>
        {
            refresh_token(client, first_by).await?;
            let request = media_request(client, uri, authenticated, &versions)?;
            let (response, _) =
                open(&http, request, proxy_resolves, &homeserver, first_by, limits).await?;
            receive(response, first_by, limits, progress).await
        }
        outcome => outcome,
    }
}

/// Lets the SDK deal with a rejected token: one small request through its own
/// client refreshes it, or reports the session as ended.
async fn refresh_token(client: &Client, by: Instant) -> matrix_sdk::Result<()> {
    let client = client.clone();
    // Its own task: a refresh dropped half way loses the new token, and a
    // cancelled download drops everything it awaits.
    let asked = tokio::spawn(async move {
        let config = crate::mediafetch::bounded_request_config(
            client.request_config(),
            Duration::from_secs(30),
        );
        client.send(whoami::v3::Request::new()).with_request_config(config).await
    });
    match timeout_at(by, asked).await.map_err(|_| StreamError::Stalled)? {
        Ok(answer) => {
            answer?;
            Ok(())
        }
        Err(err) => Err(matrix_sdk::Error::UnknownError(Box::new(err))),
    }
}

fn transport_error(err: reqwest::Error) -> matrix_sdk::Error {
    if err.is_timeout() {
        StreamError::Stalled.into()
    } else {
        err.without_url().into()
    }
}

async fn open(
    http: &reqwest::Client,
    mut request: reqwest::Request,
    proxy_resolves: bool,
    homeserver: &url::Url,
    first_by: Instant,
    limits: Limits,
) -> matrix_sdk::Result<(reqwest::Response, bool)> {
    use reqwest::header::{AUTHORIZATION, LOCATION};
    use reqwest::StatusCode;

    let mut stayed_home = true;
    let mut pinned_client = None;
    for redirects in 0..=MAX_REDIRECTS {
        let authorization = request.headers().get(AUTHORIZATION).cloned();
        *request.timeout_mut() = Some(limits.overall);
        let response = timeout_at(
            first_by, pinned_client.as_ref().unwrap_or(http).execute(request),
        )
        .await
        .map_err(|_| StreamError::Stalled)?
        .map_err(transport_error)?;
        match response.status() {
            StatusCode::MOVED_PERMANENTLY | StatusCode::FOUND | StatusCode::SEE_OTHER
            | StatusCode::TEMPORARY_REDIRECT | StatusCode::PERMANENT_REDIRECT
                if redirects < MAX_REDIRECTS => {}
            _ => return Ok((response, stayed_home)),
        }
        let location = response.headers().get(LOCATION).and_then(|value| value.to_str().ok())
            .ok_or(StreamError::Redirected)?;
        let (next, pin) =
            redirect_target(response.url(), location, homeserver, proxy_resolves, first_by).await?;
        stayed_home &= next.origin() == homeserver.origin();
        pinned_client = pin;
        request = reqwest::Request::new(reqwest::Method::GET, next);
        if stayed_home {
            if let Some(authorization) = authorization {
                request.headers_mut().insert(AUTHORIZATION, authorization);
            }
        }
    }
    unreachable!()
}

async fn receive(
    mut response: reqwest::Response,
    first_by: Instant,
    limits: Limits,
    progress: &Progress,
) -> matrix_sdk::Result<Vec<u8>> {
    let status = response.status();
    if !status.is_success() {
        return Err(if status.as_u16() < 400 {
            StreamError::Redirected.into()
        } else {
            refusal(response).await
        });
    }
    let announced = response.content_length();
    if announced.is_some_and(|len| len > limits.cap) {
        return Err(StreamError::TooLarge.into());
    }
    progress.begin(announced);
    let reserve = announced.unwrap_or(0).min(MAX_RESERVE as u64) as usize;
    let mut body: Vec<u8> = Vec::with_capacity(reserve);
    let mut deadline = first_by;
    loop {
        let chunk = timeout_at(deadline, response.chunk())
            .await
            .map_err(|_| StreamError::Stalled)?
            .map_err(transport_error)?;
        let Some(chunk) = chunk else {
            return Ok(body);
        };
        if chunk.is_empty() {
            continue;
        }
        if body.len() as u64 + chunk.len() as u64 > limits.cap {
            return Err(StreamError::TooLarge.into());
        }
        body.extend_from_slice(&chunk);
        progress.advance(body.len() as u64);
        deadline = Instant::now() + limits.stall;
    }
}

/// The error the SDK makes of the same answer, so both paths are classified
/// alike.
async fn refusal(mut response: reqwest::Response) -> matrix_sdk::Error {
    let deadline = Instant::now() + ERROR_BODY_TIMEOUT;
    let mut body: Vec<u8> = Vec::new();
    while body.len() < MAX_ERROR_BODY {
        match timeout_at(deadline, response.chunk()).await {
            Ok(Ok(Some(chunk))) => {
                let remaining = MAX_ERROR_BODY - body.len();
                body.extend_from_slice(&chunk[..chunk.len().min(remaining)]);
            }
            _ => break,
        }
    }
    let mut answer = http::Response::new(body.as_slice());
    *answer.status_mut() = response.status();
    *answer.headers_mut() = response.headers().clone();
    match authenticated_media::get_content::v1::Response::try_from_http_response(answer) {
        Err(err) => HttpError::from(err).into(),
        Ok(_) => StreamError::Redirected.into(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::mediafetch::{follow, user_download};
    use matrix_sdk::{
        media::{MediaFormat, MediaRequestParameters},
        ruma::{
            events::room::{EncryptedFile, MediaSource},
            OwnedMxcUri,
        },
        test_utils::mocks::MatrixMockServer,
    };
    use std::sync::{Arc, Mutex};
    use tokio::{
        io::{AsyncReadExt, AsyncWriteExt},
        net::TcpListener,
        sync::oneshot,
    };
    use wiremock::{
        matchers::{method, path, path_regex},
        Mock, MockServer, ResponseTemplate,
    };

    const BOUND: Duration = Duration::from_secs(20);

    fn limits() -> Limits {
        Limits {
            first_byte: Duration::from_secs(10),
            stall: Duration::from_secs(10),
            overall: Duration::from_secs(15),
            cap: 1024 * 1024,
        }
    }

    enum Step {
        Send(Vec<u8>),
        Wait(Duration),
        Until(oneshot::Receiver<()>),
        /// Stay silent until the client goes away, then say so.
        UntilClosed(oneshot::Sender<()>),
    }

    /// Answers one request with `steps`; wiremock cannot send a body in parts.
    async fn serve(steps: Vec<Step>) -> url::Url {
        let listener = TcpListener::bind("127.0.0.1:0").await.expect("bind");
        let url = format!("http://{}/file", listener.local_addr().unwrap());
        tokio::spawn(async move {
            let (mut stream, _) = listener.accept().await.expect("accept");
            let mut seen = Vec::new();
            let mut buffer = [0u8; 1024];
            while !seen.windows(4).any(|w| w == b"\r\n\r\n") {
                let read = stream.read(&mut buffer).await.unwrap_or(0);
                if read == 0 {
                    return;
                }
                seen.extend_from_slice(&buffer[..read]);
            }
            for step in steps {
                match step {
                    Step::Send(bytes) => {
                        if stream.write_all(&bytes).await.is_err() {
                            return;
                        }
                        let _ = stream.flush().await;
                    }
                    Step::Wait(time) => tokio::time::sleep(time).await,
                    Step::Until(go) => {
                        let _ = go.await;
                    }
                    Step::UntilClosed(gone) => {
                        while stream.read(&mut buffer).await.unwrap_or(0) > 0 {}
                        let _ = gone.send(());
                        return;
                    }
                }
            }
        });
        url::Url::parse(&url).unwrap()
    }

    fn head(length: usize) -> Step {
        Step::Send(
            format!("HTTP/1.1 200 OK\r\nContent-Length: {length}\r\nConnection: close\r\n\r\n")
                .into_bytes(),
        )
    }

    fn body(bytes: &[u8]) -> Step {
        Step::Send(bytes.to_vec())
    }

    async fn fetch(
        url: &url::Url,
        limits: Limits,
        progress: &Progress,
    ) -> matrix_sdk::Result<Vec<u8>> {
        let store = Path::new("");
        let (http, proxy_resolves) = http_client(store, url).unwrap();
        let request = reqwest::Request::new(reqwest::Method::GET, url.clone());
        let first_by = Instant::now() + limits.first_byte;
        tokio::time::timeout(BOUND, async {
            let (response, _) = open(&http, request, proxy_resolves, url, first_by, limits).await?;
            receive(response, first_by, limits, progress).await
        })
            .await
            .expect("bounded")
    }

    fn category(outcome: matrix_sdk::Result<Vec<u8>>) -> String {
        crate::mediafetch::failure_category(&outcome.expect_err("refused"))
    }

    #[tokio::test]
    async fn progress_counts_the_bytes_as_they_arrive() {
        let (go, wait) = oneshot::channel();
        let url = serve(vec![head(6), body(b"abc"), Step::Until(wait), body(b"def")]).await;
        let progress = Progress::default();
        let watch = async {
            while progress.snapshot(None) != (3, 6) {
                tokio::time::sleep(Duration::from_millis(5)).await;
            }
            go.send(()).unwrap();
        };
        let (outcome, ()) = tokio::time::timeout(BOUND, async {
            tokio::join!(fetch(&url, limits(), &progress), watch)
        })
        .await
        .expect("half the file was reported before the rest was sent");
        assert_eq!(outcome.unwrap(), b"abcdef");
        assert_eq!(progress.snapshot(None), (6, 6));
    }

    #[test]
    fn the_declared_size_stands_in_until_it_is_wrong() {
        let progress = Progress::default();
        progress.begin(None);
        progress.advance(40);
        assert_eq!(progress.snapshot(Some(100)), (40, 100));
        assert_eq!(progress.snapshot(Some(10)), (40, 0));
        assert_eq!(progress.snapshot(None), (40, 0));
        progress.begin(Some(80));
        progress.advance(40);
        assert_eq!(progress.snapshot(Some(100)), (40, 80));
    }

    #[tokio::test]
    async fn a_slow_download_lives_as_long_as_bytes_arrive() {
        let mut steps = vec![head(6)];
        for byte in b"abcdef" {
            steps.push(Step::Wait(Duration::from_millis(200)));
            steps.push(body(&[*byte]));
        }
        let url = serve(steps).await;
        let limits = Limits {
            first_byte: Duration::from_secs(1),
            stall: Duration::from_secs(1),
            ..limits()
        };
        let outcome = fetch(&url, limits, &Progress::default()).await;
        assert_eq!(outcome.unwrap(), b"abcdef", "1.2 s of transfer under a 1 s stall limit");
    }

    #[tokio::test]
    async fn silence_ends_a_download_before_and_after_the_first_byte() {
        let short = Duration::from_millis(200);
        let (gone, _closed) = oneshot::channel();
        let url = serve(vec![Step::UntilClosed(gone)]).await;
        let silent = Limits { first_byte: short, ..limits() };
        assert_eq!(category(fetch(&url, silent, &Progress::default()).await), "timeout");

        let (gone, _closed) = oneshot::channel();
        let url = serve(vec![head(6), body(b"abc"), Step::UntilClosed(gone)]).await;
        let stalling = Limits { stall: short, ..limits() };
        let progress = Progress::default();
        assert_eq!(category(fetch(&url, stalling, &progress).await), "timeout");
        assert_eq!(progress.snapshot(None), (3, 6));
    }

    #[tokio::test]
    async fn a_body_cut_short_is_an_error() {
        let url = serve(vec![head(6), body(b"abc")]).await;
        assert_eq!(category(fetch(&url, limits(), &Progress::default()).await), "network");
    }

    #[tokio::test]
    async fn the_cap_holds_with_and_without_a_length() {
        let small = Limits { cap: 4, ..limits() };
        let url = serve(vec![head(5), body(b"abcde")]).await;
        let progress = Progress::default();
        assert_eq!(category(fetch(&url, small, &progress).await), "too_large");
        assert_eq!(progress.snapshot(None), (0, 0), "refused on the length alone");

        let unannounced = b"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nabcde";
        let url = serve(vec![body(unannounced)]).await;
        assert_eq!(category(fetch(&url, small, &Progress::default()).await), "too_large");
    }

    const FILE: &str = "^/_matrix/client/v1/media/download/remote.example/";

    async fn logged_in() -> (MatrixMockServer, Client) {
        let server = MatrixMockServer::new().await;
        let client = server.client_builder().no_server_versions().build().await;
        server
            .mock_versions()
            .with_versions(vec!["v1.7", "v1.8", "v1.9", "v1.10"])
            .with_feature("org.matrix.msc3916.stable", true)
            .ok()
            .mount()
            .await;
        (server, client)
    }

    fn plain(id: &str) -> MediaRequestParameters {
        MediaRequestParameters {
            source: MediaSource::Plain(OwnedMxcUri::from(format!("mxc://remote.example/{id}"))),
            format: MediaFormat::File,
        }
    }

    async fn ask(
        client: &Client,
        request: &MediaRequestParameters,
        use_cache: bool,
        cap: u64,
    ) -> Result<Vec<u8>, Arc<matrix_sdk::Error>> {
        let (download, progress) =
            user_download(client, request, use_cache, Path::new(""), limits());
        tokio::time::timeout(BOUND, follow(download, &progress, cap, None, |_, _| {}))
            .await
            .expect("bounded")
    }

    fn bearer(request: &wiremock::Request) -> Option<String> {
        request.headers.get("authorization").map(|v| v.to_str().unwrap().to_owned())
    }

    #[tokio::test]
    async fn the_token_goes_to_the_homeserver() {
        let (server, client) = logged_in().await;
        server.mock_authed_media_download().ok_bytes(b"bytes".to_vec()).expect(1).mount().await;
        assert_eq!(ask(&client, &plain("Token"), false, 100).await.unwrap(), b"bytes");
        let requests = server.server().received_requests().await.unwrap();
        let file = requests.iter().find(|r| r.url.path().contains("/media/download/")).unwrap();
        assert_eq!(bearer(file), Some(format!("Bearer {}", client.access_token().unwrap())));
    }

    async fn check_external_redirect(return_home: bool) {
        let (_server, client) = logged_in().await;
        let proxy = MockServer::start().await;
        let proxy_url = url::Url::parse(&proxy.uri()).unwrap();
        let store = std::path::PathBuf::from(proxy_url.as_str());
        let route = crate::route::RouteConfig {
            kind: crate::route::RouteKind::Http,
            host: proxy_url.host_str().unwrap().to_owned(),
            port: proxy_url.port().unwrap(),
            username: None,
            password: None,
        };
        crate::route::set(0, &store, Some(crate::route::RouteState::Configured(route)));

        Mock::given(method("GET"))
            .and(path_regex(FILE))
            .respond_with(ResponseTemplate::new(307)
                .insert_header("location", "http://93.184.215.14/cdn")
                .insert_header("set-cookie", "session=private"))
            .expect(1)
            .mount(&proxy)
            .await;
        let file = ResponseTemplate::new(200).set_body_bytes(b"bytes".to_vec());
        let cdn = if return_home {
            Mock::given(method("GET"))
                .and(path("/stored"))
                .respond_with(file)
                .expect(1)
                .mount(&proxy)
                .await;
            ResponseTemplate::new(308).insert_header(
                "location", format!("{}/stored", client.homeserver().origin().ascii_serialization()),
            )
        } else {
            file
        };
        Mock::given(method("GET")).and(path("/cdn")).respond_with(cdn)
            .expect(1).mount(&proxy).await;

        let outcome = download(
            &client, &store, &OwnedMxcUri::from("mxc://remote.example/Away"),
            limits(), &Progress::default(),
        ).await;
        crate::route::forget(0, &store);
        assert_eq!(outcome.unwrap(), b"bytes");
        let requests = proxy.received_requests().await.unwrap();
        assert_eq!(requests.len(), if return_home { 3 } else { 2 });
        assert_eq!(requests[0].url.origin(), client.homeserver().origin());
        assert!(bearer(&requests[0]).is_some());
        assert_eq!(requests[1].url.host_str(), Some("93.184.215.14"));
        if return_home {
            assert_eq!(requests[2].url.origin(), client.homeserver().origin());
        }
        for request in &requests[1..] {
            assert!(bearer(request).is_none());
            assert!(!request.headers.contains_key("cookie"));
            assert!(!request.headers.contains_key("referer"));
        }
    }

    #[tokio::test]
    async fn an_external_redirect_delivers_the_file_without_credentials() {
        check_external_redirect(false).await;
    }

    #[tokio::test]
    async fn an_external_redirect_cannot_restore_credentials_on_return() {
        check_external_redirect(true).await;
    }

    #[tokio::test]
    async fn a_redirect_cannot_downgrade_https() {
        let home = url::Url::parse("https://homeserver.example").unwrap();
        let result = redirect_target(
            &home, "http://93.184.215.14/file", &home, false, Instant::now(),
        ).await;
        assert_eq!(result.unwrap_err(), StreamError::Redirected);
    }

    #[tokio::test]
    async fn a_redirect_to_another_private_origin_is_refused() {
        let (server, client) = logged_in().await;
        let home = client.homeserver();
        let elsewhere = MockServer::start().await;
        Mock::given(method("GET"))
            .and(path_regex(FILE))
            .respond_with(ResponseTemplate::new(307).insert_header("location", elsewhere.uri()))
            .expect(1)
            .mount(server.server())
            .await;
        assert_ne!(home.origin(), url::Url::parse(&elsewhere.uri()).unwrap().origin());
        let err = ask(&client, &plain("Private"), false, 100).await.unwrap_err();
        assert_eq!(stream_error(&err), Some(StreamError::Redirected));
        assert!(elsewhere.received_requests().await.unwrap().is_empty());
    }

    #[tokio::test]
    async fn a_redirect_to_a_local_hostname_is_refused_before_dns() {
        let home = url::Url::parse("https://homeserver.example").unwrap();
        let result = redirect_target(
            &home, "https://cdn.localhost./file", &home, false,
            Instant::now() + limits().first_byte,
        ).await;
        assert_eq!(result.unwrap_err(), StreamError::Redirected);
    }

    #[tokio::test]
    async fn a_redirect_loop_stops_at_the_limit() {
        let (server, client) = logged_in().await;
        Mock::given(method("GET"))
            .and(path_regex(FILE))
            .respond_with(ResponseTemplate::new(307)
                .insert_header("location", "/_matrix/client/v1/media/download/remote.example/Loop"))
            .expect((MAX_REDIRECTS + 1) as u64)
            .mount(server.server())
            .await;
        let err = ask(&client, &plain("Loop"), false, 100).await.unwrap_err();
        assert_eq!(stream_error(&err), Some(StreamError::Redirected));
    }

    #[tokio::test]
    async fn a_redirect_on_the_homeserver_is_followed() {
        let (server, client) = logged_in().await;
        Mock::given(method("GET"))
            .and(path_regex(FILE))
            .respond_with(ResponseTemplate::new(307).insert_header("location", "/stored"))
            .mount(server.server())
            .await;
        Mock::given(method("GET"))
            .and(path("/stored"))
            .respond_with(ResponseTemplate::new(200).set_body_bytes(b"bytes".to_vec()))
            .mount(server.server())
            .await;
        assert_eq!(ask(&client, &plain("Here"), false, 100).await.unwrap(), b"bytes");
    }

    #[tokio::test]
    async fn server_errors_keep_their_categories() {
        for (status, answer, expected) in [
            (404u16, serde_json::json!({"errcode": "M_NOT_FOUND", "error": "gone"}), "not_found"),
            (403, serde_json::json!({"errcode": "M_FORBIDDEN", "error": "no"}), "forbidden"),
            (502, serde_json::json!({"errcode": "M_UNKNOWN", "error": "bad"}), "server_error"),
        ] {
            let (server, client) = logged_in().await;
            Mock::given(method("GET"))
                .and(path_regex(FILE))
                .respond_with(ResponseTemplate::new(status).set_body_json(answer))
                .expect(1)
                .mount(server.server())
                .await;
            let err = ask(&client, &plain("Refused"), false, 100).await.expect_err("refused");
            assert_eq!(crate::mediafetch::classify_media_error(&err), expected);
        }
    }

    #[tokio::test]
    async fn a_rejected_token_is_left_to_the_sdk_and_the_file_asked_again() {
        let (server, client) = logged_in().await;
        Mock::given(method("GET"))
            .and(path_regex(FILE))
            .respond_with(ResponseTemplate::new(401).set_body_json(serde_json::json!({
                "errcode": "M_UNKNOWN_TOKEN", "error": "expired", "soft_logout": true
            })))
            .up_to_n_times(1)
            .expect(1)
            .mount(server.server())
            .await;
        Mock::given(method("GET"))
            .and(path_regex("^/_matrix/client/.*/account/whoami$"))
            .respond_with(ResponseTemplate::new(200).set_body_json(serde_json::json!({
                "user_id": client.user_id().unwrap()
            })))
            .expect(1)
            .mount(server.server())
            .await;
        Mock::given(method("GET"))
            .and(path_regex(FILE))
            .respond_with(ResponseTemplate::new(200).set_body_bytes(b"bytes".to_vec()))
            .expect(1)
            .mount(server.server())
            .await;
        assert_eq!(ask(&client, &plain("Expired"), false, 100).await.unwrap(), b"bytes");
    }

    fn encrypted(id: &str, content: &[u8]) -> (MediaRequestParameters, Vec<u8>) {
        use std::io::Read;
        let mut reader = std::io::Cursor::new(content.to_vec());
        let mut encryptor = matrix_sdk_base::crypto::AttachmentEncryptor::new(&mut reader);
        let mut ciphertext = Vec::new();
        encryptor.read_to_end(&mut ciphertext).expect("encrypt");
        let keys = encryptor.finish();
        let url = OwnedMxcUri::from(format!("mxc://remote.example/{id}"));
        let file = EncryptedFile::new(url, keys.encryption_info, keys.hashes);
        let request = MediaRequestParameters {
            source: MediaSource::Encrypted(Box::new(file)),
            format: MediaFormat::File,
        };
        (request, ciphertext)
    }

    #[tokio::test]
    async fn an_encrypted_file_arrives_decrypted() {
        let (server, client) = logged_in().await;
        let (request, ciphertext) = encrypted("Sealed", b"the plain file");
        assert_ne!(ciphertext, b"the plain file");
        server.mock_authed_media_download().ok_bytes(ciphertext).expect(1).mount().await;
        assert_eq!(ask(&client, &request, false, 100).await.unwrap(), b"the plain file");
    }

    #[tokio::test]
    async fn a_file_that_fails_its_hash_is_neither_returned_nor_cached() {
        let (server, client) = logged_in().await;
        let (request, mut ciphertext) = encrypted("Tampered", b"the plain file");
        *ciphertext.last_mut().unwrap() ^= 1;
        // Asked twice: the second answer must come from the server again.
        server.mock_authed_media_download().ok_bytes(ciphertext).expect(2).mount().await;
        assert!(ask(&client, &request, true, 100).await.is_err());
        assert!(ask(&client, &request, true, 100).await.is_err());
    }

    #[tokio::test]
    async fn two_waiters_share_one_transfer_and_each_keeps_its_own_cap() {
        let (server, client) = logged_in().await;
        Mock::given(method("GET"))
            .and(path_regex(FILE))
            .respond_with(
                ResponseTemplate::new(200)
                    .set_body_bytes(b"bytes".to_vec())
                    .set_delay(Duration::from_millis(300)),
            )
            .expect(1)
            .mount(server.server())
            .await;
        let request = plain("Shared");
        let (play, first) = user_download(&client, &request, false, Path::new(""), limits());
        let (save, second) = user_download(&client, &request, false, Path::new(""), limits());
        assert!(Arc::ptr_eq(&first, &second), "one download has one progress");
        let (play, save) = tokio::time::timeout(BOUND, async {
            tokio::join!(
                follow(play, &first, 4, None, |_, _| {}),
                follow(save, &second, 100, None, |_, _| {}),
            )
        })
        .await
        .expect("bounded");
        assert_eq!(stream_error(&play.unwrap_err()), Some(StreamError::TooLarge));
        assert_eq!(save.unwrap(), b"bytes");
    }

    #[tokio::test]
    async fn a_completed_download_still_respects_the_waiters_cap() {
        let bytes = Arc::new(b"bytes".to_vec());
        let outcome = follow(
            std::future::ready(Ok(bytes)), &Progress::default(), 4, None, |_, _| {},
        ).await;
        assert_eq!(stream_error(&outcome.unwrap_err()), Some(StreamError::TooLarge));
    }

    #[tokio::test]
    async fn a_waiter_reports_each_step_once_and_stops_at_its_own_cap() {
        let progress = Progress::default();
        progress.begin(Some(50));
        progress.advance(10);
        let seen = Mutex::new(Vec::new());
        let never = std::future::pending::<Result<Arc<Vec<u8>>, Arc<matrix_sdk::Error>>>();
        let outcome = {
            let waiter = follow(never, &progress, 60, None, |received, total| {
                seen.lock().unwrap().push((received, total));
            });
            let source = async {
                tokio::time::sleep(Duration::from_millis(900)).await;
                progress.advance(20);
                tokio::time::sleep(Duration::from_millis(600)).await;
                progress.advance(61);
            };
            let (outcome, ()) =
                tokio::time::timeout(BOUND, async { tokio::join!(waiter, source) })
                    .await
                    .expect("bounded");
            outcome
        };
        assert_eq!(*seen.lock().unwrap(), vec![(10, 50), (20, 50)]);
        assert_eq!(stream_error(&outcome.unwrap_err()), Some(StreamError::TooLarge));
    }

    #[tokio::test]
    async fn a_dropped_download_closes_the_connection() {
        let (gone, closed) = oneshot::channel();
        let url = serve(vec![head(6), body(b"abc"), Step::UntilClosed(gone)]).await;
        let progress = Arc::new(Progress::default());
        let seen = Arc::clone(&progress);
        let running = tokio::spawn(async move { fetch(&url, limits(), &seen).await });
        tokio::time::timeout(BOUND, async {
            while progress.snapshot(None).0 == 0 {
                tokio::time::sleep(Duration::from_millis(5)).await;
            }
        })
        .await
        .expect("the transfer started");
        running.abort();
        tokio::time::timeout(Duration::from_secs(5), closed)
            .await
            .expect("the server sees the transfer end")
            .unwrap();
    }

    #[test]
    fn the_first_byte_wait_ends_before_the_bridge_watchdog() {
        // MediaBridge::m_saveTimeoutMs, counted from the last progress.
        let watchdog = Duration::from_secs(300);
        let limits = Limits::for_user();
        assert!(limits.first_byte + limits.stall < watchdog);
        assert_eq!(limits.cap, crate::rooms::media_size_cap(2));
        assert!(limits.cap >= crate::rooms::media_size_cap(3));
    }
}
