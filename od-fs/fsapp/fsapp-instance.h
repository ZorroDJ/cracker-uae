/*
 * The single-instance lock: only one instance of the program runs at a time,
 * under a lock name the caller chooses.
 *
 * Copyright (c) 2025-2026 Frode Solheim
 */

#ifndef FSAPP_INSTANCE_H
#define FSAPP_INSTANCE_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Single instance guard return codes
typedef enum {
    FSAPP_INSTANCE_OK = 0,          // Successfully acquired instance lock
    FSAPP_INSTANCE_ALREADY_RUNNING, // Another instance is already running
    FSAPP_INSTANCE_TIMEOUT,         // Another instance kept the lock for the whole wait
    FSAPP_INSTANCE_ERROR            // Error occurred (permissions, etc.)
} fsapp_instance_result_t;

/**
 * Attempt to acquire the single instance lock.
 * Should be called very early in main() before heavy initialization.
 *
 * @param app_name Unique application identifier (e.g., "FS-UAE", "MyApp")
 * @return FSAPP_INSTANCE_OK if successful, error code otherwise
 */
fsapp_instance_result_t fsapp_instance_acquire_lock(const char *app_name);

/**
 * Acquires a named lock, optionally waiting for the holder and replacing it.
 *
 * @param lock_name Lock name, such as "FS-UAE" or "FS-UAE-debug-23456".
 * @param wait_seconds How long to poll for the lock before giving up (0: try once).
 * @param replace_existing SIGTERM the holder (from its PID), then SIGKILL it
 *     after five seconds, while waiting up to wait_seconds for the lock.
 */
fsapp_instance_result_t fsapp_instance_acquire_lock_ex(const char *lock_name,
                                                       int wait_seconds,
                                                       bool replace_existing);

/**
 * Release the single instance lock.
 * Should be called during cleanup/exit.
 */
void fsapp_instance_release_lock(void);

#ifdef __cplusplus
}
#endif

#endif /* FSAPP_INSTANCE_H */
