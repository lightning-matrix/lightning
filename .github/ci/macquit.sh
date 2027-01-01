#!/usr/bin/env bash
# Starts the packaged app a few ways, quits it like a user does, and collects crash reports.
set -uo pipefail
mkdir -p out; R="$HOME/Library/Logs/DiagnosticReports"; mkdir -p "$R"
unzip -q -o pkg/dist/macos/*.zip -d app 2>/dev/null || unzip -q -o "$(find pkg -name '*.zip' | head -1)" -d app
APP=$(find app -maxdepth 4 -name '*.app' | head -1); BIN=$(find "$APP/Contents/MacOS" -type f -perm +111 | head -1); xattr -cr "$APP"
echo "app=$APP bin=$BIN"; sw_vers
run() { # NAME HOW SECONDS ARGS...
  local name=$1 how=$2 secs=$3; shift 3
  local before; before=$(ls "$R" | wc -l)
  QT_FORCE_STDERR_LOGGING=1 "$BIN" "$@" --log-file "$PWD/out/$name.log" >"out/$name.out" 2>&1 & local p=$!
  sleep "$secs"; screencapture -x "out/$name.png" 2>/dev/null
  if ! kill -0 $p 2>/dev/null; then wait $p; echo "$name: ended by itself, status $?"; return; fi
  case $how in
    apple) osascript -e "tell application \"System Events\" to set f to name of first process whose unix id is $p" -e 'tell application "System Events" to keystroke "q" using command down' ;;
    quit) osascript -e "tell application \"$PWD/$APP\" to quit" ;;
    term) kill -TERM $p ;;
  esac
  local s="still running"; for _ in $(seq 40); do kill -0 $p 2>/dev/null || { wait $p; s="status $?"; break; }; sleep .5; done
  [ "$s" = "still running" ] && { sample $p 3 -file "out/$name.sample.txt" >/dev/null 2>&1; kill -9 $p; }
  sleep 6; echo "$name ($how): $s, new crash reports: $(( $(ls "$R" | wc -l) - before ))"
}
for i in 1 2; do run mock-quit-$i quit 15 --backend=mock; run rust-quit-$i quit 15 --backend=rust; done
run mock-key apple 15 --backend=mock
run rust-term term 12 --backend=rust
open -n "$APP" && sleep 15 && osascript -e "tell application \"$PWD/$APP\" to quit"; sleep 8; echo "after open+quit: $(pgrep -fl lightning-matrix | head -2)"
ls -la "$R"; cp "$R"/* out/ 2>/dev/null || true
