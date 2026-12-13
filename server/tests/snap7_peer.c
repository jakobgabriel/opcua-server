#include "snap7_peer.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

static gw_snap7_api api;
static const gw_snap7_api *loaded;
static char why_buf[512];
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void load(void) {
    const char *env = getenv("OPCUA_SNAP7_LIB");
    const char *names[] = {env && *env ? env : NULL, "libsnap7.so.1", "libsnap7.so", "/usr/local/lib/libsnap7.so.1",
                           "/opt/snap7/lib/libsnap7.so.1"};
    void *h = NULL;
    const char *first_error = NULL;
    for (size_t i = 0; i < sizeof names / sizeof names[0] && !h; i++) {
        if (!names[i]) continue;
        h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
        if (!h && !first_error) {
            const char *e = dlerror();
            snprintf(why_buf, sizeof why_buf, "cannot load snap7 (%s); install libsnap7.so.1 or set OPCUA_SNAP7_LIB",
                     e ? e : names[i]);
            first_error = why_buf;
        }
        if (env && *env && i == 0 && !h) break; /* an explicit library must load */
    }
    if (!h) return;
#define SYM(name)                                                                                                      \
    do {                                                                                                               \
        *(void **)&api.name = dlsym(h, #name);                                                                         \
        if (!api.name) {                                                                                               \
            snprintf(why_buf, sizeof why_buf, "the snap7 library lacks %s (snap7 1.4 or later is needed)", #name);     \
            return;                                                                                                    \
        }                                                                                                              \
    } while (0)
    SYM(Cli_Create);
    SYM(Cli_Destroy);
    SYM(Cli_SetConnectionParams);
    SYM(Cli_SetConnectionType);
    SYM(Cli_ConnectTo);
    SYM(Cli_Connect);
    SYM(Cli_Disconnect);
    SYM(Cli_SetParam);
    SYM(Cli_ReadArea);
    SYM(Cli_WriteArea);
    SYM(Cli_ReadMultiVars);
    SYM(Cli_GetPduLength);
    SYM(Cli_GetPlcStatus);
    SYM(Cli_GetCpuInfo);
    SYM(Cli_GetOrderCode);
    SYM(Cli_ListBlocksOfType);
    SYM(Cli_GetAgBlockInfo);
    SYM(Cli_SetSessionPassword);
    SYM(Cli_ErrorText);
    SYM(Srv_Create);
    SYM(Srv_Destroy);
    SYM(Srv_SetParam);
    SYM(Srv_StartTo);
    SYM(Srv_Stop);
    SYM(Srv_RegisterArea);
    SYM(Srv_SetCpuStatus);
    SYM(Srv_LockArea);
    SYM(Srv_UnlockArea);
#undef SYM
    loaded = &api;
}

const gw_snap7_api *gw_snap7(const char **why) {
    pthread_once(&once, load);
    if (!loaded && why) *why = why_buf[0] ? why_buf : "cannot load snap7";
    return loaded;
}

const char *gw_snap7_error(int code, char *buf, int len) {
    const gw_snap7_api *s = gw_snap7(NULL);
    if (!s || s->Cli_ErrorText(code, buf, len) != 0 || !buf[0]) snprintf(buf, (size_t)len, "snap7 error 0x%08x", code);
    return buf;
}
