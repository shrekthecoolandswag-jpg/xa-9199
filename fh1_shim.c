#include <stdint.h>
#include <stddef.h>
#include "detour.h"

typedef uint32_t DWORD;
typedef int32_t  LONG;
typedef LONG     NTSTATUS;
typedef void*    HANDLE;

#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)

extern NTSTATUS ExCreateThread(
    HANDLE* pHandle,
    DWORD   dwStackSize,
    DWORD*  lpThreadId,
    void*   apiThreadStartup,
    void*   lpStartAddress,
    void*   lpParameter,
    DWORD   dwCreationFlags
);
extern void XNotifyQueueUI(DWORD dwType, DWORD dwUserIndex, DWORD dwPriority, const wchar_t* pwszStringParam, uint64_t qwParam);
extern void Sleep(DWORD dwMilliseconds);
extern uint32_t XamGetCurrentTitleId(void);

extern void Fh1GetProcHook(void);
extern void Fh1SysUpdateHook(void);
extern void Fh1UpdateDialogHook(void);
extern void Fh1NotifyThread(void);

#define ADDR_KRNL_VERSION_MISMATCH  0x80076DBC
#define ADDR_XEX_GET_PROC_ADDR      0x80078008
#define ADDR_XAM_SYSUPDATE_CHECK    0x8191F498
#define ADDR_XAM_UPDATE_DIALOG      0x818F8EE8

#define DASH_TITLE_ID               0xFFFE07D1

static struct detour d_getproc = {0};
static struct detour d_sysupd  = {0};
static struct detour d_upddlg  = {0};
static int g_initialized = 0;

void xa_log(const char *fmt, ...) {
    (void)fmt;
}

static NTSTATUS __attribute__((naked)) stub_missing_ordinal(void) {
    __asm__ volatile (
        "li 3, 0\n\t"
        "blr\n\t"
    );
}

NTSTATUS Fh1GetProcHookC(HANDLE module, DWORD ordinal, void** out_addr) {
    typedef NTSTATUS (*fn_t)(HANDLE, DWORD, void**);
    fn_t orig = (fn_t)(void*)d_getproc.trampoline;
    NTSTATUS status = orig(module, ordinal, out_addr);

    /* Never stub missing ordinals for system/dashboard modules during boot!
       Only return fallback stubs when an actual game title is running. */
    uint32_t tid = XamGetCurrentTitleId();
    if (tid != 0 && tid != DASH_TITLE_ID) {
        if (status != STATUS_SUCCESS || (out_addr && *out_addr == NULL)) {
            if (out_addr) {
                *out_addr = (void*)stub_missing_ordinal;
            }
            return STATUS_SUCCESS;
        }
    }
    return status;
}

DWORD Fh1SysUpdateHookC(void* r3, void* r4, void* r5) {
    (void)r3; (void)r4; (void)r5;
    return 0;
}

DWORD Fh1UpdateDialogHookC(void* r3, void* r4, void* r5) {
    (void)r3; (void)r4; (void)r5;
    return 0;
}

static void patch_kernel_version_check(void) {
    volatile uint32_t* addr = (volatile uint32_t*)ADDR_KRNL_VERSION_MISMATCH;
    *addr = 0x38600000; /* li r3, 0 */
    __asm__ volatile (
        "dcbst 0, %0\n\t"
        "sync\n\t"
        "icbi 0, %0\n\t"
        "isync\n\t"
        : : "r"(addr) : "memory"
    );
}

DWORD Fh1NotifyThreadC(void* param) {
    (void)param;
    /* Wait until the boot intro finishes and the 9199 NXE dashboard is active */
    while (XamGetCurrentTitleId() != DASH_TITLE_ID) {
        Sleep(500);
    }
    Sleep(2500);

    /* Install hooks only AFTER the dashboard has booted cleanly */
    patch_kernel_version_check();
    detour_install(&d_getproc, "XexGetProc", (void*)ADDR_XEX_GET_PROC_ADDR, (void*)Fh1GetProcHook);
    detour_install(&d_sysupd,  "SysUpdate",  (void*)ADDR_XAM_SYSUPDATE_CHECK, (void*)Fh1SysUpdateHook);
    detour_install(&d_upddlg,  "UpdateDlg",  (void*)ADDR_XAM_UPDATE_DIALOG, (void*)Fh1UpdateDialogHook);

    XNotifyQueueUI(14, 0xFF, 1, L"FH1 9199 Shim Loaded", 0);
    return 0;
}

int DllMainC(void* hModule, DWORD ul_reason_for_call, void* lpReserved) {
    (void)hModule; (void)lpReserved;
    if (ul_reason_for_call == 1 && !g_initialized) {
        g_initialized = 1;
        HANDLE hThread = NULL;
        DWORD threadId = 0;
        ExCreateThread(&hThread, 0x4000, &threadId, NULL, (void*)Fh1NotifyThread, NULL, 0);
    }
    return 1;
}
