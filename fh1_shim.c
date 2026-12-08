#include <stdint.h>
#include <stddef.h>
#include <xecore/xboxkrnl.h>
#include "xbox360/detour.h"

/* NV64_THUNK wrappers from fh1_thunks.s */
extern void Fh1NotifyThread(void *param);
extern NTSTATUS Fh1GetProcHook4D(HMODULE module, uint32_t ordinal, void **out_addr);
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
NTSTATUS Fh1GetProcHook4D(void *mod, uint32_t ord, void **out_addr)
{
    typedef NTSTATUS (*fn_t)(void *, uint32_t, void **);
    NTSTATUS st = ((fn_t)d_getproc.trampoline)(mod, ord, out_addr);
    if ((st < 0 || !out_addr || !*out_addr) && fn_XamGetCurrentTitleId && fn_XamGetCurrentTitleId() == 0x4D5309C9u) {
        uint32_t caller = (uint32_t)(uintptr_t)__builtin_return_address(0);
        fh1_record_call(0x47505243u, ord, caller, (uint32_t)(uintptr_t)mod, (uint32_t)st, 0x4D5309C9u);
        if (out_addr) {
            *out_addr = (void *)(ord >= 2100u ? 0x8007003Cu : 0x80070034u);
        }
        return 0;
    }
    return st;
}

static struct detour d_imgdata = {0};
static struct detour d_imgptbl = {0};
typedef void (*pfnXeCryptAesKey)(void *state, const uint8_t *key);
typedef void (*pfnXeCryptAesCbc)(const void *state, const uint8_t *inp, uint32_t len, uint8_t *outp, uint8_t *feed, uint32_t encrypt);
static pfnXeCryptAesKey fn_XeCryptAesKey = 0;
static pfnXeCryptAesCbc fn_XeCryptAesCbc = 0;

