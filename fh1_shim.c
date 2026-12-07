#include <stdint.h>
#include <stddef.h>
#include <xecore/xboxkrnl.h>
#include "xbox360/detour.h"

/* NV64_THUNK wrappers from fh1_thunks.s */
extern void Fh1NotifyThread(void *param);
extern NTSTATUS Fh1GetProcHook(HMODULE module, uint32_t ordinal, void **out_addr);
extern uint32_t Fh1SysUpdateHook(void *r3, void *r4, void *r5);
extern uint32_t Fh1UpdateDialogHook(void *r3, void *r4, void *r5);

/* Generated stub pointer tables from fh1_stubs.s */
extern uint32_t g_krnl_stub_table[1200];
extern uint32_t g_xam_stub_table[2500];

/* Standard Xbox 360 kernel ordinals */
#define ORD_HalSendSMCMessage        41
#define ORD_NtClose                  146
#define ORD_NtCreateFile             152
#define ORD_NtWriteFile              216
#define ORD_XboxKrnlVersion          344
#define ORD_XexGetModuleHandle       405
#define ORD_XexGetProcedureAddress   407

/* Standard XAM ordinals */
#define ORD_XamGetCurrentTitleId     463
#define ORD_XNotifyQueueUI           656

/* 9199 XAM update-check addresses from Build #8 */
#define ADDR_9199_XAM_SYSUPDATE_CHECK 0x8191F498
#define ADDR_9199_XAM_UPDATE_DIALOG   0x818F8EE8

/* Non-system user/title thread on hw thread 4 */
#define XAM_THREAD_FLAGS (0x2u | (1u << 4) << 24)

/* Explicitly initialized globals so .bss size is strictly 0 */
static struct detour d_getproc    = {0};
static struct detour d_sysupd     = {0};
static struct detour d_upddlg     = {0};
static volatile int  g_dash_ready = 0;
static volatile uint32_t g_xam_base = 0;

static uint32_t g_krnl_eat[1200] = {1};
static uint32_t g_xam_eat[2500]  = {1};

/* Live trace ring buffer in RAM (magic "FH1L") + flushed periodically to Hdd:\fh1_log.txt */
struct fh1_call_entry {
    uint32_t seq;
    uint32_t mod;   /* 1 = xboxkrnl.exe, 2 = xam.xex, 3 = XexGetProcAddr */
    uint32_t ord;
    uint32_t lr;
    uint32_t r3;
    uint32_t r4;
    uint32_t r5;
    uint32_t tid;
};

#define LOG_CAP 256
struct fh1_log_buf {
    uint32_t magic;       /* 0x4648314C = "FH1L" */
    volatile uint32_t count;
    volatile uint32_t flushed;
    uint32_t krnl_orig_max;
    uint32_t xam_orig_max;
    struct fh1_call_entry entries[LOG_CAP];
};

__attribute__((used)) struct fh1_log_buf g_fh1_log = { 0x4648314C, 0, 0, 0, 0, {{0}} };

typedef void (*pfnHalSendSMCMessage)(void *in_buf, void *out_buf);
typedef uint32_t (*pfnXamGetCurrentTitleId)(void);
typedef void (*pfnXNotifyQueueUI)(uint32_t dwType, uint32_t dwUserIndex, uint32_t dwPriority, const wchar_t *pwszStringParam, uint32_t qwParam);

static pfnHalSendSMCMessage    fn_HalSendSMCMessage    = (pfnHalSendSMCMessage)0;
static pfnXamGetCurrentTitleId fn_XamGetCurrentTitleId = (pfnXamGetCurrentTitleId)0;
static pfnXNotifyQueueUI       fn_XNotifyQueueUI       = (pfnXNotifyQueueUI)0;

static inline void flush_icache_word(volatile uint32_t *addr) {
    __asm__ volatile (
        "dcbst 0, %0\n\t"
        "sync\n\t"
        "icbi 0, %0\n\t"
        "isync\n\t"
        : : "r"(addr) : "memory"
    );
}

