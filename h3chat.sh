#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
usage() {
    echo "server: $0 server <MagicDNS-name> <bind-address>" >&2
    echo "client: $0 join <invite.txt> <user> <list|send|photo|voice|get> [args]" >&2
    exit 2
}

[ "$#" -ge 1 ] || usage
mode=$1
shift

case "$mode" in
    server)
        [ "$#" -eq 2 ] || usage
        host=$1
        bind_address=$2
        case "$host" in ''|*[!A-Za-z0-9.-]*) echo 'Use a DNS hostname.' >&2; exit 2;; esac
        if command -v wslinfo >/dev/null 2>&1 &&
           [ "$(wslinfo --networking-mode 2>/dev/null || true)" = nat ] &&
           [ "$bind_address" != localhost ] && [ "$bind_address" != 127.0.0.1 ]; then
            echo 'WSL NAT cannot receive remote HTTP/3 UDP. Enable mirrored networking first.' >&2
            exit 1
        fi
        if [ -e "$root/cert.crt" ] || [ -e "$root/cert.key" ]; then
            [ -f "$root/cert.crt" ] && [ -f "$root/cert.key" ] || {
                echo 'Incomplete server certificate/key pair.' >&2; exit 1;
            }
            openssl x509 -in "$root/cert.crt" -noout -checkhost "$host" >/dev/null 2>&1 || {
                echo 'Existing certificate is for another hostname.' >&2; exit 1;
            }
        else
            umask 077
            openssl req -x509 -newkey rsa:2048 -nodes \
                -keyout "$root/cert.key" -out "$root/cert.crt" -days 7 \
                -subj "/CN=$host" -addext "subjectAltName=DNS:$host" >/dev/null
        fi
        { printf '%s\n' "$host"; cat "$root/cert.crt"; } > "$root/invite.txt"
        echo "Share $root/invite.txt with the clients; keep cert.key private."
        H3_CERT_FILE="$root/cert.crt" H3_KEY_FILE="$root/cert.key" \
            exec "$root/bin/server" "$bind_address" 4433
        ;;
    join)
        [ "$#" -ge 3 ] || usage
        invite=$1
        user=$2
        shift 2
        [ -r "$invite" ] || { echo 'Cannot read invite file.' >&2; exit 1; }
        host=$(head -n 1 "$invite")
        case "$host" in ''|*[!A-Za-z0-9.-]*) echo 'Invalid hostname in invite.' >&2; exit 1;; esac
        cert=$(mktemp)
        trap 'rm -f "$cert"' EXIT HUP INT TERM
        sed '1d' "$invite" > "$cert"
        openssl x509 -in "$cert" -noout -checkhost "$host" >/dev/null 2>&1 || {
            echo 'Invite certificate does not match its hostname.' >&2; exit 1;
        }
        H3_CERT_FILE="$cert" "$root/bin/client" "$host" 4433 "$user" "$@"
        ;;
    *) usage ;;
esac
