/* Northstar Web Browser — the page a browser reopens after the previous one crashed.
 * Copyright 2026 Andreas Røsdal
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef NS_GTK_SESSIONFILE_H
#define NS_GTK_SESSIONFILE_H

#include <glib.h>

G_BEGIN_DECLS

gboolean ns_session_file_open(void);
char    *ns_session_file_take_crashed_url(void);
void     ns_session_file_restored(const char *url);
void     ns_session_file_write(const char *url);
void     ns_session_file_close(void);

G_END_DECLS

#endif
