// Team: TODO - 제출 전 팀원 이름·학번·실제 담당 작업을 기입하세요.
// Windows 클라이언트: WinHTTP에서 HTTP/3만 허용하고 초대 파일로 서버 인증서를 고정한다.

#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

struct InternetHandle {
    HINTERNET h = nullptr;
    ~InternetHandle() { if (h) WinHttpCloseHandle(h); }
};

static std::string utf8(const wchar_t* text) {
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1,
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string result(static_cast<size_t>(n), '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1,
                             result.data(), n, nullptr, nullptr)) return {};
    result.pop_back();
    return result;
}

static bool read_invite(const wchar_t* path, std::wstring& host,
                        std::vector<BYTE>& expected_cert) {
    // 첫 줄은 서버 이름, 나머지는 PEM 인증서다. 비교하기 쉽도록 DER로 변환한다.
    std::ifstream file(std::filesystem::path(path), std::ios::binary);
    if (!file) return false;
    std::string invite((std::istreambuf_iterator<char>(file)), {});
    size_t line_end = invite.find('\n');
    if (line_end == std::string::npos) return false;
    std::string name = invite.substr(0, line_end);
    if (!name.empty() && name.back() == '\r') name.pop_back();
    if (name.empty() || name.size() > 253 ||
        !std::all_of(name.begin(), name.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '-' || c == '.';
        })) return false;
    host.assign(name.begin(), name.end());
    const char* pem = invite.c_str() + line_end + 1;
    DWORD pem_len = static_cast<DWORD>(invite.size() - line_end - 1);
    DWORD der_len = 0;
    if (!CryptStringToBinaryA(pem, pem_len, CRYPT_STRING_BASE64HEADER,
                              nullptr, &der_len, nullptr, nullptr) || der_len == 0) return false;
    expected_cert.resize(der_len);
    return CryptStringToBinaryA(pem, pem_len, CRYPT_STRING_BASE64HEADER,
                                 expected_cert.data(), &der_len, nullptr, nullptr) != 0;
}

static bool read_media(const wchar_t* path, std::vector<BYTE>& body) {
    std::ifstream file(std::filesystem::path(path), std::ios::binary | std::ios::ate);
    if (!file) return false;
    std::streamsize length = file.tellg();
    if (length <= 0 || length > 128 * 1024) return false;
    body.resize(static_cast<size_t>(length));
    file.seekg(0);
    return static_cast<bool>(file.read(reinterpret_cast<char*>(body.data()), length));
}

