/*
 * libxup_vmconnect - hot-patch for Hyper-V VMConnect dynamic resize
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * xrdp's xup backend never sends a Save Session Info / INFOTYPE_LOGON PDU.
 * VMConnect only enables dynamic resizing after it receives one
 * (see https://github.com/neutrinolabs/xrdp/pull/3776).
 *
 * This shared object wraps the real libxup.so. xrdp loads it as a normal
 * backend module; after the session's mod_connect() succeeds (i.e. the user
 * has logged in and the Xorg session is up), it builds a TS_LOGON_INFO
 * payload and sends it through xrdp's own xrdp_rdp_init_data() /
 * xrdp_sec_send() path. If those internal symbols are unavailable, it falls
 * back to the server_session_info() callback installed by xrdp.
 *
 * The PDU is sent uncompressed with compressedLength=0, matching
 * [MS-RDPBCGR] 3.3.5.10.1 ("The contents of this PDU SHOULD NOT be
 * compressed") and the implementation in upstream PR #3776.
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config_ac.h"
#include "xup.h"
#include "xrdp_client_info.h"

/* ABI checks for the xrdp build this hook was written against
 * (xrdp 0.10.7, x86_64). Recompile and re-check if xrdp is upgraded. */
_Static_assert(sizeof(struct mod) == 10448,
               "unexpected struct mod size - xrdp ABI changed");
_Static_assert(offsetof(struct mod, server_session_info) == 1184,
               "unexpected server_session_info offset");
_Static_assert(offsetof(struct mod, wm) == 1616,
               "unexpected wm offset");
_Static_assert(offsetof(struct mod, client_info) == 3200,
               "unexpected client_info offset");
_Static_assert(sizeof(struct xrdp_client_info) == 7216,
               "unexpected struct xrdp_client_info size");

/* Prefix of struct xrdp_wm (xrdp/xrdp_types.h) */
struct wm_prefix
{
    void *pro_layer;
    void *screen;
    void *session;
};

/* Prefix of struct xrdp_session (libxrdp/libxrdpinc.h) */
struct session_prefix
{
    intptr_t id;
    void *trans;
    void *callback;
    int check_for_app_input;
    int _pad;
    void *rdp;
};

/* Prefix of struct xrdp_rdp (libxrdp/libxrdp.h) */
struct rdp_prefix
{
    int nonpaged;
    void *session;
    void *sec_layer;
    int share_id;
    int mcs_channel;
    struct xrdp_client_info client_info;
};

_Static_assert(offsetof(struct wm_prefix, session) == 16,
               "unexpected xrdp_wm layout");
_Static_assert(offsetof(struct session_prefix, rdp) == 32,
               "unexpected xrdp_session layout");
_Static_assert(offsetof(struct rdp_prefix, client_info) == 32,
               "unexpected xrdp_rdp layout");

#define INFOTYPE_LOGON            0x00000000u
#define INFOTYPE_LOGON_PLAINNOTIFY 0x00000002u
#define LOGON_INFO_BYTES          580

/* Linux usernames are short; the RDP logon-info UserName field is 512 bytes,
 * so 254 UTF-16 code units plus the delimiter/padding always fits. */
#define MAX_LOGON_UNITS 254

typedef tintptr(*real_mod_init_fn)(void);
typedef int (*real_mod_exit_fn)(tintptr);
typedef int (*real_mod_connect_fn)(struct mod *);
typedef int (*rdp_init_data_fn)(void *rdp, struct stream *s);
typedef int (*sec_send_fn)(void *sec_layer, struct stream *s, int chan);

static void *g_real_lib;
static real_mod_exit_fn g_real_mod_exit;
static real_mod_connect_fn g_real_mod_connect;
static rdp_init_data_fn g_rdp_init_data;
static sec_send_fn g_sec_send;
static int g_session_info_sent;

static void hook_log(const char *fmt, ...)
{
    const char *path;
    char line[768];
    int fd;
    int n;
    va_list ap;

    path = getenv("XRDP_VMCONNECT_LOG");
    if (path != NULL && strcmp(path, "none") == 0)
    {
        return;
    }
    if (path == NULL || path[0] == '\0')
    {
        path = "/tmp/xrdp-vmconnect.log";
    }

    fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0)
    {
        return;
    }

    n = snprintf(line, sizeof(line), "[pid %ld] ", (long)getpid());
    if (n < 0 || n >= (int)sizeof(line))
    {
        close(fd);
        return;
    }
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
    va_end(ap);

    n = (int)strlen(line);
    if (n > 0 && line[n - 1] != '\n')
    {
        line[n++] = '\n';
    }
    (void)write(fd, line, (size_t)n);
    close(fd);
}

