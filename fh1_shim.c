#include <stdint.h>
#include <stddef.h>
#include "xbox360/detour.h"

typedef uint32_t DWORD;
typedef int32_t  LONG;
typedef LONG     NTSTATUS;
typedef void*    HANDLE;

#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)

/* NV64_THUNK wrappers from fh1_thunks.s */
extern void Fh1NotifyThread(void *param);
extern NTSTATUS Fh1GetProcHook(HANDLE module, DWORD ordinal, void **out_addr);
extern DWORD Fh1SysUpdateHook(void *r3, void *r4, void *r5);
extern DWORD Fh1UpdateDialogHook(void *r3, void *r4, void *r5);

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

/* Function pointers resolved from 9199 kernel/XAM export tables in RAM (ZERO PE IMPORTS!) */
typedef NTSTATUS (*pfnExCreateThread)(HANDLE *, DWORD, DWORD *, void *, void *, void *, DWORD);
typedef NTSTATUS (*pfnKeDelayExecutionThread)(uint8_t, uint8_t, int64_t *);
typedef NTSTATUS (*pfnXexGetModuleHandle)(const char *, HANDLE *);
typedef NTSTATUS (*pfnXexGetProcedureAddress)(HANDLE, DWORD, void **);
typedef DWORD    (*pfnXamGetCurrentTitleId)(void);
typedef void     (*pfnXNotifyQueueUI)(DWORD, DWORD, DWORD, const wchar_t *, uint64_t);

static pfnExCreateThread         fn_ExCreateThread         = (pfnExCreateThread)0;
static pfnKeDelayExecutionThread fn_KeDelayExecutionThread = (pfnKeDelayExecutionThread)0;
static pfnXexGetModuleHandle     fn_XexGetModuleHandle     = (pfnXexGetModuleHandle)0;
static pfnXexGetProcedureAddress fn_XexGetProcedureAddress = (pfnXexGetProcedureAddress)0;
static pfnXamGetCurrentTitleId   fn_XamGetCurrentTitleId   = (pfnXamGetCurrentTitleId)0;
static pfnXNotifyQueueUI         fn_XNotifyQueueUI         = (pfnXNotifyQueueUI)0;

/* Read PE export table directly from a loaded module base in RAM */
static void *find_export_by_ordinal(uint32_t module_base, uint32_t ordinal) {
    uint8_t *base = (uint8_t *)module_base;
    if (*(uint16_t *)base != 0x5A4D) return NULL; /* MZ */
    uint32_t pe_off = *(uint32_t *)(base + 0x3C);
    uint8_t *pe = base + pe_off;
    if (*(uint32_t *)pe != 0x00004550) return NULL; /* PE\0\0 */
    /* Optional header magic: 0x010B (PE32) */
    uint32_t exp_rva = *(uint32_t *)(pe + 0x78);
    if (!exp_rva) return NULL;
    uint32_t *exp = (uint32_t *)(base + exp_rva);
    uint32_t ord_base  = exp[4];
    uint32_t num_funcs = exp[5];
    uint32_t funcs_rva = exp[7];
    if (ordinal < ord_base) return NULL;
    uint32_t idx = ordinal - ord_base;
    if (idx >= num_funcs) return NULL;
    uint32_t fn_rva = ((uint32_t *)(base + funcs_rva))[idx];
    if (!fn_rva) return NULL;
    return (void *)(base + fn_rva);
}

static void resolve_all_exports(void) {
    uint32_t krnl = 0x80040000;
    /* xboxkrnl ordinals: 13=ExCreateThread, 95=KeDelayExecutionThread, 405=XexGetModuleHandle, 407=XexGetProcedureAddress */
    fn_ExCreateThread         = (pfnExCreateThread)find_export_by_ordinal(krnl, 13);
    fn_KeDelayExecutionThread = (pfnKeDelayExecutionThread)find_export_by_ordinal(krnl, 95);
    fn_XexGetModuleHandle     = (pfnXexGetModuleHandle)find_export_by_ordinal(krnl, 405);
    fn_XexGetProcedureAddress = (pfnXexGetProcedureAddress)find_export_by_ordinal(krnl, 407);

    if (fn_XexGetModuleHandle && fn_XexGetProcedureAddress) {
        HANDLE xam_mod = NULL;
        if (fn_XexGetModuleHandle("xam.xex", &xam_mod) == STATUS_SUCCESS && xam_mod != NULL) {
            void *p_tid = NULL;
            void *p_ntf = NULL;
            fn_XexGetProcedureAddress(xam_mod, 463, &p_tid);
            fn_XexGetProcedureAddress(xam_mod, 656, &p_ntf);
            fn_XamGetCurrentTitleId = (pfnXamGetCurrentTitleId)p_tid;
            fn_XNotifyQueueUI       = (pfnXNotifyQueueUI)p_ntf;
        }
    }
}

static NTSTATUS __attribute__((naked)) stub_missing_ordinal(void) {
    __asm__ volatile (
        "li 3, 0\n\t"
        "blr\n\t"
    );
}

NTSTATUS Fh1GetProcHookC(HANDLE module, DWORD ordinal, void **out_addr) {
    typedef NTSTATUS (*t_fn)(HANDLE, DWORD, void **);
    t_fn orig = (t_fn)d_getproc.trampoline;
    NTSTATUS status = orig(module, ordinal, out_addr);

    if (g_dash_ready && fn_XamGetCurrentTitleId) {
        DWORD tid = fn_XamGetCurrentTitleId();
        if (tid != 0 && tid != 0xFFFE07D1 && tid != 0xFFFE07D2) {
            if (status != STATUS_SUCCESS || (out_addr && *out_addr == NULL)) {
                if (out_addr) {
                    *out_addr = (void *)stub_missing_ordinal;
                }
                return STATUS_SUCCESS;
            }
        }
    }
    return status;
}

DWORD Fh1SysUpdateHookC(void *r3, void *r4, void *r5) {
    (void)r3; (void)r4; (void)r5;
    return 0;
}

DWORD Fh1UpdateDialogHookC(void *r3, void *r4, void *r5) {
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

void Fh1NotifyThreadC(void *param) {
    (void)param;
    if (!fn_KeDelayExecutionThread) return;

    int64_t interval = -40000000LL;
    fn_KeDelayExecutionThread(0, 0, &interval);

    if (fn_XamGetCurrentTitleId) {
        interval = -5000000LL;
        for (int i = 0; i < 40; i++) {
            if (fn_XamGetCurrentTitleId() == 0xFFFE07D1) {
                break;
            }
            fn_KeDelayExecutionThread(0, 0, &interval);
        }
    }

    interval = -20000000LL;
    fn_KeDelayExecutionThread(0, 0, &interval);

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
        resolve_all_exports();
        if (fn_ExCreateThread) {
            HANDLE hThread = NULL;
            DWORD threadId = 0;
            fn_ExCreateThread(&hThread, 0x4000, &threadId, NULL, (void *)Fh1NotifyThread, NULL, 0);
        }
    }
    return 1;
}

void xa_log(const char *fmt, ...) {
    (void)fmt;
}
