# H3 Team Chat

Tailscale 네트워크에서 채팅과 사진·녹음 파일을 주고받는 HTTP/3 과제 프로젝트입니다. 서버와 Linux/WSL 클라이언트는 C와 quiche로 UDP 소켓을 직접 사용합니다. Windows 11 클라이언트는 C++과 Windows WinHTTP의 HTTP/3 기능을 사용합니다.

## 다운로드

[최신 Release](https://github.com/nighthawk-761/h3-team-chat/releases/latest)의 **Assets**에서 사용하는 PC에 맞는 ZIP을 클릭해 받으세요. Windows에서는 다운로드한 ZIP을 우클릭해 **모두 압축 풀기**를 선택합니다. GitHub의 **Code → Download ZIP**은 실행 파일이 없는 소스 코드입니다.

| 파일 | 들어 있는 것 | 필요한 PC |
| --- | --- | --- |
| [h3chat-windows-x64.zip](https://github.com/nighthawk-761/h3-team-chat/releases/latest/download/h3chat-windows-x64.zip) | `h3chat-win.exe` 클라이언트 | Windows 11 클라이언트 |
| [h3chat-wsl-ubuntu22.04-x64.zip](https://github.com/nighthawk-761/h3-team-chat/releases/latest/download/h3chat-wsl-ubuntu22.04-x64.zip) | `h3chat.sh`, Linux 서버·클라이언트 | Ubuntu 22.04 x86-64 또는 WSL2 Ubuntu 22.04 |

Windows PC 두 대를 클라이언트로 쓸 수 있습니다. **서버는 Linux/WSL에서 실행**해야 하므로, 한 PC가 서버를 맡는다면 그 PC에는 WSL2가 필요합니다. Windows 네이티브 서버 `.exe`는 포함되어 있지 않습니다.

## 준비

1. 모든 PC를 같은 [Tailscale tailnet](https://tailscale.com/kb/1017/install)에 연결합니다. Windows에서 WSL2를 쓸 때 Tailscale은 **Windows에만** 설치합니다.
2. 서버 PC에서 [MagicDNS](https://tailscale.com/kb/1081/magicdns) 이름을 확인합니다. Windows의 Tailscale 앱 또는 `tailscale status`에서 보이는 `server-name.tailnet.ts.net` 형태의 이름을 사용하세요.
3. 서버의 UDP **4433** 포트로 클라이언트가 접근할 수 있어야 합니다. 포트 포워딩이나 Tailscale Funnel은 필요하지 않습니다.
4. 서버의 Ubuntu/WSL에는 `openssl`이 필요합니다. 없다면 `sudo apt update && sudo apt install openssl unzip`으로 설치합니다.

### 서버가 WSL2인 경우

Windows Tailscale과 WSL2의 기본 NAT 조합에서는 HTTP/3 UDP 수신이 되지 않을 수 있습니다. Windows 11 22H2 이상의 [WSL mirrored networking](https://learn.microsoft.com/windows/wsl/networking)을 설정합니다.

1. PowerShell에서 `notepad $env:USERPROFILE\.wslconfig`를 실행합니다. 기존 설정을 보존하면서 `[wsl2]` 항목에 `networkingMode=mirrored`를 넣습니다. 파일이 없다면 다음 내용으로 만듭니다.

   ```ini
   [wsl2]
   networkingMode=mirrored
   ```

2. 실행 중인 WSL 작업을 저장하고 PowerShell에서 `wsl --shutdown`을 실행합니다. WSL을 다시 열어 `wslinfo --networking-mode`가 `mirrored`인지 확인합니다.
3. UDP 4433 수신이 차단되면 Windows 방화벽과 Hyper-V 방화벽에서 **Tailscale 피어만** 이 포트에 접근하도록 허용합니다. Windows/WSL 설정별 방법은 위 Microsoft 문서를 참고하세요. 서버를 `0.0.0.0`에 바인딩하면 모든 WSL 인터페이스에서 수신하므로 방화벽 제한이 필요합니다.

이 개발 환경에서 WSL NAT의 Windows→WSL UDP 전달은 실패했습니다. Mirrored 모드의 실제 두 PC 간 Tailscale 경로는 아직 검증하지 못했습니다. 시연 안정성이 중요하면 Tailscale이 직접 설치된 Linux PC에서 서버를 실행하는 편이 단순합니다.

## 서버 실행

WSL/Linux에서 다음 명령으로 WSL용 ZIP을 받고, 압축을 푼 폴더로 이동합니다. `curl`이 없다면 먼저 `sudo apt install curl`을 실행하세요.

```sh
curl -fL -o h3chat-wsl-ubuntu22.04-x64.zip https://github.com/nighthawk-761/h3-team-chat/releases/latest/download/h3chat-wsl-ubuntu22.04-x64.zip
unzip h3chat-wsl-ubuntu22.04-x64.zip
cd h3chat-wsl
./h3chat.sh server server-name.tailnet.ts.net 0.0.0.0
```

Linux PC에 Tailscale을 직접 설치했다면 마지막 인수로 `0.0.0.0` 대신 그 PC의 Tailscale IPv4 주소를 쓰는 것이 좋습니다(`tailscale ip -4`로 확인). 명령이 처음 실행될 때 `cert.crt`, `cert.key`, `invite.txt`가 생성됩니다. 서버 터미널은 켜 둡니다.

**`invite.txt`만** 신뢰할 수 있는 방법으로 팀원에게 전달하세요. WSL과 같은 Windows PC로 복사할 때는 WSL에서 `explorer.exe .`를 실행해 열린 탐색기에서 `invite.txt`를 복사할 수 있습니다. 다른 PC에는 사설 파일 전송 등 신뢰할 수 있는 경로를 사용하세요. `cert.key`는 서버 밖으로 보내거나 GitHub에 올리면 안 됩니다. 인증서 유효 기간은 7일입니다. 만료되면 서버를 중지하고 새 폴더에 ZIP을 다시 풀어 서버 명령을 실행한 뒤, 새 `invite.txt`를 팀원에게 전달하세요.

## Windows 클라이언트

Windows용 ZIP을 압축 해제하고 받은 `invite.txt`를 `h3chat-windows` 폴더에 넣습니다. PowerShell에서 해당 폴더로 이동한 뒤 실행합니다. **실행에는 WSL, Visual Studio, Rust가 필요하지 않습니다.**

```powershell
.\bin\h3chat-win.exe .\invite.txt alice send "안녕하세요"
.\bin\h3chat-win.exe .\invite.txt bob list
.\bin\h3chat-win.exe .\invite.txt alice photo .\picture.png
.\bin\h3chat-win.exe .\invite.txt bob voice .\greeting.wav
.\bin\h3chat-win.exe .\invite.txt alice get 2 .\downloaded.png
```

`list`의 `download: /file/2`처럼 표시된 번호를 `get`에 넣습니다. Windows 클라이언트는 HTTP/3만 사용하고, 서버 인증서가 초대 파일과 일치하는지 확인한 뒤 메시지·파일 본문을 보냅니다.

## WSL/Linux 클라이언트

WSL용 ZIP을 풀고 서버의 `invite.txt`를 `h3chat-wsl` 폴더에 넣습니다.

```sh
cd h3chat-wsl
./h3chat.sh join invite.txt alice send '안녕하세요'
./h3chat.sh join invite.txt bob list
./h3chat.sh join invite.txt alice photo picture.png
./h3chat.sh join invite.txt bob voice greeting.wav
./h3chat.sh join invite.txt alice get 2 downloaded.png
```

사용자 이름은 영문·숫자·밑줄 1~20자입니다. 텍스트는 최대 1KiB, JPG/PNG 사진과 OGG/WAV 녹음 파일은 최대 128KiB입니다. `get`은 기존 파일을 덮어쓰지 않습니다. 새 메시지는 `list`를 다시 실행해 확인합니다. 서버를 다시 시작하면 최근 100개 항목의 메모리 기록이 사라집니다. 음성은 녹음 파일 전송이며 실시간 통화는 아닙니다.

## 연결 문제 확인

| 증상 | 확인할 것 |
| --- | --- |
| `tailscale ping` 실패 | 두 PC의 Tailscale 로그인, 같은 tailnet, MagicDNS 이름 |
| Ping은 성공하지만 연결 실패 | 서버 실행 여부, UDP 4433 방화벽, WSL `mirrored` 모드. Ping 성공만으로 앱 포트가 열린 것은 아닙니다. |
| `Server certificate differs from invite` | 서버에서 새 `invite.txt`를 다시 받아 이전 파일을 교체 |
| Windows HTTP/3 오류 | Windows 11인지, UDP 4433 통신이 가능한지 확인. HTTP/1.1로 자동 전환하지 않습니다. |
| Linux 실행 파일이 실행되지 않음 | 제공 바이너리는 Ubuntu 22.04 x86-64 기준입니다. 다른 배포판에서는 아래 소스 빌드를 사용하세요. |

Tailscale 없이 WSL/Linux 한 PC에서 기능을 확인하려면 두 터미널을 열어 첫 터미널에서 `./h3chat.sh server localhost localhost`, 둘째 터미널에서 `./h3chat.sh join invite.txt alice send hello`를 실행하세요. WSL NAT에서 Windows `.exe`의 localhost UDP 접속은 이 환경에서 실패했으므로 Windows 확인에는 접근 가능한 서버 IP가 필요합니다.

## 소스 빌드와 과제 제출

소스는 이 저장소의 **Code → Download ZIP** 또는 `git clone`으로 받습니다. Linux/WSL 빌드에는 C 컴파일러, `make`, Git, Rust/Cargo 1.88+, CMake, OpenSSL, `libev-dev`, `uthash-dev`가 필요합니다. 첫 `make`는 고정된 quiche 버전과 Rust 의존성을 내려받아 빌드합니다.

```sh
sudo apt install build-essential git cmake openssl libev-dev uthash-dev
make
make cert
./tests/smoke.sh
./tests/launcher-smoke.sh
```

Windows 클라이언트를 직접 빌드하려면 Visual Studio 2022 C++ 도구의 **Developer Command Prompt**에서 `build-windows.cmd`를 실행합니다. 결과물은 `bin\h3chat-win.exe`입니다. Linux C 서버·클라이언트는 `socket()`/`recvfrom()`/`sendto()`를 사용하고 quiche가 QUIC·TLS·HTTP/3를 처리합니다. Windows 클라이언트는 OS의 WinHTTP를 사용합니다.

과제 제출은 소스 코드, Makefile, README를 담은 ZIP으로 하세요. **팀원 이름·학번·실제 담당 작업**을 아래 표와 `src/`의 `Team: TODO` 주석에 채워야 합니다. 현재는 사용자 정보가 없어 자리표시자입니다. 컴파일된 바이너리, `cert.key`, `invite.txt`는 소스 제출물에 포함하지 마세요.

| 이름 | 학번 | 실제 담당 작업 |
| --- | --- | --- |
| TODO | TODO | UDP/QUIC 서버 통합 |
| TODO | TODO | HTTP/3 요청 처리와 채팅 기록 |
| TODO | TODO | 파일 전송, 클라이언트, 시연 |

## 프로토콜과 범위

[HTTP/3 RFC 9114](https://www.rfc-editor.org/rfc/rfc9114.html)와 [QUIC RFC 9000](https://www.rfc-editor.org/rfc/rfc9000.html)을 사용합니다.

| 요청 | 기능 |
| --- | --- |
| `POST /message` | 텍스트 전송 (`x-user` 헤더) |
| `POST /photo` | JPEG/PNG 전송 |
| `POST /voice` | OGG/WAV 전송 |
| `GET /events` | 메시지·파일 목록 |
| `GET /file/<id>` | 원본 파일 다운로드 |

로컬 Linux 테스트 두 개와 Windows 네이티브 클라이언트의 채팅·사진·음성·128KiB 파일 왕복 및 잘못된 인증서 거부를 확인했습니다. 실제 다른 PC 사이의 Tailscale/WSL mirrored 경로는 확인하지 못했습니다.

이 코드는 **사설 tailnet의 수업 시연용**입니다. 사용자 인증이 없어 `x-user`는 표시 이름일 뿐이고, quiche 예제에서 가져온 stateless retry 토큰은 예측 가능합니다. 공개 인터넷에 서버를 노출하지 마세요. C 네트워크 코드는 [Cloudflare quiche 예제](https://github.com/cloudflare/quiche/tree/499e8a28828880b43b9c1b4d4a8f9a85c5a98e39/quiche/examples)를 참고했으며 원본 라이선스 고지가 소스에 남아 있습니다.
