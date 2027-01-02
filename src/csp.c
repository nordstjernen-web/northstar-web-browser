/* Northstar Web Browser — Content-Security-Policy parsing and source-list matching.
 * Directive fallback, nonces, hashes, strict-dynamic, unsafe-eval/inline and frame-ancestors.
 * Copyright 2026 Andreas Røsdal
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "csp.h"

#include <string.h>

#include "net.h"
#include "security.h"

typedef struct {
    GPtrArray *sources[NS_CSP_KIND_COUNT];
    gboolean   set[NS_CSP_KIND_COUNT];
    GPtrArray *script_attr;
} ns_csp_policy;

struct ns_csp {
    GPtrArray *policies;
};

static gboolean
policy_frame_ancestors_allows(const ns_csp_policy *p,
                              const char *parent_url,
                              const char *document_url);

/* Maps a CSP directive name to its kind; NS_CSP_KIND_COUNT if unsupported. */
static ns_csp_kind
directive_kind(const char *name)
{
    static const struct { const char *name; ns_csp_kind kind; } map[] = {
        { "default-src",     NS_CSP_DEFAULT },
        { "script-src",      NS_CSP_SCRIPT },
        { "style-src",       NS_CSP_STYLE },
        { "img-src",         NS_CSP_IMG },
        { "media-src",       NS_CSP_MEDIA },
        { "connect-src",     NS_CSP_CONNECT },
        { "font-src",        NS_CSP_FONT },
        { "frame-src",       NS_CSP_FRAME },
        { "child-src",       NS_CSP_CHILD },
        { "worker-src",      NS_CSP_WORKER },
        { "frame-ancestors", NS_CSP_FRAME_ANCESTORS },
        { "object-src",      NS_CSP_OBJECT },
        { "base-uri",        NS_CSP_BASE_URI },
        { "form-action",     NS_CSP_FORM_ACTION },
    };
    for (gsize i = 0; i < G_N_ELEMENTS(map); i++)
        if (g_ascii_strcasecmp(name, map[i].name) == 0) return map[i].kind;
    return NS_CSP_KIND_COUNT;
}

/* Keywords ('self', 'none', 'unsafe-inline', ...) and the 'nonce-' /
 * 'shaNNN-' prefixes are ASCII case-insensitive; the nonce and hash values
 * themselves are not.  Lower-case the keyword part once at parse time so
 * every later comparison can stay exact. */
static char *
csp_normalize_source(const char *t)
{
    char *out = g_strdup(t);
    if (out[0] != '\'') return out;
    char *dash = NULL;
    if (g_ascii_strncasecmp(out, "'nonce-", 7) == 0 ||
        g_ascii_strncasecmp(out, "'sha256-", 8) == 0 ||
        g_ascii_strncasecmp(out, "'sha384-", 8) == 0 ||
        g_ascii_strncasecmp(out, "'sha512-", 8) == 0)
        dash = strchr(out, '-');
    for (char *c = out; *c && (!dash || c < dash); c++)
        *c = g_ascii_tolower(*c);
    return out;
}

