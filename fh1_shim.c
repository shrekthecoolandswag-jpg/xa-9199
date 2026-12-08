#include <stdint.h>
#include <stddef.h>
#include <xecore/xboxkrnl.h>
#include "xbox360/detour.h"

/* NV64_THUNK wrappers from fh1_thunks.s */
extern void Fh1NotifyThread(void *param);
extern NTSTATUS Fh1GetProcHook(HMODULE module, uint32_t ordinal, void **out_addr);
extern NTSTATUS Fh1XexpGetProcHook(uint32_t ordinal, HMODULE module, void **out_addr);
extern uint32_t Fh1HvResolveHook(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6);
extern uint32_t Fh1Hv18Hook(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6);
static volatile uint32_t g_hv17_addr = 0;
static inline uint32_t call_hv_resolve_17(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6) {
    typedef uint32_t (*fn_hv17_t)(uint32_t, uint32_t, uint32_t, uint32_t);
    return ((fn_hv17_t)g_hv17_addr)(r3, r4, r5, r6);
}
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
static volatile int  g_fh1_launched = 0;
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
        g_fh1_log.entries[idx].tid = 0;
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
    g_fh1_launched = 1;
    return 1; /* TRUE = proceed with title launch instead of aborting back to dash */
}

static inline uint32_t rd_le32(const volatile void *p) {
    return __builtin_bswap32(*(const volatile uint32_t *)p);
}
static inline uint16_t rd_le16(const volatile void *p) {
    return __builtin_bswap16(*(const volatile uint16_t *)p);
}
static inline void wr_le32(volatile void *p, uint32_t v) {
    *(volatile uint32_t *)p = __builtin_bswap32(v);
}

static uint32_t expand_krnl_eat_inplace(uint32_t image_base, uint32_t *stub_table) {
    volatile uint8_t *base = (volatile uint8_t *)image_base;
    uint32_t pe_off = rd_le32(base + 0x3C);
    if (pe_off == 0 || pe_off > 0x4000) return 0;
    uint32_t exp_rva = rd_le32(base + pe_off + 24 + 96);
    if (!exp_rva) return 0;
    volatile uint32_t *exp_dir = (volatile uint32_t *)(base + exp_rva);
    uint32_t num_funcs = rd_le32(&exp_dir[5]);
    uint32_t eat_rva = rd_le32(&exp_dir[7]);
    if (num_funcs != 797) return num_funcs;

    volatile uint32_t *eat = (volatile uint32_t *)(base + eat_rva);
    int eat_is_be = (eat[0] < 0x01000000u);
    for (uint32_t i = 797; i < 860; i++) {
        uint32_t rva = stub_table[i] - image_base;
        eat[i] = eat_is_be ? rva : __builtin_bswap32(rva);
    }
    eat[798] = eat[398]; /* ord 799 -> ord 399 (XMACreateContext) */
    eat[802] = eat[399]; /* ord 803 -> ord 400 (XMAInitializeContext) */
    eat[803] = eat[400]; /* ord 804 -> ord 401 (XMADestroyContext) */
    for (uint32_t off = 796 * 4; off < 860 * 4; off += 128) {
        __asm__ volatile ("dcbst 0, %0" : : "r"((uint8_t *)eat + off) : "memory");
    }
    __asm__ volatile ("sync" ::: "memory");
    wr_le32(&exp_dir[5], 860);
    __asm__ volatile ("dcbst 0, %0\n\tsync\n\tisync\n\t" : : "r"(exp_dir) : "memory");
    return num_funcs;
}

static volatile uint32_t g_hv18_addr = 0;
static volatile uint32_t g_hv17_ords[64];
static volatile uint32_t g_hv17_cnt = 0;
uint32_t Fh1Hv18HookC(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6) {
    typedef uint32_t (*fn_hv18_t)(uint32_t, uint32_t, uint32_t, uint32_t);
    int patched = 0;
    if (r3 >= 0x80000000u && r4 >= 0x100u && r4 <= 0x40000u && (r3 & 3u) == 0) {
        volatile uint32_t *hdr = (volatile uint32_t *)r3;
        uint32_t words = r4 >> 2;
        for (uint32_t i = 0; i < words; i++) {
            if (hdr[i] == 0x203CD600u) { /* 2.0.15574.0 */
                hdr[i] = 0x2023EF00u;    /* 2.0.9199.0 */
                __asm__ volatile ("dcbst 0, %0\n\tsync" : : "r"(&hdr[i]) : "memory");
                patched++;
            }
        }
    }
    uint32_t res = ((fn_hv18_t)g_hv18_addr)(r3, r4, r5, r6);
    if (patched || res != 0) {
        fh1_record_call(0x48563138 /* HV18 */, res, (uint32_t)patched, r3, r4, r5);
    }
    return res;
}

