#!/usr/bin/env python3
"""Apply the mOS client hook to an isolated, pinned CrossPoint checkout.

Never run this against the read-only reference trees. Builds run on Linux.
The file hashes make upstream drift fail before any source is changed.
"""
import argparse
import hashlib
import json
from pathlib import Path

PIN = "ea534874bd60074058b8862c0f57bf59def1f0ee"
PORT_FORMAT = 7
NVS_GUARD = '''#include "mos_firmware_switch.h"
// Arduino's initArduino() may format NVS after an initialization error.
// This hosted build shares NVS with mOS. Never format it, even if discovery fails.
extern "C" esp_err_t __real_esp_partition_erase_range(const esp_partition_t*, size_t, size_t);
extern "C" esp_err_t __wrap_esp_partition_erase_range(const esp_partition_t* p, size_t offset, size_t size) {
  if (p && p->type == ESP_PARTITION_TYPE_DATA && p->subtype == ESP_PARTITION_SUBTYPE_DATA_NVS &&
      offset == 0 && size == p->size) return ESP_ERR_INVALID_STATE;
  return __real_esp_partition_erase_range(p, offset, size);
}
'''
PLUS_FLAG = "  -DFREEINK_DEVICE_METALIO_EINK4_PLUS=1"
NVS_FLAG = "  -Wl,--wrap=esp_partition_erase_range"
ARCHIVES = {
    "https://github.com/bitbank2/JPEGDEC.git#86282979224c8a32fd51e091ed5a35b0c699a52b":
        "JPEGDEC=https://api.github.com/repos/bitbank2/JPEGDEC/tarball/86282979224c8a32fd51e091ed5a35b0c699a52b",
    "https://github.com/bitbank2/AnimatedGIF.git#67cfacafe12ef4926c7713342c57d2a4af040e5e":
        "AnimatedGIF=https://api.github.com/repos/bitbank2/AnimatedGIF/tarball/67cfacafe12ef4926c7713342c57d2a4af040e5e",
}
HASHES = {
    "src/activities/home/HomeActivity.h": "0d862550654b51a4fc48aecf2f7966266185668e8258ac211130a89c4734ceb2",
    "src/activities/ActivityManager.h": "202ad316028a3020f44a8746f0f6219fd9158694652ce43dcb089bfa4c4ebb5b",
    "src/components/CoverGridHomeUi.cpp": "9d6ea7fab897ef090b6c3a443000d18644d70364774ce83dba5f6a681efa6ce9",
    "src/components/CoverGridHomeUi.h": "522588448af809afaff0e23433d84d9f4c96db12953b257f332fe5fc557f5884",
    "src/activities/settings/SettingsListActivity.cpp": "950799ff51f934a6c99912b8322c80c9e5b9428f1df8714bf0c4c6529c97eaf9",
    "src/activities/settings/SettingsListActivity.h": "98debbcf9325dd3d13a548d655caa0e64d6cb0d90df8407d096fad12e70a37e6",
    "lib/hal/HalStorage.h": "4acb31dd1ec0d6790c405abfe946584a8609e5b598979bce5ab5fde88efea33a",
    "lib/hal/HalStorage.cpp": "699040cf1a16084260ac7153cc286db5ec8d7f92970957d007ec080440b113bf",
    "platformio.ini": "c025316d6c4651e8f3a78ab34498784bbb9379aa5b62474517262123aef39155",
    "src/main.cpp": "6689b35cd17fbbb3d03acdf2289d7156fee3929139f194dd755d3542fd8468fd",
    "src/activities/home/HomeActivity.cpp": "182577c0acb0c249c5d9c7b9561b96f2169e3352ca9785861b1c8f944954c5b2",
    "src/network/FirmwareFlasher.cpp": "3bafefce4c8601281d6cded29e0c87238577a9cd61462cbc0d26510d081b26bc",
    "src/network/OtaUpdater.cpp": "89bc2fa3f7496b22532b059a0969d0edf6165b282be697969ce0e316d40ab236",
    "src/activities/settings/SettingsActivity.cpp": "c5e05c1def9121c75041083fab27e55f9f0e056a6407c51a186971c745ebf14d",
    "src/activities/settings/SettingsActivity.h": "460f24ee4a7111a270fb66360115ed2fd7043b46f1a4e96055556532d527343f",
    "lib/I18n/translations/english.yaml": "18882b036e598d6d3f006c41846abc10be2c5b9592ba322fd503d006dca7ca10",
}