/* Parses one serialized policy; first occurrence of a directive wins, -elem as fallback. */
static ns_csp_policy *
policy_parse(const char *policy_text)
{
    ns_csp_policy *p = g_new0(ns_csp_policy, 1);
    GPtrArray *script_elem = NULL, *style_elem = NULL;
    char **clauses = g_strsplit(policy_text, ";", -1);
    for (int i = 0; clauses[i]; i++) {
        char *clause = g_strstrip(clauses[i]);
        if (!*clause) continue;
        /* A policy in a <meta> can have line breaks between its words. */
        char **toks = g_strsplit_set(clause, " \t\n\r\f", -1);
        if (!toks || !toks[0]) { g_strfreev(toks); continue; }
        ns_csp_kind k = directive_kind(toks[0]);
        /* script-src-elem / style-src-elem: script and style elements are
         * not told apart from other script and style loads here, so the
         * -elem list governs them all when there is no script-src /
         * style-src.  Ignoring it would fall back to default-src, or to no
         * restriction at all. */
        GPtrArray **elem = NULL;
        if (g_ascii_strcasecmp(toks[0], "script-src-elem") == 0)
            elem = &script_elem;
        else if (g_ascii_strcasecmp(toks[0], "style-src-elem") == 0)
            elem = &style_elem;
        /* script-src-attr governs inline event handlers only, ahead of
         * script-src and default-src. */
        if (g_ascii_strcasecmp(toks[0], "script-src-attr") == 0)
            elem = &p->script_attr;
        if (elem && !*elem) {
            *elem = g_ptr_array_new_with_free_func(g_free);
            for (int j = 1; toks[j]; j++) {
                char *t = g_strstrip(toks[j]);
                if (*t) g_ptr_array_add(*elem, csp_normalize_source(t));
            }
            g_strfreev(toks);
            continue;
        }
        if (k == NS_CSP_KIND_COUNT || p->set[k]) { g_strfreev(toks); continue; }
        p->set[k] = TRUE;
        if (!p->sources[k])
            p->sources[k] = g_ptr_array_new_with_free_func(g_free);
        for (int j = 1; toks[j]; j++) {
            char *t = g_strstrip(toks[j]);
            if (!*t) continue;
            g_ptr_array_add(p->sources[k], csp_normalize_source(t));
        }
        g_strfreev(toks);
    }
    g_strfreev(clauses);
    struct { GPtrArray *list; ns_csp_kind kind; } elems[] = {
        { script_elem, NS_CSP_SCRIPT }, { style_elem, NS_CSP_STYLE },
    };
    for (gsize i = 0; i < G_N_ELEMENTS(elems); i++) {
        if (!elems[i].list) continue;
        if (p->set[elems[i].kind]) {
            g_ptr_array_free(elems[i].list, TRUE);
            continue;
        }
        p->set[elems[i].kind] = TRUE;
        p->sources[elems[i].kind] = elems[i].list;
    }
    return p;
}

static void
policy_free(ns_csp_policy *p)
{
    if (!p) return;
    for (int i = 0; i < NS_CSP_KIND_COUNT; i++)
        if (p->sources[i]) g_ptr_array_free(p->sources[i], TRUE);
    if (p->script_attr) g_ptr_array_free(p->script_attr, TRUE);
    g_free(p);
}

/* Parses a comma-separated CSP header into policies; NULL if empty. */
ns_csp *
ns_csp_parse(const char *header_value)
{
    if (!header_value || !*header_value) return NULL;
    ns_csp *csp = g_new0(ns_csp, 1);
    csp->policies = g_ptr_array_new_with_free_func((GDestroyNotify)policy_free);
    char **policies = g_strsplit(header_value, ",", -1);
    for (int i = 0; policies[i]; i++) {
        char *ptext = g_strstrip(policies[i]);
        if (!*ptext) continue;
        g_ptr_array_add(csp->policies, policy_parse(ptext));
    }
    g_strfreev(policies);
    if (csp->policies->len == 0) {
        g_ptr_array_free(csp->policies, TRUE);
        g_free(csp);
        return NULL;
    }
    return csp;
}

void
ns_csp_free(ns_csp *csp)
{
    if (!csp) return;
    g_ptr_array_free(csp->policies, TRUE);
    g_free(csp);
}

/* Deep-copies a parsed policy. */
static ns_csp_policy *
policy_copy(const ns_csp_policy *src)
{
    ns_csp_policy *p = g_new0(ns_csp_policy, 1);
    for (int k = 0; k < NS_CSP_KIND_COUNT; k++) {
        p->set[k] = src->set[k];
        if (!src->sources[k]) continue;
        p->sources[k] = g_ptr_array_new_full(src->sources[k]->len, g_free);
        for (guint i = 0; i < src->sources[k]->len; i++)
            g_ptr_array_add(p->sources[k],
                            g_strdup(g_ptr_array_index(src->sources[k], i)));
    }
    if (src->script_attr) {
        p->script_attr = g_ptr_array_new_full(src->script_attr->len, g_free);
        for (guint i = 0; i < src->script_attr->len; i++)
            g_ptr_array_add(p->script_attr,
                            g_strdup(g_ptr_array_index(src->script_attr, i)));
    }
    return p;
}