/* Called from fh1_stub_common whenever ANY missing post-9199 ordinal is invoked */
void fh1_record_call(uint32_t mod, uint32_t ord, uint32_t lr, uint32_t r3, uint32_t r4, uint32_t r5) {
    uint32_t idx = g_fh1_log.count;
    if (idx < LOG_CAP) {
        g_fh1_log.entries[idx].seq = idx + 1;
        g_fh1_log.entries[idx].mod = mod;
        g_fh1_log.entries[idx].ord = ord;
        g_fh1_log.entries[idx].lr  = lr;
        g_fh1_log.entries[idx].r3  = r3;
        g_fh1_log.entries[idx].r4  = r4;
        g_fh1_log.entries[idx].r5  = r5;
        g_fh1_log.entries[idx].tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0;
        __asm__ volatile ("lwsync" ::: "memory");
        g_fh1_log.count = idx + 1;
    }
}

uint32_t Fh1SysUpdateHookC(void *r3, void *r4, void *r5) {
    (void)r3; (void)r4; (void)r5;
    return 0;
}

uint32_t Fh1UpdateDialogHookC(void *r3, void *r4, void *r5) {
    (void)r3; (void)r4; (void)r5;
    return 0;
}

NTSTATUS Fh1GetProcHookC(HMODULE module, uint32_t ordinal, void **out_addr) {
    typedef NTSTATUS (*t_fn)(HMODULE, uint32_t, void **);
    t_fn orig = (t_fn)d_getproc.trampoline;
    NTSTATUS status = orig(module, ordinal, out_addr);

    if (g_dash_ready && fn_XamGetCurrentTitleId) {
        uint32_t tid = fn_XamGetCurrentTitleId();
        if (tid != 0 && tid != 0xFFFE07D1 && tid != 0xFFFE07D2) {
            if (status != 0 || (out_addr && *out_addr == NULL)) {
                uint32_t mbase = module ? *(volatile uint32_t *)((uint8_t *)module + 0x18) : 0;
                uint32_t mod_id = (mbase == 0x80040000) ? 1 : ((mbase == g_xam_base) ? 2 : 3);
                fh1_record_call(mod_id | 0x100, ordinal, 0, mbase, 0, 0);
                if (out_addr) {
                    if (mod_id == 1 && ordinal < 1200) {
                        *out_addr = (void *)g_krnl_stub_table[ordinal];
                    } else if (mod_id == 2 && ordinal < 2500) {
                        *out_addr = (void *)g_xam_stub_table[ordinal];
                    } else {
                        *out_addr = (void *)g_krnl_stub_table[0];
                    }
                }
                return 0;
            }
        }
    }
    return status;
}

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

static uint32_t expand_module_eat(uint32_t image_base, uint32_t *new_eat, uint32_t *stub_table, uint32_t new_max_ordinals) {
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

    if (num_funcs == 0 || num_funcs >= new_max_ordinals) return num_funcs;

    volatile uint32_t *old_eat = (volatile uint32_t *)(base + eat_rva);

    for (uint32_t i = 0; i < num_funcs; i++) {
        new_eat[i] = old_eat[i];
    }
    for (uint32_t i = num_funcs; i < new_max_ordinals; i++) {
        new_eat[i] = stub_table[i] - image_base;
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
    return num_funcs;
}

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

static void flash_rol_confirm(void) {
    if (!fn_HalSendSMCMessage) return;
    uint8_t cmd[16] = { 0x99, 0x01, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    fn_HalSendSMCMessage(cmd, NULL);
}

/* Format helper without libc/float */
static char *put_str(char *p, const char *s) {
    while (*s) *p++ = *s++;
    return p;
}
static char *put_hex(char *p, uint32_t v) {
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 28; i >= 0; i -= 4) *p++ = hex[(v >> i) & 0xF];
    return p;
}
static char *put_dec(char *p, uint32_t v) {
    char tmp[12];
    int n = 0;
    if (v == 0) { *p++ = '0'; return p; }
    while (v) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n--) *p++ = tmp[n];
    return p;
}

