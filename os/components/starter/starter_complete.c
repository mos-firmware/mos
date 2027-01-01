/* Completion bookkeeping for the embedded starter pack. */
#include "starter_complete.h"

#include <stdio.h>
#include <string.h>

#define INSTALLED_PATH_MAX 512

starter_marker_state_t starter_marker_state(const char* marker_path, uint32_t fingerprint) {
    FILE* f = fopen(marker_path, "r");
    if (f == NULL) {
        return STARTER_MARKER_ABSENT;
    }
    char line[32] = {0};
    const char* got = fgets(line, sizeof(line), f);
    fclose(f);
    if (got == NULL) {
        return STARTER_MARKER_DIFFERS;
    }
    char expect[16];
    snprintf(expect, sizeof(expect), "%08x", (unsigned)fingerprint);
    return strncmp(line, expect, 8) == 0 ? STARTER_MARKER_MATCHES : STARTER_MARKER_DIFFERS;
}

bool starter_installed_matches(const char* mospkg_path, const uint8_t* data, size_t size) {
    char installed[INSTALLED_PATH_MAX];
    if (snprintf(installed, sizeof(installed), "%s.installed", mospkg_path) >=
        (int)sizeof(installed)) {
        return false;
    }
    FILE* f = fopen(installed, "rb");
    if (f == NULL) {
        return false;
    }
    bool matches = true;
    uint8_t buffer[512];
    size_t offset = 0;
    while (offset < size) {
        size_t want = size - offset;
        if (want > sizeof(buffer)) {
            want = sizeof(buffer);
        }
        const size_t got = fread(buffer, 1, want, f);
        if (got != want || memcmp(buffer, data + offset, got) != 0) {
            matches = false;
            break;
        }
        offset += got;
    }
    if (matches) {
        uint8_t extra = 0;
        if (fread(&extra, 1, 1, f) != 0) {
            matches = false;
        }
    }
    fclose(f);
    return matches;
}

bool starter_package_needs_install(bool retry_unrecorded, const char* mospkg_path,
                                   const uint8_t* data, size_t size) {
    return !(retry_unrecorded && starter_installed_matches(mospkg_path, data, size));
}

bool starter_can_record_fingerprint(bool all_packages_written, bool all_packages_installed) {
    return all_packages_written && all_packages_installed;
}
