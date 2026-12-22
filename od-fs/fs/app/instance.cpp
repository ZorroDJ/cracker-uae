/*
 * The single-instance lock: only one instance of the program runs at a time,
 * under a lock name the caller chooses.
 *
 * Copyright (c) 2025-2026 Frode Solheim
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/app/instance.h"

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#define getpid _getpid
#else
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

// The lock name's characters that are safe in a file name and a mutex name.
static char *sanitize_name(const char *name)
{
    size_t length = strlen(name);
    char *safe = (char *)malloc(length + 1);
    if (safe == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < length; i++) {
        char c = name[i];
        safe[i] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
                      ? c
                      : '_';
    }
    safe[length] = 0;
    return safe;
}

static bool named_lock_name(const char *lock_name, char **safe_name)
{
    if (lock_name == NULL || lock_name[0] == 0) {
        return false;
    }
    *safe_name = sanitize_name(lock_name);
    return *safe_name != NULL;
}

static long pid_from_lock_file(const char *path)
{
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        return 0;
    }
    long pid = 0;
    if (fscanf(file, "%ld", &pid) != 1) {
        pid = 0;
    }
    fclose(file);
    return pid > 0 && pid != (long)getpid() ? pid : 0;
}

static bool write_pid_to_lock_file(const char *path)
{
    FILE *file = fopen(path, "w");
    if (file == NULL) {
        return false;
    }
    fprintf(file, "%ld\n", (long)getpid());
    fclose(file);
    return true;
}

#ifdef _WIN32
static HANDLE g_instance_mutex = NULL;
static char *g_mutex_name = NULL;
static char *g_lock_path = NULL;
#else
static int g_lock_fd = -1;
static char *g_lock_path = NULL;
#endif

static bool g_lock_acquired = false;

#ifndef _WIN32
static char *get_lock_file_path(const char *safe_name)
{
    const char *temp_dir = getenv("TMPDIR");
    if (temp_dir == NULL) {
        temp_dir = getenv("TMP");
    }
    if (temp_dir == NULL) {
        temp_dir = "/tmp";
    }

    // Include user ID in lock file name to avoid conflicts between users
    size_t path_len = strlen(temp_dir) + strlen(safe_name) + 64; // Extra space for filename and uid
    char *lock_path = (char *)malloc(path_len);
    if (lock_path == NULL) {
        return NULL;
    }

    snprintf(lock_path, path_len, "%s/%s-instance.lock.%d", temp_dir, safe_name, (int)getuid());
    return lock_path;
}

static void sleep_ms(int ms)
{
    struct timespec delay = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&delay, NULL);
}

static bool replace_lock_holder(const char *path, bool force)
{
    long pid = pid_from_lock_file(path);
    if (pid <= 0) {
        return false;
    }
    if (kill((pid_t)pid, force ? SIGKILL : SIGTERM) == 0) {
        return true;
    }
    return errno == ESRCH;
}

static void wait_for_process_exit(long pid, int seconds)
{
    for (int i = 0; i < seconds * 10; i++) {
        if (kill((pid_t)pid, 0) != 0 && errno == ESRCH) {
            return;
        }
        sleep_ms(100);
    }
    kill((pid_t)pid, SIGKILL);
    for (int i = 0; i < 20; i++) {
        if (kill((pid_t)pid, 0) != 0 && errno == ESRCH) {
            return;
        }
        sleep_ms(100);
    }
}
#else
static char *get_lock_file_path(const char *safe_name)
{
    char temp_dir[MAX_PATH];
    DWORD length = GetTempPathA(sizeof(temp_dir), temp_dir);
    if (length == 0 || length >= sizeof(temp_dir)) {
        return NULL;
    }
    size_t path_len = strlen(temp_dir) + strlen(safe_name) + 32;
    char *lock_path = (char *)malloc(path_len);
    if (lock_path == NULL) {
        return NULL;
    }
    snprintf(lock_path, path_len, "%s%s-instance.pid", temp_dir, safe_name);
    return lock_path;
}

static void sleep_ms(int ms)
{
    Sleep(ms);
}

static bool replace_lock_holder(const char *path, bool force)
{
    long pid = pid_from_lock_file(path);
    if (pid <= 0) {
        return false;
    }
    (void)force;
    HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, (DWORD)pid);
    if (process == NULL) {
        return false;
    }
    TerminateProcess(process, 0);
    WaitForSingleObject(process, 5000);
    CloseHandle(process);
    return true;
}

static void wait_for_process_exit(long pid, int seconds)
{
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    if (process == NULL) {
        return;
    }
    if (WaitForSingleObject(process, (DWORD)seconds * 1000) == WAIT_TIMEOUT) {
        HANDLE killer = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, (DWORD)pid);
        if (killer != NULL) {
            TerminateProcess(killer, 0);
            WaitForSingleObject(killer, 2000);
            CloseHandle(killer);
        }
    }
    CloseHandle(process);
}
#endif

fsapp_instance_result_t fsapp_instance_acquire_lock(const char *app_name)
{
    return fsapp_instance_acquire_lock_ex(app_name, 0, false);
}

fsapp_instance_result_t fsapp_instance_acquire_lock_ex(const char *lock_name,
                                                       int wait_seconds,
                                                       bool replace_existing)
{
    char *safe_name = NULL;
    if (!named_lock_name(lock_name, &safe_name)) {
        return FSAPP_INSTANCE_ERROR;
    }
    if (g_lock_acquired) {
        free(safe_name);
        return FSAPP_INSTANCE_OK; // Already acquired
    }

#ifdef _WIN32
    // Create mutex name: "Global\\AppName-InstanceMutex"
    size_t mutex_name_len = strlen(safe_name) + 32;
    g_mutex_name = (char *)malloc(mutex_name_len);
    if (g_mutex_name == NULL) {
        free(safe_name);
        return FSAPP_INSTANCE_ERROR;
    }
    snprintf(g_mutex_name, mutex_name_len, "Global\\%s-InstanceMutex", safe_name);
    g_lock_path = get_lock_file_path(safe_name);
    free(safe_name);
    if (g_lock_path == NULL) {
        free(g_mutex_name);
        g_mutex_name = NULL;
        return FSAPP_INSTANCE_ERROR;
    }

    if (replace_existing && wait_seconds < 5) {
        wait_seconds = 5;
    }
    bool replaced = false;
    bool killed = false;
    long replaced_pid = 0;
    int waited_ms = 0;
    for (;;) {
        g_instance_mutex = CreateMutexA(NULL, TRUE, g_mutex_name);
        if (g_instance_mutex == NULL) {
            free(g_lock_path);
            g_lock_path = NULL;
            free(g_mutex_name);
            g_mutex_name = NULL;
            return FSAPP_INSTANCE_ERROR;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            write_pid_to_lock_file(g_lock_path);
            g_lock_acquired = true;
            if (replaced_pid > 0) {
                wait_for_process_exit(replaced_pid, 10);
            }
            return FSAPP_INSTANCE_OK;
        }
        CloseHandle(g_instance_mutex);
        g_instance_mutex = NULL;
        if (waited_ms / 1000 >= wait_seconds) {
            if (!replace_existing || killed) {
                free(g_lock_path);
                g_lock_path = NULL;
                free(g_mutex_name);
                g_mutex_name = NULL;
                return (replaced || wait_seconds > 0) ? FSAPP_INSTANCE_TIMEOUT
                                                               : FSAPP_INSTANCE_ALREADY_RUNNING;
            }
            replace_lock_holder(g_lock_path, true);
            killed = true;
            waited_ms = (wait_seconds - 2) * 1000;
            continue;
        }
        if (replace_existing && !replaced) {
            long pid = pid_from_lock_file(g_lock_path);
            if (pid > 0) {
                replaced_pid = pid;
                replace_lock_holder(g_lock_path, false);
            }
            replaced = true;
        }
        sleep_ms(100);
        waited_ms += 100;
    }
#else
    g_lock_path = get_lock_file_path(safe_name);
    free(safe_name);
    if (g_lock_path == NULL) {
        return FSAPP_INSTANCE_ERROR;
    }

    // Create/open the lock file. Not inherited by child processes, which can outlive this one and
    // would hold the lock until they end (a flock belongs to the open file, which they share).
    g_lock_fd = open(g_lock_path, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    if (g_lock_fd == -1) {
        free(g_lock_path);
        g_lock_path = NULL;
        return FSAPP_INSTANCE_ERROR;
    }

    if (replace_existing && wait_seconds < 5) {
        wait_seconds = 5;
    }
    bool replaced = false;
    bool killed = false;
    long replaced_pid = 0;
    int waited_ms = 0;
    for (;;) {
        // Try to acquire exclusive lock (non-blocking)
        if (flock(g_lock_fd, LOCK_EX | LOCK_NB) == 0) {
            // The PID is informational, for --replace-existing.
            if (ftruncate(g_lock_fd, 0) == 0) {
                char pid_str[32];
                int length = snprintf(pid_str, sizeof(pid_str), "%d\n", (int)getpid());
                if (length > 0) {
                    ssize_t ignored = pwrite(g_lock_fd, pid_str, (size_t)length, 0);
                    (void)ignored;
                }
            }
            g_lock_acquired = true;
            if (replaced_pid > 0) {
                wait_for_process_exit(replaced_pid, 10);
            }
            return FSAPP_INSTANCE_OK;
        }
        if (errno != EWOULDBLOCK) {
            close(g_lock_fd);
            g_lock_fd = -1;
            free(g_lock_path);
            g_lock_path = NULL;
            return FSAPP_INSTANCE_ERROR;
        }
        if (waited_ms / 1000 >= wait_seconds) {
            if (!replace_existing || killed) {
                close(g_lock_fd);
                g_lock_fd = -1;
                free(g_lock_path);
                g_lock_path = NULL;
                return (replaced || wait_seconds > 0) ? FSAPP_INSTANCE_TIMEOUT
                                                               : FSAPP_INSTANCE_ALREADY_RUNNING;
            }
            replace_lock_holder(g_lock_path, true);
            killed = true;
            waited_ms = (wait_seconds - 2) * 1000;
            continue;
        }
        if (replace_existing && !replaced) {
            long pid = pid_from_lock_file(g_lock_path);
            if (pid > 0) {
                replaced_pid = pid;
                replace_lock_holder(g_lock_path, false);
            }
            replaced = true;
        }
        sleep_ms(100);
        waited_ms += 100;
    }
#endif
}

void fsapp_instance_release_lock(void)
{
    if (!g_lock_acquired) {
        return; // Nothing to release
    }

#ifdef _WIN32
    if (g_instance_mutex != NULL) {
        ReleaseMutex(g_instance_mutex);
        CloseHandle(g_instance_mutex);
        g_instance_mutex = NULL;
    }

    if (g_lock_path != NULL) {
        DeleteFileA(g_lock_path);
        free(g_lock_path);
        g_lock_path = NULL;
    }

    if (g_mutex_name != NULL) {
        free(g_mutex_name);
        g_mutex_name = NULL;
    }
#else
    if (g_lock_fd != -1) {
        // Lock is automatically released when file descriptor is closed. The file stays, so that
        // processes waiting on it keep the same inode.
        close(g_lock_fd);
        g_lock_fd = -1;
    }

    if (g_lock_path != NULL) {
        free(g_lock_path);
        g_lock_path = NULL;
    }
#endif

    g_lock_acquired = false;
}
