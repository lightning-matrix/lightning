#!/usr/bin/env bash
# Reproduces and diagnoses macOS quit crashes for a signed-in Lightning session.
# Compatible with macOS default bash 3.2 and BSD userland tools.
set -uo pipefail

START_EPOCH=$(date +%s)
BUDGET_SECS=840
OUT_DIR="$PWD/out"
mkdir -p "$OUT_DIR"
RUNNER_LOG="$OUT_DIR/runner.log"
SUMMARY_FILE="$OUT_DIR/summary.txt"
: > "$RUNNER_LOG"
: > "$SUMMARY_FILE"

WORKDIR=$(mktemp -d "${TMPDIR:-/tmp}/macquit.XXXXXX")
chmod 700 "$WORKDIR"

USER_REPORTS="$HOME/Library/Logs/DiagnosticReports"
SYS_REPORTS="/Library/Logs/DiagnosticReports"
mkdir -p "$USER_REPORTS"

SYNAPSE_PID=""
CURRENT_APP_PID=""
KC_PATH=""
ORIG_DEFAULT_KC=""
ORIG_KC_LIST_FILE="$WORKDIR/orig_keychains.txt"
ORIG_KB_MODE=""
KB_MODE_CHANGED=0
UI_HELPER=""
CLICK_MODE="none"
APP=""
APP_ABS=""
BIN=""
APP_NAME="Lightning"
SYNAPSE_PORT=""
SYNAPSE_URL=""
SYNAPSE_VENV=""
SYNAPSE_DIR="$WORKDIR/synapse"
PASS_FILE="$WORKDIR/alice.pass"
ALICE_USER="alice"

TOTAL_RUNS=0
TOTAL_ABNORMAL=0
TOTAL_NEW_REPORTS=0

ts() {
  date -u +%H:%M:%S
}

say() {
  local line="[$(ts)] $*"
  printf '%s\n' "$line"
  printf '%s\n' "$line" >> "$RUNNER_LOG"
}

step() {
  say "=== $* ==="
}

record_summary() {
  printf '%s\n' "$*"
  printf '%s\n' "$*" >> "$RUNNER_LOG"
  printf '%s\n' "$*" >> "$SUMMARY_FILE"
}

elapsed_secs() {
  local now
  now=$(date +%s)
  printf '%s' $((now - START_EPOCH))
}