/* Deep-copies a CSP policy list; caller frees. */
ns_csp *
ns_csp_copy(const ns_csp *csp)
{
    if (!csp || !csp->policies) return NULL;
    ns_csp *copy = g_new0(ns_csp, 1);
    copy->policies =
        g_ptr_array_new_with_free_func((GDestroyNotify)policy_free);
    for (guint i = 0; i < csp->policies->len; i++)
        g_ptr_array_add(copy->policies,
                        policy_copy(g_ptr_array_index(csp->policies, i)));
    return copy;
}

/* Moves all of src's policies into dst, leaving src empty. */
void
ns_csp_merge(ns_csp *dst, ns_csp *src)
{
    if (!dst || !src || !dst->policies || !src->policies) return;
    g_ptr_array_set_free_func(src->policies, NULL);
    for (guint i = 0; i < src->policies->len; i++)
        g_ptr_array_add(dst->policies, g_ptr_array_index(src->policies, i));
    g_ptr_array_set_size(src->policies, 0);
}


/* CSP scheme match, allowing http to match https and ws to match wss. */
static gboolean
scheme_matches(const char *src_scheme, gsize n, const char *res_scheme)
{
    gsize rn = strlen(res_scheme);
    if (rn > 0 && res_scheme[rn - 1] == ':') rn--;
    if (rn == n && g_ascii_strncasecmp(src_scheme, res_scheme, n) == 0)
        return TRUE;
    if (n == 4 && g_ascii_strncasecmp(src_scheme, "http", 4) == 0)
        return rn == 5 && g_ascii_strncasecmp(res_scheme, "https", 5) == 0;
    if (n == 2 && g_ascii_strncasecmp(src_scheme, "ws", 2) == 0)
        return rn == 3 && g_ascii_strncasecmp(res_scheme, "wss", 3) == 0;
    return FALSE;
}

/* True for network schemes that * and 'self' may match (http, https, ws, wss, ftp). */
static gboolean
is_network_scheme(const char *res_scheme)
{
    static const char *const ok[] = {
        "http:", "https:", "ws:", "wss:", "ftp:", NULL,
    };
    for (gsize i = 0; ok[i]; i++)
        if (g_ascii_strcasecmp(res_scheme, ok[i]) == 0)
            return TRUE;
    return FALSE;
}

/* Default port string for a scheme, or empty if none. */
static const char *
default_port_for_scheme(const char *scheme)
{
    if (!scheme) return "";
    gsize n = strlen(scheme);
    if (n > 0 && scheme[n - 1] == ':') n--;
    if ((n == 5 && g_ascii_strncasecmp(scheme, "https", 5) == 0) ||
        (n == 3 && g_ascii_strncasecmp(scheme, "wss",   3) == 0)) return "443";
    if ((n == 4 && g_ascii_strncasecmp(scheme, "http",  4) == 0) ||
        (n == 2 && g_ascii_strncasecmp(scheme, "ws",    2) == 0)) return "80";
    if  (n == 3 && g_ascii_strncasecmp(scheme, "ftp",   3) == 0)  return "21";
    return "";
}

/* CSP port-part match: *, explicit port, or the scheme's default port. */
static gboolean
csp_port_matches(const char *src_port, const char *res_port,
                 const char *res_scheme)
{
    if (src_port && strcmp(src_port, "*") == 0) return TRUE;
    if (!src_port || !*src_port) {
        if (!res_port || !*res_port) return TRUE;
        const char *d = default_port_for_scheme(res_scheme);
        return *d && strcmp(res_port, d) == 0;
    }
    const char *rp = (res_port && *res_port)
                     ? res_port : default_port_for_scheme(res_scheme);
    return *rp && strcmp(src_port, rp) == 0;
}

