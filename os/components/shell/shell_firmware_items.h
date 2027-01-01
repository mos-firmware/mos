/*
 * Mos shell: resident firmware roles and the dock pin list.
 *
 * Kept out of shell_home.c / shell_settings.c so those files only call into it.
 *
 * Roles: the peer layout has one firmware (the reader). The reader+writer
 * layout (mos_firmware_roles() == 2) has two resident firmwares. Everything
 * here treats "not 2" as the legacy single-reader behaviour.
 *
 * Home shows firmware cards in their own band above the app grid
 * (shell_home.c); they are never grid tiles or dock items. Card ids are
 * "fw:<firmware id>" (for example "fw:crosspoint").
 *
 * Dock: the setting "home.pinned" holds comma-separated app item ids in dock
 * order. A "fw:" id saved by an older build matches nothing and is skipped.
 * The pure selection functions take the Home item ids as an array so the host
 * preview can test them without a layout.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "mos_firmware.h"

#define MOS_DOCK_MAX 4
#define MOS_DOCK_KEY "home.pinned"
#define MOS_FW_CARD_PREFIX "fw:"

/* Number of firmware roles Home and Settings expose: 1 (legacy / peer layout,
 * also when the table is unsupported) or 2 (reader + writer). */
int mos_fwi_role_count(void);
bool mos_fwi_dual(void);
/* Role status. With one role this is mos_firmware_status(). */
void mos_fwi_status(int role, mos_firmware_status_t* st);
/* "Reader" / "Writer". */
const char* mos_fwi_role_name(int role);
/* What a resident image is, for its Home card: the slot's role in the
 * reader+writer layout; in the single-slot layout the known ids decide
 * ("Writer" for MicroSlate, XType, Draftling; "Reader" for CrossPoint,
 * CrossInk) and anything else is just "Firmware". */
const char* mos_fwi_kind(int role, const char* firmware_id);
/* Home card id ("fw:<id>"); empty when the status has no firmware id. */
void mos_fwi_card_id(const mos_firmware_status_t* st, char* out, size_t cap);
/* A card exists only for an enabled, installed image with no pending reinstall. */
bool mos_fwi_card_ready(const mos_firmware_status_t* st);

/* Dock choice. ids[0..count) are the Home items in grid order. Writes up to
 * MOS_DOCK_MAX item indices to out (no duplicates) and returns how many:
 * the "home.pinned" ids that exist, in saved order, else the first
 * MOS_DOCK_MAX items. */
int mos_dock_select(const char* const* ids, int count, int out[MOS_DOCK_MAX]);
/* True when the item with this id is in the dock right now. */
bool mos_dock_is_pinned(const char* const* ids, int count, const char* id);
/* Pin or unpin and persist. The effective dock (including the default) is
 * written out first, so changing one item never reshuffles the others.
 * Pinning into a full dock is refused (returns false). Unpinning the last
 * item clears the setting, which restores the default. */
bool mos_dock_set_pinned(const char* const* ids, int count, const char* id, bool pinned);

/* Home's view of the dock (shell_home.c): the same ids the dock uses, applied to
 * the live item list, with the pinned row rebuilt after a change. */
bool mos_home_dock_pinned(const char* id);
bool mos_home_dock_set(const char* id, bool pinned);
