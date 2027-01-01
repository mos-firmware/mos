cmake_minimum_required(VERSION 3.16)

# mOS recovery: the factory-slot updater for the reader+writer layout
# (partitions/mos-triple.csv). A separate project so it stays tiny: no display,
# no PSRAM, no mOS components. See README.md.
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(mos_recovery)
