#include <stdint.h>
#include <stddef.h>
#include <xecore/xboxkrnl.h>
#include "xbox360/detour.h"

/* NV64_THUNK wrappers from fh1_thunks.s */
extern void Fh1NotifyThread(void *param);
extern NTSTATUS Fh1GetProcHook(HMODULE module, uint32_t ordinal, void **out_addr);
extern uint32_t Fh1SysUpdateHook(void *r3, void *r4, void *r5);
extern uint32_t Fh1UpdateDialogHook(void *r3, void *r4, void *r5);

/* Standard Xbox 360 kernel ordinals */
#define ORD_HalSendSMCMessage        41
#define ORD_XboxKrnlVersion          344
#define ORD_XexGetModuleHandle       405
#define ORD_XexGetProcedureAddress   407

/* Standard XAM ordinals */
#define ORD_XamGetCurrentTitleId     463
#define ORD_XNotifyQueueUI           656

/* 9199 XAM $SystemUpdate check & update dialog addresses (verified from Build #8) */
#define ADDR_XAM_SYSUPDATE_CHECK     0x8191F498
#define ADDR_XAM_UPDATE_DIALOG       0x818F8EE8

/* Non-system user/title thread on hw thread 4 (from xinput_360.c) */
#define XAM_THREAD_FLAGS (0x2u | (1u << 4) << 24)

/* Explicitly initialized globals so .bss size is strictly 0 */
static struct detour d_getproc    = {0};
static struct detour d_sysupd     = {0};
static struct detour d_upddlg     = {0};
static volatile int  g_dash_ready = 0;

/* Pre-allocated static export expansion tables in .data (up to 2048 ordinals each) */
static uint32_t g_krnl_eat[2048] = {1};
static uint32_t g_xam_eat[2048]  = {1};

typedef void (*pfnHalSendSMCMessage)(void *in_buf, void *out_buf);
typedef uint32_t (*pfnXamGetCurrentTitleId)(void);
typedef void (*pfnXNotifyQueueUI)(uint32_t dwType, uint32_t dwUserIndex, uint32_t dwPriority, const wchar_t *pwszStringParam, uint32_t qwParam);

static pfnHalSendSMCMessage    fn_HalSendSMCMessage    = (pfnHalSendSMCMessage)0;
static pfnXamGetCurrentTitleId fn_XamGetCurrentTitleId = (pfnXamGetCurrentTitleId)0;
static pfnXNotifyQueueUI       fn_XNotifyQueueUI       = (pfnXNotifyQueueUI)0;

/* Safe stub for missing post-9199 ordinals: returns 0 (STATUS_SUCCESS) */
static NTSTATUS __attribute__((naked)) stub_missing_ordinal(void) {
    __asm__ volatile (
        "li 3, 0\n\t"
        "blr\n\t"
    );
}

/* Flush data and instruction caches for a patched PowerPC instruction word */
static inline void flush_icache_word(volatile uint32_t *addr) {
    __asm__ volatile (
        "dcbst 0, %0\n\t"
        "sync\n\t"
        "icbi 0, %0\n\t"
        "isync\n\t"
        : : "r"(addr) : "memory"
    );
}

