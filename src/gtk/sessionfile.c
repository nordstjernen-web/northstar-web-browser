/* Northstar Web Browser — the page a browser reopens after the previous one crashed.
 * Each running browser holds an exclusive lock on session-<id>.lock in the profile
 * and keeps its page in session-<id>.url; a clean exit removes both, so a .url file
 * whose lock is free was left by a browser that crashed.
 * Copyright 2026 Andreas Røsdal
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sessionfile.h"

#include <string.h>

#include <glib/gstdio.h>

#ifdef G_OS_WIN32
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "config.h"

#define NS_SESSION_FILE_PREFIX  "session-"
#define NS_SESSION_URL_SUFFIX   ".url"
#define NS_SESSION_LOCK_SUFFIX  ".lock"
#define NS_SESSION_RESUMED_LINE "resumed"
#define NS_SESSION_SETTLE_S     60

static char    *g_owner;
static gboolean g_resumed;
static guint    g_settle_source;
#ifdef G_OS_WIN32
static HANDLE   g_lock = INVALID_HANDLE_VALUE;
#else
static int      g_lock = -1;
#endif

/* Returns the profile directory that holds the session files. */
static char *
session_dir(void)
{
    return g_build_filename(g_get_user_config_dir(), NS_APP_DIR_NAME, NULL);
}

/* Returns the path of one instance's session file with the given suffix. */
static char *
session_path(const char *owner, const char *suffix)
{
    char *dir = session_dir();
    char *name = g_strconcat(NS_SESSION_FILE_PREFIX, owner, suffix, NULL);
    char *path = g_build_filename(dir, name, NULL);
    g_free(name);
    g_free(dir);
    return path;
}

#ifdef G_OS_WIN32
/* Opens an instance's lock file unshared, so the open fails while its owner runs. */
static HANDLE
session_lock_open(const char *owner, DWORD disposition)
{
    char *path = session_path(owner, NS_SESSION_LOCK_SUFFIX);
    wchar_t *wpath = g_utf8_to_utf16(path, -1, NULL, NULL, NULL);
    g_free(path);
    HANDLE h = INVALID_HANDLE_VALUE;
    if (wpath)
        h = CreateFileW(wpath, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                        disposition,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE,
                        NULL);
    g_free(wpath);
    return h;
}

/* Takes this instance's lock; Windows deletes the file once the handle closes. */
static gboolean
session_lock_take(void)
{
    g_lock = session_lock_open(g_owner, CREATE_ALWAYS);
    return g_lock != INVALID_HANDLE_VALUE;
}

static void
session_lock_release(void)
{
    if (g_lock == INVALID_HANDLE_VALUE) return;
    CloseHandle(g_lock);
    g_lock = INVALID_HANDLE_VALUE;
}

/* Returns TRUE while another browser holds the lock of the given instance. */
static gboolean
session_owner_running(const char *owner)
{
    HANDLE h = session_lock_open(owner, OPEN_EXISTING);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_SHARING_VIOLATION;
    CloseHandle(h);
    return FALSE;
}
#else
/* Takes this instance's lock; the kernel releases it when the process ends. */
static gboolean
session_lock_take(void)
{
    char *path = session_path(g_owner, NS_SESSION_LOCK_SUFFIX);
    g_lock = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    g_free(path);
    if (g_lock < 0) return FALSE;
    if (flock(g_lock, LOCK_EX | LOCK_NB) == 0) return TRUE;
    close(g_lock);
    g_lock = -1;
    return FALSE;
}

static void
session_lock_release(void)
{
    if (g_lock < 0) return;
    char *path = session_path(g_owner, NS_SESSION_LOCK_SUFFIX);
    g_unlink(path);
    g_free(path);
    close(g_lock);
    g_lock = -1;
}

/* Returns TRUE while another browser holds the lock of the given instance;
 * removes the lock file of one that no longer runs. */
static gboolean
session_owner_running(const char *owner)
{
    char *path = session_path(owner, NS_SESSION_LOCK_SUFFIX);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    gboolean running;
    if (fd < 0) {
        running = errno != ENOENT;
    } else {
        running = flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
        if (!running) g_unlink(path);
        close(fd);
    }
    g_free(path);
    return running;
}
#endif

/* Stops marking this browser's page as restored once it has run for a minute. */
static gboolean
session_settled_cb(gpointer data)
{
    (void)data;
    g_settle_source = 0;
    g_resumed = FALSE;
    return G_SOURCE_REMOVE;
}

/* Takes this browser's lock; without it nothing is recorded, so no other
 * browser can mistake this one for a crashed one. */
