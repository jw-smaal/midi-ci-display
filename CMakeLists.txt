# Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

set(BOARD frdm_mcxn947/mcxn947/cpu0)

set(SHIELD lcd_par_s035_8080)

list(APPEND ZEPHYR_EXTRA_MODULES
	"${CMAKE_CURRENT_LIST_DIR}/../../modules/lib/midi2"
	"/Users/smaal/zephyrproject4.4.5/WORK-GIT/zephyr-midi"
)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(midi_ci_display)

include(${ZEPHYR_BASE}/samples/subsys/usb/common/common.cmake)

target_sources(app PRIVATE
	src/main.c
	src/midi_ci_explorer.c
	src/midi_ci_shell.c
	src/patch_controller.c
	src/patch_ui.c
)
