/* Host tests for mos_update_core.c: the update server's app list. */
#include <stdio.h>
#include <string.h>

#include "mos_update_core.h"

static int g_failures;

static void check(int ok, const char* what) {
    printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

#define SHA_A "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define SHA_B "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"

static int parse(const char* text, mos_update_entry_t* out, int cap) {
    char err[96] = {0};
    return mos_update_parse_index(text, strlen(text), out, cap, err, sizeof(err));
}

int main(void) {
    mos_update_entry_t e[4];
    printf("== app list\n");
    const char* good = "mos-apps 1\r\n"
                       "timer 0.2.1 9109 " SHA_A " timer.mospkg\r\n"
                       "\n"
                       "voicenotes 0.1.2 18865 " SHA_B " voicenotes.mospkg\n";
    check(parse(good, e, 4) == 2, "two entries, CRLF and blank lines");
    check(strcmp(e[0].id, "timer") == 0 && strcmp(e[0].version, "0.2.1") == 0 &&
              e[0].size == 9109 && strcmp(e[0].sha256, SHA_A) == 0,
          "fields parsed");
    check(strcmp(e[1].file, "voicenotes.mospkg") == 0, "file name kept");
    check(parse("mos-apps 1\n", e, 4) == 0, "empty list is valid");
    check(parse("", e, 4) == -1, "no header rejected");
    check(parse("mos-apps 2\n", e, 4) == -1, "unknown list version rejected");
    check(parse("mos-apps 1\ntimer 0.2.1 9109 " SHA_A " other.mospkg\n", e, 4) == -1,
          "file must be <id>.mospkg");
    check(parse("mos-apps 1\n../x 1 9 " SHA_A " ../x.mospkg\n", e, 4) == -1,
          "path in id rejected");
    check(parse("mos-apps 1\nTimer 1 9 " SHA_A " Timer.mospkg\n", e, 4) == -1,
          "upper-case id rejected");
    check(parse("mos-apps 1\ntimer 1 9 " SHA_A "0 timer.mospkg\n", e, 4) == -1,
          "65-char hash rejected");
    check(parse("mos-apps 1\ntimer 1 0 " SHA_A " timer.mospkg\n", e, 4) == -1,
          "zero size rejected");
    check(parse("mos-apps 1\ntimer 1 2000000 " SHA_A " timer.mospkg\n", e, 4) == -1,
          "over 1 MB rejected");
    check(parse("mos-apps 1\ntimer 1 9x " SHA_A " timer.mospkg\n", e, 4) == -1,
          "non-numeric size rejected");
    check(parse("mos-apps 1\ntimer 1 9 " SHA_A " timer.mospkg extra\n", e, 4) == -1,
          "extra field rejected");
    check(parse("mos-apps 1\ntimer 1 9 " SHA_A " timer.mospkg\n"
                "timer 2 9 " SHA_B " timer.mospkg\n",
                e, 4) == -1,
          "duplicate id rejected");
    check(parse("mos-apps 1\na 1 9 " SHA_A " a.mospkg\nb 1 9 " SHA_A " b.mospkg\n", e, 1) == -1,
          "more apps than room rejected");

    printf("== firmware list\n");
    mos_update_firmware_t fw;
    char ferr[96];
    const char* fw_good = "mos-firmware 1\n" SHA_A " 3787728 " SHA_B
                          " mOS-20261220-1038 mos-wifi-0123456789ab.bin\n";
    check(mos_update_parse_firmware(fw_good, strlen(fw_good), &fw, ferr, sizeof(ferr)) == 1 &&
              fw.size == 3787728 && strcmp(fw.tag, "mOS-20261220-1038") == 0 &&
              strcmp(fw.elf_sha256, SHA_A) == 0 && strcmp(fw.sha256, SHA_B) == 0,
          "firmware line parsed");
    const char* fw_named = "mos-firmware 1\n" SHA_A " 3787728 " SHA_B
                           " mOS-20261220-2250+hl-20261221 mos-wifi-0123456789ab.bin\n";
    check(mos_update_parse_firmware(fw_named, strlen(fw_named), &fw, ferr, sizeof(ferr)) == 1 &&
              strcmp(fw.tag, "mOS-20261220-2250+hl-20261221") == 0,
          "firmware tag with a build name parsed");
    check(mos_update_parse_firmware("mos-firmware 1\n", 15, &fw, ferr, sizeof(ferr)) == 0,
          "no firmware offered");
    const char* fw_name = "mos-firmware 1\n" SHA_A " 10 " SHA_B " t ../../x.bin\n";
    check(mos_update_parse_firmware(fw_name, strlen(fw_name), &fw, ferr, sizeof(ferr)) == -1,
          "file name must follow the ELF hash");
    const char* fw_big = "mos-firmware 1\n" SHA_A " 99999999 " SHA_B
                         " t mos-wifi-0123456789ab.bin\n";
    check(mos_update_parse_firmware(fw_big, strlen(fw_big), &fw, ferr, sizeof(ferr)) == -1,
          "oversized firmware rejected");
    const char* fw_tag = "mos-firmware 1\n" SHA_A " 10 " SHA_B " a/b mos-wifi-0123456789ab.bin\n";
    check(mos_update_parse_firmware(fw_tag, strlen(fw_tag), &fw, ferr, sizeof(ferr)) == -1,
          "tag with a slash rejected");
    check(mos_update_parse_firmware("mos-apps 1\n", 11, &fw, ferr, sizeof(ferr)) == -1,
          "wrong header rejected");

    printf("== discovery reply\n");
    check(mos_update_parse_discovery("mos-update 1 8765", 17) == 8765, "port read");
    check(mos_update_parse_discovery("mos-update 1 8765\n", 18) == 8765, "newline allowed");
    check(mos_update_parse_discovery("mos-update 2 8765", 17) == 0, "other version ignored");
    check(mos_update_parse_discovery("mos-update 1 99999", 18) == 0, "bad port ignored");
    check(mos_update_parse_discovery("hello", 5) == 0, "noise ignored");

    printf("update_core: %s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