/* CSP path-part match: prefix for paths ending in /, exact otherwise. */
static gboolean
csp_path_matches(const char *src_path, const char *res_path)
{
    if (!src_path || !*src_path || strcmp(src_path, "/") == 0) return TRUE;
    const char *rp = (res_path && *res_path) ? res_path : "/";
    gsize slen = strlen(src_path);
    if (src_path[slen - 1] == '/') {
        return strncmp(rp, src_path, slen) == 0;
    }
    return strcmp(rp, src_path) == 0;
}

/* Matches a URL against a CSP source expression (keywords, scheme, host, port, path). */
static gboolean
source_matches(const char *src, const char *resource_url, const char *doc_url)
{
    if (!src || !*src || !resource_url) return FALSE;
    if (strcmp(src, "'none'") == 0) return FALSE;
    if (strcmp(src, "'unsafe-inline'") == 0 ||
        strcmp(src, "'unsafe-eval'") == 0   ||
        strcmp(src, "'strict-dynamic'") == 0)
        return FALSE;

    g_autoptr(ns_url_parts) res = ns_url_parts_new(resource_url);
    if (!res || !res->protocol || !*res->protocol || !res->hostname)
        return FALSE;
    const char *res_scheme = res->protocol;

    if (strcmp(src, "*") == 0)      return is_network_scheme(res_scheme);
    /* 'self' is the document's own network origin; blob:, data: and
     * filesystem: URLs need their scheme listed (CSP3), even though a
     * blob: URL carries its creator's origin. */
    if (strcmp(src, "'self'") == 0)
        return is_network_scheme(res_scheme) &&
               ns_url_same_origin(resource_url, doc_url);

    gsize src_len = strlen(src);
    if (src[src_len - 1] == ':' && !strchr(src, '/') &&
        strchr(src, ':') == src + src_len - 1)
        return scheme_matches(src, src_len - 1, res_scheme);

    const char *scheme_sep = strstr(src, "://");
    const char *src_host_start = scheme_sep ? scheme_sep + 3 : src;
    if (scheme_sep &&
        !scheme_matches(src, (gsize)(scheme_sep - src), res_scheme))
        return FALSE;

    if (!scheme_sep) {
        g_autoptr(ns_url_parts) docp = doc_url ? ns_url_parts_new(doc_url) : NULL;
        const char *doc_scheme = (docp && docp->protocol) ? docp->protocol : NULL;
        if (doc_scheme && *doc_scheme) {
            gboolean scheme_ok =
                g_ascii_strcasecmp(res_scheme, doc_scheme) == 0 ||
                (g_ascii_strcasecmp(doc_scheme, "http:") == 0 &&
                 g_ascii_strcasecmp(res_scheme, "https:") == 0) ||
                (g_ascii_strcasecmp(doc_scheme, "ws:") == 0 &&
                 g_ascii_strcasecmp(res_scheme, "wss:") == 0);
            if (!scheme_ok) return FALSE;
        } else if (!is_network_scheme(res_scheme)) {
            return FALSE;
        }
    }

    const char *port_p = strchr(src_host_start, ':');
    const char *path_p = strchr(src_host_start, '/');
    const char *host_end = src_host_start + strlen(src_host_start);
    if (port_p && (!path_p || port_p < path_p)) host_end = port_p;
    else if (path_p)                            host_end = path_p;

    gsize host_len = (gsize)(host_end - src_host_start);
    if (host_len == 0) return FALSE;
    gboolean host_ok;
    if (host_len == 1 && *src_host_start == '*') {
        host_ok = TRUE;
    } else if (host_len >= 2 && strncmp(src_host_start, "*.", 2) == 0) {
        const char *suffix = src_host_start + 1;
        gsize sfx_len = host_len - 1;
        gsize rh_len  = strlen(res->hostname);
        host_ok = rh_len > sfx_len &&
             g_ascii_strncasecmp(res->hostname + rh_len - sfx_len, suffix,
                                 sfx_len) == 0;
    } else {
        host_ok = strlen(res->hostname) == host_len &&
             g_ascii_strncasecmp(res->hostname, src_host_start, host_len) == 0;
    }
    if (!host_ok) return FALSE;

    g_autofree char *src_port = NULL;
    if (port_p && (!path_p || port_p < path_p)) {
        const char *pe = path_p ? path_p : src + strlen(src);
        src_port = g_strndup(port_p + 1, (gsize)(pe - port_p - 1));
    }
    if (!csp_port_matches(src_port, res->port, res_scheme))
        return FALSE;

    const char *src_path = path_p ? path_p : NULL;
    if (!csp_path_matches(src_path, res->pathname)) return FALSE;

    return TRUE;
}

