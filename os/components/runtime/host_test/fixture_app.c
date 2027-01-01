/* Minimal RISC-V app for the host loader test.
 * Deliberately avoids mos_api.h so the test still works when the SDK header is
 * mid-change; it exercises PT_LOAD mapping and RELATIVE relocations. */
static const char* const kWords[3] = {"mos", "runtime", "test"};

int mos_app_main(int argc, char** argv) {
    (void)argv;
    return argc == 1 && kWords[0][0] == 'm' ? 0 : 1;
}
