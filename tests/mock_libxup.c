/*
 * Mock xrdp backend used by test_hook.c. It behaves like libxup from the
 * wrapper's point of view, but mod_connect() just succeeds.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>
#include <string.h>

#include "config_ac.h"
#include "xup.h"

static int mock_connect(struct mod *m)
{
    (void)m;
    return 0;
}

tintptr mod_init(void)
{
    struct mod *m = calloc(1, sizeof(struct mod));
    if (m == NULL)
    {
        return 0;
    }
    m->size = sizeof(struct mod);
    m->version = CURRENT_MOD_VER;
    m->handle = (tintptr)m;
    m->mod_connect = mock_connect;
    return (tintptr)m;
}

int mod_exit(tintptr handle)
{
    free((void *)(uintptr_t)handle);
    return 0;
}