gboolean
ns_session_file_open(void)
{
    if (g_owner) return TRUE;
    char *dir = session_dir();
    g_mkdir_with_parents(dir, 0700);
    g_free(dir);
    g_owner = g_uuid_string_random();
    if (session_lock_take()) return TRUE;
    g_clear_pointer(&g_owner, g_free);
    return FALSE;
}

/* Returns the instance ids of every session file whose browser no longer runs. */
static GPtrArray *
session_crashed_owners(void)
{
    GPtrArray *owners = g_ptr_array_new_with_free_func(g_free);
    char *dir = session_dir();
    GDir *d = g_dir_open(dir, 0, NULL);
    g_free(dir);
    if (!d) return owners;
    const char *name;
    while ((name = g_dir_read_name(d))) {
        if (!g_str_has_prefix(name, NS_SESSION_FILE_PREFIX) ||
            !g_str_has_suffix(name, NS_SESSION_URL_SUFFIX))
            continue;
        char *owner = g_strndup(name + strlen(NS_SESSION_FILE_PREFIX),
                                strlen(name) - strlen(NS_SESSION_FILE_PREFIX) -
                                strlen(NS_SESSION_URL_SUFFIX));
        if (g_uuid_string_is_valid(owner) && strcmp(owner, g_owner) != 0)
            g_ptr_array_add(owners, owner);
        else
            g_free(owner);
    }
    g_dir_close(d);
    for (guint i = owners->len; i > 0; i--)
        if (session_owner_running(g_ptr_array_index(owners, i - 1)))
            g_ptr_array_remove_index(owners, i - 1);
    return owners;
}

/* Reads and removes a crashed browser's page; a page that was itself restored
 * less than a minute before the crash is dropped instead of restored again. */
static char *
session_take_page(const char *owner, gint64 *mtime)
{
    char *path = session_path(owner, NS_SESSION_URL_SUFFIX);
    GStatBuf st;
    char *contents = NULL;
    char *url = NULL;
    if (g_stat(path, &st) == 0 &&
        g_file_get_contents(path, &contents, NULL, NULL)) {
        char **lines = g_strsplit(contents, "\n", 3);
        gboolean resumed = lines[0] && lines[1] &&
                           strcmp(lines[1], NS_SESSION_RESUMED_LINE) == 0;
        if (lines[0] && *lines[0] && !resumed) {
            url = g_strdup(lines[0]);
            *mtime = (gint64)st.st_mtime;
        }
        g_strfreev(lines);
        g_free(contents);
    }
    g_unlink(path);
    g_free(path);
    return url;
}

/* Returns the page of the browser that crashed most recently, or NULL, and
 * clears every crashed browser's session file. */
char *
ns_session_file_take_crashed_url(void)
{
    if (!g_owner) return NULL;
    GPtrArray *owners = session_crashed_owners();
    char *best = NULL;
    gint64 best_mtime = 0;
    for (guint i = 0; i < owners->len; i++) {
        gint64 mtime = 0;
        char *url = session_take_page(g_ptr_array_index(owners, i), &mtime);
        if (url && (!best || mtime > best_mtime)) {
            g_free(best);
            best = url;
            best_mtime = mtime;
        } else {
            g_free(url);
        }
    }
    g_ptr_array_unref(owners);
    return best;
}

/* Marks this browser as showing a restored page for its first minute, so a
 * second crash in that time does not restore the same page again. */
void
ns_session_file_restored(const char *url)
{
    if (!g_owner) return;
    g_resumed = TRUE;
    if (g_settle_source)
        g_source_remove(g_settle_source);
    g_settle_source = g_timeout_add_seconds(NS_SESSION_SETTLE_S,
                                            session_settled_cb, NULL);
    ns_session_file_write(url);
}

/* Records the page this browser would reopen after a crash ("" for none). */
void
ns_session_file_write(const char *url)
{
    if (!g_owner) return;
    char *path = session_path(g_owner, NS_SESSION_URL_SUFFIX);
    char *contents = g_strconcat(url ? url : "", "\n",
                                 g_resumed ? NS_SESSION_RESUMED_LINE "\n" : "",
                                 NULL);
    g_file_set_contents(path, contents, -1, NULL);
    g_free(contents);
    g_free(path);
}

/* Clean exit: removes this browser's session file and releases its lock. */
void
ns_session_file_close(void)
{
    if (!g_owner) return;
    if (g_settle_source) {
        g_source_remove(g_settle_source);
        g_settle_source = 0;
    }
    char *path = session_path(g_owner, NS_SESSION_URL_SUFFIX);
    g_unlink(path);
    g_free(path);
    session_lock_release();
    g_clear_pointer(&g_owner, g_free);
    g_resumed = FALSE;
}