/* Minimal UTF-8 -> UTF-16LE conversion. Invalid input maps to '?'. */
static size_t utf8_to_utf16le(uint16_t *dst, size_t dst_units,
                              const char *src)
{
    const unsigned char *p = (const unsigned char *)src;
    size_t out = 0;

    while (*p != '\0' && out < dst_units)
    {
        uint32_t cp;
        int extra;
        int i;

        if (p[0] < 0x80)
        {
            cp = p[0];
            extra = 0;
        }
        else if ((p[0] & 0xe0) == 0xc0)
        {
            cp = p[0] & 0x1f;
            extra = 1;
        }
        else if ((p[0] & 0xf0) == 0xe0)
        {
            cp = p[0] & 0x0f;
            extra = 2;
        }
        else if ((p[0] & 0xf8) == 0xf0)
        {
            cp = p[0] & 0x07;
            extra = 3;
        }
        else
        {
            cp = '?';
            extra = 0;
        }

        for (i = 1; i <= extra; i++)
        {
            if ((p[i] & 0xc0) != 0x80)
            {
                cp = '?';
                extra = 0;
                break;
            }
            cp = (cp << 6) | (p[i] & 0x3f);
        }

        p += 1 + extra;

        if (cp <= 0xffff)
        {
            dst[out++] = (uint16_t)cp;
        }
        else if (out + 2 <= dst_units)
        {
            cp -= 0x10000;
            dst[out++] = (uint16_t)(0xd800 | (cp >> 10));
            dst[out++] = (uint16_t)(0xdc00 | (cp & 0x3ff));
        }
        else
        {
            break;
        }
    }
    return out;
}

static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

/* Send the PDU ourselves so compressedLength can be set to 0.
 * This mirrors xrdp_rdp_send_data_from_channel() with compression disabled,
 * plus the clen fix from upstream PR #3776. */
static int send_session_info_pdu(struct rdp_prefix *rdp,
                                 const uint8_t *data, int bytes)
{
    struct stream *s;
    int len;
    int pdulen;
    int dlen;
    int rv;

    make_stream(s);
    init_stream(s, 8192);
    if (g_rdp_init_data(rdp, s) != 0)
    {
        free_stream(s);
        return 1;
    }
    if (s_rem_out(s) < bytes)
    {
        hook_log("stream overflow building session info");
        free_stream(s);
        return 1;
    }

    memcpy(s->p, data, (size_t)bytes);
    s->p += bytes;
    s_mark_end(s);

    s_pop_layer(s, rdp_hdr);
    len = (int)(s->end - s->p);
    pdulen = len;
    dlen = len;

    /* TS_SHARECONTROLHEADER */
    out_uint16_le(s, pdulen);
    out_uint16_le(s, 0x10 | PDUTYPE_DATAPDU);
    out_uint16_le(s, rdp->mcs_channel);
    /* TS_SHAREDATAHEADER */
    out_uint32_le(s, rdp->share_id);
    out_uint8(s, 0);                    /* pad */
    out_uint8(s, 1);                    /* streamID */
    out_uint16_le(s, dlen);             /* uncompressedLength */
    out_uint8(s, RDP_DATA_PDU_LOGON);   /* PDUTYPE2_SAVE_SESSION_INFO */
    out_uint8(s, 0);                    /* compressedType */
    out_uint16_le(s, 0);                /* compressedLength MUST be 0 */

    rv = g_sec_send(rdp->sec_layer, s, MCS_GLOBAL_CHANNEL);
    free_stream(s);
    return rv;
}

static int send_session_info_raw(struct mod *m, const uint8_t *data, int bytes)
{
    struct wm_prefix *wm;
    struct session_prefix *session;
    struct rdp_prefix *rdp;
    int saved_compression;
    int rv;

    wm = (struct wm_prefix *)(uintptr_t)m->wm;
    if (wm == NULL || wm->session == NULL)
    {
        hook_log("no wm/session yet, sending via callback as-is");
        return m->server_session_info(m, (const char *)data, bytes);
    }

    session = wm->session;
    rdp = (struct rdp_prefix *)session->rdp;
    if (rdp == NULL ||
            rdp->client_info.size != (int)sizeof(struct xrdp_client_info))
    {
        hook_log("rdp/client_info layout check failed, sending as-is");
        return m->server_session_info(m, (const char *)data, bytes);
    }

    if (g_rdp_init_data != NULL && g_sec_send != NULL)
    {
        hook_log("sending via direct xrdp_rdp_init_data/xrdp_sec_send path");
        return send_session_info_pdu(rdp, data, bytes);
    }

    hook_log("direct send symbols unavailable; falling back to callback");
    saved_compression = rdp->client_info.rdp_compression;
    rdp->client_info.rdp_compression = 0;
    rv = m->server_session_info(m, (const char *)data, bytes);
    rdp->client_info.rdp_compression = saved_compression;
    return rv;
}

