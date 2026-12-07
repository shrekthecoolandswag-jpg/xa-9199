#include <stdint.h>
#include <stddef.h>
#include <xecore/xboxkrnl.h>
#include "xbox360/detour.h"

/* NV64_THUNK wrappers from fh1_thunks.s */
extern void Fh1NotifyThread(void *param);
extern NTSTATUS Fh1GetProcHook(HMODULE module, uint32_t ordinal, void **out_addr);

/* Standard Xbox 360 kernel ordinals (same across 9199 and 17559) */
#define ORD_ExAllocatePoolWithTag     24
#define ORD_XexGetModuleHandle       405
#define ORD_XexGetProcedureAddress   407
#define ORD_XboxKrnlVersion          344

/* Standard XAM ordinals */
#define ORD_XamGetCurrentTitleId     463
#define ORD_XNotifyQueueUI           656

/* Non-system user/title thread on hw thread 4 (from xinput_360.c) so XNotifyQueueUI renders on 9199 */
#define XAM_THREAD_FLAGS (0x2u | (1u << 4) << 24)

/* Explicitly initialized globals so .bss size is strictly 0 */
static struct detour d_getproc    = {0};
static volatile int  g_dash_ready = 0;

/* Pre-allocated static export expansion tables in .data (0x2000 bytes each = up to 2048 ordinals!)
 * Using static .data arrays in our resident sysdll avoids pool fragmentation or mapping issues. */
static uint32_t g_krnl_eat[2048] = {1};
static uint32_t g_xam_eat[2048]  = {1};

typedef void *(*pfnExAllocatePoolWithTag)(uint32_t size, uint32_t tag);
typedef uint32_t (*pfnXamGetCurrentTitleId)(void);
typedef void (*pfnXNotifyQueueUI)(uint32_t dwType, uint32_t dwUserIndex, uint32_t dwPriority, const wchar_t *pwszStringParam, uint32_t qwParam);

static pfnXamGetCurrentTitleId fn_XamGetCurrentTitleId = (pfnXamGetCurrentTitleId)0;
static pfnXNotifyQueueUI       fn_XNotifyQueueUI       = (pfnXNotifyQueueUI)0;

/* Safe stub for missing post-9199 ordinals: returns 0 (STATUS_SUCCESS) */
static NTSTATUS __attribute__((naked)) stub_missing_ordinal(void) {
    __asm__ volatile (
        "li 3, 0\n\t"
        "blr\n\t"
    );
}

