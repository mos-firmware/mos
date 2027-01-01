#!/usr/bin/env python3
"""Host regression for the exact NVS erase wrapper emitted into the reader port."""
from pathlib import Path
import subprocess
import tempfile
from prepare_crosspoint_host import NVS_GUARD

with tempfile.TemporaryDirectory(prefix="mos-client-guard-") as temp:
    root = Path(temp)
    (root / "mos_firmware_switch.h").write_text('''#pragma once
#include <cstddef>
using esp_err_t = int;
constexpr int ESP_PARTITION_TYPE_DATA=1, ESP_PARTITION_SUBTYPE_DATA_NVS=2, ESP_ERR_INVALID_STATE=-1;
struct esp_partition_t { int type, subtype; size_t size; };
extern bool test_host;
inline bool mos_fw_host_present() { return test_host; }
''')
    (root / "guard.cpp").write_text(NVS_GUARD)
    (root / "test.cpp").write_text('''#include "mos_firmware_switch.h"
#include <cassert>
#include <cstdio>
bool test_host;
int calls;
extern "C" esp_err_t __real_esp_partition_erase_range(const esp_partition_t*,size_t,size_t) { ++calls; return 0; }
extern "C" esp_err_t __wrap_esp_partition_erase_range(const esp_partition_t*,size_t,size_t);
int main() {
  esp_partition_t nvs{1,2,16384}, ota{0,16,5767168}, data{1,0,8192};
  assert(__wrap_esp_partition_erase_range(&nvs,0,nvs.size)==ESP_ERR_INVALID_STATE && calls==0);
  test_host=true;
  assert(__wrap_esp_partition_erase_range(&nvs,0,nvs.size)==ESP_ERR_INVALID_STATE && calls==0);
  assert(__wrap_esp_partition_erase_range(&nvs,0,4096)==0 && calls==1);
  assert(__wrap_esp_partition_erase_range(&nvs,4096,12288)==0 && calls==2);
  assert(__wrap_esp_partition_erase_range(&ota,0,ota.size)==0 && calls==3);
  assert(__wrap_esp_partition_erase_range(&data,0,data.size)==0 && calls==4);
  std::puts("client guard: shared NVS full erase blocked even without host detection; page GC and unrelated erases allowed PASS");
}
''')
    executable = root / "test"
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "guard.cpp", "test.cpp", "-o", str(executable)], cwd=root, check=True)
    subprocess.run([str(executable)], check=True)
