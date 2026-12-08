# 빠른 실행

설치 조건, WSL NAT 중계, 문제 해결, 소스 빌드는 [README.md](README.md)에 있습니다. 서버와 클라이언트 실행 파일은 [최신 Release](https://github.com/nighthawk-761/h3-team-chat/releases/latest)의 Linux/WSL용 `tar.gz`에서 받습니다.

1. 모든 PC에서 Tailscale에 로그인하고 같은 tailnet인지 확인합니다.
2. Linux/WSL 서버에서 WSL용 `tar.gz`를 풀고 `./h3chat.sh server`를 실행합니다. Tailscale 이름·주소와 WSL UDP 중계가 자동 설정됩니다.
3. 서버가 만든 `invite.txt`를 클라이언트에게 전달합니다. `cert.key`는 서버에만 둡니다.
4. 다른 WSL/Linux PC도 같은 `tar.gz`를 풀고 받은 `invite.txt`를 `h3chat-wsl` 폴더에 놓습니다.
5. 그 폴더에서 `./h3chat.sh chat invite.txt alice`를 실행합니다.

채팅창에서 `/file /경로/영상.mp4`로 업로드하고 `/get 파일ID`로 원래 이름으로 다운로드합니다. 서버가 Linux/WSL에서 실행 중이어야 합니다.
