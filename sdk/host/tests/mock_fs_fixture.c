#include "../mock_host.h"
#include <assert.h>
int main(void) {
    MockFsClear();
    MockFsAddFile("save.txt", "old");
    MockFsAddFile("save.txt", "new");
    assert(g_mock_fs_count == 1);
    assert(strcmp(g_mock_fs[0].data, "new") == 0);
    MockFsAddFile("save.tmp", "replacement");
    assert(MockFileRename(NULL, "save.tmp", "save.txt") == MOS_OK);
    assert(g_mock_fs_count == 1);
    MockFsAddFile("save.txt", "fixture");
    assert(g_mock_fs_count == 1);
    assert(strcmp(g_mock_fs[0].data, "fixture") == 0);
    for (int i = 1; i < MOCK_FS_MAX; ++i) {
        char p[24]; snprintf(p, sizeof(p), "other-%d", i);
        MockFsAddFile(p, "x");
    }
    assert(g_mock_fs_count == MOCK_FS_MAX);
    MockFsAddFile("save.txt", "full-table replacement");
    assert(g_mock_fs_count == MOCK_FS_MAX);
    assert(strcmp(g_mock_fs[0].data, "full-table replacement") == 0);
    puts("mock fixture replacement regression PASS");
    return 0;
}
