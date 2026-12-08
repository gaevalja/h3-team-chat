// 팀원: 김원준 (22011679) - server.c 소켓 프로그래밍 담당
// 팀원: 김성주 (22011743) - client.c 소켓 프로그래밍 담당
// WSL NAT 서버를 위해 Windows Tailscale IPv4의 UDP 패킷을 WSL로 전달한다.
// 채팅 클라이언트가 아니며 Windows Tailscale IP를 유지하는 데 필요한 중계다.

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdio>
#include <cstring>

// shortcut: 수업 시연에 맞춰 IPv4와 32명까지만 지원한다; 필요하면 IPv6와 연결 표를 확장한다.
#define MAX_PEERS 32

struct Peer {
    // 외부 클라이언트마다 WSL행 UDP 소켓을 하나씩 둬 응답 목적지를 구분한다.
    SOCKET socket = INVALID_SOCKET;
    sockaddr_in client{};
    ULONGLONG last_seen = 0;
};

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: h3chat-relay-win.exe <tailscale-ipv4> <wsl-ipv4>\n");
        return 2;
    }
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;

    sockaddr_in listen_addr{}, wsl_addr{};
    listen_addr.sin_family = wsl_addr.sin_family = AF_INET;
    listen_addr.sin_port = wsl_addr.sin_port = htons(4433);
    if (InetPtonA(AF_INET, argv[1], &listen_addr.sin_addr) != 1 ||
        InetPtonA(AF_INET, argv[2], &wsl_addr.sin_addr) != 1) {
        std::fprintf(stderr, "Both addresses must be IPv4.\n");
        WSACleanup();
        return 2;
    }

    SOCKET listener = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    // 모든 인터페이스가 아닌 Windows Tailscale 주소의 UDP 4433에만 바인딩한다.
    if (listener == INVALID_SOCKET ||
        bind(listener, reinterpret_cast<sockaddr*>(&listen_addr), sizeof(listen_addr)) != 0) {
        std::fprintf(stderr, "Cannot bind Tailscale UDP 4433: %d\n", WSAGetLastError());
        if (listener != INVALID_SOCKET) closesocket(listener);
        WSACleanup();
        return 1;
    }
    std::fprintf(stderr, "H3 relay: %s:4433 -> %s:4433\n", argv[1], argv[2]);

    Peer peers[MAX_PEERS];
    char packet[2048];
    int result = 0;
    for (;;) {
        // 외부 수신 소켓과 각 클라이언트의 WSL행 소켓을 함께 감시한다.
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(listener, &reads);
        for (const Peer& peer : peers) {
            if (peer.socket != INVALID_SOCKET) FD_SET(peer.socket, &reads);
        }
        timeval timeout{1, 0};
        int ready = select(0, &reads, nullptr, nullptr, &timeout);
        if (ready == SOCKET_ERROR) {
            std::fprintf(stderr, "UDP relay select error: %d\n", WSAGetLastError());
            result = 1;
            break;
        }

        if (FD_ISSET(listener, &reads)) {
            // 클라이언트 주소·포트를 기준으로 대응하는 WSL행 소켓을 재사용한다.
            sockaddr_in from{};
            int from_len = sizeof(from);
            int n = recvfrom(listener, packet, sizeof(packet), 0,
                             reinterpret_cast<sockaddr*>(&from), &from_len);
            if (n > 0) {
                Peer* target = nullptr;
                for (Peer& peer : peers) {
                    if (peer.socket != INVALID_SOCKET &&
                        peer.client.sin_addr.s_addr == from.sin_addr.s_addr &&
                        peer.client.sin_port == from.sin_port) {
                        target = &peer;
                        break;
                    }
                }
                if (target == nullptr) {
                    for (Peer& peer : peers) {
                        if (peer.socket == INVALID_SOCKET) {
                            peer.socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                            if (peer.socket == INVALID_SOCKET ||
                                connect(peer.socket, reinterpret_cast<sockaddr*>(&wsl_addr),
                                        sizeof(wsl_addr)) != 0) {
                                if (peer.socket != INVALID_SOCKET) closesocket(peer.socket);
                                peer.socket = INVALID_SOCKET;
                                break;
                            }
                            peer.client = from;
                            target = &peer;
                            break;
                        }
                    }
                }
                if (target != nullptr) {
                    target->last_seen = GetTickCount64();
                    if (send(target->socket, packet, n, 0) != n) {
                        std::fprintf(stderr, "UDP relay send error: %d\n", WSAGetLastError());
                    }
                }
            }
        }
        for (Peer& peer : peers) {
            // WSL 서버의 응답을 원래 Tailscale 클라이언트에게 돌려준다.
            if (peer.socket != INVALID_SOCKET && FD_ISSET(peer.socket, &reads)) {
                int n = recv(peer.socket, packet, sizeof(packet), 0);
                if (n > 0) {
                    peer.last_seen = GetTickCount64();
                    if (sendto(listener, packet, n, 0,
                               reinterpret_cast<sockaddr*>(&peer.client), sizeof(peer.client)) != n) {
                        std::fprintf(stderr, "UDP relay reply error: %d\n", WSAGetLastError());
                    }
                } else if (n == SOCKET_ERROR) {
                    closesocket(peer.socket);
                    peer.socket = INVALID_SOCKET;
                }
            }
            if (peer.socket != INVALID_SOCKET && GetTickCount64() - peer.last_seen > 60000) {
                // 오래 사용하지 않은 매핑은 닫아 소켓 수를 제한한다.
                closesocket(peer.socket);
                peer.socket = INVALID_SOCKET;
            }
        }
    }
    for (Peer& peer : peers) {
        if (peer.socket != INVALID_SOCKET) closesocket(peer.socket);
    }
    closesocket(listener);
    WSACleanup();
    return result;
}