static bool save_new_file(const wchar_t* path, const std::vector<BYTE>& body) {
    // CREATE_NEW로 기존 다운로드 파일의 덮어쓰기를 막는다.
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(file, body.data(), static_cast<DWORD>(body.size()),
                        &written, nullptr) && written == body.size();
    CloseHandle(file);
    if (!ok) DeleteFileW(path);
    return ok;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) {
        std::cerr << "usage: h3chat-win.exe <invite.txt> <user> "
                     "list | send <text> | photo <jpg/png> | voice <ogg/wav> | get <id> <output>\n";
        return 2;
    }
    SetConsoleOutputCP(CP_UTF8);
    std::wstring host;
    std::vector<BYTE> expected_cert;
    if (!read_invite(argv[1], host, expected_cert)) {
        std::cerr << "Invalid invite file.\n";
        return 1;
    }
    std::string user = utf8(argv[2]);
    if (user.empty() || user.size() > 20 ||
        !std::all_of(user.begin(), user.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '_';
        })) {
        std::cerr << "User must be 1-20 ASCII letters, digits, or underscores.\n";
        return 2;
    }

    // list/send/photo/voice/get 명령을 서버의 HTTP 경로에 대응시킨다.
    std::wstring method = L"GET", path = L"/events";
    std::wstring type = L"text/plain";
    std::vector<BYTE> body;
    const wchar_t* output = nullptr;
    std::wstring command = argv[3];
    if (command == L"list" && argc == 4) {
    } else if (command == L"send" && argc == 5) {
        method = L"POST";
        path = L"/message";
        std::string message = utf8(argv[4]);
        body.assign(message.begin(), message.end());
        if (body.empty() || body.size() > 1024) {
            std::cerr << "Message must be 1-1024 bytes.\n";
            return 2;
        }
    } else if ((command == L"photo" || command == L"voice") && argc == 5) {
        method = L"POST";
        path = command == L"photo" ? L"/photo" : L"/voice";
        std::wstring ext = std::filesystem::path(argv[4]).extension().wstring();
        if (command == L"photo" && ext == L".jpg") type = L"image/jpeg";
        else if (command == L"photo" && ext == L".png") type = L"image/png";
        else if (command == L"voice" && ext == L".ogg") type = L"audio/ogg";
        else if (command == L"voice" && ext == L".wav") type = L"audio/wav";
        else { std::cerr << "Unsupported media extension.\n"; return 2; }
        if (!read_media(argv[4], body)) {
            std::cerr << "Cannot read file, or file exceeds 128 KiB.\n";
            return 1;
        }
    } else if (command == L"get" && argc == 6) {
        std::wstring id = argv[4];
        if (id.empty() || !std::all_of(id.begin(), id.end(), [](wchar_t c) {
            return c >= L'0' && c <= L'9';
        })) { std::cerr << "Invalid file ID.\n"; return 2; }
        path = L"/file/" + id;
        output = argv[5];
    } else {
        std::cerr << "Invalid command.\n";
        return 2;
    }

    InternetHandle session{WinHttpOpen(L"h3-team-chat/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    InternetHandle connect{session.h ? WinHttpConnect(session.h, host.c_str(), 4433, 0) : nullptr};
    InternetHandle request{connect.h ? WinHttpOpenRequest(connect.h, method.c_str(), path.c_str(),
                                         nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr};
    if (!request.h) { std::cerr << "WinHTTP open error: " << GetLastError() << '\n'; return 1; }
    WinHttpSetTimeouts(request.h, 5000, 5000, 10000, 10000);
    DWORD protocol = WINHTTP_PROTOCOL_FLAG_HTTP3;
    BOOL required = TRUE;
    DWORD security = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID;
    DWORD no_redirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    // HTTP/1.1로 내려가지 않게 하고, 자체 서명 인증서는 아래에서 초대 파일과 직접 비교한다.
    if (!WinHttpSetOption(request.h, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &protocol, sizeof(protocol)) ||
        !WinHttpSetOption(request.h, WINHTTP_OPTION_HTTP_PROTOCOL_REQUIRED, &required, sizeof(required)) ||
        !WinHttpSetOption(request.h, WINHTTP_OPTION_SECURITY_FLAGS, &security, sizeof(security)) ||
        !WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &no_redirect, sizeof(no_redirect))) {
        std::cerr << "WinHTTP HTTP/3 setup error: " << GetLastError() << '\n';
        return 1;
    }
    std::wstring headers = L"x-user: ";
    headers.append(user.begin(), user.end());
    headers += L"\r\ncontent-type: " + type;
    if (!WinHttpSendRequest(request.h, headers.c_str(), static_cast<DWORD>(headers.size()),
                            WINHTTP_NO_REQUEST_DATA, 0, static_cast<DWORD>(body.size()), 0)) {
        std::cerr << "HTTP/3 connection error: " << GetLastError() << '\n';
        return 1;
    }
    PCCERT_CONTEXT server_cert = nullptr;
    // 본문 전송 전에 실제 서버 인증서와 초대 파일의 DER 바이트를 비교한다.
    DWORD cert_size = sizeof(server_cert);
    if (!WinHttpQueryOption(request.h, WINHTTP_OPTION_SERVER_CERT_CONTEXT,
                            &server_cert, &cert_size)) {
        std::cerr << "Cannot inspect server certificate.\n";
        return 1;
    }
    bool pinned = server_cert->cbCertEncoded == expected_cert.size() &&
                  std::equal(expected_cert.begin(), expected_cert.end(), server_cert->pbCertEncoded);
    CertFreeCertificateContext(server_cert);
    if (!pinned) {
        std::cerr << "Server certificate differs from invite.\n";
        return 1;
    }
    if (!body.empty()) {
        // 인증서가 일치한 경우에만 메시지·사진·음성 본문을 업로드한다.
        DWORD written = 0;
        if (!WinHttpWriteData(request.h, body.data(), static_cast<DWORD>(body.size()), &written) ||
            written != body.size()) {
            std::cerr << "HTTP/3 upload error: " << GetLastError() << '\n';
            return 1;
        }
    }
    if (!WinHttpReceiveResponse(request.h, nullptr)) {
        std::cerr << "HTTP/3 response error: " << GetLastError() << '\n';
        return 1;
    }
    DWORD used = 0, length = sizeof(used);
    // 서버 응답도 HTTP/3였는지 확인한다.
    if (!WinHttpQueryOption(request.h, WINHTTP_OPTION_HTTP_PROTOCOL_USED, &used, &length) ||
        used != WINHTTP_PROTOCOL_FLAG_HTTP3) {
        std::cerr << "Server did not use HTTP/3.\n";
        return 1;
    }
    DWORD status = 0;
    length = sizeof(status);
    if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &length,
                             WINHTTP_NO_HEADER_INDEX)) return 1;
    DWORD expected_length = 0;
    length = sizeof(expected_length);
    if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &expected_length, &length,
                             WINHTTP_NO_HEADER_INDEX) || expected_length > 128 * 1024) return 1;
    std::vector<BYTE> response;
    // Content-Length만큼만 읽어 중간에 끊긴 다운로드를 성공으로 처리하지 않는다.
    while (response.size() < expected_length) {
        BYTE chunk[4096];
        DWORD received = 0;
        if (!WinHttpReadData(request.h, chunk,
                             static_cast<DWORD>(std::min<size_t>(sizeof(chunk), expected_length - response.size())),
                             &received) || received == 0) {
            std::cerr << "Incomplete HTTP/3 response.\n";
            return 1;
        }
        response.insert(response.end(), chunk, chunk + received);
    }
    if (status < 200 || status >= 300) {
        std::cerr.write(reinterpret_cast<const char*>(response.data()), response.size());
        return 1;
    }
    if (output) {
        if (!save_new_file(output, response)) {
            std::cerr << "Cannot create output file (existing files are preserved).\n";
            return 1;
        }
    } else {
        std::cout.write(reinterpret_cast<const char*>(response.data()), response.size());
    }
    return 0;
}