static gboolean list_has_token(const GPtrArray *list, const char *tok);

/* Checks one policy for a fetch, with directive fallback, nonces and strict-dynamic. */
static gboolean
policy_allows_with_nonce(const ns_csp_policy *p, ns_csp_kind kind,
                         const char *resource_url, const char *document_url,
                         const char *nonce, gboolean parser_inserted)
{
    if (kind == NS_CSP_FRAME_ANCESTORS)
        return policy_frame_ancestors_allows(p, resource_url, document_url);

    ns_csp_kind eff = kind;
    if (!p->set[eff]) {
        if (kind == NS_CSP_BASE_URI || kind == NS_CSP_FORM_ACTION)
            return TRUE;
        else if (kind == NS_CSP_WORKER && p->set[NS_CSP_CHILD])
            eff = NS_CSP_CHILD;
        else if (kind == NS_CSP_WORKER && p->set[NS_CSP_SCRIPT])
            eff = NS_CSP_SCRIPT;
        else if (kind == NS_CSP_FRAME && p->set[NS_CSP_CHILD])
            eff = NS_CSP_CHILD;
        else if (p->set[NS_CSP_DEFAULT])
            eff = NS_CSP_DEFAULT;
        else
            return TRUE;
    }
    GPtrArray *list = p->sources[eff];
    if (!list || list->len == 0) return FALSE;
    gboolean script_like = (kind == NS_CSP_SCRIPT ||
                            (kind == NS_CSP_DEFAULT && eff == NS_CSP_DEFAULT));
    gboolean strict_dynamic = script_like &&
                              list_has_token(list, "'strict-dynamic'");
    for (guint i = 0; i < list->len; i++) {
        const char *s = g_ptr_array_index(list, i);
        if (strcmp(s, "'strict-dynamic'") == 0) continue;
        if (nonce && g_str_has_prefix(s, "'nonce-")) {
            gsize slen = strlen(s);
            if (slen > 8 && s[slen - 1] == '\'') {
                gsize want_len = slen - 8;
                if (strlen(nonce) == want_len &&
                    strncmp(s + 7, nonce, want_len) == 0)
                    return TRUE;
            }
            continue;
        }
        if (strict_dynamic) continue;
        if (source_matches(s, resource_url, document_url)) return TRUE;
    }
    if (strict_dynamic && !parser_inserted)
        return TRUE;
    return FALSE;
}

gboolean
ns_csp_allows(const ns_csp *csp, ns_csp_kind kind,
              const char *resource_url, const char *document_url)
{
    return ns_csp_allows_with_nonce(csp, kind, resource_url, document_url,
                                    NULL, TRUE);
}

/* True if every policy allows the resource for the directive kind. */
gboolean
ns_csp_allows_with_nonce(const ns_csp *csp, ns_csp_kind kind,
                         const char *resource_url, const char *document_url,
                         const char *nonce, gboolean parser_inserted)
{
    if (!csp || !resource_url) return TRUE;
    if (kind >= NS_CSP_KIND_COUNT) return TRUE;
    for (guint i = 0; i < csp->policies->len; i++) {
        const ns_csp_policy *p = g_ptr_array_index(csp->policies, i);
        if (!policy_allows_with_nonce(p, kind, resource_url, document_url,
                                      nonce, parser_inserted))
            return FALSE;
    }
    return TRUE;
}