uint32_t Fh1HvResolveHookC(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6) {
    uint32_t res = call_hv_resolve_17(r3, r4, r5, r6);
    if (res != 0) {
        return res;
    }
    fh1_record_call(0x48563137 /* HV17 */, r3, r4, r5, r6, 0);

    if (r4 == 799 || r4 == 788 || r4 == 784) {
        return call_hv_resolve_17(r3, 399, r5, r6);
    }
    if (r4 == 803 || r4 == 789 || r4 == 785) {
        return call_hv_resolve_17(r3, 400, r5, r6);
    }
    if (r4 == 804 || r4 == 792 || r4 == 786) {
        return call_hv_resolve_17(r3, 401, r5, r6);
    }
    if (r4 == 2181) {
        return g_xam_stub_table[2180];
    }
    if (r4 >= 2100 && r4 < 2500) {
        return g_xam_stub_table[r4];
    }
    return g_krnl_stub_table[0];
}

NTSTATUS Fh1XexpGetProcHookC(uint32_t ordinal, HMODULE module, void **out_addr) {
    typedef NTSTATUS (*fn_xexp_t)(uint32_t, HMODULE, void **);
    fn_xexp_t orig = (fn_xexp_t)d_getproc.trampoline;
    NTSTATUS st = orig(ordinal, module, out_addr);
    if (st >= 0 && out_addr && *out_addr) {
        return st;
    }
    if (!out_addr) return st;

    uint32_t mbase = module ? *(volatile uint32_t *)((uint8_t *)module + 0x18) : 0;
    fh1_record_call(0x58455850 /* XEXP */, mbase, ordinal, (uint32_t)st, 0, 0);

    if (ordinal == 799 || ordinal == 788 || ordinal == 784) {
        return orig(399, module, out_addr);
    }
    if (ordinal == 803 || ordinal == 789 || ordinal == 785) {
        return orig(400, module, out_addr);
    }
    if (ordinal == 804 || ordinal == 792 || ordinal == 786) {
        return orig(401, module, out_addr);
    }
    if (ordinal == 2181) {
        *out_addr = (void *)g_xam_stub_table[2180];
        return 0;
    }
    if (ordinal >= 2100 && ordinal < 2500) {
        *out_addr = (void *)g_xam_stub_table[ordinal];
        return 0;
    }
    *out_addr = (void *)g_krnl_stub_table[0];
    return 0;
}

