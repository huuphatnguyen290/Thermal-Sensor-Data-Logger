# ThermoLog ESP32 firmware (ESP-IDF v5.5).
#
#   ./scripts/build-firmware.sh            # builds in the espressif/idf container
#
# The device data path (scheduler, frame assembly, journal, replay) is the
# same shared C++ the simulator and tests use: see components/thermolog_shared.
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(thermolog_firmware)