/* Directive governing scripts in a policy: script-src, else default-src. */
static ns_csp_kind
inline_script_kind(const ns_csp_policy *p)
{
    if (p->set[NS_CSP_SCRIPT])  return NS_CSP_SCRIPT;
    if (p->set[NS_CSP_DEFAULT]) return NS_CSP_DEFAULT;
    return NS_CSP_KIND_COUNT;
}

static gboolean
list_has_token(const GPtrArray *list, const char *tok)
{
    if (!list) return FALSE;
    for (guint i = 0; i < list->len; i++)
        if (strcmp(g_ptr_array_index(list, i), tok) == 0) return TRUE;
    return FALSE;
}

/* True if a source list contains a nonce or hash source. */
static gboolean
list_has_nonce_or_hash(const GPtrArray *list)
{
    if (!list) return FALSE;
    for (guint i = 0; i < list->len; i++) {
        const char *s = g_ptr_array_index(list, i);
        if (g_str_has_prefix(s, "'nonce-") ||
            g_str_has_prefix(s, "'sha256-") ||
            g_str_has_prefix(s, "'sha384-") ||
            g_str_has_prefix(s, "'sha512-"))
            return TRUE;
    }
    return FALSE;
}

static gboolean
list_has_nonce(const GPtrArray *list)
{
    for (guint i = 0; list && i < list->len; i++)
        if (g_str_has_prefix(g_ptr_array_index(list, i), "'nonce-"))
            return TRUE;
    return FALSE;
}

/* True if a 'shaNNN-...' source matches the body's digest (base64 or base64url). */
static gboolean
hash_token_matches(const char *src, const char *body, gsize body_len)
{
    GChecksumType type;
    const char *b64;
    if (g_str_has_prefix(src, "'sha256-")) { type = G_CHECKSUM_SHA256; b64 = src + 8; }
    else if (g_str_has_prefix(src, "'sha384-")) { type = G_CHECKSUM_SHA384; b64 = src + 8; }
    else if (g_str_has_prefix(src, "'sha512-")) { type = G_CHECKSUM_SHA512; b64 = src + 8; }
    else return FALSE;
    gsize b64_len = strlen(b64);
    if (b64_len < 2 || b64[b64_len - 1] != '\'') return FALSE;
    return ns_digest_b64_matches(type, b64, b64_len - 1, body, body_len, TRUE);
}

/* Checks an inline script against one policy via nonce, hash or 'unsafe-inline'. */
static gboolean
policy_inline_script_allowed(const ns_csp_policy *p,
                             const char *body, gsize body_len,
                             const char *nonce)
{
    ns_csp_kind k = inline_script_kind(p);
    if (k == NS_CSP_KIND_COUNT) return TRUE;
    const GPtrArray *list = p->sources[k];
    if (!list) return FALSE;

    if (nonce && *nonce) {
        char *want = g_strdup_printf("'nonce-%s'", nonce);
        gboolean ok = list_has_token(list, want);
        g_free(want);
        if (ok) return TRUE;
    }
    if (body && body_len > 0) {
        for (guint i = 0; i < list->len; i++) {
            const char *s = g_ptr_array_index(list, i);
            if (hash_token_matches(s, body, body_len)) return TRUE;
        }
    }
    if (list_has_token(list, "'strict-dynamic'")) return FALSE;
    if (list_has_nonce_or_hash(list)) return FALSE;
    return list_has_token(list, "'unsafe-inline'");
}

gboolean
ns_csp_script_nonce_valid(const ns_csp *csp, const char *nonce)
{
    if (!csp || !nonce || !*nonce) return FALSE;
    g_autofree char *want = g_strdup_printf("'nonce-%s'", nonce);
    gboolean any = FALSE;
    for (guint i = 0; i < csp->policies->len; i++) {
        const ns_csp_policy *p = g_ptr_array_index(csp->policies, i);
        ns_csp_kind k = inline_script_kind(p);
        if (k == NS_CSP_KIND_COUNT || !list_has_nonce(p->sources[k])) continue;
        if (!list_has_token(p->sources[k], want)) return FALSE;
        any = TRUE;
    }
    return any;
}

