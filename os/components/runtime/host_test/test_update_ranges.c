/* Exercise the real range writer without starting a device task or network. */
#include <assert.h>
#include "../mos_update.c"

static int calls, live;
static size_t fail_size;

void* mos_rt_alloc(size_t bytes) {
    if (bytes == fail_size) return NULL;
    void* ptr = malloc(bytes);
    if (ptr) ++live;
    return ptr;
}

void mos_rt_free(void* ptr) {
    if (ptr) --live;
    free(ptr);
}

void mos_rt_log(int level, const char* fmt, ...) {
    (void)level;
    (void)fmt;
}

int32_t mos_http_execute(const char* method, const char* url, const char* headers,
                         const uint8_t* body, uint32_t len, uint32_t timeout,
                         int32_t* status, void (*chunk)(void*, const uint8_t*, uint32_t),
                         void* ctx) {
    assert(!strcmp(method, "GET") && !strcmp(url, "http://pc/mos/fonts/OFL.txt"));
    assert(!strcmp(headers, "Range: bytes=0-2\r\n"));
    assert(!body && !len && timeout);
    *status = 206;
    if (++calls == 1) {
        chunk(ctx, (const uint8_t*)"x", 1);
        return -1;
    }
    chunk(ctx, (const uint8_t*)"abc", 3);
    return MOS_OK;
}

int main(int argc, char** argv) {
    assert(argc == 2 && chdir(argv[1]) == 0);
    const char* hash = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    FILE* f = fopen("OFL.txt", "wb");
    assert(f && fputs("old", f) >= 0 && !fclose(f));
    const size_t failures[] = {sizeof(range_work_t), 4096, 0, 0};
    for (int i = 0; i < 4; ++i) {
        fail_size = failures[i];
        calls = 0;
        bool ok = download_ranges("pc", ".", "fonts", "OFL.txt", 3, i == 2 ? "bad" : hash);
        assert(ok == (i == 3) && !live && calls == (i ? 2 : 0));
        assert(access(".OFL.txt.part", F_OK) && access(".OFL.txt.old", F_OK));
        f = fopen("OFL.txt", "rb");
        char buf[4] = {0};
        assert(f && fread(buf, 1, sizeof(buf), f) == 3 && !fclose(f));
        assert(!strcmp(buf, ok ? "abc" : "old"));
    }
    puts("update_ranges: PASS (allocation failures, retry, hash, replacement)");
}
