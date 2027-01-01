/* Host tests for the starter completion decisions. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "starter_complete.h"

static int s_failures;

#define CHECK(cond, ...)                                                        \
    do {                                                                        \
        if (!(cond)) {                                                          \
            ++s_failures;                                                       \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                \
            fprintf(stderr, __VA_ARGS__);                                       \
            fputc('\n', stderr);                                                \
        }                                                                       \
    } while (0)

static bool write_bytes(const char* path, const void* data, size_t size) {
    FILE* f = fopen(path, "wb");
    if (f == NULL) {
        return false;
    }
    const size_t wrote = fwrite(data, 1, size, f);
    fclose(f);
    return wrote == size;
}

static void test_marker(const char* work) {
    char marker[512];
    snprintf(marker, sizeof(marker), "%s/.starter-done", work);
    remove(marker);
    CHECK(starter_marker_state(marker, 0xdeadbeefu) == STARTER_MARKER_ABSENT,
          "missing marker not absent");
    CHECK(write_bytes(marker, "deadbeef\n", 9), "write matching marker");
    CHECK(starter_marker_state(marker, 0xdeadbeefu) == STARTER_MARKER_MATCHES,
          "matching marker not seen");
    CHECK(write_bytes(marker, "12345678\n", 9), "write other marker");
    CHECK(starter_marker_state(marker, 0xdeadbeefu) == STARTER_MARKER_DIFFERS,
          "different marker not seen");
    CHECK(write_bytes(marker, "", 0), "write empty marker");
    CHECK(starter_marker_state(marker, 0xdeadbeefu) == STARTER_MARKER_DIFFERS,
          "empty marker treated as absent");
    remove(marker);
}

static void test_installed(const char* work) {
    char package[512];
    char installed[540];
    snprintf(package, sizeof(package), "%s/timer.mospkg", work);
    snprintf(installed, sizeof(installed), "%s.installed", package);
    const uint8_t data[] = {1, 2, 3, 4};

    remove(installed);
    CHECK(!starter_installed_matches(package, data, sizeof(data)),
          "missing installed file matched");
    CHECK(starter_package_needs_install(true, package, data, sizeof(data)),
          "missing package was skipped");

    CHECK(write_bytes(installed, data, sizeof(data)), "write installed package");
    CHECK(starter_installed_matches(package, data, sizeof(data)),
          "matching installed file not seen");
    CHECK(!starter_package_needs_install(true, package, data, sizeof(data)),
          "successful package would be reinstalled");
    CHECK(starter_package_needs_install(false, package, data, sizeof(data)),
          "pack update did not rewrite a package");

    CHECK(write_bytes(installed, data, 3), "write short installed package");
    CHECK(!starter_installed_matches(package, data, sizeof(data)),
          "short installed file matched");
    CHECK(starter_package_needs_install(true, package, data, sizeof(data)),
          "short installed package was skipped");

    const uint8_t longer[] = {1, 2, 3, 4, 5};
    CHECK(write_bytes(installed, longer, sizeof(longer)), "write longer installed package");
    CHECK(!starter_installed_matches(package, data, sizeof(data)),
          "longer installed file matched");
    remove(installed);
}

static void test_completion(void) {
    CHECK(starter_can_record_fingerprint(true, true), "complete pack rejected");
    CHECK(!starter_can_record_fingerprint(false, true), "short write recorded");
    CHECK(!starter_can_record_fingerprint(true, false), "failed install recorded");
    CHECK(!starter_can_record_fingerprint(false, false), "incomplete pack recorded");
}

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <work-dir>\n", argv[0]);
        return 2;
    }
    test_marker(argv[1]);
    test_installed(argv[1]);
    test_completion();
    if (s_failures != 0) {
        fprintf(stderr, "%d starter completion test(s) failed\n", s_failures);
        return 1;
    }
    printf("all starter completion host tests passed\n");
    return 0;
}