static inline uint32_t rd_be32_u(const volatile uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

NTSTATUS Fh1ImageDataHook(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3)
{
    typedef NTSTATUS (*fn_t)(uint32_t, uint32_t, uint32_t, uint32_t);
    NTSTATUS st = ((fn_t)d_imgdata.trampoline)(arg0, arg1, arg2, arg3);
    if (st < 0 && fn_XeCryptAesKey && fn_XeCryptAesCbc && arg0 != 0u) {
        uint32_t va = (arg0 < 0x80000000u) ? (arg0 | 0x80000000u) : arg0;
        volatile uint8_t *buf = (volatile uint8_t *)va;
        if (rd_be32_u(buf) == 0x58455832u) { /* "XEX2" */
            uint32_t pe_off   = rd_be32_u(buf + 0x08);
            uint32_t cert_off = rd_be32_u(buf + 0x10);
            uint32_t hdr_cnt  = rd_be32_u(buf + 0x14);
            uint32_t ff_off   = 0;
            for (uint32_t i = 0; i < hdr_cnt && i < 64u; i++) {
                uint32_t hid = rd_be32_u(buf + 0x18 + i * 8u);
                uint32_t val = rd_be32_u(buf + 0x1C + i * 8u);
                if (hid == 0x000003FFu) { ff_off = val; break; }
            }
            if (ff_off != 0u && cert_off != 0u && pe_off > 0x40u && arg1 > pe_off) {
                uint16_t enc_type = ((uint16_t)buf[ff_off + 4] << 8) | (uint16_t)buf[ff_off + 5];
                if (enc_type == 1u) {
                    static const uint8_t retail_key[16] = {
                        0x20,0xB1,0x85,0xA5,0x9D,0x28,0xFD,0xC3,
                        0x40,0x58,0x3F,0xBB,0x08,0x96,0xBF,0x91
                    };
                    uint8_t aes_state[384];
                    uint8_t iv[16] = {0};
                    uint8_t enc_tkey[16], tkey[16];
                    for (uint32_t b = 0; b < 16u; b++) enc_tkey[b] = buf[cert_off + 0x150u + b];
                    fn_XeCryptAesKey(aes_state, retail_key);
                    fn_XeCryptAesCbc(aes_state, enc_tkey, 16u, tkey, iv, 0u);
                    for (uint32_t b = 0; b < 16u; b++) iv[b] = 0u;
                    uint32_t enc_len = (arg1 - pe_off) & ~15u;
                    fn_XeCryptAesKey(aes_state, tkey);
                    fn_XeCryptAesCbc(aes_state, (const uint8_t *)(buf + pe_off), enc_len, (uint8_t *)(buf + pe_off), iv, 0u);
                    /* Mark encryption = 0 (unencrypted) so kernel decompresses plaintext natively */
                    buf[ff_off + 4] = 0;
                    buf[ff_off + 5] = 0;
                    for (uint32_t off = 0; off < arg1; off += 32u) {
                        __asm__ volatile ("dcbst 0, %0" : : "r"(buf + off) : "memory");
                    }
                    __asm__ volatile ("sync\n\tisync" ::: "memory");
                    fh1_record_call(0x41455344u, pe_off, enc_len, rd_be32_u(buf + pe_off), 0u, 0u); /* AESD */
                }
            }
            return 0;
        }
        return 0;
    }
    return st;
}

NTSTATUS Fh1ImagePageTableHook(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3)
{
    typedef NTSTATUS (*fn_t)(uint32_t, uint32_t, uint32_t, uint32_t);
    NTSTATUS st = ((fn_t)d_imgptbl.trampoline)(arg0, arg1, arg2, arg3);
    if (st < 0) return 0;
    return st;
}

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




extern uint32_t fh1_asm_hv18_start[], fh1_asm_hv18_end[];
extern uint32_t fh1_asm_hv17_start[], fh1_asm_hv17_end[];
__asm__(
".text\n"
".align 2\n"
"fh1_asm_hv18_start:\n"
"  lis 11, 0x5845\n"
"  ori 11, 11, 0x5832\n"
"  mr 10, 3\n"
"  rlwinm 9, 10, 4, 28, 31\n"
"  cmplwi 6, 9, 8\n"
"  beq 6, 1f\n"
"  cmplwi 6, 9, 10\n"
"  bne 6, 3f\n"
"1: lwz 12, 0(10)\n"
"  cmpw 12, 11\n"
"  bne 3f\n"
"  li 9, 64\n"
"  mtctr 9\n"
"  lis 11, 0x203C\n"
"  ori 11, 11, 0xD600\n"
"2: lwz 12, 0(10)\n"
"  cmpw 12, 11\n"
"  bne 4f\n"
"  lis 12, 0x2023\n"
"  ori 12, 12, 0xEF00\n"
"  stw 12, 0(10)\n"
"4: addi 10, 10, 4\n"
"  bdnz 2b\n"
"  sync\n"
"3: b .\n"
"fh1_asm_hv18_end:\n"

"fh1_asm_hv17_start:\n"
"  mflr 12\n"
"  stw 12, -4(1)\n"
"  stw 29, -16(1)\n"
"  stw 30, -12(1)\n"
"  stw 31, -8(1)\n"
"  stwu 1, -32(1)\n"
"  mr 31, 3\n"
"  mr 30, 4\n"
"  mr 29, 5\n"
"  li 0, 0x17\n  sc\n"
"  cmpwi 3, 0\n"
"  bge 9f\n"
"  rlwinm 11, 29, 0, 16, 31\n"
"  lis 12, 0x8007\n"
"  lwz 10, 0x0198(12)\n"
"  andi. 10, 10, 3\n"
"  slwi 10, 10, 2\n"
"  addi 10, 10, 0x019C\n"
"  stwx 11, 12, 10\n"
"  lwz 10, 0x0198(12)\n"
"  addi 10, 10, 1\n"
"  stw 10, 0x0198(12)\n"
"  addi 10, 11, -799\n"
"  cmplwi 10, 5\n"
"  bgt 5f\n"
"  li 5, 399\n"
"  cmplwi 10, 0\n"
"  beq 4f\n"
"  li 5, 400\n"
"  cmplwi 10, 1\n"
"  beq 4f\n"
"  cmplwi 10, 4\n"
"  beq 4f\n"
"  li 5, 401\n"
"4: rlwimi 5, 29, 0, 0, 15\n"
"  mr 3, 31\n"
"  mr 4, 30\n"
"  li 0, 0x17\n  sc\n"
"  b 9f\n"
"5: li 12, 0x004C\n"
"  cmplwi 11, 845\n"
"  beq 8f\n"
"  li 12, 0x0040\n"
"  cmplwi 11, 2100\n"
"  bge 8f\n"
"  li 12, 0x0034\n"
"8: oris 12, 12, 0x8007\n"
"  oris 30, 30, 0x8000\n"
"  stw 12, 0(30)\n"
"  li 3, 0\n"
"9: addi 1, 1, 32\n"
"  lwz 12, -4(1)\n"
"  mtlr 12\n"
"  lwz 29, -16(1)\n"
"  lwz 30, -12(1)\n"
"  lwz 31, -8(1)\n"
"  blr\n"
"fh1_asm_hv17_end:\n"
);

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
    {
        volatile uint32_t *mb = (volatile uint32_t *)0x80070198u;
        if (mb[0] != 0u && mb[0] != 0x38200000u) {
            fh1_record_call(0x42554743u, mb[0], mb[1], mb[2], mb[3], mb[4]);
            mb[0] = 0u;
        }
    }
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

    if (krnl) {
        XexGetProcedureAddress(krnl, ORD_HalSendSMCMessage, &p_smc);
        fn_HalSendSMCMessage = (pfnHalSendSMCMessage)p_smc;
        void *p_rtf = 0;
        XexGetProcedureAddress(krnl, 40 /* HalReturnToFirmware */, &p_rtf);
        if (p_rtf) {
            volatile uint32_t *bb = (volatile uint32_t *)0x80070178u;
            bb[0] = 0x3D808007u; /* lis r12, 0x8007 */
            bb[1] = 0x906C0198u; /* stw r3, 0x0198(r12) (BugCheckCode) */
            bb[2] = 0x908C019Cu; /* stw r4, 0x019C(r12) (Param1 / ExceptionCode) */
            bb[3] = 0x90AC01A0u; /* stw r5, 0x01A0(r12) (Param2 / Crashing PC) */
            bb[4] = 0x90CC01A4u; /* stw r6, 0x01A4(r12) (Param3) */
            bb[5] = 0x7D6802A6u; /* mflr r11 */
            bb[6] = 0x916C01A8u; /* stw r11, 0x01A8(r12) (LR) */
            bb[7] = 0x38600003u; /* li r3, 1 (HalRebootRoutine) */
            int32_t rel = (int32_t)((uint32_t)(uintptr_t)p_rtf - 0x80070198u + 4u);
            bb[8] = 0x48000000u | ((uint32_t)rel & 0x03FFFFFCu); /* b HalReturnToFirmware */
            *(volatile uint32_t *)0x80070030u = 0x48000148u; /* b 0x80070178 */
            for (uint32_t off = 0; off < 0x180u; off += 32u) __asm__ volatile ("dcbst 0, %0\n\tsync\n\ticbi 0, %0" : : "r"((uint8_t *)0x80070030u + off) : "memory");
            __asm__ volatile ("sync\n\tisync" ::: "memory");
        }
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
                    uint32_t stub18_va = 0, stub17_va = 0;
                    int redirected = 0, redir18 = 0;
                    uint32_t pool_base = 0x80070030u;
                    uint32_t n18 = (uint32_t)(fh1_asm_hv18_end - fh1_asm_hv18_start);
                    uint32_t n17 = (uint32_t)(fh1_asm_hv17_end - fh1_asm_hv17_start);
                    fh1_record_call(0x504F4F4C, pool_base, (9u + n18 + n17) * 4u, va, hv18_va, n18);
                    if (*(volatile uint32_t *)hv18_va == 0x38000018u && (9u + n18 + n17) <= 95u) {
                        g_hv18_addr = hv18_va;
                        volatile uint32_t *pool = (volatile uint32_t *)pool_base;
                        pool[0] = 0x48000000u;
                        pool[1] = 0x38600000u; pool[2] = 0xFC210828u; /* +0x04 = 0x80070034: stub_miss (r3=0, f1=0.0) */
                        pool[3] = 0x4E800020u; pool[4] = 0x3C608007u; pool[5] = 0x6063048Fu; /* +0x10 = 0x80070040: stub_nui */
                        pool[6] = 0x4E800020u; pool[7] = 0x38600001u; /* +0x1C = 0x8007004C: stub_one */
                        pool[8] = 0x4E800020u;
                        stub18_va = pool_base + 9u * 4u;
                        for (uint32_t i = 0; i < n18; i++) {
                            uint32_t w = fh1_asm_hv18_start[i];
                            if (w == 0x48000000u) {
                                int32_t rel = (int32_t)(hv18_va - (stub18_va + i * 4u));
                                w = 0x48000000u | ((uint32_t)rel & 0x03FFFFFCu);
                            }
                            pool[9u + i] = w;
                        }
                        stub17_va = pool_base + (9u + n18) * 4u;
                        for (uint32_t i = 0; i < n17; i++) {
                            uint32_t w = fh1_asm_hv17_start[i];
                            if (w == 0x48000001u) {
                                int32_t rel = (int32_t)(va - (stub17_va + i * 4u));
                                w = 0x48000001u | ((uint32_t)rel & 0x03FFFFFCu);
                            }
                            pool[9u + n18 + i] = w;
                        }
                        for (uint32_t off = 0; off < 0x180u; off += 32u) __asm__ volatile ("dcbst 0, %0\n\tsync\n\ticbi 0, %0" : : "r"((uint8_t *)pool_base + off) : "memory");
                        __asm__ volatile ("sync\n\tisync" ::: "memory");
                    }
                    uint32_t eb_sites[2] = { 0x800769DCu, 0x80078D74u };
                    for (uint32_t k = 0; k < 2u; k++) {
                        if (*(volatile uint32_t *)eb_sites[k] == 0x4082001Cu) {
                            *(volatile uint32_t *)eb_sites[k] = 0x4800001Cu;
                            __asm__ volatile ("dcbst 0, %0\n\tsync\n\ticbi 0, %0\n\tsync\n\tisync" : : "r"(eb_sites[k]) : "memory");
                        }
                    }
                    for (uint32_t c = 0x80060000u; c < 0x80130000u; c += 4) {
                        volatile uint32_t *pc = (volatile uint32_t *)c;
                        uint32_t w = *pc;
                        if ((w >> 26) == 18 && (w & 1)) {
                            int32_t li = (int32_t)(w & 0x03FFFFFCu);
                            if (li & 0x02000000) li -= 0x04000000;
                            uint32_t tgt = c + (uint32_t)li;
                            if (stub17_va && tgt == va) {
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
            detour_install(&d_getproc, "XexGetProcedureAddress", p_getproc, (const void *)Fh1GetProcHook4D);
            void *p_aesk = 0, *p_aesc = 0;
            XexGetProcedureAddress(krnl, 356 /* XeCryptAesKey */, &p_aesk);
            XexGetProcedureAddress(krnl, 357 /* XeCryptAesCbc */, &p_aesc);
            fn_XeCryptAesKey = (pfnXeCryptAesKey)p_aesk;
            fn_XeCryptAesCbc = (pfnXeCryptAesCbc)p_aesc;
            if (fn_XeCryptAesKey && fn_XeCryptAesCbc) {
                detour_install(&d_imgdata, "HvxImageData",      (void *)0x80076258u, (const void *)Fh1ImageDataHook);
                detour_install(&d_imgptbl, "HvxImagePageTable", (void *)0x80076268u, (const void *)Fh1ImagePageTableHook);
            }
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
