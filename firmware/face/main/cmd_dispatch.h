/*
 * cmd_dispatch: executes one command line (JSON or plain-text shorthand)
 * against the face, display, camera, audio, and OTA subsystems, returning a
 * heap-allocated newline-terminated JSON response string.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

/* Initialize dispatcher state. Call once during app_main(). */
void cmd_dispatch_init(void);

/* Parse and execute one command line. Returns a heap-allocated (malloc or
 * PSRAM) newline-terminated JSON string that the caller must free() with free().
 * Sets *should_reboot = true when the caller should restart the chip after
 * sending the response. */
char *cmd_dispatch_json(const char *line, size_t len, bool *should_reboot);