/* Flush recorded ordinal trace to Hdd:\fh1_log.txt from background thread */

static struct detour d_loadimg = {0};
static struct detour d_loadexec = {0};
extern NTSTATUS Fh1LoadImgHook(const char *name, uint32_t flags, uint32_t min_ver, HMODULE *mod);
extern NTSTATUS Fh1LoadExecHook(const char *name, HMODULE *mod, uint32_t flags, uint32_t min_ver);

static void log_xex_event(uint32_t tag, uint32_t status, uint32_t min_ver, const char *name)
{
    uint32_t idx = g_fh1_log.count;
    if (idx < LOG_CAP) {
        g_fh1_log.count = idx + 1;
        uint32_t n0 = 0, n1 = 0;
        if (name) {
            const uint8_t *b = (const uint8_t *)name;
            for (int i = 0; i < 4 && b[i]; i++) n0 = (n0 << 8) | b[i];
            for (int i = 4; i < 8 && b[i]; i++) n1 = (n1 << 8) | b[i];
        }
        g_fh1_log.entries[idx].mod = tag;
        g_fh1_log.entries[idx].ord = status;
        g_fh1_log.entries[idx].lr  = min_ver;
        g_fh1_log.entries[idx].r3  = n0;
        g_fh1_log.entries[idx].r4  = n1;
        g_fh1_log.entries[idx].r5  = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0;
    }
}

NTSTATUS Fh1LoadImgHookC(const char *name, uint32_t flags, uint32_t min_ver, HMODULE *mod)
{
    typedef NTSTATUS (*fn_t)(const char *, uint32_t, uint32_t, HMODULE *);
    NTSTATUS st = ((fn_t)d_loadimg.trampoline)(name, flags, min_ver, mod);
    log_xex_event(0x4C494D47 /* LIMG */, (uint32_t)st, min_ver, name);
    return st;
}

NTSTATUS Fh1LoadExecHookC(const char *name, HMODULE *mod, uint32_t flags, uint32_t min_ver)
{
    typedef NTSTATUS (*fn_t)(const char *, HMODULE *, uint32_t, uint32_t);
    NTSTATUS st = ((fn_t)d_loadexec.trampoline)(name, mod, flags, min_ver);
    log_xex_event(0x4C455845 /* LEXE */, (uint32_t)st, min_ver, name);
    return st;
}

extern uint32_t xa_kcall9(void *fn, const uint32_t *args);

static void hex8(char *dst, uint32_t v)
{
    const char *h = "0123456789ABCDEF";
    for (int i = 7; i >= 0; i--) { dst[i] = h[v & 0xF]; v >>= 4; }
}

