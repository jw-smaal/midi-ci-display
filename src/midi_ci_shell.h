/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file midi_ci_shell.h
 * @brief Zephyr Shell interface for the MIDI-CI Property Exchange Explorer.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-13
 */

#ifndef MIDI_CI_SHELL_H_
#define MIDI_CI_SHELL_H_

#include "midi_ci_explorer.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Bind an initialized MIDI-CI Explorer instance to the shell commands.
 *
 * Must be called once during application startup before issuing ``midi_ci``
 * shell commands.
 *
 * @param ctx Initialized MIDI-CI Explorer instance.
 * @return 0 on success, or ``-EINVAL`` if @p ctx is NULL.
 */
int midi_ci_shell_bind(struct midi_ci_explorer *ctx);

#ifdef __cplusplus
}
#endif

#endif /* MIDI_CI_SHELL_H_ */
