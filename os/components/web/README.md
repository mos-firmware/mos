# os/components/web

M4b built-in Web UI support (pure C models + helpers).

## Browser data store (device-local, never uploaded)

- Session stack: in-RAM only, bounded to `MOS_WEB_STACK_MAX` (16) entries (URL + page index). Evicts oldest when full. Lost on Web exit/reboot.
- History: in-RAM for this slice, bounded to `MOS_WEB_HISTORY_MAX` (32) entries, address+title only (title = first heading block, else URL). Newest first, deduped by URL, removable/clearable.
- Bookmarks: in-RAM, bounded to `MOS_WEB_BOOKMARK_MAX` (64) entries, address+title only, deduped.
- Session cookies: net service session jar, cleared on Web exit (`mos_net_fetch_clear_cookies`).
- Pages are snapshots; contents are not stored across sessions.

## Persistence

- `mos_web_history_serialize` / `mos_web_history_deserialize` provide a binary round-trip (uint32 count + fixed URL/title records) for future NVS/SD storage. No file I/O in this component.

## Limits

- Inline segments derived from `mos_web_html_span_t`; only `MOS_WEB_HTML_LINK_OK` runs navigate.
- No images/scripts/forms/tabs/search. No cross-app imports.