#!/bin/sh
set -eu

cd "$(dirname "$0")/.."
test -f cert.crt || { echo 'Run make cert first' >&2; exit 1; }
test -x bin/server && test -x bin/client || { echo 'Run make first' >&2; exit 1; }

tmp=$(mktemp -d)
./bin/server localhost 44433 > "$tmp/server.log" 2>&1 &
server_pid=$!
trap 'kill "$server_pid" 2>/dev/null || true; wait "$server_pid" 2>/dev/null || true; rm -rf "$tmp"' EXIT
sleep 1

./bin/client localhost 44433 alice send 'hello bob' > "$tmp/send.txt"
./bin/client localhost 44433 bob list > "$tmp/events.txt"
grep -q 'alice | text | hello bob' "$tmp/events.txt"

printf 'PNG\000binary\377' > "$tmp/photo.png"
head -c 100000 /dev/zero > "$tmp/voice.wav"
./bin/client localhost 44433 alice photo "$tmp/photo.png" > "$tmp/photo.txt"
./bin/client localhost 44433 bob voice "$tmp/voice.wav" > "$tmp/voice.txt"
./bin/client localhost 44433 alice get 2 "$tmp/photo-copy.png"
./bin/client localhost 44433 bob get 3 "$tmp/voice-copy.wav"
cmp "$tmp/photo.png" "$tmp/photo-copy.png"
cmp "$tmp/voice.wav" "$tmp/voice-copy.wav"

if ./bin/client localhost 44433 bad-user send test > /dev/null; then
    echo 'invalid username was accepted' >&2
    exit 1
fi
echo 'HTTP/3 chat and binary transfer: OK'