static void send_logon_info(struct mod *m)
{
    uint8_t payload[LOGON_INFO_BYTES];
    uint16_t units[MAX_LOGON_UNITS];
    const char *user;
    size_t user_units;
    size_t i;
    int rv;

    if (g_session_info_sent)
    {
        return;
    }
    if (m->server_session_info == NULL &&
            (g_rdp_init_data == NULL || g_sec_send == NULL))
    {
        hook_log("no usable send path, cannot send logon info");
        return;
    }

    user = m->username;
    if (user[0] == '\0')
    {
        user = m->client_info.username;
    }

    memset(payload, 0, sizeof(payload));
    if (user[0] == '\0')
    {
        put_u32le(payload, INFOTYPE_LOGON_PLAINNOTIFY);
        user_units = 0;
        user = "(empty)";
    }
    else
    {
        user_units = utf8_to_utf16le(units, MAX_LOGON_UNITS, user);

        put_u32le(payload + 0, INFOTYPE_LOGON);
        put_u32le(payload + 4, 2);      /* cbDomain: empty UTF-16 string */
        put_u32le(payload + 60,
                  (uint32_t)(user_units * 2 + 2)); /* cbUserName */
        for (i = 0; i < user_units; i++)
        {
            payload[64 + i * 2] = (uint8_t)(units[i] & 0xff);
            payload[65 + i * 2] = (uint8_t)(units[i] >> 8);
        }
        /* UserName is NUL-terminated and zero padded, delimiter included */
        put_u32le(payload + 576, 0);    /* SessionId */
    }

    hook_log("sending Save Session Info (user='%s', units=%zu, "
             "vmconnect=%d, compression=%d)",
             user, user_units, m->client_info.vmconnect,
             m->client_info.rdp_compression);

    rv = send_session_info_raw(m, payload, (int)sizeof(payload));
    if (rv == 0)
    {
        g_session_info_sent = 1;
        hook_log("Save Session Info sent successfully");
    }
    else
    {
        hook_log("Save Session Info send failed (rv=%d)", rv);
    }
}

static int hook_mod_connect(struct mod *m)
{
    int rv;

    hook_log("mod_connect: calling real libxup connect");
    rv = g_real_mod_connect(m);
    if (rv != 0)
    {
        hook_log("real mod_connect failed (rv=%d), not sending logon info", rv);
        return rv;
    }

    hook_log("real mod_connect succeeded; sending logon notification");
    send_logon_info(m);
    return 0;
}

static void *open_real_lib(void)
{
    const char *path;
    static char derived[PATH_MAX];
    void *handle;
    Dl_info info;

    path = getenv("XRDP_XUP_REAL");
    if (path == NULL || path[0] == '\0')
    {
        path = "/usr/lib/x86_64-linux-gnu/xrdp/libxup.so";
        if (dladdr((void *)(uintptr_t)mod_init, &info) != 0 &&
                info.dli_fname != NULL)
        {
            char *copy = strdup(info.dli_fname);
            if (copy != NULL)
            {
                snprintf(derived, sizeof(derived), "%s/libxup.so",
                         dirname(copy));
                free(copy);
                path = derived;
            }
        }
    }

    handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (handle == NULL)
    {
        hook_log("failed to open real backend '%s': %s", path, dlerror());
        return 0;
    }
    hook_log("opened real backend '%s'", path);
    return handle;
}

__attribute__((visibility("default")))
tintptr mod_init(void)
{
    real_mod_init_fn real_init;
    struct mod *m;

    if (g_real_lib == NULL)
    {
        g_real_lib = open_real_lib();
        if (g_real_lib == NULL)
        {
            return 0;
        }
        g_real_mod_exit = (real_mod_exit_fn)dlsym(g_real_lib, "mod_exit");
        if (g_real_mod_exit == NULL)
        {
            hook_log("real backend has no mod_exit");
            return 0;
        }

        g_rdp_init_data = (rdp_init_data_fn)dlsym(RTLD_DEFAULT,
                                                  "xrdp_rdp_init_data");
        g_sec_send = (sec_send_fn)dlsym(RTLD_DEFAULT, "xrdp_sec_send");
        if (g_rdp_init_data == NULL || g_sec_send == NULL)
        {
            hook_log("direct send symbols not found; "
                     "will use the callback fallback");
        }
    }

    real_init = (real_mod_init_fn)dlsym(g_real_lib, "mod_init");
    if (real_init == NULL)
    {
        hook_log("real backend has no mod_init");
        return 0;
    }

    m = (struct mod *)(uintptr_t)real_init();
    if (m == NULL)
    {
        hook_log("real mod_init returned NULL");
        return 0;
    }

    g_real_mod_connect = m->mod_connect;
    if (g_real_mod_connect == NULL)
    {
        hook_log("real module has no mod_connect");
        return (tintptr)(uintptr_t)m;
    }

    if (m->size != (int)sizeof(struct mod) ||
            m->version != CURRENT_MOD_VER)
    {
        hook_log("unexpected backend interface (size=%d version=%d, "
                 "expected %zu/%d); leaving it unhooked",
                 m->size, m->version, sizeof(struct mod), CURRENT_MOD_VER);
        return (tintptr)(uintptr_t)m;
    }

    m->mod_connect = hook_mod_connect;
    g_session_info_sent = 0;
    hook_log("hook installed (module size=%d version=%d)", m->size,
             m->version);
    return (tintptr)(uintptr_t)m;
}

__attribute__((visibility("default")))
int mod_exit(tintptr handle)
{
    if (g_real_mod_exit != NULL)
    {
        return g_real_mod_exit(handle);
    }
    return 0;
}