static void flush_log_to_hdd(void)
{
    static char out[16384];
    char *p = out;
    const char *hdr = "FH1_SHIM krnl_max=00000000 xam_max=00000000 tid=00000000 cnt=00000000\r\n";
    for (int i = 0; hdr[i]; i++) *p++ = hdr[i];
    hex8(out + 18, g_fh1_log.krnl_orig_max);
    hex8(out + 35, g_fh1_log.xam_orig_max);
    hex8(out + 48, fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0);
    hex8(out + 61, g_fh1_log.count);

    uint32_t cur = g_fh1_log.count;
    if (cur > LOG_CAP) cur = LOG_CAP;
    for (uint32_t i = 0; i < cur && (p - out) < 16000; i++) {
        const char *row = "E mod=00000000 ord=00000000 lr=00000000 r3=00000000 r4=00000000 r5=00000000\r\n";
        for (int j = 0; row[j]; j++) p[j] = row[j];
        hex8(p + 6,  g_fh1_log.entries[i].mod);
        hex8(p + 19, g_fh1_log.entries[i].ord);
        hex8(p + 31, g_fh1_log.entries[i].lr);
        hex8(p + 43, g_fh1_log.entries[i].r3);
        hex8(p + 55, g_fh1_log.entries[i].r4);
        hex8(p + 67, g_fh1_log.entries[i].r5);
        p += 77;
    }

    uint32_t total = (uint32_t)(p - out);
    const char *paths[4] = {
        "\\Device\\Mass0\\fh1_log.txt",
        "\\Device\\Mass1\\fh1_log.txt",
        "\\Device\\Mass2\\fh1_log.txt",
        "\\Device\\Harddisk0\\Partition1\\fh1_log.txt"
    };
    int wrote_any = 0;
    for (int i = 0; i < 4; i++) {
        const char *path = paths[i];
        uint16_t len = (uint16_t)__builtin_strlen(path);
        ANSI_STRING as = { len, (uint16_t)(len + 1), (char *)path };
        OBJECT_ATTRIBUTES oa = { 0, &as, 0x40 };
        IO_STATUS_BLOCK iosb = {0};
        HANDLE fh = NULL;
        if (NtCreateFile(&fh, 0x40100080, &oa, &iosb, NULL, 0x80, 1, 5 /* FILE_OVERWRITE_IF */, 0x40 /* FILE_NON_DIRECTORY_FILE */) == 0 && fh) {
            uint32_t wargs[9] = { (uint32_t)fh, 0, 0, 0, (uint32_t)&iosb, (uint32_t)out, total, 0, 0 };
            if (xa_kcall9((void *)NtWriteFile, wargs) == 0) wrote_any = 1;
            NtClose(fh);
        }
    }
    if (wrote_any) {
        uint8_t smc[16] = {0};
        smc[0] = 0x99; smc[1] = 0x01; smc[2] = 0xF0;
        /* no LED lock */
    }
}

extern uint8_t g_fh1_krnl_hits[32];
extern uint8_t g_fh1_xam_hits[32];
static void write_fh1_hit_log(void)
{
    static const uint16_t kords[19] = {781,784,785,786,788,789,792,799,803,804,818,820,821,845,848,849,851,853,855};
    static const uint16_t xords[30] = {971,972,973,977,1131,1136,1143,1146,1154,1155,1156,1157,1175,1189,1670,2017,2121,2122,2147,2149,2153,2154,2157,2160,2163,2176,2177,2179,2181,2197};
    char buf[1024];
    char *p = buf;
    const char *hdr = "=== FH1 HITS ===\r\n";
    while (*hdr) *p++ = *hdr++;
    for (int i = 0; i < 19; i++) {
        if (g_fh1_krnl_hits[i]) {
            const char *k = "KRNL "; while (*k) *p++ = *k++;
            uint32_t v = kords[i]; char tmp[16]; int n = 0;
            do { tmp[n++] = (char)('0' + (v % 10)); v /= 10; } while (v);
            while (n--) *p++ = tmp[n];
            *p++ = '\r'; *p++ = '\n';
        }
    }
    for (int i = 0; i < 30; i++) {
        if (g_fh1_xam_hits[i]) {
            const char *x = "XAM  "; while (*x) *p++ = *x++;
            uint32_t v = xords[i]; char tmp[16]; int n = 0;
            do { tmp[n++] = (char)('0' + (v % 10)); v /= 10; } while (v);
            while (n--) *p++ = tmp[n];
            *p++ = '\r'; *p++ = '\n';
        }
    }
    const char *end = "=== END ===\r\n";
    while (*end) *p++ = *end++;
    uint32_t len = (uint32_t)(p - buf);

    const char *paths[3] = { "\\Device\\Mass0\\fh1_log.txt", "\\Device\\Mass1\\fh1_log.txt", "\\Device\\Harddisk0\\Partition1\\fh1_log.txt" };
    for (int d = 0; d < 3; d++) {
        ANSI_STRING as;
        as.Length = (uint16_t)strlen(paths[d]);
        as.MaximumLength = as.Length + 1;
        as.Buffer = (char *)paths[d];
        OBJECT_ATTRIBUTES oa = { 0, &as, 0x40 };
        IO_STATUS_BLOCK iosb = {0};
        HANDLE h = 0;
        NTSTATUS st = NtCreateFile(&h, 0x40100080 /* GENERIC_WRITE | SYNCHRONIZE */, &oa, &iosb, 0, 0x80, 0, 5 /* FILE_OVERWRITE_IF */, 0x60 /* FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE */);
        if (st >= 0 && h) {
            LARGE_INTEGER off = {0};
            uint32_t wargs[9] = { (uint32_t)h, 0, 0, 0, (uint32_t)&iosb, (uint32_t)buf, len, (uint32_t)&off, 0 };
            xa_kcall9((void *)NtWriteFile, wargs);
            NtClose(h);
        }
    }
}

