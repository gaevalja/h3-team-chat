#!/bin/sh
set -eu

cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
mkdir -p "$tmp/bin"
cp bin/server bin/client "$tmp/bin/"
cp h3chat.sh "$tmp/"
trap 'kill "$server_pid" 2>/dev/null || true; wait "$server_pid" 2>/dev/null || true; rm -rf "$tmp"' EXIT

"$tmp/h3chat.sh" server localhost localhost > "$tmp/server.log" 2>&1 &
server_pid=$!
sleep 1
"$tmp/h3chat.sh" join "$tmp/invite.txt" alice send 'hello from launcher' > "$tmp/sent.txt"
"$tmp/h3chat.sh" join "$tmp/invite.txt" bob list > "$tmp/events.txt"
grep -q 'alice | text | hello from launcher' "$tmp/events.txt"

printf '/quit\n' | "$tmp/h3chat.sh" chat "$tmp/invite.txt" alice > "$tmp/chat.txt"
"$tmp/h3chat.sh" join "$tmp/invite.txt" bob list > "$tmp/after-chat.txt"
grep -q 'alice | joined |' "$tmp/after-chat.txt"
grep -q 'alice | left |' "$tmp/after-chat.txt"

mkdir -p "$tmp/sender" "$tmp/receiver"
printf 'sent from the chat window\n' > "$tmp/sender/file with spaces.txt"
{ printf '/file %s\n' "$tmp/sender/file with spaces.txt"; sleep 3; printf '/quit\n'; } |
    "$tmp/h3chat.sh" chat "$tmp/invite.txt" alice > "$tmp/chat-file.txt"
file_id=$(sed -n 's/.*id \([0-9a-f]\{32\}\)$/\1/p' "$tmp/chat-file.txt")
test "${#file_id}" -eq 32
grep -q '\[file upload complete\]' "$tmp/chat-file.txt"
(cd "$tmp/receiver" &&
    { printf '/get %s\n' "$file_id"; sleep 3; printf '/quit\n'; } |
    "$tmp/h3chat.sh" chat "$tmp/invite.txt" bob > "$tmp/chat-get.txt")
grep -q '\[file download complete\]' "$tmp/chat-get.txt"
cmp "$tmp/sender/file with spaces.txt" "$tmp/receiver/file with spaces.txt"

{ printf 'wrong-host\n'; sed '1d' "$tmp/invite.txt"; } > "$tmp/wrong-invite.txt"
if "$tmp/h3chat.sh" join "$tmp/wrong-invite.txt" bob list > /dev/null 2>&1; then
    echo 'mismatched invite accepted' >&2
    exit 1
fi
echo 'runtime launcher: OK'
