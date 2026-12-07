#include <stdint.h>
#include <stddef.h>
#include "detour.h"

#define STATUS_SUCCESS ((int32_t)0x00000000L)

extern int32_t ExCreateThread(
    void **pHandle,
    uint32_t dwStackSize,
    uint32_t *lpThreadId,
    void *apiThreadStartup,
    void *lpStartAddress,
    void *lpParameter,
    uint32_t dwCreationFlags
);
extern void XNotifyQueueUI(uint32_t dwType, uint32_t dwUserIndex, uint32_t dwPriority, const uint16_t *pwszStringParam, uint64_t qwParam);
extern void Sleep(uint32_t dwMilliseconds);

#define ADDR_KRNL_VERSION_MISMATCH  0x80076DBC
#define ADDR_XEX_GET_PROC_ADDR      0x80078008
#define ADDR_XAM_SYSUPDATE_CHECK    0x8191F498
#define ADDR_XAM_UPDATE_DIALOG      0x818F8EE8

extern void Fh1GetProcHook(void);
extern void Fh1SysUpdateHook(void);
extern void Fh1UpdateDialogHook(void);
extern void Fh1NotifyThread(void);

static struct detour d_getproc = { "XexGetProcedureAddress", NULL, {0}, NULL };
static struct detour d_sysupd  = { "XamSysUpdateCheck", NULL, {0}, NULL };
static struct detour d_upddlg  = { "XamUpdateDialog", NULL, {0}, NULL };

static int32_t __attribute__((naked)) stub_missing_ordinal(void) {
    __asm__ volatile (
        "li 3, 0\n\t"
        "blr\n\t"
    );
}

int32_t Fh1GetProcHookC(void *module, uint32_t ordinal, void **out_addr) {
    typedef int32_t (*fn_t)(void *, uint32_t, void **);
    fn_t orig = (fn_t)d_getproc.trampoline;
    int32_t status = orig(module, ordinal, out_addr);
    if (status != STATUS_SUCCESS || (out_addr && *out_addr == NULL)) {
        if (out_addr) {
            *out_addr = (void *)stub_missing_ordinal;
        }
        return STATUS_SUCCESS;
    }
    return status;
}

uint32_t Fh1SysUpdateHookC(void *r3, void *r4, void *r5) {
    (void)r3; (void)r4; (void)r5;
    return 0;
}

uint32_t Fh1UpdateDialogHookC(void *r3, void *r4, void *r5) {
    (void)r3; (void)r4; (void)r5;
    return 0;
}

static void patch_kernel_version_check(void) {
    volatile uint32_t *addr = (volatile uint32_t *)ADDR_KRNL_VERSION_MISMATCH;
    *addr = 0x38600000;
    __asm__ volatile (
        "dcbst 0, %0\n\t"
        "sync\n\t"
        "icbi 0, %0\n\t"
        "isync\n\t"
        : : "r"(addr) : "memory"
    );
}

uint32_t Fh1NotifyThreadC(void *param) {
    (void)param;
    static const uint16_t msg[] = {
        'F','H','1',' ','9','1','9','9',' ','S','h','i','m',' ','L','o','a','d','e','d', 0
    };
    Sleep(3000);
    XNotifyQueueUI(14, 0xFF, 1, msg, 0);
    return 0;
}

int DllMainC(void *hinst, uint32_t reason, void *reserved) {
    (void)hinst; (void)reserved;
    if (reason == 1) {
        patch_kernel_version_check();
        detour_install(&d_getproc, "XexGetProcedureAddress", (void *)ADDR_XEX_GET_PROC_ADDR, (const void *)Fh1GetProcHook);
        detour_install(&d_sysupd, "XamSysUpdateCheck", (void *)ADDR_XAM_SYSUPDATE_CHECK, (const void *)Fh1SysUpdateHook);
        detour_install(&d_upddlg, "XamUpdateDialog", (void *)ADDR_XAM_UPDATE_DIALOG, (const void *)Fh1UpdateDialogHook);

        void *hThread = (void *)1;
        uint32_t threadId = 1;
        ExCreateThread(&hThread, 0x4000, &threadId, NULL, (void *)Fh1NotifyThread, NULL, 0);
    }
    return 1;
}

void xa_log(const char *fmt, ...) { (void)fmt; }