cleanup() {
  set +e
  set +u
  if [ -n "$CURRENT_APP_PID" ] && kill -0 "$CURRENT_APP_PID" 2>/dev/null; then
    kill -TERM "$CURRENT_APP_PID" 2>/dev/null || true
    sleep 1
    kill -9 "$CURRENT_APP_PID" 2>/dev/null || true
    wait "$CURRENT_APP_PID" 2>/dev/null || true
  fi
  if [ -n "$SYNAPSE_PID" ] && kill -0 "$SYNAPSE_PID" 2>/dev/null; then
    say "Stopping Synapse (pid $SYNAPSE_PID)"
    kill -TERM "$SYNAPSE_PID" 2>/dev/null || true
    local i=0
    while [ "$i" -lt 15 ]; do
      kill -0 "$SYNAPSE_PID" 2>/dev/null || break
      sleep 0.5
      i=$((i + 1))
    done
    kill -9 "$SYNAPSE_PID" 2>/dev/null || true
    wait "$SYNAPSE_PID" 2>/dev/null || true
  fi
  if [ "$KB_MODE_CHANGED" -eq 1 ]; then
    if [ -n "$ORIG_KB_MODE" ]; then
      defaults write NSGlobalDomain AppleKeyboardUIMode -int "$ORIG_KB_MODE" 2>/dev/null || true
    else
      defaults delete NSGlobalDomain AppleKeyboardUIMode 2>/dev/null || true
    fi
  fi
  if [ -n "$KC_PATH" ]; then
    if [ -s "$ORIG_KC_LIST_FILE" ]; then
      local kc_arr=()
      local kc_line
      while IFS= read -r kc_line; do
        [ -n "$kc_line" ] && kc_arr[${#kc_arr[@]}]="$kc_line"
      done < "$ORIG_KC_LIST_FILE"
      if [ "${#kc_arr[@]}" -gt 0 ]; then
        security list-keychains -d user -s "${kc_arr[@]}" 2>/dev/null || true
      fi
    fi
    if [ -n "$ORIG_DEFAULT_KC" ]; then
      security default-keychain -d user -s "$ORIG_DEFAULT_KC" 2>/dev/null || true
    fi
    security delete-keychain "$KC_PATH" 2>/dev/null || true
  fi
  rm -rf "$WORKDIR" 2>/dev/null || true
}
trap cleanup EXIT

die() {
  say "FATAL: $*"
  record_summary "FATAL: $*"
  exit 1
}

# ---------------------------------------------------------------------------
# Environment & App Bundle
# ---------------------------------------------------------------------------
step "Environment and packaged app"
say "bash=$BASH_VERSION uname=$(uname -m)"
sw_vers 2>&1 | while IFS= read -r l; do say "os: $l"; done
system_profiler SPDisplaysDataType 2>/dev/null | grep -E 'Resolution|UI Looks|Main Display' | while IFS= read -r l; do say "display: $l"; done || true

ZIP_PATH=""
for candidate in pkg/dist/macos/*.zip; do
  if [ -f "$candidate" ]; then
    ZIP_PATH="$candidate"
    break
  fi
done
if [ -z "$ZIP_PATH" ]; then
  ZIP_PATH=$(find pkg -name '*.zip' -type f 2>/dev/null | head -1)
fi
[ -n "$ZIP_PATH" ] && [ -f "$ZIP_PATH" ] || die "No macOS zip package found under pkg/"
say "Unpacking $ZIP_PATH into app/"
rm -rf app
mkdir -p app
unzip -q -o "$ZIP_PATH" -d app || die "Failed to unzip $ZIP_PATH"

APP=$(find app -maxdepth 4 -name '*.app' -type d | head -1)
[ -n "$APP" ] && [ -d "$APP" ] || die "No .app bundle found after unzip"
xattr -cr "$APP" 2>/dev/null || true

PLIST="$APP/Contents/Info.plist"
EXEC_NAME=""
if [ -f "$PLIST" ] && [ -x /usr/libexec/PlistBuddy ]; then
  EXEC_NAME=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$PLIST" 2>/dev/null || true)
  BUNDLE_NAME=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleName' "$PLIST" 2>/dev/null || true)
  [ -n "$BUNDLE_NAME" ] && APP_NAME="$BUNDLE_NAME"
fi
if [ -n "$EXEC_NAME" ] && [ -x "$APP/Contents/MacOS/$EXEC_NAME" ]; then
  BIN="$APP/Contents/MacOS/$EXEC_NAME"
else
  BIN=$(find "$APP/Contents/MacOS" -maxdepth 1 -type f -perm +111 ! -name 'gst-plugin-scanner' ! -name 'lightning-doc-worker' | head -1)
fi
[ -n "$BIN" ] && [ -x "$BIN" ] || die "Could not find executable inside $APP/Contents/MacOS"
APP_ABS="$(cd "$(dirname "$APP")" && pwd -P)/$(basename "$APP")"
say "app=$APP_ABS bin=$BIN app_name=$APP_NAME"
codesign -dv "$APP" 2>&1 | head -6 | while IFS= read -r l; do say "codesign: $l"; done || true
VER_OUT=$("$BIN" --version 2>&1 || true)
say "version: $VER_OUT"

# ---------------------------------------------------------------------------
# Python selection
# ---------------------------------------------------------------------------
step "Selecting Python for Synapse venv"
pick_python() {
  local cand
  for cand in \
    /opt/homebrew/opt/python@3.12/bin/python3.12 \
    /opt/homebrew/opt/python@3.13/bin/python3.13 \
    /opt/homebrew/opt/python@3.11/bin/python3.11 \
    /opt/homebrew/bin/python3.12 \
    /opt/homebrew/bin/python3.13 \
    /opt/homebrew/bin/python3.11 \
    /opt/homebrew/bin/python3.10 \
    /Library/Frameworks/Python.framework/Versions/3.12/bin/python3 \
    /Library/Frameworks/Python.framework/Versions/3.13/bin/python3 \
    /Library/Frameworks/Python.framework/Versions/3.11/bin/python3 \
    python3.12 python3.13 python3.11 python3.10 python3; do
    if command -v "$cand" >/dev/null 2>&1; then
      local p
      p=$(command -v "$cand")
      if "$p" -c 'import sys; sys.exit(0 if (3,10) <= sys.version_info[:2] <= (3,13) else 1)' 2>/dev/null; then
        printf '%s' "$p"
        return 0
      fi
    fi
  done
  return 1
}

BASE_PY=$(pick_python || true)
if [ -z "$BASE_PY" ]; then
  if command -v brew >/dev/null 2>&1; then
    say "No Python 3.10-3.13 found; installing python@3.12 via Homebrew"
    brew install -q python@3.12 >>"$OUT_DIR/setup-python.log" 2>&1 || true
    BASE_PY=$(pick_python || true)
  fi
fi
if [ -z "$BASE_PY" ]; then
  if command -v python3 >/dev/null 2>&1 && python3 -c 'import sys; sys.exit(0 if sys.version_info >= (3,10) else 1)' 2>/dev/null; then
    BASE_PY=$(command -v python3)
  fi
fi
[ -n "$BASE_PY" ] || die "No Python >= 3.10 available to run Synapse"
say "Using Python: $BASE_PY ($("$BASE_PY" --version 2>&1))"

# ---------------------------------------------------------------------------
# Temporary unlocked macOS Keychain & Full Keyboard Access
# ---------------------------------------------------------------------------
step "Creating fresh unlocked temporary Keychain"
ORIG_DEFAULT_KC=$(security default-keychain -d user 2>/dev/null | sed 's/^[[:space:]]*"//; s/"[[:space:]]*$//' || true)
security list-keychains -d user 2>/dev/null | sed 's/^[[:space:]]*"//; s/"[[:space:]]*$//' > "$ORIG_KC_LIST_FILE" || true
KC_PATH="$WORKDIR/macquit.keychain-db"
KC_PASS_FILE="$WORKDIR/kc.pass"
KC_PASS_FILE="$KC_PASS_FILE" "$BASE_PY" -c '
import os, secrets, string
pw = "".join(secrets.choice(string.ascii_letters + string.digits) for _ in range(32))
fd = os.open(os.environ["KC_PASS_FILE"], os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
with os.fdopen(fd, "w") as f:
    f.write(pw)
' || die "Failed to generate temporary keychain passphrase"

KC_PASS=""
IFS= read -r KC_PASS < "$KC_PASS_FILE"
security create-keychain -p "$KC_PASS" "$KC_PATH" || die "security create-keychain failed"
security set-keychain-settings "$KC_PATH" || die "security set-keychain-settings failed"
security unlock-keychain -p "$KC_PASS" "$KC_PATH" || die "security unlock-keychain failed"
security list-keychains -d user -s "$KC_PATH" || die "security list-keychains failed"
security default-keychain -d user -s "$KC_PATH" || die "security default-keychain failed"
KC_PASS=""
rm -f "$KC_PASS_FILE"
say "Default keychain set to temporary unlocked keychain: $(security default-keychain -d user 2>/dev/null)"

ORIG_KB_MODE=$(defaults read NSGlobalDomain AppleKeyboardUIMode 2>/dev/null || true)
if defaults write NSGlobalDomain AppleKeyboardUIMode -int 2 2>/dev/null; then
  KB_MODE_CHANGED=1
  say "Enabled macOS Full Keyboard Access (AppleKeyboardUIMode=2) for Tab fallback"
else
  say "Warning: could not set AppleKeyboardUIMode=2"
fi

# ---------------------------------------------------------------------------
# Private Synapse Homeserver on 127.0.0.1
# ---------------------------------------------------------------------------
step "Installing and starting private Synapse homeserver"
SYNAPSE_VENV="$WORKDIR/synapse-venv"
"$BASE_PY" -m venv "$SYNAPSE_VENV" || die "Failed to create Python venv"
"$SYNAPSE_VENV/bin/python" -m pip install --quiet --upgrade pip >>"$OUT_DIR/pip-synapse.log" 2>&1 || die "pip upgrade failed (see out/pip-synapse.log)"
say "Installing matrix-synapse from PyPI (preferring wheels)..."
"$SYNAPSE_VENV/bin/python" -m pip install --prefer-binary matrix-synapse "prometheus-client<0.22" >>"$OUT_DIR/pip-synapse.log" 2>&1 || die "pip install matrix-synapse failed (see out/pip-synapse.log)"
SYNAPSE_VER=$("$SYNAPSE_VENV/bin/python" -c 'import synapse; print(synapse.__version__)' 2>/dev/null || echo "unknown")
say "Installed matrix-synapse $SYNAPSE_VER (elapsed $(elapsed_secs)s)"

SYNAPSE_PORT=$("$SYNAPSE_VENV/bin/python" -c '
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
')
[ -n "$SYNAPSE_PORT" ] || die "Could not allocate loopback port"
SYNAPSE_URL="http://127.0.0.1:$SYNAPSE_PORT"
mkdir -p "$SYNAPSE_DIR"
chmod 700 "$SYNAPSE_DIR"

"$SYNAPSE_VENV/bin/python" -m synapse.app.homeserver \
  --server-name "localhost" \
  --config-path "$SYNAPSE_DIR/homeserver.yaml" \
  --generate-config \
  --report-stats=no \
  --data-directory "$SYNAPSE_DIR" >>"$OUT_DIR/synapse-gen.log" 2>&1 || die "Synapse --generate-config failed (see out/synapse-gen.log)"

cat <<'PYEOF' > "$WORKDIR/patch_synapse_config.py"
import os
import secrets
import sys
import yaml

synapse_dir = sys.argv[1]
port = int(sys.argv[2])
cfg_path = os.path.join(synapse_dir, "homeserver.yaml")

with open(cfg_path, "r", encoding="utf-8") as f:
    cfg = yaml.safe_load(f) or {}

cfg["server_name"] = "localhost"
cfg["public_baseurl"] = f"http://127.0.0.1:{port}/"
cfg["pid_file"] = os.path.join(synapse_dir, "homeserver.pid")
cfg["media_store_path"] = os.path.join(synapse_dir, "media_store")
cfg["report_stats"] = False
cfg["enable_metrics"] = False
cfg["federation_domain_whitelist"] = []
cfg["trusted_key_servers"] = []
cfg["suppress_key_server_warning"] = True
cfg["allow_public_rooms_over_federation"] = False
cfg["allow_public_rooms_without_auth"] = False
cfg["enable_registration"] = False
cfg["password_config"] = {"enabled": True}
cfg["enable_media_repo"] = True
cfg["max_upload_size"] = "10M"
cfg["database"] = {
    "name": "sqlite3",
    "args": {"database": os.path.join(synapse_dir, "homeserver.db")},
}
cfg["listeners"] = [
    {
        "port": port,
        "tls": False,
        "type": "http",
        "x_forwarded": False,
        "bind_addresses": ["127.0.0.1"],
        "resources": [{"names": ["client"], "compress": False}],
    }
]
if not cfg.get("registration_shared_secret"):
    cfg["registration_shared_secret"] = secrets.token_hex(32)

no_limit = {"per_second": 1000, "burst_count": 1000}
cfg["rc_message"] = dict(no_limit)
cfg["rc_registration"] = dict(no_limit)
cfg["rc_admin_redaction"] = dict(no_limit)
cfg["rc_joins_per_room"] = dict(no_limit)
cfg["rc_login"] = {
    "address": dict(no_limit),
    "account": dict(no_limit),
    "failed_attempts": dict(no_limit),
}
cfg["rc_joins"] = {
    "local": dict(no_limit),
    "remote": dict(no_limit),
}
cfg["rc_invites"] = {
    "per_room": dict(no_limit),
    "per_user": dict(no_limit),
    "per_issuer": dict(no_limit),
}

fd = os.open(cfg_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
with os.fdopen(fd, "w", encoding="utf-8") as f:
    yaml.safe_dump(cfg, f, sort_keys=False)

log_cfg_path = cfg.get("log_config")
if log_cfg_path and os.path.exists(log_cfg_path):
    with open(log_cfg_path, "r", encoding="utf-8") as f:
        lcfg = yaml.safe_load(f) or {}
    if isinstance(lcfg.get("root"), dict):
        lcfg["root"]["level"] = "WARNING"
    with open(log_cfg_path, "w", encoding="utf-8") as f:
        yaml.safe_dump(lcfg, f, sort_keys=False)

print(f"Configured Synapse SQLite homeserver on http://127.0.0.1:{port} (federation/telemetry/rate-limits disabled)")
PYEOF

"$SYNAPSE_VENV/bin/python" "$WORKDIR/patch_synapse_config.py" "$SYNAPSE_DIR" "$SYNAPSE_PORT" || die "Failed to patch homeserver.yaml"

"$SYNAPSE_VENV/bin/python" -m synapse.app.homeserver -c "$SYNAPSE_DIR/homeserver.yaml" >"$SYNAPSE_DIR/synapse.out" 2>&1 &
SYNAPSE_PID=$!
say "Started Synapse (pid $SYNAPSE_PID) on $SYNAPSE_URL; waiting for readiness..."

READY=0
i=0
while [ "$i" -lt 60 ]; do
  if ! kill -0 "$SYNAPSE_PID" 2>/dev/null; then
    grep -viE 'secret|token|password' "$SYNAPSE_DIR/synapse.out" | tail -n 80 > "$OUT_DIR/synapse-startup-error.log" 2>/dev/null || true
    cat "$OUT_DIR/synapse-startup-error.log"
    die "Synapse exited prematurely during startup"
  fi
  if curl -sf --max-time 2 "$SYNAPSE_URL/_matrix/client/versions" >/dev/null 2>&1; then
    READY=1
    break
  fi
  sleep 1
  i=$((i + 1))
done
if [ "$READY" -ne 1 ]; then
  grep -viE 'secret|token|password' "$SYNAPSE_DIR/synapse.out" | tail -n 80 > "$OUT_DIR/synapse-startup-error.log" 2>/dev/null || true
  die "Synapse did not respond on $SYNAPSE_URL within 60s"
fi
say "Synapse is ready on $SYNAPSE_URL (elapsed $(elapsed_secs)s)"

# ---------------------------------------------------------------------------
# Register two throwaway users & seed 5 rooms (1 encrypted, 1 picture, 1 DM) + Space
# ---------------------------------------------------------------------------
step "Registering users and seeding rooms over Matrix API"
cat <<'PYEOF' > "$WORKDIR/seed.py"
import hashlib
import hmac
import json
import os
import secrets
import string
import struct
import sys
import urllib.error
import urllib.parse
import urllib.request
import yaml
import zlib

base_url = sys.argv[1].rstrip("/")
cfg_path = sys.argv[2]
pass_file = sys.argv[3]
alice_user = sys.argv[4]
bob_user = "bob"

with open(cfg_path, "r", encoding="utf-8") as f:
    cfg = yaml.safe_load(f)
shared_secret = cfg["registration_shared_secret"]

def api(method, path, body=None, token=None, raw_bytes=None, content_type="application/json"):
    url = base_url + path
    headers = {}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    data = None
    if raw_bytes is not None:
        data = raw_bytes
        headers["Content-Type"] = content_type
    elif body is not None:
        data = json.dumps(body).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=20) as resp:
            payload = resp.read()
            return json.loads(payload.decode("utf-8")) if payload else {}
    except urllib.error.HTTPError as e:
        err_body = e.read().decode("utf-8", errors="replace")
        raise RuntimeError(f"HTTP {e.code} on {method} {path}: {err_body[:300]}") from None

def make_password():
    alphabet = string.ascii_letters + string.digits
    return "".join(secrets.choice(alphabet) for _ in range(24))

def register(username, password):
    nonce = api("GET", "/_synapse/admin/v1/register")["nonce"]
    mac = hmac.new(
        shared_secret.encode("utf-8"),
        b"\0".join([
            nonce.encode("utf-8"),
            username.encode("utf-8"),
            password.encode("utf-8"),
            b"notadmin",
        ]),
        hashlib.sha1,
    ).hexdigest()
    res = api(
        "POST",
        "/_synapse/admin/v1/register",
        {
            "nonce": nonce,
            "username": username,
            "password": password,
            "admin": False,
            "mac": mac,
        },
    )
    return res["user_id"], res["access_token"]

def make_png(width=64, height=64):
    def chunk(ctype, cdata):
        body = ctype + cdata
        return struct.pack(">I", len(cdata)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)
    rows = []
    for y in range(height):
        row = bytearray([0])
        for x in range(width):
            r = (x * 4) & 255
            g = (y * 4) & 255
            b = 180
            row.extend((r, g, b, 255))
        rows.append(bytes(row))
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(b"".join(rows)))
        + chunk(b"IEND", b"")
    )

txn_counter = [0]
def send_event(token, room_id, event_type, content):
    txn_counter[0] += 1
    rid = urllib.parse.quote(room_id, safe="")
    et = urllib.parse.quote(event_type, safe="")
    return api("PUT", f"/_matrix/client/v3/rooms/{rid}/send/{et}/txn{txn_counter[0]}", content, token=token)

def send_text(token, room_id, text):
    return send_event(token, room_id, "m.room.message", {"msgtype": "m.text", "body": text})

def join_room(token, room_id):
    rid = urllib.parse.quote(room_id, safe="")
    return api("POST", f"/_matrix/client/v3/join/{rid}", {}, token=token)

def put_state(token, room_id, event_type, state_key, content):
    rid = urllib.parse.quote(room_id, safe="")
    et = urllib.parse.quote(event_type, safe="")
    sk = urllib.parse.quote(state_key, safe="")
    return api("PUT", f"/_matrix/client/v3/rooms/{rid}/state/{et}/{sk}", content, token=token)

alice_pw = make_password()
bob_pw = make_password()

# Write Alice's password only to a 0600 file outside out/; never print it.
fd = os.open(pass_file, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
with os.fdopen(fd, "w", encoding="utf-8") as f:
    f.write(alice_pw)

alice_id, alice_tok = register(alice_user, alice_pw)
bob_id, bob_tok = register(bob_user, bob_pw)

api("PUT", f"/_matrix/client/v3/profile/{urllib.parse.quote(alice_id, safe='')}/displayname",
    {"displayname": "Alice"}, token=alice_tok)
api("PUT", f"/_matrix/client/v3/profile/{urllib.parse.quote(bob_id, safe='')}/displayname",
    {"displayname": "Bob"}, token=bob_tok)

# 1. General room
general_id = api("POST", "/_matrix/client/v3/createRoom", {
    "name": "General",
    "topic": "General discussion",
    "preset": "private_chat",
    "invite": [bob_id],
}, token=alice_tok)["room_id"]
join_room(bob_tok, general_id)
send_text(alice_tok, general_id, "Welcome to General.")
send_text(bob_tok, general_id, "Hi Alice, checking in on the local test server.")
send_text(alice_tok, general_id, "We have several rooms and a Space set up here.")
send_text(bob_tok, general_id, "Sounds good, let us test quitting Lightning cleanly.")

# 2. Media room with an uploaded PNG picture
media_id = api("POST", "/_matrix/client/v3/createRoom", {
    "name": "Media",
    "topic": "Pictures and attachments",
    "preset": "private_chat",
    "invite": [bob_id],
}, token=alice_tok)["room_id"]
join_room(bob_tok, media_id)
png_bytes = make_png(64, 64)
upload = api(
    "POST",
    "/_matrix/media/v3/upload?filename=sample.png",
    token=alice_tok,
    raw_bytes=png_bytes,
    content_type="image/png",
)
mxc_uri = upload["content_uri"]
send_text(alice_tok, media_id, "Sharing a test picture below:")
send_event(alice_tok, media_id, "m.room.message", {
    "msgtype": "m.image",
    "body": "sample.png",
    "url": mxc_uri,
    "info": {
        "mimetype": "image/png",
        "w": 64,
        "h": 64,
        "size": len(png_bytes),
    },
})
send_text(bob_tok, media_id, "Got the picture, looks crisp.")

# 3. Encrypted room (Megolm)
encrypted_id = api("POST", "/_matrix/client/v3/createRoom", {
    "name": "Encrypted",
    "topic": "End-to-end encrypted room",
    "preset": "private_chat",
    "invite": [bob_id],
    "initial_state": [
        {
            "type": "m.room.encryption",
            "state_key": "",
            "content": {"algorithm": "m.megolm.v1.aes-sha2"},
        }
    ],
}, token=alice_tok)["room_id"]
join_room(bob_tok, encrypted_id)

# 4. Updates room
updates_id = api("POST", "/_matrix/client/v3/createRoom", {
    "name": "Updates",
    "topic": "Release notes and announcements",
    "preset": "private_chat",
    "invite": [bob_id],
}, token=alice_tok)["room_id"]
join_room(bob_tok, updates_id)
send_text(alice_tok, updates_id, "Test environment initialized.")
send_text(bob_tok, updates_id, "Tracking macOS quit behavior across multiple scenarios.")
send_text(alice_tok, updates_id, "Room 4 seeded with multiple messages.")

# 5. Direct Message (DM) room
dm_id = api("POST", "/_matrix/client/v3/createRoom", {
    "is_direct": True,
    "preset": "trusted_private_chat",
    "invite": [bob_id],
}, token=alice_tok)["room_id"]
join_room(bob_tok, dm_id)
api("PUT", f"/_matrix/client/v3/user/{urllib.parse.quote(alice_id, safe='')}/account_data/m.direct",
    {bob_id: [dm_id]}, token=alice_tok)
api("PUT", f"/_matrix/client/v3/user/{urllib.parse.quote(bob_id, safe='')}/account_data/m.direct",
    {alice_id: [dm_id]}, token=bob_tok)
send_text(alice_tok, dm_id, "Hey Bob, this is a direct message.")
send_text(bob_tok, dm_id, "Hi Alice, loud and clear in our DM.")
send_text(alice_tok, dm_id, "Thanks for helping verify macOS quit handling.")

# 6. Space linking the 4 non-DM rooms
child_rooms = [general_id, media_id, encrypted_id, updates_id]
space_id = api("POST", "/_matrix/client/v3/createRoom", {
    "name": "Team Space",
    "topic": "Shared workspace",
    "preset": "private_chat",
    "creation_content": {"type": "m.space"},
    "invite": [bob_id],
    "initial_state": [
        {
            "type": "m.space.child",
            "state_key": rid,
            "content": {"via": ["localhost"], "order": f"{idx:02d}"},
        }
        for idx, rid in enumerate(child_rooms)
    ],
}, token=alice_tok)["room_id"]
join_room(bob_tok, space_id)
for rid in child_rooms:
    put_state(alice_tok, rid, "m.space.parent", space_id, {"via": ["localhost"], "canonical": True})

print(
    f"Seeded users ({alice_id}, {bob_id}): 5 rooms "
    f"(General={general_id}, Media={media_id} [png={len(png_bytes)}B], "
    f"Encrypted={encrypted_id}, Updates={updates_id}, DM={dm_id}) + Space={space_id}"
)
PYEOF

SEED_OUT=$("$SYNAPSE_VENV/bin/python" "$WORKDIR/seed.py" "$SYNAPSE_URL" "$SYNAPSE_DIR/homeserver.yaml" "$PASS_FILE" "$ALICE_USER" 2>&1) || {
  say "Seeding failed: $SEED_OUT"
  die "Matrix API seeding failed"
}
say "$SEED_OUT"

# ---------------------------------------------------------------------------
# Build tiny Swift UI helper & .ips JSON parser
# ---------------------------------------------------------------------------
step "Compiling Swift UI helper and preparing crash report parser"
cat <<'SWIFTEOF' > "$WORKDIR/uihelper.swift"
import Foundation
import AppKit
import CoreGraphics
import ApplicationServices

let args = CommandLine.arguments
guard args.count >= 2 else { exit(2) }
let cmd = args[1]

func postKey(code: CGKeyCode, flags: CGEventFlags) {
    let src = CGEventSource(stateID: .hidSystemState)
    guard let down = CGEvent(keyboardEventSource: src, virtualKey: code, keyDown: true),
          let up = CGEvent(keyboardEventSource: src, virtualKey: code, keyDown: false) else {
        exit(1)
    }
    down.flags = flags
    up.flags = flags
    down.post(tap: .cghidEventTap)
    usleep(35000)
    up.post(tap: .cghidEventTap)
    usleep(35000)
}

switch cmd {
case "trusted":
    let ax = AXIsProcessTrusted() ? 1 : 0
    let post = CGPreflightPostEventAccess() ? 1 : 0
    print("ax=\(ax) post=\(post)")
    exit((ax == 1 || post == 1) ? 0 : 1)
case "activate":
    guard args.count >= 3, let pid = Int32(args[2]) else { exit(2) }
    guard let app = NSRunningApplication(processIdentifier: pid) else { exit(1) }
    let ok = app.activate(options: [.activateAllWindows])
    print(ok ? "ok" : "fail")
    exit(ok ? 0 : 1)
case "winrect":
    guard args.count >= 3, let pid = Int32(args[2]) else { exit(2) }
    let opts: CGWindowListOption = [.optionOnScreenOnly, .excludeDesktopElements]
    guard let list = CGWindowListCopyWindowInfo(opts, kCGNullWindowID) as? [[String: Any]] else { exit(1) }
    var best: CGRect? = nil
    for w in list {
        guard let owner = w[kCGWindowOwnerPID as String] as? Int32, owner == pid else { continue }
        let layer = (w[kCGWindowLayer as String] as? Int) ?? 0
        if layer != 0 { continue }
        guard let b = w[kCGWindowBounds as String] as? [String: Any],
              let r = CGRect(dictionaryRepresentation: b as CFDictionary),
              r.width >= 200, r.height >= 200 else { continue }
        if best == nil || (r.width * r.height) > (best!.width * best!.height) {
            best = r
        }
    }
    if let r = best {
        print("\(Int(r.origin.x)) \(Int(r.origin.y)) \(Int(r.size.width)) \(Int(r.size.height))")
        exit(0)
    }
    exit(1)
case "click":
    guard args.count >= 4, let x = Double(args[2]), let y = Double(args[3]) else { exit(2) }
    let pt = CGPoint(x: x, y: y)
    let src = CGEventSource(stateID: .hidSystemState)
    if let move = CGEvent(mouseEventSource: src, mouseType: .mouseMoved, mouseCursorPosition: pt, mouseButton: .left) {
        move.post(tap: .cghidEventTap)
        usleep(50000)
    }
    guard let down = CGEvent(mouseEventSource: src, mouseType: .leftMouseDown, mouseCursorPosition: pt, mouseButton: .left),
          let up = CGEvent(mouseEventSource: src, mouseType: .leftMouseUp, mouseCursorPosition: pt, mouseButton: .left) else {
        exit(1)
    }
    down.post(tap: .cghidEventTap)
    usleep(50000)
    up.post(tap: .cghidEventTap)
    usleep(50000)
case "key":
    guard args.count >= 3, let code = UInt16(args[2]) else { exit(2) }
    var flags: CGEventFlags = []
    if args.count >= 4 {
        for part in args[3].split(separator: ",") {
            switch part {
            case "cmd": flags.insert(.maskCommand)
            case "shift": flags.insert(.maskShift)
            case "ctrl": flags.insert(.maskControl)
            case "opt": flags.insert(.maskAlternate)
            default: break
            }
        }
    }
    postKey(code: CGKeyCode(code), flags: flags)
default:
    exit(2)
}
SWIFTEOF

if command -v swiftc >/dev/null 2>&1; then
  if swiftc -O "$WORKDIR/uihelper.swift" -o "$WORKDIR/uihelper" 2>"$OUT_DIR/swiftc.log"; then
    UI_HELPER="$WORKDIR/uihelper"
    TRUST_OUT=$("$UI_HELPER" trusted 2>&1 || true)
    say "Compiled Swift UI helper ($TRUST_OUT)"
    case "$TRUST_OUT" in
      *"post=1"*|*"ax=1"*) CLICK_MODE="swift" ;;
      *) CLICK_MODE="osascript" ;;
    esac
  else
    say "Warning: swiftc failed (see out/swiftc.log); falling back to osascript"
    CLICK_MODE="osascript"
  fi
else
  say "Warning: swiftc not found; falling back to osascript"
  CLICK_MODE="osascript"
fi

SE_CHECK=$(osascript -e 'tell application "System Events" to return name of first process whose frontmost is true' 2>&1 || true)
say "System Events probe: $SE_CHECK (initial click_mode=$CLICK_MODE)"

cat <<'PYEOF' > "$WORKDIR/parse_ips.py"
import json
import os
import sys

path = sys.argv[1]
with open(path, "r", encoding="utf-8", errors="replace") as f:
    raw = f.read()

s = raw.lstrip()
dec = json.JSONDecoder()
try:
    obj1, idx = dec.raw_decode(s)
    rest = s[idx:].lstrip()
    payload = dec.raw_decode(rest)[0] if rest else obj1
except Exception as exc:
    print(f"  [ips-parse-fallback: {exc}]")
    lines = raw.splitlines()
    for i, line in enumerate(lines):
        if "Crashed:" in line:
            for fl in lines[i:i + 26]:
                print("  " + fl)
            sys.exit(0)
    for fl in lines[:25]:
        print("  " + fl)
    sys.exit(0)

exc_info = payload.get("exception") or {}
term_info = payload.get("termination") or {}
exc_str = " ".join(
    str(x) for x in [exc_info.get("type"), exc_info.get("signal"), exc_info.get("subtype")] if x
)
term_str = " ".join(
    str(x) for x in [term_info.get("namespace"), term_info.get("indicator")] if x
)
threads = payload.get("threads") or []
images = payload.get("usedImages") or []

ft_idx = payload.get("faultingThread")
thread = None
if isinstance(ft_idx, int) and 0 <= ft_idx < len(threads):
    thread = threads[ft_idx]
else:
    for idx_t, t in enumerate(threads):
        if t.get("triggered"):
            ft_idx = idx_t
            thread = t
            break
if thread is None and threads:
    ft_idx = 0
    thread = threads[0]

tname = ""
if thread:
    tname = thread.get("name") or thread.get("queue") or ""
print(f"  crash-detail ({os.path.basename(path)}): exception=[{exc_str}] termination=[{term_str}] faultingThread={ft_idx} ({tname})")

if not thread:
    print("  (no threads in .ips payload)")
    sys.exit(0)

frames = thread.get("frames") or []
for i, fr in enumerate(frames[:25]):
    img_idx = fr.get("imageIndex")
    img_name = "?"
    if isinstance(img_idx, int) and 0 <= img_idx < len(images):
        img = images[img_idx] or {}
        img_name = img.get("name") or os.path.basename(img.get("path", "")) or f"img[{img_idx}]"
    img_off = fr.get("imageOffset")
    off_str = f"0x{img_off:x}" if isinstance(img_off, int) else str(img_off)
    sym = fr.get("symbol")
    sym_loc = fr.get("symbolLocation")
    if sym:
        loc_part = f"+{sym_loc}" if isinstance(sym_loc, int) else ""
        print(f"  #{i:02d}  {img_name}  {sym}{loc_part}  (image+{off_str})")
    else:
        print(f"  #{i:02d}  {img_name}  +{off_str}")
PYEOF

# ---------------------------------------------------------------------------
# UI & Process Helper Functions
# ---------------------------------------------------------------------------
activate_pid() {
  local pid=$1
  if [ -n "$UI_HELPER" ]; then
    "$UI_HELPER" activate "$pid" >/dev/null 2>&1 || true
  fi
  osascript -e "tell application \"System Events\"
    set p to first process whose unix id is $pid
    if frontmost of p is false then set frontmost of p to true
  end tell" >/dev/null 2>&1 || true
}

get_win_rect() {
  local pid=$1
  local rect=""
  if [ -n "$UI_HELPER" ]; then
    rect=$("$UI_HELPER" winrect "$pid" 2>/dev/null || true)
  fi
  if [ -z "$rect" ]; then
    rect=$(osascript -e "tell application \"System Events\"
      set p to first process whose unix id is $pid
      set pos to position of window 1 of p
      set sz to size of window 1 of p
      return ((item 1 of pos) as text) & \" \" & ((item 2 of pos) as text) & \" \" & ((item 1 of sz) as text) & \" \" & ((item 2 of sz) as text)
    end tell" 2>/dev/null || true)
  fi
  if [ -n "$rect" ]; then
    printf '%s' "$rect"
    return 0
  fi
  return 1
}

do_click() {
  local pid=$1 x=$2 y=$3
  if [ "$CLICK_MODE" = "swift" ] && [ -n "$UI_HELPER" ]; then
    if "$UI_HELPER" click "$x" "$y" 2>/dev/null; then
      return 0
    fi
    say "Warning: Swift CGEvent click failed; trying System Events click"
    CLICK_MODE="osascript"
  fi
  if [ "$CLICK_MODE" = "osascript" ]; then
    local err
    err=$(osascript -e "tell application \"System Events\"
      set p to first process whose unix id is $pid
      set frontmost of p to true
      click at {$x, $y}
    end tell" 2>&1)
    if [ $? -eq 0 ]; then
      return 0
    fi
    say "Warning: System Events click refused ($err); switching to keyboard-only mode"
    CLICK_MODE="keyboard"
  fi
  return 1
}

send_keycode() {
  local pid=$1 code=$2 mods=${3:-}
  local using_clause=""
  case "$mods" in
    cmd) using_clause=" using command down" ;;
    shift) using_clause=" using shift down" ;;
    cmd,shift) using_clause=" using {command down, shift down}" ;;
    ctrl) using_clause=" using control down" ;;
  esac
  if osascript -e "tell application \"System Events\"
    set p to first process whose unix id is $pid
    if frontmost of p is false then set frontmost of p to true
    key code $code$using_clause
  end tell" >/dev/null 2>&1; then
    return 0
  fi
  if [ -n "$UI_HELPER" ]; then
    if [ -n "$mods" ]; then
      "$UI_HELPER" key "$code" "$mods" >/dev/null 2>&1 && return 0
    else
      "$UI_HELPER" key "$code" >/dev/null 2>&1 && return 0
    fi
  fi
  say "Warning: send_keycode pid=$pid code=$code mods=$mods failed"
  return 1
}

send_keystroke() {
  local pid=$1 ch=$2 mods=${3:-}
  local using_clause=""
  case "$mods" in
    cmd) using_clause=" using command down" ;;
    cmd,shift) using_clause=" using {command down, shift down}" ;;
  esac
  MACQUIT_CH="$ch" osascript -e "tell application \"System Events\"
    set p to first process whose unix id is $pid
    if frontmost of p is false then set frontmost of p to true
    keystroke (system attribute \"MACQUIT_CH\")$using_clause
  end tell" >/dev/null 2>&1
}

type_text_plain() {
  local pid=$1 text=$2
  MACQUIT_TEXT="$text" osascript -e "tell application \"System Events\"
    set p to first process whose unix id is $pid
    if frontmost of p is false then set frontmost of p to true
    keystroke (system attribute \"MACQUIT_TEXT\")
  end tell" >/dev/null 2>&1
}

type_password_from_file() {
  local pid=$1
  local pw=""
  IFS= read -r pw < "$PASS_FILE"
  MACQUIT_SECRET="$pw" osascript -e "tell application \"System Events\"
    set p to first process whose unix id is $pid
    if frontmost of p is false then set frontmost of p to true
    keystroke (system attribute \"MACQUIT_SECRET\")
  end tell" >/dev/null 2>&1
  local rc=$?
  pw=""
  return "$rc"
}

snap_screen() {
  local target=$1
  screencapture -x "$target" 2>/dev/null || say "Warning: screencapture failed for $target"
}

wait_log_pattern() {
  local logfile=$1 pattern=$2 max_secs=$3 pid=$4
  local i=0
  while [ "$i" -lt "$max_secs" ]; do
    if [ -f "$logfile" ] && grep -E -q "$pattern" "$logfile" 2>/dev/null; then
      return 0
    fi
    if ! kill -0 "$pid" 2>/dev/null; then
      return 2
    fi
    sleep 1
    i=$((i + 1))
  done
  return 1
}

ensure_no_stray_app() {
  local stray
  stray=$(pgrep -f "$BIN" 2>/dev/null || true)
  if [ -n "$stray" ]; then
    say "Warning: stray app process(es) still running ($stray); terminating before next run"
    # shellcheck disable=SC2086
    kill -TERM $stray 2>/dev/null || true
    sleep 2
    # shellcheck disable=SC2086
    kill -9 $stray 2>/dev/null || true
    sleep 1
  fi
}

# ---------------------------------------------------------------------------
# DiagnosticReports snapshot, ReportCrash wait, and .ips parsing
# ---------------------------------------------------------------------------
snapshot_reports() {
  local out_list=$1
  {
    find "$USER_REPORTS" -maxdepth 1 \( -name '*.ips' -o -name '*.crash' \) -type f 2>/dev/null
    find "$SYS_REPORTS" -maxdepth 1 \( -name '*.ips' -o -name '*.crash' \) -type f 2>/dev/null
  } | LC_ALL=C sort > "$out_list"
}

describe_exit_status() {
  local rc=$1
  if [ "$rc" -eq 0 ]; then
    printf 'exit 0'
  elif [ "$rc" -gt 128 ]; then
    local sig=$((rc - 128))
    local signame
    signame=$(kill -l "$sig" 2>/dev/null || echo "$sig")
    printf 'signal %s (SIG%s, rc=%s)' "$sig" "$signame" "$rc"
  else
    printf 'exit %s' "$rc"
  fi
}

wait_for_exit_and_collect() {
  local name=$1 how=$2 view=$3 pid=$4 before_list=$5
  local logfile="$OUT_DIR/$name.log"
  local outfile="$OUT_DIR/$name.out"

  local status_str="still running"
  local rc=0
  local exited=0
  local i=0
  while [ "$i" -lt 50 ]; do
    if ! kill -0 "$pid" 2>/dev/null; then
      rc=0
      wait "$pid" || rc=$?
      status_str=$(describe_exit_status "$rc")
      exited=1
      break
    fi
    sleep 0.5
    i=$((i + 1))
  done
  CURRENT_APP_PID=""

  if [ "$exited" -eq 0 ]; then
    say "$name: still running after 25s; capturing sample and sending SIGKILL"
    sample "$pid" 3 -file "$OUT_DIR/$name.sample.txt" >/dev/null 2>&1 || true
    kill -9 "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    rc=137
    status_str="hung (sampled+SIGKILL)"
  fi

  # Wait for ReportCrash to flush any .ips report.
  local after_list="$WORKDIR/reports_after_${name}.txt"
  local new_list="$WORKDIR/reports_new_${name}.txt"
  local wait_limit=4
  if [ "$rc" -ne 0 ]; then
    wait_limit=20
  fi
  local w=0
  while [ "$w" -lt "$wait_limit" ]; do
    sleep 1
    w=$((w + 1))
    snapshot_reports "$after_list"
    comm -13 "$before_list" "$after_list" > "$new_list"
    if [ -s "$new_list" ]; then
      if ! pgrep -x ReportCrash >/dev/null 2>&1; then
        sleep 1
        break
      fi
    elif [ "$rc" -eq 0 ] && [ "$w" -ge 4 ] && ! pgrep -x ReportCrash >/dev/null 2>&1; then
      break
    fi
  done
  snapshot_reports "$after_list"
  comm -13 "$before_list" "$after_list" > "$new_list"

  # Write bounded log tails to out/.
  {
    printf '=== tail %s ===\n' "$name.log"
    tail -n 150 "$logfile" 2>/dev/null || true
    printf '\n=== tail %s ===\n' "$name.out"
    tail -n 150 "$outfile" 2>/dev/null || true
  } > "$OUT_DIR/$name.tail.txt"

  local new_count=0
  local new_names=""
  local rpt
  while IFS= read -r rpt; do
    [ -n "$rpt" ] || continue
    local bname
    bname=$(basename "$rpt")
    cp -p "$rpt" "$OUT_DIR/${name}__${bname}" 2>/dev/null || true
    new_count=$((new_count + 1))
    if [ -z "$new_names" ]; then
      new_names="$bname"
    else
      new_names="$new_names,$bname"
    fi
  done < "$new_list"
  [ -n "$new_names" ] || new_names="none"

  TOTAL_RUNS=$((TOTAL_RUNS + 1))
  if [ "$rc" -ne 0 ]; then
    TOTAL_ABNORMAL=$((TOTAL_ABNORMAL + 1))
  fi
  TOTAL_NEW_REPORTS=$((TOTAL_NEW_REPORTS + new_count))

  record_summary "RUN $name | how=$how | view=$view | status=$status_str | new_reports=$new_count ($new_names)"

  if [ "$new_count" -gt 0 ]; then
    while IFS= read -r rpt; do
      [ -n "$rpt" ] || continue
      local copied="$OUT_DIR/${name}__$(basename "$rpt")"
      if [ -f "$copied" ]; then
        "$BASE_PY" "$WORKDIR/parse_ips.py" "$copied" | while IFS= read -r fl; do
          record_summary "$fl"
        done
      fi
    done < "$new_list"
  fi
}

# ---------------------------------------------------------------------------
# View helpers: open room / open Settings
# ---------------------------------------------------------------------------
open_room_via_switcher() {
  local pid=$1 room_name=$2
  say "Opening room '$room_name' via Quick Switcher (Cmd+K)"
  activate_pid "$pid"
  sleep 0.3
  send_keystroke "$pid" "k" "cmd"
  sleep 0.6
  type_text_plain "$pid" "$room_name"
  sleep 0.6
  send_keycode "$pid" 36
  sleep 1.5
}

open_settings_view() {
  local pid=$1 logfile=$2
  say "Opening Settings (Cmd+,)"
  activate_pid "$pid"
  sleep 0.3
  send_keystroke "$pid" "," "cmd"
  if wait_log_pattern "$logfile" 'screen change [0-9]+ -> 2' 5 "$pid"; then
    say "Confirmed Settings open (screen change -> 2)"
    return 0
  fi
  say "Settings not yet confirmed via Cmd+,; retrying via Quick Switcher command mode"
  activate_pid "$pid"
  send_keystroke "$pid" "k" "cmd,shift"
  sleep 0.6
  type_text_plain "$pid" "Open Settings"
  sleep 0.6
  send_keycode "$pid" 36
  if wait_log_pattern "$logfile" 'screen change [0-9]+ -> 2' 5 "$pid"; then
    say "Confirmed Settings open via command mode (screen change -> 2)"
    return 0
  fi
  say "Warning: did not observe 'screen change -> 2' in $logfile"
  return 1
}

# ---------------------------------------------------------------------------
# Quit triggers
# ---------------------------------------------------------------------------
trigger_cmdq() {
  local pid=$1
  say "Quitting pid $pid via Cmd+Q"
  activate_pid "$pid"
  sleep 0.3
  send_keystroke "$pid" "q" "cmd" || say "Warning: Cmd+Q keystroke returned non-zero"
}

trigger_appmenu_quit() {
  local pid=$1
  say "Quitting pid $pid via app menu Quit"
  local out
  out=$(osascript -e "tell application \"System Events\"
    set p to first process whose unix id is $pid
    if frontmost of p is false then set frontmost of p to true
    delay 0.3
    tell menu bar 1 of p
      set appMenu to menu 1 of menu bar item 2
      set qItems to (every menu item of appMenu whose name starts with \"Quit\")
      if (count of qItems) > 0 then
        set qName to name of item 1 of qItems
        click item 1 of qItems
        return \"clicked menu item: \" & qName
      else
        set qName to name of last menu item of appMenu
        click last menu item of appMenu
        return \"clicked last menu item: \" & qName
      end if
    end tell
  end tell" 2>&1)
  if [ $? -eq 0 ]; then
    say "App menu Quit succeeded: $out"
    return 0
  fi
  say "Warning: App menu AX click failed ($out); falling back to Apple Event quit"
  osascript -e "tell application \"$APP_ABS\" to quit" 2>&1 | while IFS= read -r l; do say "osascript quit: $l"; done || true
}

close_window_only() {
  local pid=$1 name=$2
  say "Closing window for pid $pid (Cmd+W / close button)"
  activate_pid "$pid"
  sleep 0.3
  local rect_before
  rect_before=$(get_win_rect "$pid" || true)
  send_keystroke "$pid" "w" "cmd" || true
  sleep 1.5
  if get_win_rect "$pid" >/dev/null 2>&1; then
    say "Window still visible after Cmd+W; trying AXCloseButton / red button click"
    if ! osascript -e "tell application \"System Events\"
      set p to first process whose unix id is $pid
      click (first button of window 1 of p whose subrole is \"AXCloseButton\")
    end tell" >/dev/null 2>&1; then
      if [ -n "$rect_before" ]; then
        local rx=0 ry=0 rw=0 rh=0
        IFS=' ' read -r rx ry rw rh <<EOF
$rect_before
EOF
        do_click "$pid" $((rx + 15)) $((ry + 15)) || true
      fi
    fi
    sleep 1.5
  fi
  snap_screen "$OUT_DIR/${name}-after-close.png"
  if kill -0 "$pid" 2>/dev/null; then
    say "Process $pid still running after window close (expected macOS behavior)"
  else
    say "Note: process $pid already exited on window close"
  fi
}

trigger_dock_quit() {
  local pid=$1
  say "Quitting pid $pid via Dock menu Quit"
  local out
  out=$(osascript -e "tell application \"System Events\"
    tell process \"Dock\"
      set targetItem to missing value
      repeat with uiElem in (UI elements of list 1)
        try
          set nm to name of uiElem
          if nm is \"$APP_NAME\" or nm contains \"Lightning\" or nm contains \"lightning\" then
            set targetItem to uiElem
            exit repeat
          end if
        end try
      end repeat
      if targetItem is missing value then error \"Dock item for $APP_NAME not found\"
      set dockName to name of targetItem
      perform action \"AXShowMenu\" of targetItem
      delay 0.6
      set qItems to (every menu item of menu 1 of targetItem whose name starts with \"Quit\")
      if (count of qItems) is 0 then error \"Quit item not found in Dock menu of \" & dockName
      click item 1 of qItems
      return \"clicked Dock Quit on \" & dockName
    end tell
  end tell" 2>&1)
  if [ $? -eq 0 ]; then
    say "Dock Quit succeeded: $out"
    return 0
  fi
  say "Warning: Dock menu Quit failed ($out); falling back to app menu Quit"
  trigger_appmenu_quit "$pid"
}

trigger_early_quit() {
  local pid=$1
  say "Quitting pid $pid early (Cmd+Q with Apple Event fallback)"
  local attempt=0
  while [ "$attempt" -lt 3 ]; do
    kill -0 "$pid" 2>/dev/null || return 0
    activate_pid "$pid"
    send_keystroke "$pid" "q" "cmd" || true
    sleep 1.5
    kill -0 "$pid" 2>/dev/null || return 0
    osascript -e "tell application \"$APP_ABS\" to quit" >/dev/null 2>&1 || true
    sleep 1.5
    attempt=$((attempt + 1))
  done
}

# ---------------------------------------------------------------------------
# Sign-in Flow Through Lightning's Own Window (Run 0)
# ---------------------------------------------------------------------------
step "Run 0: Interactive sign-in through Lightning window"

# Computes LoginScreen.qml coordinates from window bounds (matches rust-quit-1.png: 1024x768, win 0,31 1024x674).
compute_login_coords() {
  local wx=$1 wy=$2 ww=$3 wh=$4
  local title_h=32
  local content_y=$((wy + title_h))
  local content_h=$((wh - title_h))
  local panel_w=$((ww - 48))
  [ "$panel_w" -gt 420 ] && panel_w=420
  [ "$panel_w" -lt 300 ] && panel_w=300
  local panel_x=$((wx + (ww - panel_w) / 2))
  local rel_y=$(((content_h * 8 + 50) / 100))
  [ "$rel_y" -lt 24 ] && rel_y=24
  [ "$rel_y" -gt 96 ] && rel_y=96
  local panel_y=$((content_y + rel_y))

  # Measured from rust-quit-1.png (card 303..720, top 115) & LoginScreen.qml:
  # Change button / right edge of homeserverField: x=674 (panel_right-46), y=292 (panel_y+177)
  # userField: center y=417 (panel_y+302); passField: y=483 (panel_y+368); submit: y=532 (panel_y+417)
  CHANGE_X=$((panel_x + panel_w - 46))
  CHANGE_Y=$((panel_y + 177))
  USER_X=$((panel_x + panel_w / 2))
  USER_Y=$((panel_y + 302))
  PASS_X=$((panel_x + panel_w / 2 - 20))
  PASS_Y=$((panel_y + 368))
  SUBMIT_X=$((panel_x + panel_w / 2))
  SUBMIT_Y=$((panel_y + 417))
}

attempt_ui_signin_click() {
  local pid=$1
  say "Sign-in (click+keys): clicking Change/Server at ($CHANGE_X, $CHANGE_Y)"
  activate_pid "$pid"
  sleep 0.3
  do_click "$pid" "$CHANGE_X" "$CHANGE_Y" || return 1
  sleep 0.5
  snap_screen "$OUT_DIR/login-02-server-focus.png"

  send_keystroke "$pid" "a" "cmd"
  sleep 0.1
  send_keycode "$pid" 51
  sleep 0.1
  type_text_plain "$pid" "$SYNAPSE_URL"
  sleep 0.3
  snap_screen "$OUT_DIR/login-03-server-typed.png"

  # Return triggers homeserverField.onAccepted -> discovery -> focusWayIn() focuses userField.
  send_keycode "$pid" 36
  sleep 3
  snap_screen "$OUT_DIR/login-04-server-discovered.png"

  say "Sign-in (click+keys): clicking Username at ($USER_X, $USER_Y) and entering credentials"
  do_click "$pid" "$USER_X" "$USER_Y" || true
  sleep 0.3
  send_keystroke "$pid" "a" "cmd"
  sleep 0.1
  send_keycode "$pid" 51
  sleep 0.1
  type_text_plain "$pid" "$ALICE_USER"
  sleep 0.3
  snap_screen "$OUT_DIR/login-05-user-typed.png"

  # Tab moves directly from userField to passField (LoginScreen.qml).
  send_keycode "$pid" 48
  sleep 0.3
  type_password_from_file "$pid" || say "Warning: typing password returned non-zero"
  sleep 0.3
  snap_screen "$OUT_DIR/login-06-pass-typed.png"

  # Return triggers passField.onAccepted -> root.submit().
  send_keycode "$pid" 36
  sleep 1
  snap_screen "$OUT_DIR/login-07-submitted.png"
  return 0
}

attempt_ui_signin_keyboard() {
  local pid=$1 prefix=$2
  say "Sign-in (keyboard-only Tab order from LoginScreen.qml)"
  activate_pid "$pid"
  sleep 0.4
  # On LoginScreen.qml with no active account/errors, first Tab stop is serverChangeButton (or homeserverField).
  send_keycode "$pid" 48
  sleep 0.3
  # Space activates Change (opening homeserverField) or inserts a space wiped by Cmd+A+Backspace.
  send_keycode "$pid" 49
  sleep 0.5
  snap_screen "$OUT_DIR/${prefix}-server-focus.png"

  send_keystroke "$pid" "a" "cmd"
  sleep 0.1
  send_keycode "$pid" 51
  sleep 0.1
  type_text_plain "$pid" "$SYNAPSE_URL"
  sleep 0.3
  snap_screen "$OUT_DIR/${prefix}-server-typed.png"

  send_keycode "$pid" 36
  sleep 3
  snap_screen "$OUT_DIR/${prefix}-server-discovered.png"

  # focusWayIn() focuses userField automatically once password-only discovery completes.
  send_keystroke "$pid" "a" "cmd"
  sleep 0.1
  send_keycode "$pid" 51
  sleep 0.1
  type_text_plain "$pid" "$ALICE_USER"
  sleep 0.3
  snap_screen "$OUT_DIR/${prefix}-user-typed.png"

  send_keycode "$pid" 48
  sleep 0.3
  type_password_from_file "$pid" || say "Warning: typing password (keyboard fallback) returned non-zero"
  sleep 0.3
  snap_screen "$OUT_DIR/${prefix}-pass-typed.png"

  send_keycode "$pid" 36
  sleep 1
  snap_screen "$OUT_DIR/${prefix}-submitted.png"
}

SIGNIN_NAME="signin-cmdq-room"
SIGNIN_LOG="$OUT_DIR/$SIGNIN_NAME.log"
SIGNIN_OUT="$OUT_DIR/$SIGNIN_NAME.out"
SIGNIN_BEFORE="$WORKDIR/reports_before_${SIGNIN_NAME}.txt"
snapshot_reports "$SIGNIN_BEFORE"

QT_FORCE_STDERR_LOGGING=1 "$BIN" --backend=rust --log-file "$SIGNIN_LOG" >"$SIGNIN_OUT" 2>&1 &
CURRENT_APP_PID=$!
SIGNIN_PID=$CURRENT_APP_PID
say "Started Lightning for sign-in (pid $SIGNIN_PID)"

wait_log_pattern "$SIGNIN_LOG" 'scene graph backend=' 30 "$SIGNIN_PID" || say "Warning: scene graph line not seen within 30s"
kill -0 "$SIGNIN_PID" 2>/dev/null || die "Lightning exited before sign-in screen appeared (see out/$SIGNIN_NAME.log)"
sleep 4
activate_pid "$SIGNIN_PID"
sleep 0.5
snap_screen "$OUT_DIR/login-01-initial.png"

WIN_RECT=$(get_win_rect "$SIGNIN_PID" || echo "0 31 1024 674")
say "Login window rect: $WIN_RECT"
WX=0; WY=31; WW=1024; WH=674
IFS=' ' read -r WX WY WW WH <<EOF
$WIN_RECT
EOF
compute_login_coords "$WX" "$WY" "$WW" "$WH"
say "Computed login coords: change=($CHANGE_X,$CHANGE_Y) user=($USER_X,$USER_Y) pass=($PASS_X,$PASS_Y) submit=($SUBMIT_X,$SUBMIT_Y)"

USED_CLICK=0
if [ "$CLICK_MODE" != "keyboard" ]; then
  if attempt_ui_signin_click "$SIGNIN_PID"; then
    USED_CLICK=1
  else
    say "Click helper refused; falling back to keyboard-only Tab flow"
    attempt_ui_signin_keyboard "$SIGNIN_PID" "login-kb"
  fi
else
  attempt_ui_signin_keyboard "$SIGNIN_PID" "login-kb"
fi

if ! wait_log_pattern "$SIGNIN_LOG" 'login succeeded|screen change [0-9]+ -> 1' 20 "$SIGNIN_PID"; then
  if [ "$USED_CLICK" -eq 1 ] && kill -0 "$SIGNIN_PID" 2>/dev/null; then
    say "Sign-in not confirmed after click attempt; trying submit click then keyboard-only fallback"
    do_click "$SIGNIN_PID" "$SUBMIT_X" "$SUBMIT_Y" || true
    if ! wait_log_pattern "$SIGNIN_LOG" 'login succeeded|screen change [0-9]+ -> 1' 8 "$SIGNIN_PID"; then
      kill -TERM "$SIGNIN_PID" 2>/dev/null || true
      wait "$SIGNIN_PID" 2>/dev/null || true
      CURRENT_APP_PID=""
      ensure_no_stray_app
      mv -f "$SIGNIN_LOG" "$OUT_DIR/${SIGNIN_NAME}-click-attempt.log" 2>/dev/null || true
      mv -f "$SIGNIN_OUT" "$OUT_DIR/${SIGNIN_NAME}-click-attempt.out" 2>/dev/null || true
      CLICK_MODE="keyboard"
      snapshot_reports "$SIGNIN_BEFORE"
      QT_FORCE_STDERR_LOGGING=1 "$BIN" --backend=rust --log-file "$SIGNIN_LOG" >"$SIGNIN_OUT" 2>&1 &
      CURRENT_APP_PID=$!
      SIGNIN_PID=$CURRENT_APP_PID
      wait_log_pattern "$SIGNIN_LOG" 'scene graph backend=' 30 "$SIGNIN_PID" || true
      sleep 4
      attempt_ui_signin_keyboard "$SIGNIN_PID" "login-kb-retry"
    fi
  fi
fi

if ! wait_log_pattern "$SIGNIN_LOG" 'screen change [0-9]+ -> 1' 35 "$SIGNIN_PID"; then
  snap_screen "$OUT_DIR/login-failed.png"
  tail -n 120 "$SIGNIN_LOG" 2>/dev/null > "$OUT_DIR/$SIGNIN_NAME.tail.txt" || true
  die "Failed to sign in (no 'screen change -> 1' in $SIGNIN_LOG)"
fi
say "Confirmed screen change to Main (1)"

if wait_log_pattern "$SIGNIN_LOG" 'sync state= "running"|room_list mode=' 30 "$SIGNIN_PID"; then
  say "Confirmed sync running"
else
  say "Warning: sync running line not yet seen within 30s; continuing"
fi
sleep 2
snap_screen "$OUT_DIR/login-08-signed-in.png"

open_room_via_switcher "$SIGNIN_PID" "Media"
snap_screen "$OUT_DIR/login-09-room-open.png"

say "Waiting 20s signed in with Media room open before first quit..."
sleep 20
snap_screen "$OUT_DIR/${SIGNIN_NAME}-before-quit.png"
trigger_cmdq "$SIGNIN_PID"
wait_for_exit_and_collect "$SIGNIN_NAME" "cmdq" "room:Media" "$SIGNIN_PID" "$SIGNIN_BEFORE"
ensure_no_stray_app

# ---------------------------------------------------------------------------
# Signed-in Quit Matrix (restarting on the same profile every time)
# ---------------------------------------------------------------------------
run_signed_in_case() {
  local name=$1 how=$2 view=$3 room_name=$4
  local now_el
  now_el=$(elapsed_secs)
  if [ "$now_el" -ge "$BUDGET_SECS" ]; then
    say "SKIP $name: elapsed ${now_el}s >= budget ${BUDGET_SECS}s"
    record_summary "SKIP $name | how=$how | view=$view | reason=time-budget"
    return 0
  fi

  step "Run $name (how=$how view=$view elapsed=${now_el}s)"
  ensure_no_stray_app

  local logfile="$OUT_DIR/$name.log"
  local outfile="$OUT_DIR/$name.out"
  local before_list="$WORKDIR/reports_before_${name}.txt"
  snapshot_reports "$before_list"

  QT_FORCE_STDERR_LOGGING=1 "$BIN" --backend=rust --log-file "$logfile" >"$outfile" 2>&1 &
  CURRENT_APP_PID=$!
  local pid=$CURRENT_APP_PID
  say "$name: started pid $pid"

  if [ "$how" = "early2s-launch" ]; then
    sleep 2
    snap_screen "$OUT_DIR/${name}-before-quit.png"
    if kill -0 "$pid" 2>/dev/null; then
      trigger_early_quit "$pid"
    else
      say "$name: exited before 2s elapsed"
    fi
    wait_for_exit_and_collect "$name" "$how" "$view" "$pid" "$before_list"
    return 0
  fi

  # Wait for signed-in session restore (screen change -> 1).
  if wait_log_pattern "$logfile" 'screen change [0-9]+ -> 1' 45 "$pid"; then
    say "$name: restored signed-in Main screen"
  else
    say "WARNING: $name did not log 'screen change -> 1' within 45s (check session restore/keychain!)"
  fi

  if [ "$how" != "early2s-cmdq" ]; then
    if wait_log_pattern "$logfile" 'sync state= "running"|room_list mode=' 30 "$pid"; then
      say "$name: sync running"
    else
      say "Warning: $name did not log sync running within 30s"
    fi
  fi

  if kill -0 "$pid" 2>/dev/null; then
    case "$view" in
      room)
        if [ "$how" != "early2s-cmdq" ]; then
          open_room_via_switcher "$pid" "$room_name"
        fi
        ;;
      settings)
        open_settings_view "$pid" "$logfile" || true
        ;;
    esac
  fi

  local wait_secs=20
  if [ "$how" = "early2s-cmdq" ]; then
    wait_secs=2
  fi
  say "$name: waiting ${wait_secs}s before quit..."
  sleep "$wait_secs"
  snap_screen "$OUT_DIR/${name}-before-quit.png"

  if kill -0 "$pid" 2>/dev/null; then
    case "$how" in
      cmdq)
        trigger_cmdq "$pid"
        ;;
      appmenu)
        trigger_appmenu_quit "$pid"
        ;;
      close-dock)
        close_window_only "$pid" "$name"
        if kill -0 "$pid" 2>/dev/null; then
          sleep 1
          trigger_dock_quit "$pid"
        fi
        ;;
      close-menu)
        close_window_only "$pid" "$name"
        if kill -0 "$pid" 2>/dev/null; then
          sleep 1
          trigger_appmenu_quit "$pid"
        fi
        ;;
      sigterm)
        say "Quitting pid $pid via kill -TERM"
        kill -TERM "$pid" 2>/dev/null || true
        ;;
      early2s-cmdq)
        trigger_early_quit "$pid"
        ;;
    esac
  else
    say "$name: process exited by itself before quit trigger"
  fi

  wait_for_exit_and_collect "$name" "$how" "${view}:${room_name}" "$pid" "$before_list"
}

run_signed_in_case "cmdq-room-1"          "cmdq"           "room"     "Media"
run_signed_in_case "cmdq-settings-2"      "cmdq"           "settings" "General"
run_signed_in_case "appmenu-room-1"       "appmenu"        "room"     "Encrypted"
run_signed_in_case "appmenu-settings-2"   "appmenu"        "settings" "General"
run_signed_in_case "closequit-room-1"     "close-dock"     "room"     "General"
run_signed_in_case "closequit-settings-2" "close-menu"     "settings" "Media"
run_signed_in_case "sigterm-room-1"       "sigterm"        "room"     "Media"
run_signed_in_case "sigterm-settings-2"   "sigterm"        "settings" "General"
run_signed_in_case "early2s-launch-1"     "early2s-launch" "launch"   "restored"
run_signed_in_case "early2s-launch-2"     "early2s-launch" "launch"   "restored"
run_signed_in_case "early2s-room-3"       "early2s-cmdq"   "room"     "General"
run_signed_in_case "early2s-settings-4"   "early2s-cmdq"   "settings" "General"

# ---------------------------------------------------------------------------
# Final Summary
# ---------------------------------------------------------------------------
step "Final Summary (elapsed $(elapsed_secs)s)"
printf 'runs=%d abnormal_exits=%d new_crash_reports=%d elapsed_s=%d\n' \
  "$TOTAL_RUNS" "$TOTAL_ABNORMAL" "$TOTAL_NEW_REPORTS" "$(elapsed_secs)"
cat "$SUMMARY_FILE"

if [ "$TOTAL_NEW_REPORTS" -gt 0 ] || [ "$TOTAL_ABNORMAL" -gt 0 ]; then
  say "RESULT: CRASH OR ABNORMAL EXIT REPRODUCED (abnormal=$TOTAL_ABNORMAL reports=$TOTAL_NEW_REPORTS)"
  exit 1
fi

say "RESULT: ALL $TOTAL_RUNS SIGNED-IN QUIT RUNS EXITED CLEANLY WITH 0 CRASH REPORTS"
exit 0
