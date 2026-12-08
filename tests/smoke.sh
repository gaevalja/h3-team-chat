#!/bin/sh
set -eu

cd "$(dirname "$0")/.."
test -f cert.crt || { echo 'Run make cert first' >&2; exit 1; }
test -x bin/server && test -x bin/client || { echo 'Run make first' >&2; exit 1; }

tmp=$(mktemp -d)
project_dir=$PWD
cc -std=c11 -Wall -Wextra -Isrc -o "$tmp/file-name-test" tests/file-name.c
"$tmp/file-name-test"
H3_DATA_DIR="$tmp/data" ./bin/server localhost 44433 > "$tmp/server.log" 2>&1 &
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

head -c 1048576 /dev/urandom > "$tmp/영상 clip.mp4"
./bin/client localhost 44433 alice file "$tmp/영상 clip.mp4" > "$tmp/file.txt"
file_id=$(sed -n 's/^id \([0-9a-f]*\)$/\1/p' "$tmp/file.txt")
test "${#file_id}" -eq 32
./bin/client localhost 44433 bob list > "$tmp/with-file.txt"
grep -q "download: /blob/$file_id (1048576 bytes)" "$tmp/with-file.txt"
grep -q 'name: 영상 clip.mp4' "$tmp/with-file.txt"
mkdir "$tmp/download"
(cd "$tmp/download" && H3_CERT_FILE="$project_dir/cert.crt" \
    "$project_dir/bin/client" localhost 44433 bob get "$file_id")
cmp "$tmp/영상 clip.mp4" "$tmp/download/영상 clip.mp4"
if (cd "$tmp/download" && H3_CERT_FILE="$project_dir/cert.crt" \
    "$project_dir/bin/client" localhost 44433 bob get "$file_id" > /dev/null 2>&1); then
    echo 'existing file was overwritten' >&2
    exit 1
fi
./bin/client localhost 44433 bob get "$file_id" "$tmp/large-copy.bin"
cmp "$tmp/영상 clip.mp4" "$tmp/large-copy.bin"
kill "$server_pid"
wait "$server_pid" 2>/dev/null || true
H3_DATA_DIR="$tmp/data" ./bin/server localhost 44433 > "$tmp/restarted-server.log" 2>&1 &
server_pid=$!
sleep 1
mkdir "$tmp/after-restart"
(cd "$tmp/after-restart" && H3_CERT_FILE="$project_dir/cert.crt" \
    "$project_dir/bin/client" localhost 44433 bob get "$file_id")
cmp "$tmp/영상 clip.mp4" "$tmp/after-restart/영상 clip.mp4"
legacy_id=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
printf 'old upload\n' > "$tmp/data/$legacy_id"
mkdir "$tmp/legacy-download"
(cd "$tmp/legacy-download" && H3_CERT_FILE="$project_dir/cert.crt" \
    "$project_dir/bin/client" localhost 44433 bob get "$legacy_id")
cmp "$tmp/data/$legacy_id" "$tmp/legacy-download/$legacy_id.bin"
printf 'executable without extension\n' > "$tmp/hi"
./bin/client localhost 44433 alice file "$tmp/hi" > "$tmp/hi-id.txt"
hi_id=$(sed -n 's/^id \([0-9a-f]*\)$/\1/p' "$tmp/hi-id.txt")
test "${#hi_id}" -eq 32
mkdir "$tmp/hi-download"
(cd "$tmp/hi-download" && H3_CERT_FILE="$project_dir/cert.crt" \
    "$project_dir/bin/client" localhost 44433 bob get "$hi_id")
cmp "$tmp/hi" "$tmp/hi-download/hi"

H3_CLIENT_ID=11111111111111111111111111111111 ./bin/client localhost 44433 alice enter > "$tmp/alice-enter.txt"
H3_CLIENT_ID=22222222222222222222222222222222 ./bin/client localhost 44433 bob enter > "$tmp/bob-enter.txt"
./bin/client localhost 44433 alice list > "$tmp/online.txt"
grep -q '^online: 2 | alice, bob$' "$tmp/online.txt"
grep -q 'alice | joined |' "$tmp/online.txt"
grep -q 'bob | joined |' "$tmp/online.txt"
if H3_CLIENT_ID=33333333333333333333333333333333 ./bin/client localhost 44433 alice enter > /dev/null 2>&1; then
    echo 'duplicate nickname was accepted' >&2
    exit 1
fi
H3_CLIENT_ID=22222222222222222222222222222222 ./bin/client localhost 44433 bob leave > "$tmp/bob-left.txt"
./bin/client localhost 44433 alice list > "$tmp/after-leave.txt"
grep -q '^online: 1 | alice$' "$tmp/after-leave.txt"
grep -q 'bob | left |' "$tmp/after-leave.txt"
sleep 16
./bin/client localhost 44433 bob list > "$tmp/expired.txt"
grep -q '^online: 0 | $' "$tmp/expired.txt"
grep -q 'alice | left |' "$tmp/expired.txt"

if ./bin/client localhost 44433 bad-user send test > /dev/null; then
    echo 'invalid username was accepted' >&2
    exit 1
fi
echo 'HTTP/3 chat, media, and streamed file transfer: OK'