/* Hook on REAL 9199 XexGetProcedureAddress: catches both dynamic lookups AND static XEX loader ordinal resolution! */
NTSTATUS Fh1GetProcHookC(HMODULE module, uint32_t ordinal, void **out_addr) {
    typedef NTSTATUS (*t_fn)(HMODULE, uint32_t, void **);
    t_fn orig = (t_fn)d_getproc.trampoline;
    NTSTATUS status = orig(module, ordinal, out_addr);

    if (g_dash_ready && fn_XamGetCurrentTitleId) {
        uint32_t tid = fn_XamGetCurrentTitleId();
        /* Only shim when a game title is launching/running (never dash.xex 0xFFFE07D1) */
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

/* Expand a loaded PE module's Export Address Table (EAT) in RAM up to 2048 ordinals,
 * pointing every missing post-9199 slot to stub_missing_ordinal so static XEX imports resolve! */
static int expand_module_eat(uint32_t image_base, uint32_t *new_eat, uint32_t new_max_ordinals) {
    if (!image_base) return 0;
    volatile uint8_t *base = (volatile uint8_t *)image_base;
    if (base[0] != 'M' || base[1] != 'Z') return 0;

    uint32_t pe_off = *(volatile uint32_t *)(base + 0x3C);
    if (pe_off > 0x1000) return 0;

    /* PE Optional Header starts at pe_off + 24; DataDirectory[0] (Export Table) is at opt + 96 */
    uint32_t exp_rva  = *(volatile uint32_t *)(base + pe_off + 24 + 96);
    uint32_t exp_size = *(volatile uint32_t *)(base + pe_off + 24 + 100);
    if (!exp_rva || !exp_size) return 0;

    volatile uint32_t *exp_dir = (volatile uint32_t *)(base + exp_rva);
    /* IMAGE_EXPORT_DIRECTORY layout (all uint32_t):
     * [4] Base, [5] NumberOfFunctions, [6] NumberOfNames, [7] AddressOfFunctions (RVA) */
    uint32_t ord_base  = exp_dir[4];
    uint32_t num_funcs = exp_dir[5];
    uint32_t eat_rva   = exp_dir[7];

    if (num_funcs == 0 || num_funcs >= new_max_ordinals) return 0;

    volatile uint32_t *old_eat = (volatile uint32_t *)(base + eat_rva);
    uint32_t stub_rva = (uint32_t)stub_missing_ordinal - image_base;

    /* Copy existing 9199 export RVAs */
    for (uint32_t i = 0; i < num_funcs; i++) {
        new_eat[i] = old_eat[i];
    }
    /* Fill missing post-9199 ordinals up to new_max_ordinals with stub_missing_ordinal RVA */
    for (uint32_t i = num_funcs; i < new_max_ordinals; i++) {
        new_eat[i] = stub_rva;
    }

    /* Flush data cache for new_eat */
    for (uint32_t off = 0; off < new_max_ordinals * 4; off += 128) {
        __asm__ volatile ("dcbst 0, %0" : : "r"((uint8_t *)new_eat + off) : "memory");
    }
    __asm__ volatile ("sync" ::: "memory");

    /* Patch IMAGE_EXPORT_DIRECTORY in RAM to point to new_eat and report new_max_ordinals */
    exp_dir[7] = (uint32_t)new_eat - image_base;
    exp_dir[5] = new_max_ordinals;
    (void)ord_base;

    __asm__ volatile (
        "dcbst 0, %0\n\t"
        "sync\n\t"
        "isync\n\t"
        : : "r"(exp_dir) : "memory"
    );
    return 1;
}

/* Spoof XboxKrnlVersion in RAM from 9199 to 17559 so XEX loaders & games pass version checks */
static void spoof_kernel_version(HMODULE krnl) {
    void *p_ver = 0;
    XexGetProcedureAddress(krnl, ORD_XboxKrnlVersion, &p_ver);
    if (p_ver) {
        /* XBOX_KRNL_VERSION: Major(u16), Minor(u16), Build(u16), Qfe(u16) */
        volatile uint16_t *ver = (volatile uint16_t *)p_ver;
        if (ver[2] == 9199) {
            ver[2] = 17559;
            __asm__ volatile ("dcbst 0, %0\n\tsync\n\tisync\n\t" : : "r"(ver) : "memory");
        }
    }
}

void Fh1NotifyThreadC(void *param) {
    (void)param;
    int64_t interval = -40000000LL; /* 4.0s initial boot delay */
    KeDelayExecutionThread(0, 0, &interval);

    HMODULE krnl = 0;
    HMODULE xam  = 0;
    void *p_getproc = 0;
    void *p_tid     = 0;
    void *p_ntf     = 0;

    XexGetModuleHandle("xboxkrnl.exe", &krnl);
    XexGetModuleHandle("xam.xex", &xam);

    if (xam) {
        XexGetProcedureAddress(xam, ORD_XamGetCurrentTitleId, &p_tid);
        XexGetProcedureAddress(xam, ORD_XNotifyQueueUI, &p_ntf);
        fn_XamGetCurrentTitleId = (pfnXamGetCurrentTitleId)p_tid;
        fn_XNotifyQueueUI       = (pfnXNotifyQueueUI)p_ntf;
    }

    /* Wait until 9199 NXE dashboard (0xFFFE07D1) is active */
    if (fn_XamGetCurrentTitleId) {
        interval = -5000000LL;
        for (int i = 0; i < 40; i++) {
            if (fn_XamGetCurrentTitleId() == 0xFFFE07D1) {
                break;
            }
            KeDelayExecutionThread(0, 0, &interval);
        }
    }

    interval = -20000000LL; /* 2.0s settle */
    KeDelayExecutionThread(0, 0, &interval);

    /* 1. Spoof exported XboxKrnlVersion 9199 -> 17559 */
    if (krnl) {
        spoof_kernel_version(krnl);
    }

    /* 2. Expand live PE Export Address Tables in RAM for both xboxkrnl.exe (0x80040000) and xam.xex */
    expand_module_eat(0x80040000, g_krnl_eat, 1200);
    if (xam) {
        /* LDR_DATA_TABLE_ENTRY->ImageBase is at offset +0x18 on Xbox 360 */
        uint32_t xam_base = *(volatile uint32_t *)((uint8_t *)xam + 0x18);
        if ((xam_base & 0xFF000000) == 0x81000000) {
            expand_module_eat(xam_base, g_xam_eat, 1500);
        }
    }

    /* 3. Hook the REAL 9199 XexGetProcedureAddress resolved dynamically from xboxkrnl.exe */
    if (krnl) {
        XexGetProcedureAddress(krnl, ORD_XexGetProcedureAddress, &p_getproc);
        if (p_getproc) {
            detour_install(&d_getproc, "XexGetProcedureAddress", p_getproc, (const void *)Fh1GetProcHook);
        }
    }

    g_dash_ready = 1;

    /* 4. Queue toast on non-system thread (XAM_THREAD_FLAGS) */
    if (fn_XNotifyQueueUI) {
        fn_XNotifyQueueUI(14, 0xFF, 1, L"9199->17559 Compat Shim Loaded", 0);
    }
}

int DllMainC(void *hinst, u32 reason, void *reserved) {
    (void)hinst; (void)reserved;
    if (reason == 1) {
        HANDLE hThread = NULL;
        uint32_t threadId = 0;
        /* Non-system user thread on hw thread 4 (from xinput_360.c) so XNotifyQueueUI renders cleanly */
        ExCreateThread(&hThread, 0x4000, &threadId, NULL, (void *)Fh1NotifyThread, NULL, XAM_THREAD_FLAGS);
    }
    return 1;
}

void xa_log(const char *fmt, ...) {
    (void)fmt;
}
