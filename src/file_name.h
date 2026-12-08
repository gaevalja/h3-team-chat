#ifndef H3_FILE_NAME_H
#define H3_FILE_NAME_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define H3_FILE_NAME_MAX 255
#define H3_FILE_NAME_HEX_MAX (H3_FILE_NAME_MAX * 2)

// 업로드 파일의 basename만 전달한다. 최대 255바이트까지 허용하고 경로 구분자,
// 제어 문자, '.'·'..'를 거부해 다운로드 경로가 서버 입력으로 바뀌지 않게 한다.
static inline bool h3_file_name_valid(const char *name, size_t len) {
    if (len == 0 || len > H3_FILE_NAME_MAX ||
        (len == 1 && name[0] == '.') ||
        (len == 2 && name[0] == '.' && name[1] == '.')) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char) name[i];
        if (c < 32 || c == 127 || c == '/' || c == '\\') return false;
    }
    return true;
}

static inline bool h3_file_name_encode(const char *name,
                                       char out[H3_FILE_NAME_HEX_MAX + 1]) {
    // 임의의 UTF-8 바이트를 HTTP 헤더에서 안전한 ASCII 16진수로 표현한다.
    // 서버는 이 문자열을 ID.name 파일에 저장해 재시작 후에도 이름을 돌려준다.
    static const char hex[] = "0123456789abcdef";
    size_t len = strlen(name);
    if (!h3_file_name_valid(name, len)) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char) name[i];
        out[2 * i] = hex[c >> 4];
        out[2 * i + 1] = hex[c & 15];
    }
    out[2 * len] = '\0';
    return true;
}

static inline int h3_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static inline bool h3_file_name_decode(const char *hex, size_t len,
                                       char out[H3_FILE_NAME_MAX + 1]) {
    // 잘못된 인코딩은 실패로 돌리고 out을 빈 문자열로 남겨 경로에 쓰이지 않게 한다.
    out[0] = '\0';
    if (len == 0 || len > H3_FILE_NAME_HEX_MAX || len % 2 != 0) return false;
    for (size_t i = 0; i < len / 2; i++) {
        int high = h3_hex_digit(hex[2 * i]);
        int low = h3_hex_digit(hex[2 * i + 1]);
        if (high < 0 || low < 0) { out[0] = '\0'; return false; }
        out[i] = (char) (high * 16 + low);
    }
    out[len / 2] = '\0';
    if (!h3_file_name_valid(out, len / 2)) { out[0] = '\0'; return false; }
    return true;
}

#endif
