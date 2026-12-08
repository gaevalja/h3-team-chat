# 빠른 실행

설치 조건, WSL mirrored 설정, 문제 해결, 소스 빌드는 [README.md](README.md)에 있습니다. 실행 파일은 [최신 Release](https://github.com/nighthawk-761/h3-team-chat/releases/latest)의 Windows용·WSL용 ZIP에서 각각 받습니다.

1. 모든 PC에서 Tailscale에 로그인하고 같은 tailnet인지 확인합니다.
2. Linux/WSL 서버에서 WSL용 ZIP을 풀고 `./h3chat.sh server <서버-MagicDNS-이름> <바인딩-주소>`를 실행합니다. WSL 서버는 먼저 mirrored 모드를 설정해야 합니다.
3. 서버가 만든 `invite.txt`를 클라이언트에게 전달합니다. `cert.key`는 서버에만 둡니다.
4. Windows 클라이언트는 Windows용 ZIP을 풀고 `invite.txt`를 같은 폴더에 놓은 뒤 PowerShell에서 `.\bin\h3chat-win.exe .\invite.txt alice list`를 실행합니다.
5. WSL/Linux 클라이언트는 WSL용 ZIP을 풀고 `./h3chat.sh join invite.txt alice list`를 실행합니다.

채팅은 `send "안녕하세요"`, 사진은 `photo picture.png`, 녹음 파일은 `voice greeting.wav`, 다운로드는 `get 2 downloaded.png`입니다. 서버가 Linux/WSL에서 실행 중이어야 합니다.
