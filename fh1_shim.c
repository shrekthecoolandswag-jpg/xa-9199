#include <stdint.h>
#include <stddef.h>
#include <xecore/xboxkrnl.h>
#include "xbox360/detour.h"

/* NV64_THUNK wrappers from fh1_thunks.s */
extern void Fh1NotifyThread(void *param);
extern NTSTATUS Fh1GetProcHook(HMODULE module, uint32_t ordinal, void **out_addr);
extern uint32_t Fh1SysUpdateHook(void *r3, void *r4, void *r5);
extern uint32_t Fh1UpdateDialogHook(void *r3, void *r4, void *r5);

/* 9199 Kernel & XAM target addresses */
#define ADDR_KRNL_VERSION_MISMATCH  0x80076DBC
#define ADDR_XEX_GET_PROC_ADDR      0x80078008
#define ADDR_XAM_SYSUPDATE_CHECK    0x8191F498
#define ADDR_XAM_UPDATE_DIALOG      0x818F8EE8

/* All globals explicitly initialized so .bss size is strictly 0 */
static struct detour d_getproc    = {0};
static struct detour d_sysupdate  = {0};
static struct detour d_updatedlg  = {0};
static volatile int  g_dash_ready = 0;

/* Exact XNotifyQueueUI ABI from docs/INTERNALS.md: 3rd param declared 32-bit so text lands in r6! */
typedef uint32_t (*pfnXamGetCurrentTitleId)(void);
typedef void     (*pfnXNotifyQueueUI)(uint32_t dwType, uint32_t dwUserIndex, uint32_t dwPriority, const wchar_t *pwszStringParam, uint32_t qwParam);

static pfnXamGetCurrentTitleId fn_XamGetCurrentTitleId = (pfnXamGetCurrentTitleId)0;
static pfnXNotifyQueueUI       fn_XNotifyQueueUI       = (pfnXNotifyQueueUI)0;

static NTSTATUS __attribute__((naked)) stub_missing_ordinal(void) {
    __asm__ volatile (
        "li 3, 0\n\t"
        "blr\n\t"
    );
}

NTSTATUS Fh1GetProcHookC(HMODULE module, uint32_t ordinal, void **out_addr) {
    typedef NTSTATUS (*t_fn)(HMODULE, uint32_t, void **);
    t_fn orig = (t_fn)d_getproc.trampoline;
    NTSTATUS status = orig(module, ordinal, out_addr);

    if (g_dash_ready && fn_XamGetCurrentTitleId) {
        uint32_t tid = fn_XamGetCurrentTitleId();
        if (tid != 0 && tid != 0xFFFE07D1 && tid != 0xFFFE07D2) {
            if (status != 0 || (out_addr && *out_addr == NULL)) {
                if (out_addr) {
                    *out_addr = (void *)stub_missing_ordinal;
                }
                return 0;
            }
        }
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
    *addr = 0x38600000; /* li r3, 0 */
    __asm__ volatile (
        "dcbst 0, %0\n\t"
        "sync\n\t"
        "icbi 0, %0\n\t"
        "isync\n\t"
        : : "r"(addr) : "memory"
    );
}

static void resolve_xam_exports(void) {
    HMODULE xam = 0;
    void *p_tid = 0;
    void *p_ntf = 0;
    XexGetModuleHandle("xam.xex", &xam);
    if (xam) {
        XexGetProcedureAddress(xam, 463, &p_tid);
        XexGetProcedureAddress(xam, 656, &p_ntf);
        fn_XamGetCurrentTitleId = (pfnXamGetCurrentTitleId)p_tid;
        fn_XNotifyQueueUI       = (pfnXNotifyQueueUI)p_ntf;
    }
}

void Fh1NotifyThreadC(void *param) {
    (void)param;
    int64_t interval = -40000000LL;
    KeDelayExecutionThread(0, 0, &interval);

    resolve_xam_exports();

    if (fn_XamGetCurrentTitleId) {
        interval = -5000000LL;
        for (int i = 0; i < 40; i++) {
            if (fn_XamGetCurrentTitleId() == 0xFFFE07D1) {
                break;
            }
            KeDelayExecutionThread(0, 0, &interval);
        }
    }

    interval = -20000000LL;
    KeDelayExecutionThread(0, 0, &interval);

    patch_kernel_version_check();
    detour_install(&d_getproc, "XexGetProcedureAddress", (void *)ADDR_XEX_GET_PROC_ADDR, (const void *)Fh1GetProcHook);
    detour_install(&d_sysupdate, "XamSysUpdateCheck", (void *)ADDR_XAM_SYSUPDATE_CHECK, (const void *)Fh1SysUpdateHook);
    detour_install(&d_updatedlg, "XamUpdateDialog", (void *)ADDR_XAM_UPDATE_DIALOG, (const void *)Fh1UpdateDialogHook);

    g_dash_ready = 1;

    if (fn_XNotifyQueueUI) {
        fn_XNotifyQueueUI(14, 0xFF, 1, L"FH1 9199 Shim Loaded", 0);
    }
}

int DllMainC(void *hinst, u32 reason, void *reserved) {
    (void)hinst; (void)reserved;
    if (reason == 1) {
        HANDLE hThread = NULL;
        uint32_t threadId = 0;
        /* Exact affinity mask from docs/INTERNALS.md: top byte (0x04000000 = hw thread 2) required for DLL system threads! */
        ExCreateThread(&hThread, 0x4000, &threadId, NULL, (void *)Fh1NotifyThread, NULL, 0x04000002);
    }
    return 1;
}

void xa_log(const char *fmt, ...) {
    (void)fmt;
}
