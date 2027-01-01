#pragma once
/* Completion bookkeeping for the embedded starter pack.  These are plain file
 * checks so the install/retry decisions can be tested on the host. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    STARTER_MARKER_ABSENT = 0, /* no marker file to compare */
    STARTER_MARKER_MATCHES,    /* the marker carries this pack fingerprint */
    STARTER_MARKER_DIFFERS,    /* marker exists but is corrupt or another pack */
} starter_marker_state_t;

/* Read marker_path and compare it with the pack fingerprint. */
starter_marker_state_t starter_marker_state(const char* marker_path, uint32_t fingerprint);

/* True when mospkg_path has a companion ".installed" file with exactly data. */
bool starter_installed_matches(const char* mospkg_path, const uint8_t* data, size_t size);

/* Decide whether a bundle entry must be written for this attempt.  On a retry
 * with no marker, an ".installed" copy that already matches the bundled bytes
 * is left alone so successful packages are not reinstalled. */
bool starter_package_needs_install(bool retry_unrecorded, const char* mospkg_path,
                                   const uint8_t* data, size_t size);

/* Only a pack whose entries were all written and whose written packages all
 * installed may record its fingerprint. */
bool starter_can_record_fingerprint(bool all_packages_written, bool all_packages_installed);
