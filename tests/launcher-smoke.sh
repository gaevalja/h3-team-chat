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

{ printf 'wrong-host\n'; sed '1d' "$tmp/invite.txt"; } > "$tmp/wrong-invite.txt"
if "$tmp/h3chat.sh" join "$tmp/wrong-invite.txt" bob list > /dev/null 2>&1; then
    echo 'mismatched invite accepted' >&2
    exit 1
fi
echo 'runtime launcher: OK'
