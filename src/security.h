/* Northstar Web Browser — security API: refuse-root, OS sandboxes, CSPRNG, SRI, download origin.
 * Also env flags, the sandbox-writable downloads dir and the tool-mode switch for test hooks.
 * Copyright 2026 Andreas Røsdal
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef NS_SECURITY_H
#define NS_SECURITY_H

#include <gio/gio.h>

G_BEGIN_DECLS

const char *ns_security_downloads_dir(void);

/* A boolean environment switch: set to anything other than "", "0",
 * "false", "no" or "off" (so NS_NO_SANDBOX=0 keeps the sandbox on). */
gboolean ns_env_flag(const char *name);

/* Headless/tooling runs (WPT, --dump, ...) may honour test-only hooks such
 * as NS_CAMERA_ALLOW and NS_EARLY_JS_FILE; the interactive browser never
 * does. */
void     ns_security_set_tool_mode(gboolean on);
gboolean ns_security_tool_mode(void);

gboolean ns_security_refuse_root(void);

void ns_security_sandbox_init(const char *self_exe);

/* TRUE when the sandbox also refuses reads outside the folders it grants
 * (Landlock on Linux), so an unreadable local file may be its doing. */
gboolean    ns_security_sandbox_limits_reads(void);
/* The download directory, when that sandbox lets the browser read it. */
const char *ns_security_sandbox_readable_downloads(void);

void ns_security_add_writable_dir(const char *dir);

void ns_security_allow_gpu_devices(void);

void ns_security_seccomp_init(void);
/* gpu_driver: the thread will run a GPU driver (WebGL), so executable
 * mappings and memfds stay allowed; new UNIX sockets are refused either way. */
void ns_security_deny_exec_memory(gboolean whole_process, gboolean gpu_driver);

/* Applies the content-thread filter, without the GPU exception, to the
 * calling thread; does nothing the second time. */
void ns_security_confine_content_thread(void);

/* g_task_run_in_thread() for work on untrusted data: runs func on a thread
 * that only does such work and is confined.  GLib's own pool is shared with
 * the toolkit and its threads descend from the unconfined main thread. */
void ns_security_run_content_task(GTask *task, GTaskThreadFunc func);

void ns_security_win32_mitigations_init(gboolean interactive);

gboolean ns_security_csprng_fill(void *buf, gsize len);

gboolean ns_digest_b64_matches(GChecksumType type, const char *want_b64,
                               gsize want_len, const void *body,
                               gsize body_len, gboolean allow_b64url);
gboolean ns_security_sri_check(const char *integrity_attr,
                               const void *body,
                               gsize       body_len);

/* TRUE if the attribute names a hash that ns_security_sri_check() checks.
 * Such a resource of another origin must also be shared with the document
 * (CORS): whether it loads tells the page whether the hash matched. */
gboolean ns_security_sri_present(const char *integrity_attr);

void ns_security_mark_download_origin(const char *path, const char *url);

/* chmod() for one of the browser's own files or directories, done through a
 * descriptor: the Linux sandbox refuses changing permissions by path, which
 * could name any file of the user's. */
void ns_security_chmod(const char *path, int mode);

void ns_security_harden_allocator(void);

G_END_DECLS

#endif
