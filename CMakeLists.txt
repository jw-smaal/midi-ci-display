# Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

if(NOT DEFINED BOARD)
	set(BOARD frdm_mcxn947/mcxn947/cpu0)
endif()

if(NOT DEFINED SHIELD)
	set(SHIELD lcd_par_s035_8080)
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(midi_ci_display)

target_sources(app PRIVATE
	src/main.c
	src/midi_ci_explorer.c
	src/midi_ci_shell.c
	src/patch_controller.c
	src/patch_ui.c
)