def prepare(root: Path, pristine: Path | None = None):
    sdk = Path(__file__).resolve().parents[2] / "sdk/include/mos_firmware_switch.h"
    stamp = root / ".mos-host-port.json"
    upgrade = False
    if stamp.exists():
        old = json.loads(stamp.read_text())
        if old.get("format") not in (2, 3, 4, 5, 6, PORT_FORMAT) or old["pin"] != PIN or any(
            hashlib.sha256((root / name).read_bytes()).hexdigest() != sha
            for name, sha in old["files"].items()
        ) or (root / "src/mos_firmware_switch.h").read_bytes() != sdk.read_bytes():
            raise ValueError("Previously patched tree changed; use a fresh isolated checkout")
        if old["format"] == PORT_FORMAT:
            print("mOS hooks already applied and verified")
            return
        upgrade = True
        if pristine is None:
            raise ValueError("Older port upgrade requires --pristine <unchanged pinned source tree>; no files changed")
    changed = {}
    for name, expected in HASHES.items():
        raw = ((pristine if upgrade else root) / name).read_bytes()
        if hashlib.sha256(raw).hexdigest() != expected:
            raise ValueError(f"Pinned source mismatch: {name}; no files changed")
        changed[name] = raw.decode()

    def replace(name, before, after):
        if changed[name].count(before) != 1:
            raise ValueError(f"Patch anchor changed: {name}; no files changed")
        changed[name] = changed[name].replace(before, after)

    for before, after in ARCHIVES.items():
        replace("platformio.ini", before, after)
    replace("platformio.ini", PLUS_FLAG, PLUS_FLAG + "\n" + NVS_FLAG)
    replace("lib/hal/HalStorage.h", "  bool ready() const;",
            "  bool ready() const;\n  bool syncFilesystem();  // checked flush before returning to mOS")
    replace("lib/hal/HalStorage.cpp", "void HalStorage::prepareForDeepSleep() {", """bool HalStorage::syncFilesystem() {
  StorageLock lock;
  return SDCard.syncFilesystem();
}

void HalStorage::prepareForDeepSleep() {""")

    main = "src/main.cpp"
    changed[main] = '#include "MosHost.h"\n' + changed[main]
    replace(main, "void setup() {", "void setup() {\n  mos_fw_switch_begin();")
    # Function lives next to the existing silent restart functions: the same
    # activity/UI lock and storage lifecycle apply to both restart paths.
    replace(main, "void silentRestart() {", """bool returnToMos() {
  if (deepSleepInProgress || !mos_fw_host_present()) return false;
  RenderLock lock;
  GUI.drawPopup(renderer, "Opening Home...");
  if (!bleturner::beforeSleep(2000)) return false;
  WiFi.disconnect(true);
  trustedtime::note();
  if (!SETTINGS.saveToFile() || !APP_STATE.saveToFile() || !Storage.syncFilesystem()) return false;
  return mos_fw_return_home();
}

void silentRestart() {""")
    home = "src/activities/home/HomeActivity.cpp"
    changed[home] = '#include "MosHost.h"\n' + changed[home]
    # Same list/selection pattern as MicroSlate v3's CrossPoint fork (773b807a).
    replace("src/activities/ActivityManager.h", "FILE_TRANSFER, SETTINGS_MENU };",
            "FILE_TRANSFER, SETTINGS_MENU, MOS_HOME };")
    hh = "src/activities/home/HomeActivity.h"
    replace(hh, "  bool hasPlugins = false;", "  bool hasPlugins = false;\n  bool hasMos = false;")
    replace(hh, "    if (item == HomeMenuItem::SETTINGS_MENU) return i;",
            "    if (item == HomeMenuItem::SETTINGS_MENU) return i;\n    ++i;\n    if (item == HomeMenuItem::MOS_HOME) return i;")
    replace(hh, "indexToMenuItem(int idx, HomeMenuItem slot)", "indexToMenuItem(int idx, HomeMenuItem slot, bool hasMos)")
    replace(hh, "    if (idx == i) return HomeMenuItem::SETTINGS_MENU;",
            "    if (idx == i++) return HomeMenuItem::SETTINGS_MENU;\n    if (hasMos && idx == i) return HomeMenuItem::MOS_HOME;")
    replace(home, "  int count = 4;  // File Browser, Library, File transfer, Settings",
            "  int count = 4;  // File Browser, Library, File transfer, Settings\n  if (hasMos) ++count;")
    replace(home, "  hasPlugins = SETTINGS.pluginsEnabled != 0;",
            "  hasPlugins = SETTINGS.pluginsEnabled != 0;\n  hasMos = mos_fw_host_present();")
    replace(home, "indexToMenuItem(menuIndex, slotItem())", "indexToMenuItem(menuIndex, slotItem(), hasMos)")
    replace(home, "      case HomeMenuItem::SETTINGS_MENU:\n        onSettingsOpen();\n        break;",
            "      case HomeMenuItem::SETTINGS_MENU:\n        onSettingsOpen();\n        break;\n"
            '      case HomeMenuItem::MOS_HOME:\n        if (!returnToMos()) GUI.drawPopup(renderer, "Could not open Home");\n        break;')
    replace(home, "  std::vector<UIIcon> menuIcons = {Folder, Library, Transfer, Settings};",
            "  std::vector<UIIcon> menuIcons = {Folder, Library, Transfer, Settings};\n"
            "  if (hasMos) { menuItems.push_back(tr(STR_MOS_HOME)); menuIcons.push_back(Text); }")
    replace(home, "                       hasContinueReading);", "                       hasContinueReading, hasMos);")
    gh = "src/components/CoverGridHomeUi.h"
    gc = "src/components/CoverGridHomeUi.cpp"
    changed[gc] = '#include "UiAppHelpers.h"\n' + changed[gc]
    replace(gh, "bool hasContinueReading);", "bool hasContinueReading, bool hasMos = false);")
    replace(gh, "  bool hasContinueReading = false;", "  bool hasContinueReading = false;\n  bool hasMos = false;")
    replace(gh, "std::array<freeink::ui::TabItem, 5>", "std::array<freeink::ui::TabItem, 6>")
    replace(gc, "bool continuing) {", "bool continuing, bool mos) {")
    replace(gc, "  hasContinueReading = continuing;", "  hasContinueReading = continuing;\n  hasMos = mos;")
    replace(gc, "  for (int i = 0; i < 5; ++i) {", "  for (int i = 0; i < 6; ++i) {\n    if (i == 5 && !hasMos) continue;")
    replace(gc, "[](fui::DrawTarget&, fui::Rect iconRect", "[](fui::DrawTarget& target, fui::Rect iconRect")
    replace(gc, "    const uint8_t* bitmap = icon == 2", """    if (icon >= 5) {
      fui::drawBitmap(target, iconRect, listIconFor(UIIcon::Text, 32), fui::BitmapMode::Center);
      return true;
    }
    const uint8_t* bitmap = icon == 2""")
    replace(home, "  // Back is otherwise unused on the home menu:", """  if (mos_fw_host_present() && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (!returnToMos()) GUI.drawPopup(renderer, "Could not open Home");
    return;
  }

  // Back is otherwise unused on the home menu:""")
    replace(home, 'hasContinueReading ? tr(STR_RESUME) : "", tr(STR_SELECT)',
            'mos_fw_host_present() ? "mOS" : (hasContinueReading ? tr(STR_RESUME) : ""), tr(STR_SELECT)')
    replace(home, 'recentBooks.empty() ? "" : tr(STR_RESUME), tr(STR_SELECT)',
            'mos_fw_host_present() ? "mOS" : (recentBooks.empty() ? "" : tr(STR_RESUME)), tr(STR_SELECT)')

    for name, anchor, guard in [
        ("src/network/FirmwareFlasher.cpp",
         "Result flashFromSdPath(const char* sdPath, ProgressCb onProgress, void* ctx, bool alreadyValidated) {",
         "  return Result::WRITE_FAIL;  // hosted images update through mOS only"),
        ("src/network/OtaUpdater.cpp",
         "OtaUpdater::OtaUpdaterError OtaUpdater::installUpdate(ProgressCallback onProgress, void* ctx) {",
         "  return INTERNAL_UPDATE_ERROR;  // hosted images update through mOS only"),
    ]:
        changed[name] = '#include "mos_firmware_switch.h"\n' + changed[name]
        replace(name, anchor, anchor + "\n" + guard)
    replace("src/network/OtaUpdater.cpp", "OtaUpdater::OtaUpdaterError OtaUpdater::checkForUpdate() {",
            "OtaUpdater::OtaUpdaterError OtaUpdater::checkForUpdate() {\n  return NO_UPDATE;  // hosted images update through mOS only")
    settings = "src/activities/settings/SettingsActivity.cpp"
    changed[settings] = '#include "MosHost.h"\n' + changed[settings]
    replace(settings, "  if (!BoardConfig::isPicco()) {",
            "  if (false) {  // hosted images update through mOS only")
    replace(settings, "  addAction(SettingsSection::General, StrId::STR_ABOUT, SettingAction::About);",
            "  addAction(SettingsSection::General, StrId::STR_ABOUT, SettingAction::About);")
    replace(settings, "  // Language leads so a user stuck in an unfamiliar language finds it first.",
            "  if (mos_fw_host_present()) addAction(SettingsSection::General, StrId::STR_MOS_HOME, SettingAction::MosHome);\n"
            "  // Language leads so a user stuck in an unfamiliar language finds it first.")
    replace(settings, "    auto resultHandler = [this](const ActivityResult&) { SETTINGS.saveToFile(); };\n\n    switch (setting.action) {", """    auto resultHandler = [this](const ActivityResult&) { SETTINGS.saveToFile(); };

    switch (setting.action) {
      case SettingAction::MosHome:
        if (!returnToMos()) GUI.drawPopup(renderer, "Could not open Home");
        break;""")
    replace("src/activities/settings/SettingsActivity.h", "  About,", "  About,\n  MosHome,")
    root_header = "src/activities/settings/SettingsListActivity.h"
    changed[root_header] = '#include "MosHost.h"\n' + changed[root_header]
    replace(root_header, "SETTINGS_SECTION_COUNT> rowItems_", "SETTINGS_SECTION_COUNT + 1> rowItems_")
    replace(root_header, "return static_cast<int>(SETTINGS_SECTION_COUNT);",
            "return static_cast<int>(SETTINGS_SECTION_COUNT) + (mos_fw_host_present() ? 1 : 0);")
    root_menu = "src/activities/settings/SettingsListActivity.cpp"
    replace(root_menu, "void SettingsListActivity::rebuildRows() {", """void SettingsListActivity::rebuildRows() {
  const bool hosted = mos_fw_host_present();
  if (hosted) {
    rowItems_[0].label = "Home";
    rowItems_[0].icon = fui::bitmapFromIcon(icon_settings_32);
    rowItems_[0].actionValue = 0;
  }""")
    replace(root_menu, "auto& item = rowItems_[i];", "auto& item = rowItems_[i + (hosted ? 1 : 0)];")
    replace(root_menu, "item.actionValue = static_cast<int16_t>(i);",
            "item.actionValue = static_cast<int16_t>(i + (hosted ? 1 : 0));")
    replace(root_menu, "static_cast<uint16_t>(rowItems_.size())", "static_cast<uint16_t>(listCount())")
    replace(root_menu, "  openSection(static_cast<SettingsSection>(index));", """  if (mos_fw_host_present() && index == 0) {
    if (!returnToMos()) GUI.drawPopup(renderer, "Could not open Home");
    return;
  }
  openSection(static_cast<SettingsSection>(index - (mos_fw_host_present() ? 1 : 0)));""")
    replace(root_menu, "nav.selected = static_cast<int>(section);",
            "nav.selected = static_cast<int>(section) + (mos_fw_host_present() ? 1 : 0);")
    changed["lib/I18n/translations/english.yaml"] += '\nSTR_MOS_HOME: "Home"\n'
    changed["src/MosHost.h"] = '#pragma once\n#include "mos_firmware_switch.h"\nbool returnToMos();\n'
    changed["src/MosMarker.cpp"] = '#include "mos_firmware_switch.h"\nMOS_FIRMWARE_APP("crosspoint", "CrossPoint", MOS_FW_DEVICE);\n'
    changed["src/MosNvsGuard.cpp"] = NVS_GUARD
    for name, value in changed.items():
        (root / name).write_bytes(value.encode())
    (root / "src/mos_firmware_switch.h").write_bytes(sdk.read_bytes())
    output = {name: hashlib.sha256((root / name).read_bytes()).hexdigest() for name in changed}
    stamp.write_text(json.dumps({"format": PORT_FORMAT, "pin": PIN, "files": output}, indent=2) + "\n")
    print("Applied mOS marker, return menu, Home Back action and all updater guards")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path)
    parser.add_argument("--pristine", type=Path, help="Unchanged pinned sources, required when upgrading a verified format 2 tree")
    args = parser.parse_args()
    prepare(args.checkout.resolve(), args.pristine.resolve() if args.pristine else None)
