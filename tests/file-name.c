#include <assert.h>
#include <string.h>

#include "file_name.h"

int main(void) {
    char hex[H3_FILE_NAME_HEX_MAX + 1];
    char name[H3_FILE_NAME_MAX + 1];
    assert(h3_file_name_encode("영상 clip.mp4", hex));
    assert(h3_file_name_decode(hex, strlen(hex), name));
    assert(strcmp(name, "영상 clip.mp4") == 0);
    assert(h3_file_name_encode("hi", hex));
    assert(h3_file_name_decode(hex, strlen(hex), name));
    assert(strcmp(name, "hi") == 0);
    assert(!h3_file_name_decode("2e2e", 4, name));
    assert(name[0] == '\0');
    assert(!h3_file_name_decode("2f", 2, name));
    assert(!h3_file_name_decode("5c", 2, name));
    assert(!h3_file_name_decode("0a", 2, name));
    assert(!h3_file_name_decode("00", 2, name));
    return 0;
}