/* Hook on REAL 9199 XexGetProcedureAddress: catches dynamic lookups when game titles run */
NTSTATUS Fh1GetProcHookC(HMODULE module, uint32_t ordinal, void **out_addr) {
    typedef NTSTATUS (*t_fn)(HMODULE, uint32_t, void **);
    t_fn orig = (t_fn)d_getproc.trampoline;
    NTSTATUS status = orig(module, ordinal, out_addr);

    if (g_dash_ready && fn_XamGetCurrentTitleId) {
        uint32_t tid = fn_XamGetCurrentTitleId();
        /* Only shim game titles (never dash.xex 0xFFFE07D1 or bootanim 0xFFFE07D2) */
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

/* Suppress XAM $SystemUpdate check (from Build #8) */
uint32_t Fh1SysUpdateHookC(void *r3, void *r4, void *r5) {
    (void)r3; (void)r4; (void)r5;
    return 0;
}

/* Suppress XAM update prompt dialog (from Build #8) */
uint32_t Fh1UpdateDialogHookC(void *r3, void *r4, void *r5) {
    (void)r3; (void)r4; (void)r5;
    return 0;
}

/* Scan a memory range in RAM for every occurrence of STATUS_REVISION_MISMATCH (0xC0000059)
 * loaded into r3 (`lis r3, -0x4000` followed within 4 words by `ori r3, r3, 0x0059`)
 * and patch it to `li r3, 0` (STATUS_SUCCESS) */
static int patch_revision_mismatch_in_range(uint32_t start_addr, uint32_t end_addr) {
    int patched = 0;
    volatile uint32_t *p = (volatile uint32_t *)start_addr;
    volatile uint32_t *end = (volatile uint32_t *)end_addr;

    while (p + 4 < end) {
        if (p[0] == 0x3C60C000u) {
            for (int k = 1; k <= 4; k++) {
                if (p[k] == 0x60630059u) {
                    p[k] = 0x38600000u;
                    flush_icache_word(&p[k]);
                    patched++;
                    break;
                }
            }
        }
        p++;
    }
    return patched;
}

/* Scan a memory range in RAM for immediate comparisons against 9199 (0x23EF)
 * and bump 0x23EF -> 0x4497 (17559) */
static int bump_9199_version_immediates(uint32_t start_addr, uint32_t end_addr) {
    int patched = 0;
    volatile uint32_t *p = (volatile uint32_t *)start_addr;
    volatile uint32_t *end = (volatile uint32_t *)end_addr;

    while (p < end) {
        uint32_t insn = *p;
        if ((insn & 0xFFFFu) == 0x23EFu) {
            uint32_t op = (insn >> 26) & 0x3Fu;
            if (op == 10 || op == 11 || op == 14 || op == 24) {
                *p = (insn & 0xFFFF0000u) | 0x4497u;
                flush_icache_word(p);
                patched++;
            }
        }
        p++;
    }
    return patched;
}

/* Expand a loaded PE module's Export Address Table (EAT) in RAM up to new_max_ordinals,
 * pointing every missing post-9199 slot to stub_missing_ordinal so static XEX imports resolve! */
static int expand_module_eat(uint32_t image_base, uint32_t *new_eat, uint32_t new_max_ordinals) {
    if (!image_base) return 0;
    volatile uint8_t *base = (volatile uint8_t *)image_base;
    if (base[0] != 'M' || base[1] != 'Z') return 0;

    uint32_t pe_off = *(volatile uint32_t *)(base + 0x3C);
    if (pe_off > 0x1000) return 0;

    uint32_t exp_rva  = *(volatile uint32_t *)(base + pe_off + 24 + 96);
    uint32_t exp_size = *(volatile uint32_t *)(base + pe_off + 24 + 100);
    if (!exp_rva || !exp_size) return 0;

    volatile uint32_t *exp_dir = (volatile uint32_t *)(base + exp_rva);
    uint32_t num_funcs = exp_dir[5];
    uint32_t eat_rva   = exp_dir[7];

    if (num_funcs == 0 || num_funcs >= new_max_ordinals) return 0;

    volatile uint32_t *old_eat = (volatile uint32_t *)(base + eat_rva);
    uint32_t stub_rva = (uint32_t)stub_missing_ordinal - image_base;

    for (uint32_t i = 0; i < num_funcs; i++) {
        new_eat[i] = old_eat[i];
    }
    for (uint32_t i = num_funcs; i < new_max_ordinals; i++) {
        new_eat[i] = stub_rva;
    }

    for (uint32_t off = 0; off < new_max_ordinals * 4; off += 128) {
        __asm__ volatile ("dcbst 0, %0" : : "r"((uint8_t *)new_eat + off) : "memory");
    }
    __asm__ volatile ("sync" ::: "memory");

    exp_dir[7] = (uint32_t)new_eat - image_base;
    exp_dir[5] = new_max_ordinals;

    __asm__ volatile (
        "dcbst 0, %0\n\t"
        "sync\n\t"
        "isync\n\t"
        : : "r"(exp_dir) : "memory"
    );
    return 1;
}

/* Spoof exported XboxKrnlVersion in RAM from 9199 to 17559 */
static void spoof_kernel_version(HMODULE krnl) {
    void *p_ver = 0;
    XexGetProcedureAddress(krnl, ORD_XboxKrnlVersion, &p_ver);
    if (p_ver) {
        volatile uint16_t *ver = (volatile uint16_t *)p_ver;
        if (ver[2] == 9199) {
            ver[2] = 17559;
            __asm__ volatile ("dcbst 0, %0\n\tsync\n\tisync\n\t" : : "r"(ver) : "memory");
        }
    }
}

/* Visual confirmation on Ring of Light LEDs (4 red LED flash) */
static void flash_rol_confirm(void) {
    if (!fn_HalSendSMCMessage) return;
    uint8_t cmd[16] = { 0x99, 0x01, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    fn_HalSendSMCMessage(cmd, NULL);
}

void Fh1NotifyThreadC(void *param) {
    (void)param;
    int64_t interval = -40000000LL; /* 4.0s initial boot delay */
    KeDelayExecutionThread(0, 0, &interval);

    HMODULE krnl = 0;
    HMODULE xam  = 0;
    void *p_getproc = 0;
    void *p_smc     = 0;
    void *p_tid     = 0;
    void *p_ntf     = 0;

    XexGetModuleHandle("xboxkrnl.exe", &krnl);
    XexGetModuleHandle("xam.xex", &xam);

    if (krnl) {
        XexGetProcedureAddress(krnl, ORD_HalSendSMCMessage, &p_smc);
        fn_HalSendSMCMessage = (pfnHalSendSMCMessage)p_smc;
    }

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

    /* 2. Dynamic pattern scan in xboxkrnl.exe (0x80040000 - 0x80150000) */
    patch_revision_mismatch_in_range(0x80040000, 0x80150000);
    bump_9199_version_immediates(0x80040000, 0x80150000);

    /* 3. Expand live PE Export Address Table for xboxkrnl.exe */
    expand_module_eat(0x80040000, g_krnl_eat, 1200);

    /* 4. Patch XAM in RAM + expand XAM EAT */
    if (xam) {
        uint32_t xam_base = *(volatile uint32_t *)((uint8_t *)xam + 0x18);
        uint32_t xam_size = *(volatile uint32_t *)((uint8_t *)xam + 0x20);
        if ((xam_base & 0xFF000000) == 0x81000000) {
            if (xam_size == 0 || xam_size > 0x400000) xam_size = 0x280000;
            patch_revision_mismatch_in_range(xam_base, xam_base + xam_size);
            bump_9199_version_immediates(xam_base, xam_base + xam_size);
            expand_module_eat(xam_base, g_xam_eat, 1500);
        }
    }

    /* 5. Install Build #8's XAM $SystemUpdate check & update dialog hooks */
    detour_install(&d_sysupd, "XamSysUpdateCheck", (void *)ADDR_XAM_SYSUPDATE_CHECK, (const void *)Fh1SysUpdateHook);
    detour_install(&d_upddlg, "XamUpdateDialog", (void *)ADDR_XAM_UPDATE_DIALOG, (const void *)Fh1UpdateDialogHook);

    /* 6. Hook REAL 9199 XexGetProcedureAddress */
    if (krnl) {
        XexGetProcedureAddress(krnl, ORD_XexGetProcedureAddress, &p_getproc);
        if (p_getproc) {
            detour_install(&d_getproc, "XexGetProcedureAddress", p_getproc, (const void *)Fh1GetProcHook);
        }
    }

    g_dash_ready = 1;

    /* 7. Visual confirmation via 4-LED Ring of Light flash + toast */
    flash_rol_confirm();
    if (fn_XNotifyQueueUI) {
        fn_XNotifyQueueUI(14, 0xFF, 1, L"9199->17559 Combined Shim Active", 0);
    }
}

int DllMainC(void *hinst, u32 reason, void *reserved) {
    (void)hinst; (void)reserved;
    if (reason == 1) {
        HANDLE hThread = NULL;
        uint32_t threadId = 0;
        ExCreateThread(&hThread, 0x4000, &threadId, NULL, (void *)Fh1NotifyThread, NULL, XAM_THREAD_FLAGS);
    }
    return 1;
}

void xa_log(const char *fmt, ...) {
    (void)fmt;
}