void Fh1NotifyThreadC(void *param) {
    (void)param;
    int64_t interval = -40000000LL;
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

    if (fn_XamGetCurrentTitleId) {
        interval = -5000000LL;
        for (int i = 0; i < 40; i++) {
            if (fn_XamGetCurrentTitleId() == 0xFFFE07D1) break;
            KeDelayExecutionThread(0, 0, &interval);
        }
    }

    interval = -20000000LL;
    KeDelayExecutionThread(0, 0, &interval);

    if (krnl) spoof_kernel_version(krnl);

    /* removed blind kernel scan */
    /* removed blind kernel bump */

    g_fh1_log.krnl_orig_max = expand_module_eat(0x80040000, g_krnl_eat, g_krnl_stub_table, 1200);

    if (xam) {
        uint32_t xam_base = *(volatile uint32_t *)((uint8_t *)xam + 0x18);
        uint32_t xam_size = *(volatile uint32_t *)((uint8_t *)xam + 0x20);
        g_xam_base = xam_base;
        if ((xam_base & 0xFF000000) == 0x81000000) {
            if (xam_size == 0 || xam_size > 0x400000) xam_size = 0x280000;
            patch_revision_mismatch_in_range(xam_base, xam_base + xam_size);
            bump_9199_version_immediates(xam_base, xam_base + xam_size);
            g_fh1_log.xam_orig_max = expand_module_eat(xam_base, g_xam_eat, g_xam_stub_table, 2500);
        }
    }

    detour_install(&d_sysupd, "XamSysUpdateCheck", (void *)ADDR_9199_XAM_SYSUPDATE_CHECK, (const void *)Fh1SysUpdateHook);
    detour_install(&d_upddlg, "XamUpdateDialog",   (void *)ADDR_9199_XAM_UPDATE_DIALOG,   (const void *)Fh1UpdateDialogHook);

    if (krnl) {
        XexGetProcedureAddress(krnl, ORD_XexGetProcedureAddress, &p_getproc);
        if (p_getproc) {
            /* EAT stubs handle all missing ordinals safely */
        }
    }

    g_dash_ready = 1;
    /* no red ring lock */

    /* Continuously flush any recorded missing ordinal calls to Hdd:\fh1_log.txt every 2 seconds */
    interval = -20000000LL;
    for (;;) {
        KeDelayExecutionThread(0, 0, &interval);
        /* Wait for Forza Horizon 1 (0x4D5309C9) + 10s, then write hit log with valid ByteOffset */
    {
        int dumped = 0;
        while (!dumped) {
            int64_t iv = -20000000LL;
            KeDelayExecutionThread(0, 0, &iv);
            uint32_t tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0;
            if (tid == 0x4D5309C9) {
                dumped = 1;
                int64_t wait10 = -100000000LL;
                KeDelayExecutionThread(0, 0, &wait10);
                write_fh1_hit_log();
            }
        }
    }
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
