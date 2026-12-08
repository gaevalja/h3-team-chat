#!/bin/sh
set -eu

# 어느 위치에서 실행해도 배포 폴더의 인증서·바이너리·data/를 찾는다.
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
usage() {
    echo "server: $0 server [<MagicDNS-name> <bind-address>]" >&2
    echo "client: $0 join <invite.txt> <user> <list|send|photo|voice|file|get|chat> [args]" >&2
    echo "chat: $0 chat <invite.txt> <nickname>" >&2
    exit 2
}

openssl_cmd() {
    # 배포판에 포함된 OpenSSL을 우선 사용해 별도 패키지 설치를 피한다.
    if [ -x "$root/bin/openssl" ]; then
        OPENSSL_CONF=/dev/null LD_LIBRARY_PATH="$root/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
            "$root/bin/openssl" "$@"
    else
        openssl "$@"
    fi
}

[ "$#" -ge 1 ] || usage
mode=$1
shift

case "$mode" in
    server)
        # 인자를 생략하면 Tailscale 상태에서 서버 주소를 자동 선택한다.
        # 두 인자를 주는 경로는 localhost 등 로컬 시험에 사용한다.
        relay=0
        if [ "$#" -eq 0 ]; then
            # 자동 실행에서는 Tailscale 상태에서 MagicDNS 이름과 주소를 읽는다.
            command -v python3 >/dev/null 2>&1 || {
                echo 'Python 3 is required to read Tailscale status.' >&2; exit 1;
            }
            if command -v wslinfo >/dev/null 2>&1; then
                # WSL의 Tailscale 중복 설치 없이 Windows Tailscale을 사용한다.
                tail_cli='/mnt/c/Program Files/Tailscale/tailscale.exe'
                [ -x "$tail_cli" ] || tail_cli=$(command -v tailscale.exe || true)
                [ -x "$tail_cli" ] || {
                    echo 'Install and sign in to Tailscale on Windows first.' >&2; exit 1;
                }
                [ -f "$root/bin/h3chat-relay-win.exe" ] || {
                    echo 'Windows UDP relay is missing from this WSL bundle.' >&2; exit 1;
                }
                bind_address=$(ip -4 -o addr show dev eth0 | awk 'NR == 1 { split($4, a, "/"); print a[1] }')
                tail_ip=$("$tail_cli" ip -4 | tr -d '\r\n')
                # WSL은 자신의 eth0에 서버를 열고 Windows Tailscale IP로 온 패킷은 중계한다.
                relay=1
            else
                command -v tailscale >/dev/null 2>&1 || {
                    echo 'Install and sign in to Tailscale first.' >&2; exit 1;
                }
                tail_cli=tailscale
                bind_address=$("$tail_cli" ip -4 | tr -d '\r\n')
            fi
            host=$("$tail_cli" status --json | python3 -c '
import json, sys
state = json.load(sys.stdin)
host = state.get("Self", {}).get("DNSName", "").rstrip(".")
if state.get("BackendState") != "Running" or not host:
    sys.exit(1)
print(host)
') || {
                echo 'Tailscale must be signed in and running.' >&2; exit 1;
            }
            [ -n "$bind_address" ] && [ "$bind_address" != '0.0.0.0' ] || {
                echo 'Cannot find a local address for the server.' >&2; exit 1;
            }
        elif [ "$#" -eq 2 ]; then
            host=$1
            bind_address=$2
        else
            usage
        fi
        case "$host" in ''|*[!A-Za-z0-9.-]*) echo 'Use a DNS hostname.' >&2; exit 2;; esac
        if command -v wslinfo >/dev/null 2>&1 &&
           [ "$(wslinfo --networking-mode 2>/dev/null || true)" = nat ] &&
           [ "$bind_address" != localhost ] && [ "$bind_address" != 127.0.0.1 ] &&
           [ "$relay" -eq 0 ]; then
            echo 'Use server without arguments to start the Windows Tailscale UDP relay.' >&2
            exit 1
        fi
        if [ -e "$root/cert.crt" ] || [ -e "$root/cert.key" ]; then
            # 기존 인증서를 재사용해야 팀원에게 보낸 invite.txt도 계속 유효하다.
            [ -f "$root/cert.crt" ] && [ -f "$root/cert.key" ] || {
                echo 'Incomplete server certificate/key pair.' >&2; exit 1;
            }
            openssl_cmd x509 -in "$root/cert.crt" -noout -checkhost "$host" >/dev/null 2>&1 || {
                echo 'Existing certificate is for another hostname.' >&2; exit 1;
            }
        else
            umask 077
            # 비밀키는 서버 폴더에만 만들고 초대 파일에는 공개 인증서만 넣는다.
            openssl_cmd req -x509 -newkey rsa:2048 -nodes \
                -keyout "$root/cert.key" -out "$root/cert.crt" -days 7 \
                -subj "/CN=$host" -addext "subjectAltName=DNS:$host" >/dev/null 2>&1
        fi
        { printf '%s\n' "$host"; cat "$root/cert.crt"; } > "$root/invite.txt"
        # invite에는 접속 호스트와 공개 인증서만 들어간다. 개인키는 서버에만 둔다.
        echo "Share $root/invite.txt with the clients; keep cert.key private."
        if [ "$relay" -eq 1 ]; then
            # WSL NAT는 외부 UDP를 직접 받지 못하므로 Windows 중계를 함께 실행한다.
            "$root/bin/h3chat-relay-win.exe" "$tail_ip" "$bind_address" &
            relay_pid=$!
            sleep 1
            kill -0 "$relay_pid" 2>/dev/null || {
                echo 'Windows Tailscale UDP relay could not start.' >&2; exit 1;
            }
            trap 'kill "$relay_pid" 2>/dev/null || true; wait "$relay_pid" 2>/dev/null || true' EXIT
            trap 'exit 130' INT TERM
            H3_CERT_FILE="$root/cert.crt" H3_KEY_FILE="$root/cert.key" H3_DATA_DIR="$root/data" \
                "$root/bin/server" "$bind_address" 4433
            exit $?
        fi
        H3_CERT_FILE="$root/cert.crt" H3_KEY_FILE="$root/cert.key" H3_DATA_DIR="$root/data" \
            exec "$root/bin/server" "$bind_address" 4433
        ;;
    chat)
        # 채팅도 같은 초대 파일 검증 경로를 거치도록 join 모드로 연결한다.
        [ "$#" -eq 2 ] || usage
        exec "$root/h3chat.sh" join "$1" "$2" chat
        ;;
    join)
        # 초대 파일의 호스트 이름과 인증서가 일치하는지 먼저 확인한다.
        [ "$#" -ge 3 ] || usage
        invite=$1
        user=$2
        shift 2
        [ -r "$invite" ] || { echo 'Cannot read invite file.' >&2; exit 1; }
        host=$(head -n 1 "$invite")
        case "$host" in ''|*[!A-Za-z0-9.-]*) echo 'Invalid hostname in invite.' >&2; exit 1;; esac
        cert=$(mktemp)
        # quiche가 읽을 임시 PEM 파일을 만들고 클라이언트 종료 시 삭제한다.
        trap 'rm -f "$cert"' EXIT HUP INT TERM
        sed '1d' "$invite" > "$cert"
        openssl_cmd x509 -in "$cert" -noout -checkhost "$host" >/dev/null 2>&1 || {
            echo 'Invite certificate does not match its hostname.' >&2; exit 1;
        }
        H3_CERT_FILE="$cert" "$root/bin/client" "$host" 4433 "$user" "$@"
        ;;
    *) usage ;;
esac
