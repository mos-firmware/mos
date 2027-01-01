#!/usr/bin/env python3
"""Compile the emitted reader's actual menu routing and test every slot variant."""
from pathlib import Path
import argparse
import re
import subprocess
import tempfile


def method(source, name):
    start = source.index("  static " + name)
    brace = source.index("{", start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path)
    root = parser.parse_args().checkout
    header = (root / "src/activities/home/HomeActivity.h").read_text()
    manager = (root / "src/activities/ActivityManager.h").read_text()
    enum = re.search(r"enum class HomeMenuItem\s*\{[^}]+\};", manager).group()
    methods = method(header, "int menuItemToIndex(") + method(header, "HomeMenuItem indexToMenuItem(")
    test = '''
#include <cassert>
#include <cstdio>
#include <vector>
ENUM
struct Menu { METHODS };
int main() {
  using H = HomeMenuItem;
  for (H slot : {H::NONE, H::PLUGINS, H::OPDS_BROWSER}) {
    for (bool hosted : {false, true}) {
      std::vector<H> items{H::FILE_BROWSER, H::LIBRARY};
      if (slot != H::NONE) items.push_back(slot);
      items.push_back(H::FILE_TRANSFER); items.push_back(H::SETTINGS_MENU);
      if (hosted) items.push_back(H::MOS_HOME);
      for (unsigned i=0; i<items.size(); ++i) {
        assert(Menu::indexToMenuItem(i,slot,hosted)==items[i]);
        assert(Menu::menuItemToIndex(items[i],slot)==static_cast<int>(i));
      }
      assert(Menu::indexToMenuItem(-1,slot,hosted)==H::NONE);
      assert(Menu::indexToMenuItem(items.size(),slot,hosted)==H::NONE);
    }
  }
  std::puts("reader menu: listed Home routes correctly with optional OPDS/Plugins and host presence PASS");
}
'''.replace("ENUM", enum).replace("METHODS", methods)
    with tempfile.TemporaryDirectory(prefix="mos-reader-menu-") as folder:
        source = Path(folder) / "menu.cpp"
        source.write_text(test)
        exe = Path(folder) / "test"
        subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", str(source), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