NTSTATUS Fh1GetProcHookC(HMODULE module, uint32_t ordinal, void **out_addr) {
    typedef NTSTATUS (*fn_getproc_t)(HMODULE, uint32_t, void **);
    fn_getproc_t orig = (fn_getproc_t)d_getproc.trampoline;
    NTSTATUS st = orig(module, ordinal, out_addr);
    if (st >= 0 && out_addr && *out_addr) {
        return st;
    }
    if (!out_addr) return st;
    uint32_t mbase = module ? *(volatile uint32_t *)((uint8_t *)module + 0x18) : 0;
    fh1_record_call(mbase, ordinal, (uint32_t)st, 0, 0, 0);

    if (ordinal == 799 || ordinal == 788 || ordinal == 784) {
        return orig(module, 399, out_addr);
    }
    if (ordinal == 803 || ordinal == 789 || ordinal == 785) {
        return orig(module, 400, out_addr);
    }
    if (ordinal == 804 || ordinal == 792 || ordinal == 786) {
        return orig(module, 401, out_addr);
    }
    if (ordinal == 2181) {
        *out_addr = (void *)g_xam_stub_table[2180];
        return 0;
    }
    if (ordinal >= 2100 && ordinal < 2500) {
        *out_addr = (void *)g_xam_stub_table[ordinal];
        return 0;
    }
    *out_addr = (void *)g_krnl_stub_table[0];
    return 0;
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
    if (image_base == 0x80040000 && num_funcs == 797 && new_max_ordinals > 805) {
        new_eat[798] = old_eat[398]; /* ord 799 -> ord 399 (XMACreateContext) */
        new_eat[802] = old_eat[399]; /* ord 803 -> ord 400 (XMAInitializeContext) */
        new_eat[803] = old_eat[400]; /* ord 804 -> ord 401 (XMADestroyContext) */
    }

    for (uint32_t off = 0; off < new_max_ordinals * 4; off += 128) {
        __asm__ volatile ("dcbst 0, %0" : : "r"((uint8_t *)new_eat + off) : "memory");
    }
    __asm__ volatile ("sync" ::: "memory");

    uint32_t new_eat_rva = (uint32_t)new_eat - image_base;
    volatile uint32_t *p_size_of_image = (volatile uint32_t *)(base + pe_off + 24 + 56);
    uint32_t needed_size = new_eat_rva + new_max_ordinals * 4 + 0x1000;
    if (*p_size_of_image < needed_size) {
        *p_size_of_image = needed_size;
    }
    exp_dir[7] = new_eat_rva;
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

static void flush_log_to_hdd(void);
NTSTATUS Fh1LoadImgHookC(const char *name, uint32_t flags, uint32_t min_ver, HMODULE *mod)
{
    typedef NTSTATUS (*fn_t)(const char *, uint32_t, uint32_t, HMODULE *);
    NTSTATUS st = ((fn_t)d_loadimg.trampoline)(name, flags, min_ver, mod);
    log_xex_event(0x4C494D47 /* LIMG */, (uint32_t)st, min_ver, name);
    if (name && name[0] == '\\' && name[8] == 'C') { /* \Device\CdRom0\default.xex */
        uint32_t n = g_hv17_cnt;
        if (n > 64) n = 64;
        for (uint32_t i = 0; i < n; i++) {
            fh1_record_call(0x48563137 /* HV17 */, g_hv17_ords[i], i, n, 0, 0);
        }
        flush_log_to_hdd();
    }
    return st;
}

NTSTATUS Fh1LoadExecHookC(const char *name, HMODULE *mod, uint32_t flags, uint32_t min_ver)
{
    typedef NTSTATUS (*fn_t)(const char *, HMODULE *, uint32_t, uint32_t);
    NTSTATUS st = ((fn_t)d_loadexec.trampoline)(name, mod, flags, min_ver);
    log_xex_event(0x4C455845 /* LEXE */, (uint32_t)st, min_ver, name);
    if (g_fh1_launched) {
        uint32_t n = g_hv17_cnt;
        if (n > 64) n = 64;
        for (uint32_t i = 0; i < n; i++) {
            fh1_record_call(0x48563137 /* HV17 */, g_hv17_ords[i], i, n, 0, 0);
        }
        flush_log_to_hdd();
        g_fh1_launched = 2;
    }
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
        int64_t offset = 0;
        const uint32_t cargs[9] = { (uint32_t)&fh, 0x40100000, (uint32_t)&oa, (uint32_t)&iosb, 0, 0x80, 1, 5, 0x60 };
        if ((int32_t)xa_kcall9(cargs, (void *)NtCreateFile) >= 0 && fh) {
            if ((int32_t)NtWriteFile(fh, 0, 0, 0, &iosb, (void *)out, total, &offset) >= 0) wrote_any = 1;
            NtClose(fh);
        }
    }
    if (wrote_any) {
        uint8_t smc[16] = {0};
        smc[0] = 0x99; smc[1] = 0x01; smc[2] = 0xF0;
        /* no LED lock */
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

    /* Check if previous run left crash telemetry in persistent RAM at 0x8003F000 (magic 0x4648314C) */
    {
        volatile uint32_t *persist = (volatile uint32_t *)0x8003F000u;
        if (persist[0] == 0x4648314Cu) {
            uint32_t n = persist[1];
            if (n > 64) n = 64;
            for (uint32_t i = 0; i < n; i++) {
                fh1_record_call(0x48563137 /* HV17 */, persist[2 + i], i, n, 0, 0);
            }
            uint32_t cidx = persist[128];
            for (uint32_t j = 0; j < 16; j++) {
                uint32_t lr_val = persist[129 + j];
                if (lr_val) fh1_record_call(0x4C52434C /* LRCL */, lr_val, j, cidx, 0, 0);
            }
            persist[0] = 0;
            flush_log_to_hdd();
        }
    }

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

    /* Locate and patch the ONLY STATUS_REVISION_MISMATCH (0xC0000059) in xboxkrnl .text (0x800B0000..0x800C8000) */
    for (uint32_t va = 0x80060000u; va < 0x80130000u; va += 4) {
        volatile uint32_t *p_rev = (volatile uint32_t *)va;
        if (p_rev[0] == 0x3C60C000u && p_rev[1] == 0x60630059u) {
            p_rev[0] = 0x38600000u; /* li r3, 0 */
            p_rev[1] = 0x60000000u; /* nop */
            __asm__ volatile ("dcbst 0, %0\n\tsync\n\ticbi 0, %0\n\tsync\n\tisync\n\t" : : "r"(p_rev) : "memory");
            fh1_record_call(0x52455646 /* REVF */, va, p_rev[0], p_rev[1], 0, 0);
            break;
        }
    }

    if (krnl) {
        void *p_li = 0, *p_le = 0;
        XexGetProcedureAddress(krnl, 408 /* XexLoadImage */, &p_li);
        XexGetProcedureAddress(krnl, 409 /* XexLoadExecutable */, &p_le);
        if (p_li) detour_install(&d_loadimg,  "XexLoadImage",      p_li, Fh1LoadImgHook);
        if (p_le) detour_install(&d_loadexec, "XexLoadExecutable", p_le, Fh1LoadExecHook);
        g_fh1_log.krnl_orig_max = expand_krnl_eat_inplace(0x80040000, g_krnl_stub_table);
    }

    if (xam) {
        uint32_t xam_base = *(volatile uint32_t *)((uint8_t *)xam + 0x18);
        uint32_t xam_size = *(volatile uint32_t *)((uint8_t *)xam + 0x20);
        g_xam_base = xam_base;
        if ((xam_base & 0xFF000000) == 0x81000000) {
            if (xam_size == 0 || xam_size > 0x400000) xam_size = 0x280000;
            patch_revision_mismatch_in_range(xam_base, xam_base + xam_size);
        }
    }

    if (krnl) {
        XexGetProcedureAddress(krnl, ORD_XexGetProcedureAddress, &p_getproc);
        if (p_getproc) {
            uint32_t *insns = (uint32_t *)p_getproc;
            void *inner_target = 0;
            for (int k = 0; k < 10; k++) {
                uint32_t w = insns[k];
                if ((w >> 26) == 18 && (w & 1)) {
                    int32_t li = (int32_t)(w & 0x03FFFFFCu);
                    if (li & 0x02000000) li -= 0x04000000;
                    inner_target = (void *)((uint32_t)&insns[k] + li);
                    break;
                }
            }
            /* insns[14] (0x80078040) is bl 0x80076650 (XexpGetProcedureAddress(ordinal, module, out_addr)) */
            uint32_t w14 = insns[14];
            void *xexp_getproc = (void *)0x80076650;
            if ((w14 >> 26) == 18 && (w14 & 1)) {
                int32_t li = (int32_t)(w14 & 0x03FFFFFCu);
                if (li & 0x02000000) li -= 0x04000000;
                xexp_getproc = (void *)((uint32_t)&insns[14] + li);
            }
            for (uint32_t va = 0x80060000u; va < 0x80130000u; va += 4) {
                volatile uint32_t *p_hv17 = (volatile uint32_t *)va;
                if (p_hv17[0] == 0x38000017u && p_hv17[1] == 0x44000002u && p_hv17[2] == 0x4E800020u) {
                    g_hv17_addr = va;
                    g_fh1_log.xam_orig_max = va;
                    /* 1. Pure zero-stack PPC leaf stub for HV18 (va + 0x10 = 0x80076248) inside 0x80076D78..0x80076DD4 (24 words max!) */
                    uint32_t hv18_va = va + 0x10u;
                    uint32_t stub18_va = 0x80076D78u; /* exact start of dead XexpVerifyMinimumVersion (ends at 0x80076DD4) */
                    int redirected = 0, redir18 = 0;
                    if (((volatile uint32_t *)hv18_va)[0] == 0x38000018u) {
                        g_hv18_addr = hv18_va;
                        volatile uint32_t *p = (volatile uint32_t *)stub18_va;
                        /* Indices 0..20 (21 words <= 24 words, never touches 0x80076DD8!) */
                        p[0]  = 0x3D808000u; /* 0: lis r12, 0x8000 */
                        p[1]  = 0x7C036040u; /* 1: cmplw cr0, r3, r12 */
                        p[2]  = 0x41800000u | ((20u - 2u) * 4u); /* 2: blt -> 20 (tail) */
                        p[3]  = 0x3D80A000u; /* 3: lis r12, 0xA000 */
                        p[4]  = 0x7C036040u; /* 4: cmplw cr0, r3, r12 */
                        p[5]  = 0x40800000u | ((20u - 5u) * 4u); /* 5: bge -> 20 (tail) */
                        p[6]  = 0x2B040100u; /* 6: cmplwi cr6, r4, 0x100 */
                        p[7]  = 0x41980000u | ((20u - 7u) * 4u); /* 7: blt cr6 -> 20 (tail) */
                        p[8]  = 0x5489F0BEu; /* 8: rlwinm r9, r4, 30, 2, 31 (words = r4 >> 2) */
                        p[9]  = 0x7D2903A6u; /* 9: mtctr r9 */
                        p[10] = 0x7C6A1B78u; /* 10: mr r10, r3 */
                        p[11] = 0x3D60203Cu; /* 11: lis r11, 0x203C */
                        p[12] = 0x616BD600u; /* 12: ori r11, r11, 0xD600 (0x203CD600 = 15574) */
                        p[13] = 0x818A0000u; /* 13: loop: lwz r12, 0(r10) */
                        p[14] = 0x7C0C5800u; /* 14: cmpw cr0, r12, r11 */
                        p[15] = 0x40820000u | ((18u - 15u) * 4u); /* 15: bne -> 18 (next) */
                        p[16] = 0x3D802023u; /* 16: lis r12, 0x2023 */
                        p[17] = 0x618CEF00u; /* 17: ori r12, r12, 0xEF00 (0x2023EF00 = 9199) */
                        /* wait: need 1 more word for stw + dcbst -> 22 words total (0x80076D78..0x80076DCC <= 0x80076DD4!) */
                        p[2]  = 0x41800000u | ((22u - 2u) * 4u);
                        p[5]  = 0x40800000u | ((22u - 5u) * 4u);
                        p[7]  = 0x41980000u | ((22u - 7u) * 4u);
                        p[15] = 0x40820000u | ((20u - 15u) * 4u);
                        p[18] = 0x918A0000u; /* 18: stw r12, 0(r10) */
                        p[19] = 0x7C0050ACu; /* 19: dcbst 0, r10 */
                        p[20] = 0x394A0004u; /* 20: next: addi r10, r10, 4 */
                        p[21] = 0x42000000u | (((uint32_t)(13 - 21) * 4u) & 0xFFFFu); /* 21: bdnz -> 13 */
                        int32_t tail18 = (int32_t)(hv18_va - (stub18_va + 22u * 4u));
                        p[22] = 0x48000000u | ((uint32_t)tail18 & 0x03FFFFFCu); /* 22: b hv18_va */
                        for (uint32_t off = 0; off < 23u * 4u; off += 32u) {
                            __asm__ volatile ("dcbst 0, %0\n\tsync\n\ticbi 0, %0" : : "r"((uint8_t *)p + off) : "memory");
                        }
                        __asm__ volatile ("sync\n\tisync" ::: "memory");
                    }

                    /* 2. PPC stub for HV17 (va = 0x80076238): saves LR/r3/r4 across sc (hypervisor clobbers volatile r4..r12!) */
                    extern uint32_t xa_trampolines[];
                    uint32_t stub17_va = (uint32_t)&xa_trampolines[0];
                    {
                        volatile uint32_t *q = (volatile uint32_t *)stub17_va;
                        /* Place title-callable stubs inside xboxkrnl.exe executable .text (0x800763EC..0x80076418) so title NX never faults! */
                        volatile uint32_t *kstub = (volatile uint32_t *)0x800763ECu;
                        /* kstub[0..10] = 0x800763EC: s_miss -> log LR to 0x8003F200 ring, li r3, 0; blr */
                        kstub[0]  = 0x7D8802A6u; /* mflr r12 */
                        kstub[1]  = 0x3D608003u; /* lis r11, 0x8003 */
                        kstub[11]  = 0x616BF200u; /* ori r11, r11, 0xF200 */
                        kstub[12]  = 0x814B0000u; /* lwz r10, 0(r11) (ring idx) */
                        kstub[13]  = 0x392A0001u; /* addi r9, r10, 1 */
                        kstub[14]  = 0x912B0000u; /* stw r9, 0(r11) */
                        kstub[15]  = 0x554A103Eu; /* rlwinm r10, r10, 2, 26, 29 ((idx & 15) * 4) */
                        kstub[16]  = 0x396BF204u; /* addi r11, r11, 4 */
                        kstub[17]  = 0x7D8B512Eu; /* stwx r12, r11, r10 */
                        kstub[18]  = 0x38600000u; /* li r3, 0 */
                        kstub[19] = 0x4E800020u; /* blr */
                        /* kstub[2..4] = 0x800763F4: s_nui -> lis r3, 0x8007; ori r3, r3, 0x048F; blr */
                        kstub[11]  = 0x3C608007u; /* lis r3, 0x8007 */
                        kstub[12]  = 0x6063048Fu; /* ori r3, r3, 0x048F (E_NUI_NOTCONNECTED) */
                        kstub[13]  = 0x4E800020u; /* blr */
                        /* kstub[5..17] = 0x80076400: exact xam_stub_2181 (writes E_NUI_NOTCONNECTED=0x8007048F to 12(r3) & returns it) */
                        kstub[14]  = 0x3D608007u; /* lis r11, 0x8007 */
                        kstub[15]  = 0x616B048Fu; /* ori r11, r11, 0x048F (E_NUI_NOTCONNECTED) */
                        kstub[16]  = 0x2B030000u; /* cmplwi cr6, r3, 0 */
                        kstub[17]  = 0x419A0020u; /* beq cr6, +32 (kstub[25]) */
                        kstub[18]  = 0x39400000u; /* li r10, 0 */
                        kstub[19] = 0x91430000u; /* stw r10, 0(r3) */
                        kstub[20] = 0x91430004u; /* stw r10, 4(r3) */
                        kstub[21] = 0x91430008u; /* stw r10, 8(r3) */
                        kstub[22] = 0x9163000Cu; /* stw r11, 12(r3) */
                        kstub[23] = 0x91430010u; /* stw r10, 16(r3) */
                        kstub[24] = 0x91430014u; /* stw r10, 20(r3) */
                        kstub[25] = 0x7D635B78u; /* mr r3, r11 */
                        kstub[26] = 0x4E800020u; /* blr */
                        for (uint32_t off = 0; off < 28u * 4u; off += 32u) {
                            __asm__ volatile ("dcbst 0, %0\n\tsync\n\ticbi 0, %0" : : "r"((uint8_t *)kstub + off) : "memory");
                        }
                        __asm__ volatile ("sync\n\tisync" ::: "memory");

                        uint32_t s_miss = 0x800763ECu;
                        uint32_t s_nui  = 0x80076418u;
                        uint32_t s_2181 = 0x80076424u;
                        /* Save LR + r29..r31 in 0x30-byte stack frame so hypervisor sc cannot clobber LR/mod/ord! */
                        q[0]  = 0x7D8802A6u; /* 0: mflr r12 */
                        q[1]  = 0x9181FFF8u; /* 1: stw r12, -8(r1) */
                        q[2]  = 0x93A1FFE4u; /* 2: stw r29, -0x1C(r1) */
                        q[3]  = 0x93C1FFE8u; /* 3: stw r30, -0x18(r1) */
                        q[4]  = 0x93E1FFECu; /* 4: stw r31, -0x14(r1) */
                        q[5]  = 0x9421FFD0u; /* 5: stwu r1, -0x30(r1) */
                        q[6]  = 0x7C7F1B78u; /* 6: mr r31, r3 (save mod) */
                        q[7]  = 0x7C9E2378u; /* 7: mr r30, r4 (save ord) */
                        int32_t call17 = (int32_t)(va - (stub17_va + 8u * 4u));
                        q[8]  = 0x48000001u | ((uint32_t)call17 & 0x03FFFFFCu); /* 8: bl va */
                        q[9]  = 0x2B030000u; /* 9: cmplwi cr6, r3, 0 */
                        q[10] = 0x409A0000u | ((50u - 10u) * 4u); /* 10: bne cr6 -> 50 (epilogue) */
                        /* 11..20: record missing ordinal r30 into g_hv17_ords[g_hv17_cnt++] in pure PPC (no C calls!) */
                        volatile uint32_t *persist = (volatile uint32_t *)0x8003F000u;
                        persist[0] = 0x4648314Cu;
                        persist[1] = 0;
                        for (int z = 0; z < 17; z++) persist[128 + z] = 0;
                        uint32_t p_cnt = 0x8003F004u;
                        uint32_t p_arr = 0x8003F008u;
                        q[11] = 0x3D200000u | ((p_cnt >> 16) & 0xFFFFu);
                        q[12] = 0x61290000u | (p_cnt & 0xFFFFu);
                        q[13] = 0x81490000u; /* lwz r10, 0(r9) */
                        q[14] = 0x2B0A0040u; /* cmplwi cr6, r10, 64 */
                        q[15] = 0x40980018u; /* bge cr6, +24 (q[21]) */
                        q[16] = 0x396A0001u; /* addi r11, r10, 1 */
                        q[17] = 0x91690000u; /* stw r11, 0(r9) */
                        q[18] = 0x554A103Au; /* slwi r10, r10, 2 */
                        q[19] = 0x3D200000u | ((p_arr >> 16) & 0xFFFFu);
                        q[20] = 0x61290000u | (p_arr & 0xFFFFu);
                        /* wait: need 1 more instruction stwx r30, r9, r10 -> q[21], so shift rest to 22..51! */
                        q[10] = 0x409A0000u | ((51u - 10u) * 4u);
                        q[15] = 0x4098001Cu; /* bge cr6, +28 (q[22]) */
                        q[21] = 0x7FC9512Eu; /* stwx r30, r9, r10 */
                        /* 22: missing ordinal -> map XMA (799/803/804), 2181, Kinect (2100+), or 0 */
                        q[22] = 0x2B1E031Fu; /* 22: cmplwi cr6, r30, 799 */
                        q[23] = 0x409A0000u | ((27u - 23u) * 4u); /* 23: bne -> 27 */
                        q[24] = 0x7FE3FB78u; /* 24: mr r3, r31 */
                        q[25] = 0x3880018Fu; /* 25: li r4, 399 */
                        int32_t c17_a = (int32_t)(va - (stub17_va + 26u * 4u));
                        q[26] = 0x48000001u | ((uint32_t)c17_a & 0x03FFFFFCu); /* 26: bl va */
                        q[27] = 0x2B1E0323u; /* 27: cmplwi cr6, r30, 803 */
                        q[28] = 0x409A0000u | ((32u - 28u) * 4u); /* 28: bne -> 32 */
                        q[29] = 0x7FE3FB78u; /* 29: mr r3, r31 */
                        q[30] = 0x38800190u; /* 30: li r4, 400 */
                        int32_t c17_b = (int32_t)(va - (stub17_va + 31u * 4u));
                        q[31] = 0x48000001u | ((uint32_t)c17_b & 0x03FFFFFCu); /* 31: bl va */
                        q[32] = 0x2B1E0324u; /* 32: cmplwi cr6, r30, 804 */
                        q[33] = 0x409A0000u | ((37u - 33u) * 4u); /* 33: bne -> 37 */
                        q[34] = 0x7FE3FB78u; /* 34: mr r3, r31 */
                        q[35] = 0x38800191u; /* 35: li r4, 401 */
                        int32_t c17_c = (int32_t)(va - (stub17_va + 36u * 4u));
                        q[36] = 0x48000001u | ((uint32_t)c17_c & 0x03FFFFFCu); /* 36: bl va */
                        q[37] = 0x2B030000u; /* 37: cmplwi cr6, r3, 0 */
                        q[38] = 0x409A0000u | ((51u - 38u) * 4u); /* 38: bne -> 51 */
                        q[39] = 0x2B1E0885u; /* 39: cmplwi cr6, r30, 2181 */
                        q[40] = 0x409A0000u | ((44u - 40u) * 4u); /* 40: bne -> 44 */
                        q[41] = 0x3C600000u | ((s_2181 >> 16) & 0xFFFFu);
                        q[42] = 0x60630000u | (s_2181 & 0xFFFFu);
                        q[43] = 0x48000000u | ((51u - 43u) * 4u); /* 43: b -> 51 */
                        q[44] = 0x2B1E0834u; /* 44: cmplwi cr6, r30, 2100 */
                        q[45] = 0x41980000u | ((49u - 45u) * 4u); /* 45: blt -> 49 */
                        q[46] = 0x3C600000u | ((s_nui >> 16) & 0xFFFFu);
                        q[47] = 0x60630000u | (s_nui & 0xFFFFu);
                        q[48] = 0x48000000u | ((51u - 48u) * 4u); /* 48: b -> 51 */
                        q[49] = 0x3C600000u | ((s_miss >> 16) & 0xFFFFu);
                        q[50] = 0x60630000u | (s_miss & 0xFFFFu);
                        /* 51: epilogue */
                        q[51] = 0x38210030u;
                        q[52] = 0x8181FFF8u;
                        q[53] = 0x7D8803A6u;
                        q[54] = 0x83A1FFE4u;
                        q[55] = 0x83C1FFE8u;
                        q[56] = 0x83E1FFECu;
                        q[57] = 0x4E800020u;
                        for (uint32_t off = 0; off < 60u * 4u; off += 32u) {
                            __asm__ volatile ("dcbst 0, %0\n\tsync\n\ticbi 0, %0" : : "r"((uint8_t *)q + off) : "memory");
                        }
                        __asm__ volatile ("sync\n\tisync" ::: "memory");
                    }

                    for (uint32_t c = 0x80060000u; c < 0x80130000u; c += 4) {
                        volatile uint32_t *pc = (volatile uint32_t *)c;
                        uint32_t w = *pc;
                        if ((w >> 26) == 18 && (w & 1)) {
                            int32_t li = (int32_t)(w & 0x03FFFFFCu);
                            if (li & 0x02000000) li -= 0x04000000;
                            uint32_t tgt = c + (uint32_t)li;
                            if (tgt == va) {
                                int32_t new_li = (int32_t)(stub17_va - c);
                                *pc = 0x48000001u | ((uint32_t)new_li & 0x03FFFFFCu);
                                __asm__ volatile ("dcbst 0, %0\n\tsync\n\ticbi 0, %0\n\tsync\n\tisync\n\t" : : "r"(pc) : "memory");
                                redirected++;
                            } else if (g_hv18_addr && tgt == hv18_va) {
                                int32_t new_li = (int32_t)(stub18_va - c);
                                *pc = 0x48000001u | ((uint32_t)new_li & 0x03FFFFFCu);
                                __asm__ volatile ("dcbst 0, %0\n\tsync\n\ticbi 0, %0\n\tsync\n\tisync\n\t" : : "r"(pc) : "memory");
                                redir18++;
                            }
                        }
                    }
                    uint32_t stub_va = stub18_va;
                    fh1_record_call(0x48563146 /* HV1F */, va, redirected, redir18, stub_va, 0);
                    break;
                }
            }
        }
    }

    /* Keep 0x8191F498 (XamLoaderLaunchTitle) untouched; return 1 from XamUpdateDialog (0x818F8EE8) to proceed */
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
    int flushed = 0;
    for (;;) {
        KeDelayExecutionThread(0, 0, &interval);
        if (g_fh1_launched && !flushed) {
            int64_t wait3 = -30000000LL;
            KeDelayExecutionThread(0, 0, &wait3);
            flush_log_to_hdd();
            flushed = 1;
        } else if (flushed == 1 && fn_XamGetCurrentTitleId && fn_XamGetCurrentTitleId() == 0xFFFE07D1) {
            flush_log_to_hdd();
            flushed = 2;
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
