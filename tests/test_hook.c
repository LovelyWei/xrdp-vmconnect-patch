/*
 * Unit test for libxup_vmconnect.so.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Loads the wrapper against a mock backend, installs a fake wm/session/rdp
 * chain, and provides shims for xrdp_rdp_init_data()/xrdp_sec_send() so the
 * direct (uncompressed, clen=0) PDU construction path is exercised.
 */
#define _GNU_SOURCE

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config_ac.h"
#include "xup.h"
#include "xrdp_client_info.h"

struct fake_wm
{
    void *pro_layer;
    void *screen;
    void *session;
};

struct fake_session
{
    intptr_t id;
    void *trans;
    void *callback;
    int check_for_app_input;
    int _pad;
    void *rdp;
};

struct fake_rdp
{
    int nonpaged;
    void *session;
    void *sec_layer;
    int share_id;
    int mcs_channel;
    struct xrdp_client_info client_info;
};

static unsigned char g_capture[1024];
static int g_capture_bytes;
static int g_capture_calls;
static unsigned char g_pdu[1024];
static int g_pdu_len;

/* Shims for the two libxrdp functions used by the direct send path. They are
 * exported with -rdynamic so the wrapper's dlsym(RTLD_DEFAULT, ...) finds
 * them instead of the real libxrdp. */
int xrdp_rdp_init_data(void *rdp, struct stream *s)
{
    (void)rdp;
    init_stream(s, 8192);
    s_push_layer(s, rdp_hdr, 18);
    return 0;
}

int xrdp_sec_send(void *sec_layer, struct stream *s, int chan)
{
    (void)sec_layer;
    (void)chan;
    g_pdu_len = (int)(s->end - s->rdp_hdr);
    if (g_pdu_len > (int)sizeof(g_pdu))
    {
        g_pdu_len = (int)sizeof(g_pdu);
    }
    memcpy(g_pdu, s->rdp_hdr, (size_t)g_pdu_len);
    return 0;
}

static int capture_session_info(struct mod *m, const char *data, int bytes)
{
    (void)m;
    g_capture_calls++;
    g_capture_bytes = bytes;
    if (bytes > (int)sizeof(g_capture))
    {
        bytes = (int)sizeof(g_capture);
    }
    memcpy(g_capture, data, (size_t)bytes);
    return 0;
}

static uint32_t get_u32le(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t get_u16le(const unsigned char *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static int check_logon_payload(const unsigned char *p, uint32_t expected_type,
                               size_t expected_units, const char *username)
{
    int ok = 1;
    ok = ok && (get_u32le(p) == expected_type);
    if (expected_type == 0)
    {
        ok = ok && (get_u32le(p + 4) == 2);
        ok = ok && (get_u32le(p + 60) ==
                    (uint32_t)(expected_units * 2 + 2));
        ok = ok && (get_u32le(p + 576) == 0);
        if (expected_units >= 1)
        {
            ok = ok && (p[64] == (unsigned char)username[0]);
            ok = ok && (p[65] == 0);
        }
    }
    return ok;
}

static int run_case(const char *username, uint32_t expected_info_type,
                    size_t expected_units)
{
    static struct fake_wm wm;
    static struct fake_session session;
    static struct fake_rdp rdp;
    tintptr (*wrapper_init)(void);
    int (*wrapper_exit)(tintptr);
    struct mod *m;
    void *handle;
    const unsigned char *payload;
    int payload_bytes;
    int direct;
    int rv;
    int ok;

    memset(&wm, 0, sizeof(wm));
    memset(&session, 0, sizeof(session));
    memset(&rdp, 0, sizeof(rdp));
    memset(g_capture, 0, sizeof(g_capture));
    memset(g_pdu, 0, sizeof(g_pdu));
    g_capture_bytes = 0;
    g_capture_calls = 0;
    g_pdu_len = 0;

    handle = dlopen("./libxup_vmconnect.so", RTLD_NOW | RTLD_LOCAL);
    if (handle == NULL)
    {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }
    wrapper_init = (tintptr(*)(void))dlsym(handle, "mod_init");
    wrapper_exit = (int (*)(tintptr))dlsym(handle, "mod_exit");
    if (wrapper_init == NULL || wrapper_exit == NULL)
    {
        fprintf(stderr, "missing mod_init/mod_exit\n");
        return 1;
    }

    m = (struct mod *)(uintptr_t)wrapper_init();
    if (m == NULL)
    {
        fprintf(stderr, "wrapper mod_init failed\n");
        return 1;
    }

    rdp.client_info.size = (int)sizeof(struct xrdp_client_info);
    rdp.client_info.rdp_compression = 0x5a5a;
    rdp.mcs_channel = 1003;
    rdp.share_id = 0x000103ea;
    session.rdp = &rdp;
    wm.session = &session;
    m->wm = (tintptr)(uintptr_t)&wm;
    m->server_session_info = capture_session_info;
    strncpy(m->username, username, sizeof(m->username) - 1);
    m->client_info.vmconnect = 1;

    rv = m->mod_connect(m);
    direct = (g_pdu_len > 0);

    if (direct)
    {
        payload = g_pdu + 18;
        payload_bytes = g_pdu_len - 18;
        ok = (rv == 0);
        ok = ok && (g_capture_calls == 0);
        ok = ok && (g_pdu_len == 598);
        ok = ok && (get_u16le(g_pdu) == 598);          /* totalLength */
        ok = ok && (get_u16le(g_pdu + 2) == 0x0017);   /* pduType */
        ok = ok && (get_u16le(g_pdu + 4) == 1003);     /* pduSource */
        ok = ok && (get_u32le(g_pdu + 6) == 0x000103eau); /* shareId */
        ok = ok && (g_pdu[10] == 0);                   /* pad */
        ok = ok && (g_pdu[11] == 1);                   /* streamID */
        ok = ok && (get_u16le(g_pdu + 12) == 598);     /* uncompressedLength */
        ok = ok && (g_pdu[14] == 38);                  /* pduType2 */
        ok = ok && (g_pdu[15] == 0);                   /* compressedType */
        ok = ok && (get_u16le(g_pdu + 16) == 0);       /* compressedLength */
        ok = ok && (payload_bytes == 580);
        ok = ok && (rdp.client_info.rdp_compression == 0x5a5a);
        ok = ok && check_logon_payload(payload, expected_info_type,
                                       expected_units, username);
    }
    else
    {
        fprintf(stderr, "direct send path not used; test shims not resolved\n");
        payload = g_capture;
        payload_bytes = g_capture_bytes;
        ok = 0;
    }

    printf("case '%s': %s mode=%s pdu_bytes=%d callback_calls=%d\n",
           username, ok ? "PASS" : "FAIL",
           direct ? "direct" : "fallback", g_pdu_len, g_capture_calls);

    wrapper_exit((tintptr)(uintptr_t)m);
    dlclose(handle);
    return ok ? 0 : 1;
}

int main(void)
{
    int failures = 0;

    setenv("XRDP_XUP_REAL", "./tests/mock_libxup.so", 1);
    setenv("XRDP_VMCONNECT_LOG", "/tmp/test-vmconnect-hook.log", 1);

    failures += run_case("alice", 0x00000000u, 5);
    failures += run_case("bob", 0x00000000u, 3);
    failures += run_case("", 0x00000002u, 0);

    if (failures != 0)
    {
        fprintf(stderr, "%d test case(s) failed\n", failures);
        return 1;
    }
    printf("all test cases passed\n");
    return 0;
}