/* Checks a module import URL, trusting what a nonced script imports. */
gboolean
ns_csp_allows_import(const ns_csp *csp, const char *resource_url,
                     const char *document_url, gboolean importer_nonced)
{
    if (!csp || !resource_url) return TRUE;
    for (guint i = 0; i < csp->policies->len; i++) {
        const ns_csp_policy *p = g_ptr_array_index(csp->policies, i);
        ns_csp_kind k = inline_script_kind(p);
        if (k == NS_CSP_KIND_COUNT) continue;
        /* Imported modules inherit the importing script's nonce, and
         * 'strict-dynamic' trusts whatever a script it let run loads.  A
         * script let in by its URL or hash passes nothing on: the import's
         * own URL must match. */
        if ((importer_nonced && list_has_nonce(p->sources[k])) ||
            list_has_token(p->sources[k], "'strict-dynamic'"))
            continue;
        if (!policy_allows_with_nonce(p, NS_CSP_SCRIPT, resource_url,
                                      document_url, NULL, FALSE))
            return FALSE;
    }
    return TRUE;
}

/* True unless some script policy lacks 'unsafe-eval'. */
gboolean
ns_csp_allows_eval(const ns_csp *csp)
{
    if (!csp) return TRUE;
    for (guint i = 0; i < csp->policies->len; i++) {
        const ns_csp_policy *p = g_ptr_array_index(csp->policies, i);
        ns_csp_kind k = inline_script_kind(p);
        if (k == NS_CSP_KIND_COUNT) continue;
        if (!list_has_token(p->sources[k], "'unsafe-eval'")) return FALSE;
    }
    return TRUE;
}

/* True if every policy allows the inline script body with this nonce. */
gboolean
ns_csp_inline_script_allowed(const ns_csp *csp,
                             const char *body, gsize body_len,
                             const char *nonce)
{
    if (!csp) return TRUE;
    for (guint i = 0; i < csp->policies->len; i++) {
        const ns_csp_policy *p = g_ptr_array_index(csp->policies, i);
        if (!policy_inline_script_allowed(p, body, body_len, nonce))
            return FALSE;
    }
    return TRUE;
}

/* Inline handlers need 'unsafe-inline' without nonces, hashes or strict-dynamic. */
static gboolean
policy_inline_event_handler_allowed(const ns_csp_policy *p)
{
    const GPtrArray *list = p->script_attr;
    if (!list) {
        ns_csp_kind k = inline_script_kind(p);
        if (k == NS_CSP_KIND_COUNT) return TRUE;
        list = p->sources[k];
    }
    if (!list) return FALSE;
    if (list_has_token(list, "'strict-dynamic'")) return FALSE;
    if (list_has_nonce_or_hash(list)) return FALSE;
    return list_has_token(list, "'unsafe-inline'");
}

/* True if every policy allows inline event handler attributes. */
gboolean
ns_csp_inline_event_handler_allowed(const ns_csp *csp)
{
    if (!csp) return TRUE;
    for (guint i = 0; i < csp->policies->len; i++) {
        const ns_csp_policy *p = g_ptr_array_index(csp->policies, i);
        if (!policy_inline_event_handler_allowed(p))
            return FALSE;
    }
    return TRUE;
}

/* Checks frame-ancestors against the embedding parent's URL. */
static gboolean
policy_frame_ancestors_allows(const ns_csp_policy *p,
                              const char *parent_url,
                              const char *document_url)
{
    if (!p || !p->set[NS_CSP_FRAME_ANCESTORS]) return TRUE;
    GPtrArray *list = p->sources[NS_CSP_FRAME_ANCESTORS];
    if (!list || list->len == 0) return FALSE;
    if (!parent_url) return TRUE;
    for (guint i = 0; i < list->len; i++) {
        const char *s = g_ptr_array_index(list, i);
        if (source_matches(s, parent_url, document_url)) return TRUE;
    }
    return FALSE;
}
