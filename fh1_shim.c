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
extern void Fh1Hv18Impl(void);
extern void Fh1Hv17Impl(void);
extern void Fh1BugCheck(uint32_t code, uint32_t p1, uint32_t p2, uint32_t p3);
static volatile uint32_t g_hv17_addr = 0;
static inline uint32_t call_hv_resolve_17(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6) {
    typedef uint32_t (*fn_hv17_t)(uint32_t, uint32_t, uint32_t, uint32_t);
    return ((fn_hv17_t)g_hv17_addr)(r3, r4, r5, r6);
}
extern uint32_t Fh1SysUpdateHook(void *r3, void *r4, void *r5);
extern uint32_t Fh1UpdateDialogHook(void *r3, void *r4, void *r5);

/* Verified unreferenced xboxkrnl .text slack 0x8012BA70..0x8012BED0 (user + kernel executable) */
#define VA_POOL_BASE  0x8012BB00u
#define VA_STUB_MISS  0x8012BB04u
#define VA_STUB_ONE   0x8012BB20u
#define VA_XAM_2181   0x8012BB28u
#define VA_STUB_W204  0x8012BB54u
#define VA_STUB_HV18  0x8012BB68u
#define VA_STUB_HV17  0x8012BB78u
#define VA_STUB_BC    0x8012BB88u

typedef uint32_t (*pfnMmPhys)(void *);
static pfnMmPhys g_pfn_mmp = 0;
static void patch_fh1_title_code(void);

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
static volatile uint32_t g_xam_size = 0;
static volatile int g_flush_lock = 0;
static volatile uint32_t g_xmedia_st = 0;
static inline int is_retail_game_tid(uint32_t tid) {
    if (tid == 0u || (tid & 0xFF000000u) == 0xFF000000u) return 0;
    if (tid == 0xF5D20000u || tid == 0xC0DE9999u || tid == 0x00000189u) return 0;
    return 1;
}
static volatile uint32_t g_xmedia_mod = 0;
static volatile uint32_t g_getproc_cnt = 0;
static volatile uint32_t g_last_xmgp_ord = 0xFFFFFFFFu;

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

/* Real XeCrypt SHA-256 / SHA-384 / SHA-512 for 9199 (4-byte aligned, .bss = 0) */
typedef struct {
    uint32_t count;
    uint32_t state[8];
    uint8_t  buffer[64];
} fh1_sha256_ctx_t;

typedef struct {
    uint32_t count_hi;
    uint32_t count_lo;
    uint32_t state[16];
    uint8_t  buffer[128];
} fh1_sha512_ctx_t;

static inline uint32_t fh1_rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }
static inline uint64_t fh1_rotr64(uint64_t x, uint32_t n) { return (x >> n) | (x << (64u - n)); }

static void fh1_sha256_block(uint32_t state[8], const uint8_t blk[64]) {
    static const uint32_t K[64] = {
        0x428A2F98u, 0x71374491u, 0xB5C0FBCFu, 0xE9B5DBA5u, 0x3956C25Bu, 0x59F111F1u, 0x923F82A4u, 0xAB1C5ED5u,
        0xD807AA98u, 0x12835B01u, 0x243185BEu, 0x550C7DC3u, 0x72BE5D74u, 0x80DEB1FEu, 0x9BDC06A7u, 0xC19BF174u,
        0xE49B69C1u, 0xEFBE4786u, 0x0FC19DC6u, 0x240CA1CCu, 0x2DE92C6Fu, 0x4A7484AAu, 0x5CB0A9DCu, 0x76F988DAu,
        0x983E5152u, 0xA831C66Du, 0xB00327C8u, 0xBF597FC7u, 0xC6E00BF3u, 0xD5A79147u, 0x06CA6351u, 0x14292967u,
        0x27B70A85u, 0x2E1B2138u, 0x4D2C6DFCu, 0x53380D13u, 0x650A7354u, 0x766A0ABBu, 0x81C2C92Eu, 0x92722C85u,
        0xA2BFE8A1u, 0xA81A664Bu, 0xC24B8B70u, 0xC76C51A3u, 0xD192E819u, 0xD6990624u, 0xF40E3585u, 0x106AA070u,
        0x19A4C116u, 0x1E376C08u, 0x2748774Cu, 0x34B0BCB5u, 0x391C0CB3u, 0x4ED8AA4Au, 0x5B9CCA4Fu, 0x682E6FF3u,
        0x748F82EEu, 0x78A5636Fu, 0x84C87814u, 0x8CC70208u, 0x90BEFFFAu, 0xA4506CEBu, 0xBEF9A3F7u, 0xC67178F2u
    };
    uint32_t W[64];
    for (uint32_t i = 0; i < 16u; i++) {
        W[i] = ((uint32_t)blk[i * 4u] << 24) | ((uint32_t)blk[i * 4u + 1u] << 16) |
               ((uint32_t)blk[i * 4u + 2u] << 8) | (uint32_t)blk[i * 4u + 3u];
    }
    for (uint32_t i = 16u; i < 64u; i++) {
        uint32_t s0 = fh1_rotr32(W[i - 15u], 7u) ^ fh1_rotr32(W[i - 15u], 18u) ^ (W[i - 15u] >> 3);
        uint32_t s1 = fh1_rotr32(W[i - 2u], 17u) ^ fh1_rotr32(W[i - 2u], 19u) ^ (W[i - 2u] >> 10);
        W[i] = W[i - 16u] + s0 + W[i - 7u] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (uint32_t i = 0; i < 64u; i++) {
        uint32_t S1 = fh1_rotr32(e, 6u) ^ fh1_rotr32(e, 11u) ^ fh1_rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K[i] + W[i];
        uint32_t S0 = fh1_rotr32(a, 2u) ^ fh1_rotr32(a, 13u) ^ fh1_rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

void Fh1XeCryptSha256Init(fh1_sha256_ctx_t *ctx) {
    static const uint32_t IV[8] = {
        0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au, 0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u
    };
    if (!ctx) return;
    ctx->count = 0u;
    for (uint32_t i = 0; i < 8u; i++) ctx->state[i] = IV[i];
}

void Fh1XeCryptSha256Update(fh1_sha256_ctx_t *ctx, const uint8_t *inp, uint32_t len) {
    if (!ctx || !inp || !len) return;
    uint32_t idx = ctx->count & 63u;
    ctx->count += len;
    if (idx) {
        uint32_t fill = 64u - idx;
        if (len < fill) {
            for (uint32_t i = 0; i < len; i++) ctx->buffer[idx + i] = inp[i];
            return;
        }
        for (uint32_t i = 0; i < fill; i++) ctx->buffer[idx + i] = inp[i];
        fh1_sha256_block(ctx->state, ctx->buffer);
        inp += fill;
        len -= fill;
    }
    while (len >= 64u) {
        fh1_sha256_block(ctx->state, inp);
        inp += 64u;
        len -= 64u;
    }
    for (uint32_t i = 0; i < len; i++) ctx->buffer[i] = inp[i];
}

void Fh1XeCryptSha256Final(fh1_sha256_ctx_t *ctx, uint8_t *out, uint32_t out_len) {
    if (!ctx) return;
    uint32_t idx = ctx->count & 63u;
    uint64_t bits = ((uint64_t)ctx->count) << 3;
    ctx->buffer[idx++] = 0x80u;
    if (idx > 56u) {
        while (idx < 64u) ctx->buffer[idx++] = 0u;
        fh1_sha256_block(ctx->state, ctx->buffer);
        idx = 0u;
    }
    while (idx < 56u) ctx->buffer[idx++] = 0u;
    for (uint32_t i = 0; i < 8u; i++) {
        ctx->buffer[56u + i] = (uint8_t)(bits >> ((7u - i) * 8u));
    }
    fh1_sha256_block(ctx->state, ctx->buffer);
    if (out && out_len) {
        uint32_t n = (out_len < 32u) ? out_len : 32u;
        for (uint32_t i = 0; i < n; i++) {
            out[i] = (uint8_t)(ctx->state[i >> 2] >> ((3u - (i & 3u)) * 8u));
        }
    }
}

void Fh1XeCryptSha256(const uint8_t *p1, uint32_t l1, const uint8_t *p2, uint32_t l2,
                     const uint8_t *p3, uint32_t l3, uint8_t *out, uint32_t out_len) {
    fh1_sha256_ctx_t ctx;
    Fh1XeCryptSha256Init(&ctx);
    Fh1XeCryptSha256Update(&ctx, p1, l1);
    Fh1XeCryptSha256Update(&ctx, p2, l2);
    Fh1XeCryptSha256Update(&ctx, p3, l3);
    Fh1XeCryptSha256Final(&ctx, out, out_len);
}

static void fh1_sha512_block(uint32_t s32[16], const uint8_t blk[128]) {
    static const uint64_t K[80] = {
        0x428A2F98D728AE22ULL, 0x7137449123EF65CDULL, 0xB5C0FBCFEC4D3B2FULL, 0xE9B5DBA58189DBBCULL,
        0x3956C25BF348B538ULL, 0x59F111F1B605D019ULL, 0x923F82A4AF194F9BULL, 0xAB1C5ED5DA6D8118ULL,
        0xD807AA98A3030242ULL, 0x12835B0145706FBEULL, 0x243185BE4EE4B28CULL, 0x550C7DC3D5FFB4E2ULL,
        0x72BE5D74F27B896FULL, 0x80DEB1FE3B1696B1ULL, 0x9BDC06A725C71235ULL, 0xC19BF174CF692694ULL,
        0xE49B69C19EF14AD2ULL, 0xEFBE4786384F25E3ULL, 0x0FC19DC68B8CD5B5ULL, 0x240CA1CC77AC9C65ULL,
        0x2DE92C6F592B0275ULL, 0x4A7484AA6EA6E483ULL, 0x5CB0A9DCBD41FBD4ULL, 0x76F988DA831153B5ULL,
        0x983E5152EE66DFABULL, 0xA831C66D2DB43210ULL, 0xB00327C898FB213FULL, 0xBF597FC7BEEF0EE4ULL,
        0xC6E00BF33DA88FC2ULL, 0xD5A79147930AA725ULL, 0x06CA6351E003826FULL, 0x142929670A0E6E70ULL,
        0x27B70A8546D22FFCULL, 0x2E1B21385C26C926ULL, 0x4D2C6DFC5AC42AEDULL, 0x53380D139D95B3DFULL,
        0x650A73548BAF63DEULL, 0x766A0ABB3C77B2A8ULL, 0x81C2C92E47EDAEE6ULL, 0x92722C851482353BULL,
        0xA2BFE8A14CF10364ULL, 0xA81A664BBC423001ULL, 0xC24B8B70D0F89791ULL, 0xC76C51A30654BE30ULL,
        0xD192E819D6EF5218ULL, 0xD69906245565A910ULL, 0xF40E35855771202AULL, 0x106AA07032BBD1B8ULL,
        0x19A4C116B8D2D0C8ULL, 0x1E376C085141AB53ULL, 0x2748774CDF8EEB99ULL, 0x34B0BCB5E19B48A8ULL,
        0x391C0CB3C5C95A63ULL, 0x4ED8AA4AE3418ACBULL, 0x5B9CCA4F7763E373ULL, 0x682E6FF3D6B2B8A3ULL,
        0x748F82EE5DEFB2FCULL, 0x78A5636F43172F60ULL, 0x84C87814A1F0AB72ULL, 0x8CC702081A6439ECULL,
        0x90BEFFFA23631E28ULL, 0xA4506CEBDE82BDE9ULL, 0xBEF9A3F7B2C67915ULL, 0xC67178F2E372532BULL,
        0xCA273ECEEA26619CULL, 0xD186B8C721C0C207ULL, 0xEADA7DD6CDE0EB1EULL, 0xF57D4F7FEE6ED178ULL,
        0x06F067AA72176FBAULL, 0x0A637DC5A2C898A6ULL, 0x113F9804BEF90DAEULL, 0x1B710B35131C471BULL,
        0x28DB77F523047D84ULL, 0x32CAAB7B40C72493ULL, 0x3C9EBE0A15C9BEBCULL, 0x431D67C49C100D4CULL,
        0x4CC5D4BECB3E42B6ULL, 0x597F299CFC657E2AULL, 0x5FCB6FAB3AD6FAECULL, 0x6C44198C4A475817ULL
    };
    uint64_t S[8], W[80];
    for (uint32_t i = 0; i < 8u; i++) {
        S[i] = ((uint64_t)s32[i * 2u] << 32) | (uint64_t)s32[i * 2u + 1u];
    }
    for (uint32_t i = 0; i < 16u; i++) {
        uint64_t v = 0;
        for (uint32_t j = 0; j < 8u; j++) v = (v << 8) | (uint64_t)blk[i * 8u + j];
        W[i] = v;
    }
    for (uint32_t i = 16u; i < 80u; i++) {
        uint64_t s0 = fh1_rotr64(W[i - 15u], 1u) ^ fh1_rotr64(W[i - 15u], 8u) ^ (W[i - 15u] >> 7);
        uint64_t s1 = fh1_rotr64(W[i - 2u], 19u) ^ fh1_rotr64(W[i - 2u], 61u) ^ (W[i - 2u] >> 6);
        W[i] = W[i - 16u] + s0 + W[i - 7u] + s1;
    }
    uint64_t a = S[0], b = S[1], c = S[2], d = S[3];
    uint64_t e = S[4], f = S[5], g = S[6], h = S[7];
    for (uint32_t i = 0; i < 80u; i++) {
        uint64_t S1 = fh1_rotr64(e, 14u) ^ fh1_rotr64(e, 18u) ^ fh1_rotr64(e, 41u);
        uint64_t ch = (e & f) ^ ((~e) & g);
        uint64_t t1 = h + S1 + ch + K[i] + W[i];
        uint64_t S0 = fh1_rotr64(a, 28u) ^ fh1_rotr64(a, 34u) ^ fh1_rotr64(a, 39u);
        uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint64_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    S[0] += a; S[1] += b; S[2] += c; S[3] += d;
    S[4] += e; S[5] += f; S[6] += g; S[7] += h;
    for (uint32_t i = 0; i < 8u; i++) {
        s32[i * 2u]      = (uint32_t)(S[i] >> 32);
        s32[i * 2u + 1u] = (uint32_t)S[i];
    }
}

void Fh1XeCryptSha512Init(fh1_sha512_ctx_t *ctx) {
    static const uint64_t IV[8] = {
        0x6A09E667F3BCC908ULL, 0xBB67AE8584CAA73BULL, 0x3C6EF372FE94F82BULL, 0xA54FF53A5F1D36F1ULL,
        0x510E527FADE682D1ULL, 0x9B05688C2B3E6C1FULL, 0x1F83D9ABFB41BD6BULL, 0x5BE0CD19137E2179ULL
    };
    if (!ctx) return;
    ctx->count_hi = 0u;
    ctx->count_lo = 0u;
    for (uint32_t i = 0; i < 8u; i++) {
        ctx->state[i * 2u]      = (uint32_t)(IV[i] >> 32);
        ctx->state[i * 2u + 1u] = (uint32_t)IV[i];
    }
}

void Fh1XeCryptSha384Init(fh1_sha512_ctx_t *ctx) {
    static const uint64_t IV[8] = {
        0xCBBB9D5DC1059ED8ULL, 0x629A292A367CD507ULL, 0x9159015A3070DD17ULL, 0x152FECD8F70E5939ULL,
        0x67332667FFC00B31ULL, 0x8EB44A8768581511ULL, 0xDB0C2E0D64F98FA7ULL, 0x47B5481DBEFA4FA4ULL
    };
    if (!ctx) return;
    ctx->count_hi = 0u;
    ctx->count_lo = 0u;
    for (uint32_t i = 0; i < 8u; i++) {
        ctx->state[i * 2u]      = (uint32_t)(IV[i] >> 32);
        ctx->state[i * 2u + 1u] = (uint32_t)IV[i];
    }
}

void Fh1XeCryptSha512Update(fh1_sha512_ctx_t *ctx, const uint8_t *inp, uint32_t len) {
    if (!ctx || !inp || !len) return;
    uint32_t idx = ctx->count_lo & 127u;
    uint32_t nlo = ctx->count_lo + len;
    if (nlo < ctx->count_lo) ctx->count_hi++;
    ctx->count_lo = nlo;
    if (idx) {
        uint32_t fill = 128u - idx;
        if (len < fill) {
            for (uint32_t i = 0; i < len; i++) ctx->buffer[idx + i] = inp[i];
            return;
        }
        for (uint32_t i = 0; i < fill; i++) ctx->buffer[idx + i] = inp[i];
        fh1_sha512_block(ctx->state, ctx->buffer);
        inp += fill;
        len -= fill;
    }
    while (len >= 128u) {
        fh1_sha512_block(ctx->state, inp);
        inp += 128u;
        len -= 128u;
    }
    for (uint32_t i = 0; i < len; i++) ctx->buffer[i] = inp[i];
}

static void fh1_sha512_final_n(fh1_sha512_ctx_t *ctx, uint8_t *out, uint32_t out_len, uint32_t max_bytes) {
    if (!ctx) return;
    uint32_t idx = ctx->count_lo & 127u;
    uint64_t bits_lo = (((uint64_t)ctx->count_hi) << 35) | (((uint64_t)ctx->count_lo) << 3);
    uint64_t bits_hi = ((uint64_t)ctx->count_hi) >> 29;
    ctx->buffer[idx++] = 0x80u;
    if (idx > 112u) {
        while (idx < 128u) ctx->buffer[idx++] = 0u;
        fh1_sha512_block(ctx->state, ctx->buffer);
        idx = 0u;
    }
    while (idx < 112u) ctx->buffer[idx++] = 0u;
    for (uint32_t i = 0; i < 8u; i++) {
        ctx->buffer[112u + i] = (uint8_t)(bits_hi >> ((7u - i) * 8u));
        ctx->buffer[120u + i] = (uint8_t)(bits_lo >> ((7u - i) * 8u));
    }
    fh1_sha512_block(ctx->state, ctx->buffer);
    if (out && out_len) {
        uint32_t n = (out_len < max_bytes) ? out_len : max_bytes;
        for (uint32_t i = 0; i < n; i++) {
            out[i] = (uint8_t)(ctx->state[i >> 2] >> ((3u - (i & 3u)) * 8u));
        }
    }
}

void Fh1XeCryptSha512Final(fh1_sha512_ctx_t *ctx, uint8_t *out, uint32_t out_len) {
    fh1_sha512_final_n(ctx, out, out_len, 64u);
}

void Fh1XeCryptSha384Final(fh1_sha512_ctx_t *ctx, uint8_t *out, uint32_t out_len) {
    fh1_sha512_final_n(ctx, out, out_len, 48u);
}

void Fh1XeCryptSha512(const uint8_t *p1, uint32_t l1, const uint8_t *p2, uint32_t l2,
                     const uint8_t *p3, uint32_t l3, uint8_t *out, uint32_t out_len) {
    fh1_sha512_ctx_t ctx;
    Fh1XeCryptSha512Init(&ctx);
    Fh1XeCryptSha512Update(&ctx, p1, l1);
    Fh1XeCryptSha512Update(&ctx, p2, l2);
    Fh1XeCryptSha512Update(&ctx, p3, l3);
    Fh1XeCryptSha512Final(&ctx, out, out_len);
}

void Fh1XeCryptSha384(const uint8_t *p1, uint32_t l1, const uint8_t *p2, uint32_t l2,
                     const uint8_t *p3, uint32_t l3, uint8_t *out, uint32_t out_len) {
    fh1_sha512_ctx_t ctx;
    Fh1XeCryptSha384Init(&ctx);
    Fh1XeCryptSha512Update(&ctx, p1, l1);
    Fh1XeCryptSha512Update(&ctx, p2, l2);
    Fh1XeCryptSha512Update(&ctx, p3, l3);
    Fh1XeCryptSha384Final(&ctx, out, out_len);
}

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
    uint32_t miss_rva = VA_STUB_MISS - image_base;
    uint32_t miss_enc = eat_is_be ? miss_rva : __builtin_bswap32(miss_rva);
    for (uint32_t i = 0; i < num_funcs; i++) {
        if (eat[i] == 0u) eat[i] = miss_enc;
    }
    {
        uint32_t bb_rva = VA_STUB_BC - image_base;
        uint32_t bb_enc = eat_is_be ? bb_rva : __builtin_bswap32(bb_rva);
        eat[93] = bb_enc;
        eat[94] = bb_enc;
        uint32_t orig_204_rva = eat_is_be ? eat[203] : __builtin_bswap32(eat[203]);
        if (orig_204_rva > 0x1000u && orig_204_rva < 0x100000u) {
            uint32_t orig_204_va = image_base + orig_204_rva;
            volatile uint32_t *pool = (volatile uint32_t *)VA_POOL_BASE;
            pool[21] = 0x54A500BEu; /* rlwinm r5, r5, 0, 2, 31 (clear 0x40000000 MEM_LARGE_PAGES) */
            pool[22] = 0x3D600000u | (orig_204_va >> 16);
            pool[23] = 0x616B0000u | (orig_204_va & 0xFFFFu);
            pool[24] = 0x7D6903A6u; /* mtctr r11 */
            pool[25] = 0x4E800420u; /* bctr */
            for (uint32_t i = 21; i <= 25; i++) flush_icache_word(&pool[i]);
            uint32_t w204_rva = VA_STUB_W204 - image_base;
            eat[203] = eat_is_be ? w204_rva : __builtin_bswap32(w204_rva);
        }
    }
    {
        stub_table[783] = (uint32_t)(uintptr_t)Fh1XeCryptSha256Init;
        stub_table[784] = (uint32_t)(uintptr_t)Fh1XeCryptSha256Update;
        stub_table[785] = (uint32_t)(uintptr_t)Fh1XeCryptSha256Final;
        stub_table[786] = (uint32_t)(uintptr_t)Fh1XeCryptSha256;
        stub_table[787] = (uint32_t)(uintptr_t)Fh1XeCryptSha384Init;
        stub_table[788] = (uint32_t)(uintptr_t)Fh1XeCryptSha512Update;
        stub_table[791] = (uint32_t)(uintptr_t)Fh1XeCryptSha384Final;
        stub_table[797] = (uint32_t)(uintptr_t)Fh1XeCryptSha384;
        stub_table[798] = (uint32_t)(uintptr_t)Fh1XeCryptSha512Init;
        stub_table[802] = (uint32_t)(uintptr_t)Fh1XeCryptSha512Update;
        stub_table[803] = (uint32_t)(uintptr_t)Fh1XeCryptSha512Final;
        stub_table[804] = (uint32_t)(uintptr_t)Fh1XeCryptSha512;
    }
    for (uint32_t off = 0; off < num_funcs * 4u; off += 128u) {
        __asm__ volatile ("dcbst 0, %0" : : "r"((uint8_t *)eat + off) : "memory");
    }
    __asm__ volatile ("sync\n\tisync" ::: "memory");
    return num_funcs;
}

static volatile uint32_t g_hv18_addr = 0;
volatile uint32_t g_hv17_ords[64] = {0};
volatile uint32_t g_hv17_cnt = 0;
static uint32_t g_xam_2181_va = VA_XAM_2181;
static uint32_t g_krnl_xex_exp[11 + 900] = {1};
static uint32_t g_xam_xex_exp[11 + 3000] = {1};
static volatile uint32_t g_krnl_exp_hdr = 0;
static volatile uint32_t g_xam_exp_hdr = 0;

static uint32_t get_xex_sec_exports(uint32_t mod_ptr) {
    if (mod_ptr < 0x10000u) return 0u;
    uint32_t hdr_ptr = *(volatile uint32_t *)(mod_ptr + 0x58u);
    uint32_t sec_info = (hdr_ptr >= 0x10000u) ? *(volatile uint32_t *)(hdr_ptr + 0x10u) : 0u;
    uint32_t exp_va = (sec_info >= 0x10000u) ? *(volatile uint32_t *)(sec_info + 0x160u) : 0u;
    return (exp_va >= 0x80000000u) ? exp_va : 0u;
}

static volatile uint32_t *va_to_kptr(uint32_t va) {
    return (volatile uint32_t *)va;
}

static uint32_t expand_xex_sec_exports(uint32_t mod_ptr, uint32_t image_base, uint32_t *new_exp, uint32_t new_max, int is_xam) {
    if (!mod_ptr || !image_base) {
        if (is_xam) fh1_record_call(0x58414D45u, 1u, mod_ptr, image_base, 0u, 0u);
        return 0;
    }
    uint32_t hdr_ptr = *(volatile uint32_t *)(mod_ptr + 0x58u);
    uint32_t sec_info = (hdr_ptr >= 0x10000u) ? *(volatile uint32_t *)(hdr_ptr + 0x10u) : 0u;
    uint32_t old_exp_va = (sec_info >= 0x10000u) ? *(volatile uint32_t *)(sec_info + 0x160u) : 0u;
    if (is_xam) fh1_record_call(0x58414D45u, mod_ptr, image_base, hdr_ptr, sec_info, old_exp_va);
    if (hdr_ptr < 0x10000u || sec_info < 0x10000u || old_exp_va < 0x80000000u) return 0;
    const volatile uint32_t *old_exp = (const volatile uint32_t *)old_exp_va;
    uint32_t orig_cnt = old_exp[0x24u / 4u];
    uint32_t base_ord = old_exp[0x28u / 4u];
    if (base_ord != 1u || orig_cnt < 100u || orig_cnt >= new_max) return orig_cnt;

    for (uint32_t i = 0; i < 11u; i++) new_exp[i] = old_exp[i];
    uint32_t *ents = &new_exp[11];
    const volatile uint32_t *old_ents = &old_exp[11];
    uint32_t miss_rva = VA_STUB_MISS - image_base;
    for (uint32_t i = 0; i < orig_cnt; i++) {
        uint32_t rva = old_ents[i];
        ents[i] = rva ? rva : miss_rva;
    }
    for (uint32_t i = orig_cnt; i < new_max; i++) {
        ents[i] = miss_rva;
    }
    if (!is_xam && new_max > 855u) {
        ents[93] = VA_STUB_BC - image_base;
        ents[94] = VA_STUB_BC - image_base;
        if (ents[203] != miss_rva) ents[203] = VA_STUB_W204 - image_base;
        ents[783] = (uint32_t)(uintptr_t)Fh1XeCryptSha256Init - image_base;
        ents[784] = (uint32_t)(uintptr_t)Fh1XeCryptSha256Update - image_base;
        ents[785] = (uint32_t)(uintptr_t)Fh1XeCryptSha256Final - image_base;
        ents[786] = (uint32_t)(uintptr_t)Fh1XeCryptSha256 - image_base;
        ents[787] = (uint32_t)(uintptr_t)Fh1XeCryptSha384Init - image_base;
        ents[788] = (uint32_t)(uintptr_t)Fh1XeCryptSha512Update - image_base;
        ents[791] = (uint32_t)(uintptr_t)Fh1XeCryptSha384Final - image_base;
        ents[797] = (uint32_t)(uintptr_t)Fh1XeCryptSha384 - image_base;
        ents[798] = (uint32_t)(uintptr_t)Fh1XeCryptSha512Init - image_base;
        ents[802] = (uint32_t)(uintptr_t)Fh1XeCryptSha512Update - image_base;
        ents[803] = (uint32_t)(uintptr_t)Fh1XeCryptSha512Final - image_base;
        ents[804] = (uint32_t)(uintptr_t)Fh1XeCryptSha512 - image_base;
        ents[844] = VA_STUB_ONE - image_base;
    } else if (is_xam && new_max > 2181u) {
        ents[2180] = VA_XAM_2181 - image_base;
    }
    new_exp[0x24u / 4u] = new_max;
    uint32_t total_bytes = (11u + new_max) * 4u;
    for (uint32_t off = 0; off < total_bytes; off += 128u) {
        __asm__ volatile ("dcbst 0, %0" : : "r"((uint8_t *)new_exp + off) : "memory");
    }
    __asm__ volatile ("sync" ::: "memory");
    *(volatile uint32_t *)(sec_info + 0x160u) = (uint32_t)(uintptr_t)new_exp;
    __asm__ volatile ("dcbst 0, %0\n\tsync" : : "r"(sec_info + 0x160u) : "memory");
    return orig_cnt;
}

extern void Fh1MissK_781(void);
extern void Fh1MissK_784(void);
extern void Fh1MissK_785(void);
extern void Fh1MissK_786(void);
extern void Fh1MissK_788(void);
extern void Fh1MissK_789(void);
extern void Fh1MissK_818(void);
extern void Fh1MissK_820(void);
extern void Fh1MissK_821(void);
extern void Fh1MissK_848(void);
extern void Fh1MissK_849(void);
extern void Fh1MissK_851(void);
extern void Fh1MissK_853(void);
extern void Fh1MissK_800(void);
extern void Fh1MissK_801(void);
extern void Fh1MissK_802(void);
extern void Fh1MissK_844(void);
extern void Fh1MissK_855(void);
extern void Fh1MissX_685(void);
extern void Fh1MissX_854(void);
extern void Fh1MissX_1131(void);
extern void Fh1MissX_1136(void);
extern void Fh1MissX_1143(void);
extern void Fh1MissX_1146(void);
extern void Fh1MissX_1154(void);
extern void Fh1MissX_1155(void);
extern void Fh1MissX_1156(void);
extern void Fh1MissX_1157(void);
extern void Fh1MissX_1175(void);
extern void Fh1MissX_1189(void);
extern void Fh1MissX_1670(void);
extern void Fh1MissX_2017(void);
extern void Fh1MissX_2121(void);
extern void Fh1MissX_2122(void);
extern void Fh1MissX_2147(void);
extern void Fh1MissX_2149(void);
extern void Fh1MissX_2153(void);
extern void Fh1MissX_2154(void);
extern void Fh1MissX_2157(void);
extern void Fh1MissX_2160(void);
extern void Fh1MissX_2163(void);
extern void Fh1MissX_2176(void);
extern void Fh1MissX_2177(void);
extern void Fh1MissX_2179(void);
extern void Fh1MissX_425(void);
extern void Fh1MissX_732(void);
extern void Fh1MissX_971(void);
extern void Fh1MissX_972(void);
extern void Fh1MissX_973(void);
extern void Fh1MissX_977(void);
extern void Fh1MissX_1164(void);
extern void Fh1MissX_1166(void);
extern void Fh1MissX_1168(void);
extern void Fh1MissX_2197(void);
extern void Fh1MissX_2269(void);
static uint32_t g_miss_seen_tag[32] = {0};
static uint32_t g_miss_seen_lr[32]  = {0};
static uint32_t g_miss_seen_cnt = 0;
static void flush_log_to_hdd(void);
extern void Fh1GenericMissHook(void);
extern uint32_t Fh1GenTable[];
static uint32_t g_gen_tags[64] = {0};
static volatile uint32_t g_gen_cnt = 0;

static int kptr_readable(uint32_t va) {
    if (va < 0x10000u || (va & 3u)) return 0;
    if (!g_pfn_mmp) return (va >= 0x80000000u && va < 0x9F000000u);
    uint32_t ph = g_pfn_mmp((void *)(uintptr_t)va);
    return (ph != 0u && ph < 0x20000000u);
}

static uint32_t alloc_gen_miss_stub(uint32_t lib_tag, uint32_t ord) {
    uint32_t tag = ((lib_tag & 0xFFFFu) << 16) | (ord & 0xFFFFu);
    uint32_t n = g_gen_cnt;
    if (n > 64u) n = 64u;
    for (uint32_t i = 0; i < n; i++) {
        if (g_gen_tags[i] == tag) return ((uint32_t)(uintptr_t)Fh1GenTable) + i * 8u;
    }
    uint32_t idx = __sync_fetch_and_add(&g_gen_cnt, 1u);
    if (idx < 64u) {
        g_gen_tags[idx] = tag;
        return ((uint32_t)(uintptr_t)Fh1GenTable) + idx * 8u;
    }
    return (uint32_t)(uintptr_t)Fh1GenericMissHook;
}

void Fh1MissLogC(uint32_t tag, uint32_t caller_lr, uint32_t a0, uint32_t a1);
void Fh1GenMissLogC(uint32_t idx, uint32_t caller_lr, uint32_t a0, uint32_t a1) {
    if (!g_fh1_launched) return;
    uint32_t tag = (idx < 64u) ? g_gen_tags[idx] : (0x00090000u | idx);
    Fh1MissLogC(tag, caller_lr, a0, a1);
}
extern void Fh1DirtyDiscHook(void);
static uint32_t g_ddis_seen[16] = {0};
static uint32_t g_ddis_cnt = 0;
uint32_t Fh1DirtyDiscHookC(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t caller_lr) {
    uint32_t n = g_ddis_cnt;
    if (n > 16u) n = 16u;
    for (uint32_t i = 0; i < n; i++) {
        if (g_ddis_seen[i] == caller_lr) return 0u;
    }
    if (n < 16u) {
        g_ddis_seen[n] = caller_lr;
        g_ddis_cnt = n + 1u;
    }
    fh1_record_call(0x44444953u /* DDIS */, caller_lr, r3, r4, r5, fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u);
    return 0u;
}
void Fh1MissLogC(uint32_t tag, uint32_t caller_lr, uint32_t a0, uint32_t a1) {
    if (tag == 0x00099999u && !g_fh1_launched) return;
    uint32_t n = g_miss_seen_cnt;
    if (n > 32u) n = 32u;
    for (uint32_t i = 0; i < n; i++) {
        if (g_miss_seen_tag[i] == tag && g_miss_seen_lr[i] == caller_lr) return;
    }
    if (n < 32u) {
        g_miss_seen_tag[n] = tag;
        g_miss_seen_lr[n] = caller_lr;
        g_miss_seen_cnt = n + 1u;
    }
    fh1_record_call(0x4D495353u /* MISS */, tag, caller_lr, a0, a1, fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u);
}
static uint32_t lookup_miss_stub(uint32_t is_xam, uint32_t ord) {
    if (!is_xam) {
        switch (ord) {
        case 781u: return (uint32_t)(uintptr_t)Fh1MissK_781;
        case 818u: return (uint32_t)(uintptr_t)Fh1MissK_818;
        case 820u: return (uint32_t)(uintptr_t)Fh1MissK_820;
        case 821u: return (uint32_t)(uintptr_t)Fh1MissK_821;
        case 848u: return (uint32_t)(uintptr_t)Fh1MissK_848;
        case 849u: return (uint32_t)(uintptr_t)Fh1MissK_849;
        case 851u: return (uint32_t)(uintptr_t)Fh1MissK_851;
        case 853u: return (uint32_t)(uintptr_t)Fh1MissK_853;
        case 800u: return (uint32_t)(uintptr_t)Fh1MissK_800;
        case 801u: return (uint32_t)(uintptr_t)Fh1MissK_801;
        case 802u: return (uint32_t)(uintptr_t)Fh1MissK_802;
        case 844u: return (uint32_t)(uintptr_t)Fh1MissK_844;
        case 855u: return (uint32_t)(uintptr_t)Fh1MissK_855;
        default: return 0u;
        }
    } else {
        switch (ord) {
        case 685u: return (uint32_t)(uintptr_t)Fh1MissX_685;
        case 854u: return (uint32_t)(uintptr_t)Fh1MissX_854;
        case 1131u: return (uint32_t)(uintptr_t)Fh1MissX_1131;
        case 1136u: return (uint32_t)(uintptr_t)Fh1MissX_1136;
        case 1143u: return (uint32_t)(uintptr_t)Fh1MissX_1143;
        case 1146u: return (uint32_t)(uintptr_t)Fh1MissX_1146;
        case 1154u: return (uint32_t)(uintptr_t)Fh1MissX_1154;
        case 1155u: return (uint32_t)(uintptr_t)Fh1MissX_1155;
        case 1156u: return (uint32_t)(uintptr_t)Fh1MissX_1156;
        case 1157u: return (uint32_t)(uintptr_t)Fh1MissX_1157;
        case 1175u: return VA_STUB_ONE; /* XamVoiceIsActiveProcess -> TRUE */
        case 1189u: return (uint32_t)(uintptr_t)Fh1MissX_1189;
        case 1670u: return (uint32_t)(uintptr_t)Fh1MissX_1670;
        case 2017u: return (uint32_t)(uintptr_t)Fh1MissX_2017;
        case 2121u: return (uint32_t)(uintptr_t)Fh1MissX_2121;
        case 2122u: return (uint32_t)(uintptr_t)Fh1MissX_2122;
        case 2147u: return (uint32_t)(uintptr_t)Fh1MissX_2147;
        case 2149u: return (uint32_t)(uintptr_t)Fh1MissX_2149;
        case 2153u: return (uint32_t)(uintptr_t)Fh1MissX_2153;
        case 2154u: return (uint32_t)(uintptr_t)Fh1MissX_2154;
        case 2157u: return (uint32_t)(uintptr_t)Fh1MissX_2157;
        case 2160u: return (uint32_t)(uintptr_t)Fh1MissX_2160;
        case 2163u: return (uint32_t)(uintptr_t)Fh1MissX_2163;
        case 2176u: return (uint32_t)(uintptr_t)Fh1MissX_2176;
        case 2177u: return (uint32_t)(uintptr_t)Fh1MissX_2177;
        case 2179u: return (uint32_t)(uintptr_t)Fh1MissX_2179;
        case 425u: return (uint32_t)(uintptr_t)Fh1MissX_425;
        case 732u: return (uint32_t)(uintptr_t)Fh1MissX_732;
        case 971u: return (uint32_t)(uintptr_t)Fh1MissX_971;
        case 972u: return (uint32_t)(uintptr_t)Fh1MissX_972;
        case 973u: return (uint32_t)(uintptr_t)Fh1MissX_973;
        case 977u: return (uint32_t)(uintptr_t)Fh1MissX_977;
        case 1164u: return (uint32_t)(uintptr_t)Fh1MissX_1164; /* XamVoiceSetMicArrayIdleUsers -> 0 */
        case 1166u: return (uint32_t)(uintptr_t)Fh1MissX_1166;
        case 1168u: return (uint32_t)(uintptr_t)Fh1MissX_1168;
        case 2197u: return (uint32_t)(uintptr_t)Fh1MissX_2197;
        case 2269u: return (uint32_t)(uintptr_t)Fh1MissX_2269;
        default: return 0u;
        }
    }
}

static uint32_t resolve_fallback_stub(uint32_t lib_idx, uint32_t ord, const volatile uint32_t *exp_tbl, uint32_t exp_base, uint32_t exp_cnt, uint32_t dep_base) {
    if (lib_idx == 0u && ord == 204u) return VA_STUB_W204;
    if (dep_base >= 0x80000000u && exp_tbl && exp_base == 1u && ord >= 1u && (ord - 1u) < exp_cnt) {
        uint32_t rva = exp_tbl[ord - 1u];
        if (rva && (dep_base + rva) != VA_STUB_MISS) return dep_base + rva;
    }
    if (lib_idx == 0u) {
        switch (ord) {
        case 784u: return (uint32_t)(uintptr_t)Fh1XeCryptSha256Init;
        case 785u: return (uint32_t)(uintptr_t)Fh1XeCryptSha256Update;
        case 786u: return (uint32_t)(uintptr_t)Fh1XeCryptSha256Final;
        case 787u: return (uint32_t)(uintptr_t)Fh1XeCryptSha256;
        case 788u: return (uint32_t)(uintptr_t)Fh1XeCryptSha384Init;
        case 789u: return (uint32_t)(uintptr_t)Fh1XeCryptSha512Update;
        case 792u: return (uint32_t)(uintptr_t)Fh1XeCryptSha384Final;
        case 798u: return (uint32_t)(uintptr_t)Fh1XeCryptSha384;
        case 799u: return (uint32_t)(uintptr_t)Fh1XeCryptSha512Init;
        case 803u: return (uint32_t)(uintptr_t)Fh1XeCryptSha512Update;
        case 804u: return (uint32_t)(uintptr_t)Fh1XeCryptSha512Final;
        case 805u: return (uint32_t)(uintptr_t)Fh1XeCryptSha512;
        case 845u: return VA_STUB_ONE;
        default: break;
        }
        uint32_t m = lookup_miss_stub(0u, ord);
        return m ? m : alloc_gen_miss_stub(0u, ord);
    }
    if (ord == 2181u) return VA_XAM_2181;
    if (ord == 1175u) return VA_STUB_ONE; /* XamVoiceIsActiveProcess */
    if (ord == 1164u) return (uint32_t)(uintptr_t)Fh1MissX_1164; /* XamVoiceSetMicArrayIdleUsers -> 0 */
    uint32_t m = lookup_miss_stub(1u, ord);
    return m ? m : alloc_gen_miss_stub(1u, ord);
}

static volatile int g_in_facade = 0;
static volatile int g_fac_lock = 0;
static char g_fac_buf[8192] = {0};
static uint32_t g_fac_len = 0u;
extern uint32_t xa_kcall9(const void *args, const void *fn);
static void fac_hex8(char *dst, uint32_t v) {
    const char *h = "0123456789ABCDEF";
    for (int i = 7; i >= 0; i--) { dst[i] = h[v & 0xF]; v >>= 4; }
}
static void fac_buf_append_locked(uint32_t tag, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) {
    if (g_fac_len + 64u < sizeof(g_fac_buf)) {
        char *dst = g_fac_buf + g_fac_len;
        const char *fmt = "00000000 00000000 00000000 00000000 00000000 00000000\r\n";
        for (int j = 0; fmt[j]; j++) dst[j] = fmt[j];
        fac_hex8(dst + 0,  tag);
        fac_hex8(dst + 9,  a);
        fac_hex8(dst + 18, b);
        fac_hex8(dst + 27, c);
        fac_hex8(dst + 36, d);
        fac_hex8(dst + 45, e);
        g_fac_len += 55u;
    }
}
static void fac_buf_append(uint32_t tag, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) {
    if (!g_in_facade) return;
    while (__sync_lock_test_and_set(&g_fac_lock, 1)) {}
    fac_buf_append_locked(tag, a, b, c, d, e);
    __sync_lock_release(&g_fac_lock);
}
static void fac_trace_line(uint32_t tag, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e) {
    if (!g_in_facade) return;
    while (__sync_lock_test_and_set(&g_fac_lock, 1)) {}
    fac_buf_append_locked(tag, a, b, c, d, e);
    const char *paths[2] = { "\\Device\\Mass0\\fh1_fac.txt", "\\Device\\Harddisk0\\Partition1\\fh1_fac.txt" };
    for (int i = 0; i < 2; i++) {
        uint16_t len = (uint16_t)__builtin_strlen(paths[i]);
        ANSI_STRING as = { len, (uint16_t)(len + 1), (char *)paths[i] };
        OBJECT_ATTRIBUTES oa = { 0, &as, 0x40 };
        IO_STATUS_BLOCK iosb = {0};
        HANDLE fh = NULL;
        int64_t off = 0;
        const uint32_t cargs[9] = { (uint32_t)&fh, 0x40100000, (uint32_t)&oa, (uint32_t)&iosb, 0, 0x80, 1, 5, 0x60 };
        if ((int32_t)xa_kcall9((void *)cargs, (const uint32_t *)NtCreateFile) >= 0 && fh) {
            NtWriteFile(fh, 0, 0, 0, &iosb, (void *)g_fac_buf, g_fac_len, &off);
            NtClose(fh);
        }
    }
    __sync_lock_release(&g_fac_lock);
}
uint32_t Fh1Hv17HookC(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t imp_va) {
    uint32_t pre_lib = 0xFFFFFFFFu;
    {
        uint32_t pre_va = 0u;
        if (r4 > 0u && r4 <= 0xFFFFu) pre_va = 0x8E050000u + r4;
        else if (imp_va >= 0x00010000u) {
            uint32_t iph = g_pfn_mmp ? g_pfn_mmp((void *)imp_va) : 1u;
            if (iph && (!g_pfn_mmp || iph < 0x20000000u)) pre_va = imp_va;
        }
        if (pre_va) {
            const volatile uint8_t *pimp = (const volatile uint8_t *)pre_va;
            uint16_t pcnt = ((uint16_t)pimp[0x22] << 8) | pimp[0x23];
            const volatile uint32_t *precs = (const volatile uint32_t *)(pimp + 0x24);
            if (pcnt > 0u && pcnt < 4096u && precs[0] >= 0x80000000u) {
                uint32_t r0ph = g_pfn_mmp ? g_pfn_mmp((void *)precs[0]) : 1u;
                if (r0ph && (!g_pfn_mmp || r0ph < 0x20000000u)) {
                    uint32_t fw = *va_to_kptr(precs[0]);
                    if ((fw >> 24) <= 1u) pre_lib = (fw >> 16) & 0xFFu;
                }
            }
        }
    }
    int32_t res = (int32_t)call_hv_resolve_17(r3, r4, r5, 0u);
    if (res >= 0) {
        if (g_in_facade) fac_trace_line(0x48563137u, (uint32_t)res, r4, r5, imp_va, 1u);
        return (uint32_t)res;
    }
    uint32_t use_va = 0u;
    if (r4 > 0u && r4 <= 0xFFFFu) {
        use_va = 0x8E050000u + r4;
    } else if (imp_va >= 0x00010000u) {
        uint32_t iph = g_pfn_mmp ? g_pfn_mmp((void *)imp_va) : 1u;
        if (iph && (!g_pfn_mmp || iph < 0x20000000u)) use_va = imp_va;
    }
    if (!use_va || r5 < 0x80000000u) {
        fh1_record_call(0x48563137u, (uint32_t)res, r3, r4, r5, imp_va);
        if (g_in_facade) fac_trace_line(0x48563137u, (uint32_t)res, r4, r5, imp_va, 0xBAD00002u);
        return (uint32_t)res;
    }
    const volatile uint8_t *imp = (const volatile uint8_t *)use_va;
    uint16_t cnt = ((uint16_t)imp[0x22] << 8) | imp[0x23];
    const volatile uint32_t *recs = (const volatile uint32_t *)(imp + 0x24);
    const volatile uint32_t *exp_hdr = (const volatile uint32_t *)r5;
    uint32_t exp_cnt  = exp_hdr[0x24u / 4u];
    uint32_t exp_base = exp_hdr[0x28u / 4u];
    const volatile uint32_t *exp_tbl = &exp_hdr[11];

    uint32_t raw_base = exp_hdr[0x20u / 4u];
    uint32_t hdr_base = (raw_base >= 0x80000000u) ? raw_base
                      : ((raw_base >= 0x8000u && raw_base <= 0xFFFFu) ? (raw_base << 16) : 0u);
    uint32_t dep_base = 0u;
    uint32_t is_xam = 0u;
    if (g_krnl_exp_hdr && r5 == g_krnl_exp_hdr) {
        dep_base = 0x80040000u; is_xam = 0u;
    } else if (g_xam_exp_hdr && r5 == g_xam_exp_hdr) {
        dep_base = g_xam_base ? g_xam_base : hdr_base; is_xam = 1u;
    } else if (hdr_base >= 0x80000000u) {
        dep_base = hdr_base;
        is_xam = (g_xam_base && hdr_base == g_xam_base) ? 1u : (hdr_base == 0x80040000u ? 0u : 2u);
    } else if (pre_lib == 1u && g_xam_base) {
        dep_base = g_xam_base; is_xam = 1u;
    } else {
        dep_base = 0x80040000u; is_xam = 0u;
    }
    uint32_t patched = 0u, bad = 0u;
    uint32_t fb_i = 0xFFFFFFFFu, fb_va = 0u, fb_ph = 0u, fb_w0 = 0u;
    if (cnt > 0u && cnt < 4096u) {
        fh1_record_call(0x48565245u, recs[0], (cnt > 1u) ? recs[1] : 0u, (cnt > 2u) ? recs[2] : 0u, (cnt > 3u) ? recs[3] : 0u, (cnt > 4u) ? recs[4] : 0u);
        if (g_in_facade) fac_trace_line(0x48565245u, (uint32_t)res, cnt, recs[0], dep_base, r5);
        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t va = recs[i];
            if (va < 0x80000000u) {
                if (fb_i == 0xFFFFFFFFu) { fb_i = i; fb_va = va; }
                bad++; continue;
            }
            uint32_t ph0 = g_pfn_mmp ? g_pfn_mmp((void *)va) : 0u;
            if (g_pfn_mmp && (!ph0 || ph0 >= 0x20000000u)) {
                if (fb_i == 0xFFFFFFFFu) { fb_i = i; fb_va = va; fb_ph = ph0; }
                bad++; continue;
            }
            volatile uint32_t *p0 = (volatile uint32_t *)va;
            uint32_t w0 = *p0;
            uint32_t type = w0 >> 24;
            uint32_t lib  = (w0 >> 16) & 0xFFu; (void)lib;
            uint32_t ord  = w0 & 0xFFFFu;
            if (type > 1u) {
                if (fb_i == 0xFFFFFFFFu) { fb_i = i; fb_va = va; fb_ph = ph0; fb_w0 = w0; }
                bad++; continue;
            }
            uint32_t target = (is_xam <= 1u)
                ? resolve_fallback_stub(is_xam, ord, exp_tbl, exp_base, exp_cnt, dep_base)
                : ((dep_base >= 0x80000000u && exp_tbl && exp_base == 1u && ord >= 1u && (ord - 1u) < exp_cnt && exp_tbl[ord - 1u])
                    ? (dep_base + exp_tbl[ord - 1u]) : alloc_gen_miss_stub(2u, ord));
            if (va == 0x831EDEDCu || va == 0x831ECEFCu) {
                fh1_record_call(0x53545542u /* STUB */, (is_xam << 16) | (type & 0xFFFFu), ord, target, va, w0);
            }
            if (g_in_facade) {
                fac_buf_append(0x46494D50u /* FIMP */, (is_xam << 16) | (type & 0xFFFFu), ord, target, va, i);
            }
            if (type == 0u) {
                *p0 = target;
                flush_icache_word(p0);
                patched++;
            } else {
                volatile uint32_t *p1 = va_to_kptr(va + 4u);
                *p0 = 0x3D600000u | (target >> 16);
                *p1 = 0x616B0000u | (target & 0xFFFFu);
                flush_icache_word(p0);
                flush_icache_word(p1);
                patched++;
            }
        }
    }
    uint32_t idx = g_hv17_cnt;
    if (idx < 64u) { g_hv17_ords[idx] = ((uint32_t)cnt << 16) | (patched & 0xFFFFu); g_hv17_cnt = idx + 1u; }
    if (bad) fh1_record_call(0x48564244u, bad, fb_i, fb_va, fb_ph, fb_w0);
    fh1_record_call(0x48563137u, (uint32_t)res, r4, r5, ((uint32_t)cnt << 16) | patched, dep_base);
    if (g_in_facade) fac_trace_line(0x48563137u, (uint32_t)res, ((uint32_t)cnt << 16) | patched, bad, fb_va, dep_base);
    return 0u;
}
static void *g_pfn_rtf = 0;
static int g_fh1_stream = 0;
static uint8_t g_fh1_iv[16] = {0};
static void *g_pfn_aeskey = 0;
static void *g_pfn_aescbc = 0;
uint32_t Fh1Hv18HookC(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6) {
    typedef uint32_t (*fn_hv18_t)(uint32_t, uint32_t, uint32_t, uint32_t);
    int patched = 0;
    int is_xex2 = 0;
    uint32_t xex_tid = 0u;
    uint32_t buf_va = (r3 >= 0x80000000u) ? r3 : ((r3 > 0u && r3 < 0x20000000u) ? (0x80000000u | r3) : 0u);
    if (buf_va >= 0x80000000u && r4 >= 0x100u && r4 <= 0x40000u && (buf_va & 3u) == 0u) {
        volatile uint32_t *hdr = (volatile uint32_t *)buf_va;
        if (hdr[0] == 0x58455832u) {
            is_xex2 = 1;
            uint32_t words = r4 >> 2;
            int is_fh1_xex2 = 0;
            if (hdr[5] > 0u && hdr[5] < 256u && (6u + hdr[5] * 2u) <= words) {
                uint32_t cnt = hdr[5];
                for (uint32_t i = 0; i < cnt; i++) {
                    uint32_t hid = hdr[6u + i * 2u];
                    uint32_t val = hdr[7u + i * 2u];
                    if (hid == 0x00040006u && (val & 3u) == 0u && (val >> 2) + 4u <= words) {
                        xex_tid = hdr[(val >> 2) + 3u];
                        if (xex_tid == 0x4D5309C9u) is_fh1_xex2 = 1;
                        break;
                    }
                }
            }
            if (is_retail_game_tid(xex_tid)) g_fh1_launched = 1;
            if (is_fh1_xex2) {
                for (uint32_t i = 0; i < words; i++) {
                    if (hdr[i] == 0x203CD600u) { /* 2.0.15574.0 */
                        hdr[i] = 0x2023EF00u;    /* 2.0.9199.0 */
                        __asm__ volatile ("dcbst 0, %0\n\tsync" : : "r"(&hdr[i]) : "memory");
                        patched++;
                    }
                }
                /* Strip ONLY the 3 post-9199 XEX2 optional headers & clear SystemFlags (keep stack/heap/workspace headers!) */
                if (hdr[5] > 0u && hdr[5] < 256u) {
                    uint32_t cnt = hdr[5], kept = 0u;
                    for (uint32_t i = 0; i < cnt; i++) {
                        uint32_t hid = hdr[6u + i * 2u];
                        uint32_t val = hdr[7u + i * 2u];
                        if (hid != 0x000183FFu && hid != 0x000405FFu && hid != 0x000407FFu) {
                            if (hid == 0x00030000u) val = 0u;
                            hdr[6u + kept * 2u] = hid;
                            hdr[7u + kept * 2u] = val;
                            kept++;
                        }
                    }
                    for (uint32_t i = kept; i < cnt; i++) {
                        hdr[6u + i * 2u] = 0u;
                        hdr[7u + i * 2u] = 0u;
                    }
                    hdr[5] = kept;
                    for (uint32_t off = 0; off < 0x1000u; off += 128u) {
                        __asm__ volatile ("dcbst 0, %0" : : "r"((uint8_t *)hdr + off) : "memory");
                    }
                    __asm__ volatile ("sync" ::: "memory");
                }
            }
        }
    }
    uint32_t res = ((fn_hv18_t)g_hv18_addr)(r3, r4, r5, r6);
    uint32_t w0 = (buf_va && r4 >= 0x1000u && (buf_va & 0xFu) == 0u) ? *(volatile uint32_t *)buf_va : 0u;
    if (w0 == 0x6C22B760u) {
        g_fh1_stream = 1;
        for (int j = 0; j < 16; j++) g_fh1_iv[j] = 0u;
    } else if (w0 == 0xD7F6334Du) {
        g_fh1_stream = 2;
        for (int j = 0; j < 16; j++) g_fh1_iv[j] = 0u;
    } else if (w0 == 0x17E22974u) {
        g_fh1_stream = 3;
        for (int j = 0; j < 16; j++) g_fh1_iv[j] = 0u;
    }
    if (res != 0u && g_fh1_stream && buf_va && r4 >= 0x1000u && (buf_va & 0xFu) == 0u) {
        typedef void (*pfnAesKey)(void *, const uint8_t *);
        typedef void (*pfnAesCbc)(const void *, const uint8_t *, uint32_t, uint8_t *, uint8_t *, uint32_t);
        if (g_pfn_aeskey && g_pfn_aescbc) {
            static const uint8_t tkeys[3][16] = {
                { 0x36,0xf4,0x4c,0x67,0xc8,0x02,0x85,0x40, 0xa3,0x8c,0x71,0x3f,0x41,0xaf,0x88,0x0a },
                { 0xf0,0x37,0xcf,0xcd,0xa3,0x29,0xb1,0x42, 0x57,0x1a,0xe1,0xa2,0x3c,0x3d,0xd3,0xaf },
                { 0x32,0xef,0x18,0x00,0xf2,0xf7,0x38,0xe5, 0xc7,0xa7,0xa2,0xca,0x38,0x7f,0x62,0xa3 },
            };
            const uint8_t *tkey = tkeys[(g_fh1_stream >= 1 && g_fh1_stream <= 3) ? (g_fh1_stream - 1) : 0];
            uint8_t next_iv[16] = {0};
            uint8_t ksched[512] = {0};
            uint8_t *p = (uint8_t *)buf_va;
            uint32_t len = r4 & ~0xFu;
            for (int j = 0; j < 16; j++) next_iv[j] = p[len - 16u + (uint32_t)j];
            ((pfnAesKey)g_pfn_aeskey)(ksched, tkey);
            ((pfnAesCbc)g_pfn_aescbc)(ksched, p, len, p, g_fh1_iv, 0u);
            for (int j = 0; j < 16; j++) g_fh1_iv[j] = next_iv[j];
            for (uint32_t off = 0; off < len; off += 128u) {
                __asm__ volatile ("dcbst 0, %0\n\ticbi 0, %0" : : "r"(p + off) : "memory");
            }
            __asm__ volatile ("sync\n\tisync" ::: "memory");
            res = 0u;
            fh1_record_call(0x44454352u, buf_va, r4, w0, *(volatile uint32_t *)buf_va, r5);
        }
    }
    static uint32_t hv18_seen = 0u;
    if (hv18_seen < 48u || is_xex2 || patched || res != 0 || g_fh1_stream >= 2) {
        hv18_seen++;
        uint32_t cur_tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u;
        fh1_record_call(0x48563138 /* HV18 */, res, r4, r3, w0, xex_tid ? xex_tid : (cur_tid ? cur_tid : r5));
    }
    return res;
}

uint32_t Fh1HvResolveHookC(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6) {
    uint32_t res = call_hv_resolve_17(r3, r4, r5, r6);
    if (res != 0) {
        return res;
    }
    fh1_record_call(0x48563137 /* HV17 */, r3, r4, r5, r6, 0);

    if (r4 == 799) return g_krnl_stub_table[798]; /* KeTlsAlloc */
    if (r4 == 803) return g_krnl_stub_table[802]; /* KeTlsSetValue */
    if (r4 == 804) return g_krnl_stub_table[803]; /* KeTlsGetValue */
    if (r4 >= 798 && r4 <= 860) return g_krnl_stub_table[r4 - 1];
    if (r4 == 2181) {
        return g_xam_2181_va;
    }
    if (r4 >= 2100 && r4 < 2500) {
        return VA_STUB_MISS;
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

    if (ordinal == 799) { *out_addr = (void *)g_krnl_stub_table[798]; return 0; }
    if (ordinal == 803) { *out_addr = (void *)g_krnl_stub_table[802]; return 0; }
    if (ordinal == 804) { *out_addr = (void *)g_krnl_stub_table[803]; return 0; }
    if (ordinal >= 798 && ordinal <= 860) { *out_addr = (void *)g_krnl_stub_table[ordinal - 1]; return 0; }
    if (ordinal == 1164) {
        *out_addr = (void *)(uintptr_t)Fh1MissX_1164;
        return 0;
    }
    if (ordinal == 2181) {
        *out_addr = (void *)g_xam_2181_va;
        return 0;
    }
    if (ordinal >= 2100 && ordinal < 2500) {
        *out_addr = (void *)VA_STUB_MISS;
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

    if (ordinal == 799) { *out_addr = (void *)g_krnl_stub_table[798]; return 0; }
    if (ordinal == 803) { *out_addr = (void *)g_krnl_stub_table[802]; return 0; }
    if (ordinal == 804) { *out_addr = (void *)g_krnl_stub_table[803]; return 0; }
    if (ordinal >= 798 && ordinal <= 860) { *out_addr = (void *)g_krnl_stub_table[ordinal - 1]; return 0; }
    if (ordinal == 1164) {
        *out_addr = (void *)(uintptr_t)Fh1MissX_1164;
        return 0;
    }
    if (ordinal == 2181) {
        *out_addr = (void *)g_xam_2181_va;
        return 0;
    }
    if (ordinal >= 2100 && ordinal < 2500) {
        *out_addr = (void *)VA_STUB_MISS;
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
        uint32_t n0 = 0, n1 = 0, n2 = 0;
        if (name) {
            const uint8_t *b = (const uint8_t *)name;
            int i = 0;
            for (; i < 4 && b[i]; i++) n0 = (n0 << 8) | b[i];
            for (; i < 8 && b[i]; i++) n1 = (n1 << 8) | b[i];
            for (; i < 12 && b[i]; i++) n2 = (n2 << 8) | b[i];
        }
        g_fh1_log.entries[idx].mod = tag;
        g_fh1_log.entries[idx].ord = status;
        g_fh1_log.entries[idx].lr  = n2 ? n2 : min_ver;
        g_fh1_log.entries[idx].r3  = n0;
        g_fh1_log.entries[idx].r4  = n1;
        g_fh1_log.entries[idx].r5  = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0;
    }
}

static void flush_log_to_hdd(void);
NTSTATUS Fh1GetProcHook4DC(void *mod, uint32_t ord, void **out_addr)
{
    typedef NTSTATUS (*fn_t)(void *, uint32_t, void **);
    uint32_t cur_tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u;
    if (g_fh1_launched && (uint32_t)(uintptr_t)mod == 0x82000000u) {
        fh1_record_call(0x47505243u, ord, (uint32_t)(uintptr_t)__builtin_return_address(0), (uint32_t)(uintptr_t)mod, 0xBAD00001u, cur_tid);
        if (out_addr) *out_addr = (void *)(uintptr_t)alloc_gen_miss_stub(3u, ord);
        return 0;
    }
    NTSTATUS st = ((fn_t)d_getproc.trampoline)(mod, ord, out_addr);
    if (g_fh1_launched) {
        uint32_t tid = cur_tid;
        if (tid == 0x4D5309C9u) patch_fh1_title_code();
        if (is_retail_game_tid(tid)) {
            g_getproc_cnt++;
            if (g_xmedia_mod && (uint32_t)(uintptr_t)mod == g_xmedia_mod) {
                if (ord != g_last_xmgp_ord) {
                    g_last_xmgp_ord = ord;
                    fh1_record_call(0x584D4750u /* XMGP */, ord, (uint32_t)(uintptr_t)__builtin_return_address(0), (uint32_t)st, (out_addr && *out_addr) ? (uint32_t)(uintptr_t)*out_addr : 0u, g_xmedia_mod);
                }
            }
            if (st < 0 || !out_addr || !*out_addr) {
        uint32_t mbase = mod ? *(volatile uint32_t *)((uint8_t *)mod + 0x18) : 0u;
        uint32_t caller = (uint32_t)(uintptr_t)__builtin_return_address(0);
        fh1_record_call(0x47505243u, ord, caller, mbase, (uint32_t)st, tid);
        if (out_addr) {
            if (mbase == 0x80040000u) {
                *out_addr = (void *)resolve_fallback_stub(0u, ord, NULL, 1u, 0u, 0x80040000u);
            } else if (g_xam_base && mbase == g_xam_base) {
                *out_addr = (void *)resolve_fallback_stub(1u, ord, NULL, 1u, 0u, g_xam_base);
            } else {
                *out_addr = (void *)(uintptr_t)alloc_gen_miss_stub(3u, ord);
            }
        }
        return 0;
            }
        }
    }
    return st;
}

void Fh1BugCheckC(uint32_t code, uint32_t p1, uint32_t p2, uint32_t p3)
{
    fh1_record_call(0x42554743u, code, p1, p2, p3, 0u);
    flush_log_to_hdd();
    for (;;) {}
}

static struct detour d_kbugex    = {0};
static struct detour d_termtitle = {0};
extern void Fh1KeBugCheckExHook(uint32_t code, uint32_t p1, uint32_t p2, uint32_t p3, uint32_t p4);
extern NTSTATUS Fh1TermTitleHook(NTSTATUS exit_code);

void Fh1KeBugCheckExHookC(uint32_t code, uint32_t p1, uint32_t p2, uint32_t p3, uint32_t p4)
{
    fh1_record_call(0x42554758u /* BUGX */, code, p1, p2, p3, p4);
    flush_log_to_hdd();
    for (;;) {}
}

extern void Fh1ExcHook(void);
uint32_t g_orig_80126720 = 0x91F05C30u;
static uint32_t g_exc_seen_code[16] = {0};
static uint32_t g_exc_seen_addr[16] = {0};
static uint32_t g_exc_seen_r6[16]   = {0};
static volatile uint32_t g_exc_seen_cnt = 0;
static volatile int g_excd_done = 0;
static volatile uint32_t g_recv_cnt = 0;
static volatile uint32_t g_dbg0_cnt = 0;
static volatile int g_spch_done = 0;
static void dump_words(uint32_t tag, uint32_t start_va, uint32_t n_quads);

uint32_t Fh1ExcHookC(uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6)
{
    if (!g_fh1_launched) return 0u;
    if (!kptr_readable(r4 + 0x18u)) return 0u;
    uint32_t code = *(volatile uint32_t *)(uintptr_t)(r4 + 0x00u);
    if (code == 0x406D1388u) return 0u; /* ignore SetThreadName */
    uint32_t flags   = *(volatile uint32_t *)(uintptr_t)(r4 + 0x04u);
    uint32_t ex_addr = *(volatile uint32_t *)(uintptr_t)(r4 + 0x0Cu);
    uint32_t nparams = *(volatile uint32_t *)(uintptr_t)(r4 + 0x10u);
    uint32_t info0   = (nparams >= 1u) ? *(volatile uint32_t *)(uintptr_t)(r4 + 0x14u) : 0u;
    uint32_t info1   = (nparams >= 2u) ? *(volatile uint32_t *)(uintptr_t)(r4 + 0x18u) : 0u;

    uint32_t ctx_base = (r5 >= 0x10000u && (r5 & 3u) == 0u && kptr_readable(r5 + 0x200u)) ? r5
                      : ((r3 >= 0x10000u && (r3 & 3u) == 0u && kptr_readable(r3 + 0x200u)) ? r3 : 0u);
    uint32_t can_recv = 0u;
    uint32_t r_sp = 0u, r_back = 0u, r_m8 = 0u, r_m4 = 0u, r_b2m8 = 0u;
    if (code == 0xC0000005u && r6 == 0u && ex_addr >= 0xFFFF0000u && ctx_base) {
        uint32_t ctx_lr = *(volatile uint32_t *)(uintptr_t)(ctx_base + 0x0Cu);
        r_sp = *(volatile uint32_t *)(uintptr_t)(ctx_base + 0x24u);
        r_back = kptr_readable(r_sp) ? *(volatile uint32_t *)(uintptr_t)r_sp : 0u;
        r_m8 = (r_back >= 0x70000000u && kptr_readable(r_back - 8u)) ? *(volatile uint32_t *)(uintptr_t)(r_back - 8u) : 0u;
        r_m4 = (r_back >= 0x70000000u && kptr_readable(r_back - 4u)) ? *(volatile uint32_t *)(uintptr_t)(r_back - 4u) : 0u;
        uint32_t b2 = (r_back >= 0x70000000u && kptr_readable(r_back)) ? *(volatile uint32_t *)(uintptr_t)r_back : 0u;
        r_b2m8 = (b2 >= 0x70000000u && kptr_readable(b2 - 8u)) ? *(volatile uint32_t *)(uintptr_t)(b2 - 8u) : 0u;
        uint32_t exc_tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u;
        if (exc_tid == 0x4D5309C9u && ctx_lr == 0x82A746B0u && (r_m8 == 0x82A74EFCu || r_m4 == 0x82A74EFCu) && g_recv_cnt < 64u) {
            can_recv = 1u;
        }
    }

    int seen = 0;
    uint32_t n = g_exc_seen_cnt;
    if (n > 16u) n = 16u;
    for (uint32_t i = 0u; i < n; i++) {
        if (g_exc_seen_code[i] == code && g_exc_seen_addr[i] == ex_addr && g_exc_seen_r6[i] == r6) {
            seen = 1;
            break;
        }
    }
    if (!seen) {
        if (n >= 12u && r6 == 0u && code != 0xC000001Du) seen = 1;
    }
    if (!seen) {
        uint32_t idx = __sync_fetch_and_add(&g_exc_seen_cnt, 1u);
        if (idx < 16u) {
            g_exc_seen_code[idx] = code;
            g_exc_seen_addr[idx] = ex_addr;
            g_exc_seen_r6[idx]   = r6;
            fh1_record_call(0x45584331u /* EXC1 */, code, ex_addr, r3, r5, r6);
            fh1_record_call(0x45584332u /* EXC2 */, flags, nparams, info0, info1, g_getproc_cnt);
            if (code == 0x80000003u && g_dbg0_cnt < 2u) {
                g_dbg0_cnt++;
                if (info0 >= 0x10000u && kptr_readable(info0 + 12u)) dump_words(0x44424730u /* DBG0 */, info0, 1u);
                if (info1 >= 0x10000u && kptr_readable(info1 + 12u)) dump_words(0x44424731u /* DBG1 */, info1, 1u);
            }
            if (ex_addr >= 0x10000u && (ex_addr & 3u) == 0u && kptr_readable(ex_addr)) {
                uint32_t wm4 = kptr_readable(ex_addr - 4u) ? *(volatile uint32_t *)(uintptr_t)(ex_addr - 4u) : 0u;
                uint32_t w0  = *(volatile uint32_t *)(uintptr_t)ex_addr;
                uint32_t wp4 = kptr_readable(ex_addr + 4u) ? *(volatile uint32_t *)(uintptr_t)(ex_addr + 4u) : 0u;
                uint32_t wp8 = kptr_readable(ex_addr + 8u) ? *(volatile uint32_t *)(uintptr_t)(ex_addr + 8u) : 0u;
                fh1_record_call(0x45584349u /* EXCI */, ex_addr, wm4, w0, wp4, wp8);
            }
            if (code != 0x80000003u && !__sync_lock_test_and_set(&g_excd_done, 1)) {
                uint32_t sp_found = 0u;
                if (ctx_base) {
                    uint32_t po[10] = {0}, pw[10] = {0}, pn = 0u;
                    uint32_t stk_hi = ctx_base & 0xFF000000u;
                    for (uint32_t off = 0u; off < 0x280u && pn < 10u; off += 4u) {
                        uint32_t va = ctx_base + off;
                        if (!kptr_readable(va)) break;
                        uint32_t w = *(volatile uint32_t *)(uintptr_t)va;
                        int ok = ((w >= 0x80040000u && w < 0x84000000u) ||
                                  (w >= 0x88000000u && w < 0x8A000000u) ||
                                  (w >= 0xFFFF0000u));
                        if (!sp_found && (w & 0xFF000000u) == stk_hi && w > ctx_base + 0x200u && w < ctx_base + 0x20000u && w != r3) {
                            sp_found = w;
                            ok = 1;
                        }
                        if (ok) { po[pn] = off; pw[pn] = w; pn++; }
                    }
                    for (uint32_t i = 0u; i < pn; i += 2u) {
                        fh1_record_call(0x45584344u /* EXCD */, ctx_base, po[i], pw[i],
                                        (i + 1u < pn) ? po[i + 1u] : 0u, (i + 1u < pn) ? pw[i + 1u] : 0u);
                    }
                    uint32_t exc_tid2 = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u;
                    uint32_t ddmp_cnt = (exc_tid2 == 0x4D5309C9u && kptr_readable(0x833165BCu)) ? *(volatile uint32_t *)(uintptr_t)0x833165BCu : 0u;
                    if (!__sync_lock_test_and_set(&g_spch_done, 1)) {
                        fh1_record_call(0x53504348u /* SPCH */, r_sp, r_back, r_m8, r_b2m8, ddmp_cnt);
                        fh1_record_call(0x47505233u /* GPR3 */,
                                        *(volatile uint32_t *)(uintptr_t)(ctx_base + 0x34u),
                                        *(volatile uint32_t *)(uintptr_t)(ctx_base + 0x3Cu),
                                        *(volatile uint32_t *)(uintptr_t)(ctx_base + 0x44u),
                                        *(volatile uint32_t *)(uintptr_t)(ctx_base + 0x4Cu),
                                        *(volatile uint32_t *)(uintptr_t)(ctx_base + 0x54u));
                    }
                }
                if (sp_found && kptr_readable(sp_found)) {
                    uint32_t sw[8] = {0}, sn = 0u;
                    for (uint32_t off = 0u; off < 0x400u && sn < 8u; off += 4u) {
                        uint32_t va = sp_found + off;
                        if (!kptr_readable(va)) break;
                        uint32_t w = *(volatile uint32_t *)(uintptr_t)va;
                        if ((w >= 0x82000000u && w < 0x84000000u) || (w >= 0x88000000u && w < 0x8A000000u)) {
                            int dup = 0;
                            for (uint32_t j = 0u; j < sn; j++) if (sw[j] == w) { dup = 1; break; }
                            if (!dup) sw[sn++] = w;
                        }
                    }
                    for (uint32_t i = 0u; i < sn; i += 4u) {
                        fh1_record_call(0x45584353u /* EXCS */, sp_found, sw[i],
                                        (i + 1u < sn) ? sw[i + 1u] : 0u,
                                        (i + 2u < sn) ? sw[i + 2u] : 0u,
                                        (i + 3u < sn) ? sw[i + 3u] : 0u);
                    }
                }
            }
        }
    }

    if (can_recv) {
        uint32_t rc = __sync_fetch_and_add(&g_recv_cnt, 1u);
        if (rc < 64u) {
            if (rc < 3u) {
                uint32_t ddmp_cnt = kptr_readable(0x833165BCu) ? *(volatile uint32_t *)(uintptr_t)0x833165BCu : 0u;
                fh1_record_call(0x52454356u /* RECV */, rc, ex_addr, r_sp, r_back, ddmp_cnt);
            }
            *(volatile uint32_t *)(uintptr_t)(ctx_base + 0x08u) = 0x82A746B0u;
            *(volatile uint32_t *)(uintptr_t)(ctx_base + 0x30u) = 0xFFFFFFFFu;
            *(volatile uint32_t *)(uintptr_t)(ctx_base + 0x34u) = 0xC0000001u;
            return 1u;
        }
    }
    return 0u;
}

NTSTATUS Fh1TermTitleHookC(NTSTATUS exit_code, uint32_t caller_lr, uint32_t caller_sp)
{
    uint32_t tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u;
    fh1_record_call(0x54544552u /* TTER */, (uint32_t)exit_code, caller_lr, caller_sp, g_xmedia_mod, g_getproc_cnt);
    if (g_fh1_launched) {
        static int xamc_done = 0;
        if (!xamc_done && caller_lr >= 0x81800000u && caller_lr < 0x81E00000u && (caller_lr & 3u) == 0u) {
            xamc_done = 1;
            for (uint32_t base = caller_lr - 0x20u; base <= caller_lr; base += 0x10u) {
                uint32_t w0 = kptr_readable(base)       ? *(volatile uint32_t *)(uintptr_t)base        : 0u;
                uint32_t w1 = kptr_readable(base + 4u)  ? *(volatile uint32_t *)(uintptr_t)(base + 4u) : 0u;
                uint32_t w2 = kptr_readable(base + 8u)  ? *(volatile uint32_t *)(uintptr_t)(base + 8u) : 0u;
                uint32_t w3 = kptr_readable(base + 12u) ? *(volatile uint32_t *)(uintptr_t)(base + 12u): 0u;
                fh1_record_call(0x58414D43u /* XAMC */, base, w0, w1, w2, w3);
            }
        }
    }
    if (g_fh1_launched && caller_sp >= 0x70000000u && (caller_sp & 3u) == 0u) {
        uint32_t st_words[24] = {0};
        uint32_t st_n = 0u;
        uint32_t exc_logged = 0u;
        for (uint32_t off = 0u; off < 0x600u; off += 4u) {
            uint32_t va = caller_sp + off;
            if (!kptr_readable(va)) break;
            uint32_t w = *(volatile uint32_t *)(uintptr_t)va;
            int interesting = ((w >= 0x80040000u && w < 0x801C0000u) ||
                               (w >= 0x81800000u && w < 0x81E00000u) ||
                               (w >= 0x82000000u && w < 0x84000000u) ||
                               (w >= 0x88000000u && w < 0x94000000u) ||
                               (w >= 0xC0000000u && w < 0xC0100000u));
            if (interesting && st_n < 24u) {
                int dup = 0;
                for (uint32_t j = 0; j < st_n; j++) {
                    if (st_words[j] == w) { dup = 1; break; }
                }
                if (!dup) st_words[st_n++] = w;
            }
            if (exc_logged < 2u && w >= 0x10000u && (w & 3u) == 0u && kptr_readable(w) && kptr_readable(w + 16u)) {
                uint32_t c0 = *(volatile uint32_t *)(uintptr_t)w;
                uint32_t c3 = *(volatile uint32_t *)(uintptr_t)(w + 12u);
                if (((c0 & 0xF0000000u) == 0xC0000000u || c0 == 0x80000003u || c0 == 0x80000004u) &&
                    ((c3 >= 0x80040000u && c3 < 0x84000000u) || (c3 >= 0x88000000u && c3 < 0x94000000u))) {
                    exc_logged++;
                    fh1_record_call(0x45584352u /* EXCR */, c0, *(volatile uint32_t *)(uintptr_t)(w + 4u), c3,
                                    *(volatile uint32_t *)(uintptr_t)(w + 20u), off);
                }
            }
        }
        for (uint32_t i = 0; i < st_n; i += 4u) {
            fh1_record_call(0x5354434Bu /* STCK */, tid,
                            st_words[i],
                            (i + 1u < st_n) ? st_words[i + 1u] : 0u,
                            (i + 2u < st_n) ? st_words[i + 2u] : 0u,
                            (i + 3u < st_n) ? st_words[i + 3u] : 0u);
        }
    }
    flush_log_to_hdd();
    typedef NTSTATUS (*fn_t)(NTSTATUS);
    return d_termtitle.trampoline ? ((fn_t)d_termtitle.trampoline)(exit_code) : 0;
}

static const uint8_t fh1_sbox[256] = {
  0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
  0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
  0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
  0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
  0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
  0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
  0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
  0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
  0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
  0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
  0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
  0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
  0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
  0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
  0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
  0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};
static const uint8_t fh1_rsbox[256] = {
  0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
  0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
  0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
  0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
  0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
  0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
  0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
  0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
  0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
  0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
  0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
  0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
  0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
  0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
  0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
  0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};
static uint8_t fh1_xtime(uint8_t x) { return (uint8_t)((x << 1) ^ (((x >> 7) & 1) * 0x1b)); }
static uint8_t fh1_mul(uint8_t x, uint8_t y) {
    uint8_t r = 0;
    for (int i = 0; i < 8; i++) { if (y & 1) r ^= x; x = fh1_xtime(x); y >>= 1; }
    return r;
}
static void fh1_aes128_init(uint8_t rk[176], const uint8_t key[16]) {
    static const uint8_t rcon[11] = {0x8d,0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};
    for (int i = 0; i < 16; i++) rk[i] = key[i];
    for (int i = 4; i < 44; i++) {
        uint8_t t0 = rk[(i-1)*4], t1 = rk[(i-1)*4+1], t2 = rk[(i-1)*4+2], t3 = rk[(i-1)*4+3];
        if ((i & 3) == 0) {
            uint8_t u = t0;
            t0 = fh1_sbox[t1] ^ rcon[i >> 2]; t1 = fh1_sbox[t2]; t2 = fh1_sbox[t3]; t3 = fh1_sbox[u];
        }
        rk[i*4] = rk[(i-4)*4]^t0; rk[i*4+1] = rk[(i-4)*4+1]^t1; rk[i*4+2] = rk[(i-4)*4+2]^t2; rk[i*4+3] = rk[(i-4)*4+3]^t3;
    }
}
static void fh1_aes128_dec_blk(const uint8_t rk[176], uint8_t s[16]) {
    for (int i = 0; i < 16; i++) s[i] ^= rk[160 + i];
    for (int r = 9; r >= 0; r--) {
        uint8_t t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
        t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;
        for (int i = 0; i < 16; i++) s[i] = fh1_rsbox[s[i]] ^ rk[r * 16 + i];
        if (r > 0) {
            for (int c = 0; c < 4; c++) {
                uint8_t a0 = s[c*4], a1 = s[c*4+1], a2 = s[c*4+2], a3 = s[c*4+3];
                s[c*4]   = fh1_mul(a0,14)^fh1_mul(a1,11)^fh1_mul(a2,13)^fh1_mul(a3,9);
                s[c*4+1] = fh1_mul(a0,9)^fh1_mul(a1,14)^fh1_mul(a2,11)^fh1_mul(a3,13);
                s[c*4+2] = fh1_mul(a0,13)^fh1_mul(a1,9)^fh1_mul(a2,14)^fh1_mul(a3,11);
                s[c*4+3] = fh1_mul(a0,11)^fh1_mul(a1,13)^fh1_mul(a2,9)^fh1_mul(a3,14);
            }
        }
    }
}
static void fh1_aes128_cbc_dec(const uint8_t rk[176], uint8_t *buf, uint32_t len) {
    uint8_t iv[16] = {0}, next_iv[16];
    for (uint32_t off = 0; off + 16u <= len; off += 16u) {
        for (int i = 0; i < 16; i++) next_iv[i] = buf[off + i];
        fh1_aes128_dec_blk(rk, buf + off);
        for (int i = 0; i < 16; i++) { buf[off + i] ^= iv[i]; iv[i] = next_iv[i]; }
    }
}
static inline uint32_t rd_be32_u(const volatile uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint8_t g_last_enc_tkey[16] = {0};
static uint32_t g_has_tkey = 0;

static void fh1_aes128_cbc_dec_iv(const uint8_t rk[176], uint8_t *buf, uint32_t len, uint8_t iv[16]) {
    uint8_t next_iv[16];
    for (uint32_t off = 0; off + 16u <= len; off += 16u) {
        for (int i = 0; i < 16; i++) next_iv[i] = buf[off + i];
        fh1_aes128_dec_blk(rk, buf + off);
        for (int i = 0; i < 16; i++) { buf[off + i] ^= iv[i]; iv[i] = next_iv[i]; }
    }
}

extern uint32_t xa_kcall9(const void *args, const void *fn);

static struct detour d_ep = {0};
extern void Fh1EntryProbe(void);
void Fh1EntryProbeC(void) {
    fh1_record_call(0x45503030u, 0x82A6FBC0u, 0u, 0u, 0u, 0u);
    ((void (*)(void))d_ep.trampoline)();
}

extern void Fh1CrashFlush(void);
void Fh1CrashFlushC(void) {
    flush_log_to_hdd();
}

typedef void (*pfnAesKey)(void *state, const uint8_t *key);
typedef void (*pfnAesCbc)(const void *state, const uint8_t *in, uint32_t len, uint8_t *out, uint8_t *iv, uint32_t encrypt);

static uint32_t g_pdbg_cnt = 0;
static uint32_t g_pdbg_last_vg = 0xFFFFFFFFu;

static uint32_t Fh1SafeFailRead(void) {
    return 0xC0000001u;
}

static void patch_fh1_title_code(void) {
    uint32_t w0     = kptr_readable(0x82000000u) ? *(volatile uint32_t *)(uintptr_t)0x82000000u : 0u;
    uint32_t cur_vg = kptr_readable(0x82481324u) ? *(volatile uint32_t *)(uintptr_t)0x82481324u : 0u;
    uint32_t cur_fb = kptr_readable(0x82C0ADB8u) ? *(volatile uint32_t *)(uintptr_t)0x82C0ADB8u : 0u;
    uint32_t ph0    = g_pfn_mmp ? g_pfn_mmp((void *)0x82000000u) : 0u;
    uint32_t ph_vg  = g_pfn_mmp ? g_pfn_mmp((void *)0x82481324u) : 0u;

    static int g_pdbg_mz = 0;
    if (g_pdbg_cnt == 0u || (g_pdbg_cnt < 3u && cur_vg != g_pdbg_last_vg) || (w0 == 0x4D5A9000u && !g_pdbg_mz)) {
        if (w0 == 0x4D5A9000u) g_pdbg_mz = 1;
        g_pdbg_cnt++;
        g_pdbg_last_vg = cur_vg;
        fh1_record_call(0x50444247u /* PDBG */, ph0, w0, ph_vg, cur_vg, cur_fb);
    }

    if (w0 != 0x4D5A9000u) return;

    /* Patch 1: 0x82481324 video facade gate -> unconditional branch to intro video bctrl */
    if (cur_vg == 0x409A000Cu && kptr_readable(0x82481328u)) {
        volatile uint32_t *p_vg = (volatile uint32_t *)(uintptr_t)0x82481324u;
        uint32_t old_vg1 = p_vg[1];
        p_vg[0] = 0x4800000Cu; /* b 0x82481330 */
        p_vg[1] = 0x60000000u; /* nop */
        flush_icache_word(&p_vg[0]);
        flush_icache_word(&p_vg[1]);
        fh1_record_call(0x56475041u /* VGPA */, 0x82481324u, cur_vg, old_vg1, p_vg[0], ph_vg);
        cur_vg = p_vg[0];
    }

    /* Patch 2: 0x82C0ADB8 central dirty-disc / fatal abort helper -> Fh1DirtyDiscHook */
    if ((cur_vg == 0x409A000Cu || cur_vg == 0x4800000Cu) && kptr_readable(0x82C0ADC4u)) {
        volatile uint32_t *p_fb = (volatile uint32_t *)(uintptr_t)0x82C0ADB8u;
        uint32_t ddh = (uint32_t)(uintptr_t)Fh1DirtyDiscHook;
        uint32_t expect0 = 0x3D600000u | (ddh >> 16);
        if (p_fb[0] != expect0) {
            uint32_t orig_fb0 = p_fb[0];
            p_fb[0] = expect0;
            p_fb[1] = 0x616B0000u | (ddh & 0xFFFFu);
            p_fb[2] = 0x7D6903A6u;
            p_fb[3] = 0x4E800420u;
            flush_icache_word(&p_fb[0]);
            flush_icache_word(&p_fb[1]);
            flush_icache_word(&p_fb[2]);
            flush_icache_word(&p_fb[3]);
            fh1_record_call(0x46425041u /* FBPA */, 0x82C0ADB8u, orig_fb0, p_fb[0], ddh, cur_vg);
        }
    }
}

static void fh1_decrypt_pal_image_direct(uint32_t start_routine) {
    static int done = 0;
    if (done) return;
    done = 1;

    HMODULE krnl = 0;
    void *p_akey = 0, *p_acbc = 0;
    XexGetModuleHandle("xboxkrnl.exe", &krnl);
    if (!krnl || !g_pfn_mmp) {
        fh1_record_call(0x44454352u, 3u, start_routine, 0u, 0u, 0u);
        return;
    }
    XexGetProcedureAddress(krnl, 354, &p_akey);
    XexGetProcedureAddress(krnl, 356, &p_acbc);
    if (!p_akey || !p_acbc) return;

    uint32_t ph0 = g_pfn_mmp((void *)0x82000000u);
    uint32_t before_w = (ph0 && ph0 < 0x20000000u) ? *(volatile uint32_t *)0x82000000u : 0u;
    uint32_t after_w = before_w, ep_w = 0u;

    if (ph0 && ph0 < 0x20000000u && before_w != 0x4D5A9000u) {
        static const uint8_t tkey[16] = {
            0x36,0xf4,0x4c,0x67,0xc8,0x02,0x85,0x40,
            0xa3,0x8c,0x71,0x3f,0x41,0xaf,0x88,0x0a
        };
        static const uint32_t blk_va[4]  = { 0x82000000u, 0x823E0000u, 0x83508000u, 0x83520000u };
        static const uint32_t blk_len[4] = { 0x003D8000u, 0x00F00000u, 0x00010000u, 0x000F8000u };
        uint8_t ksched[512] = {0};
        uint8_t iv[16] = {0};
        uint8_t next_iv[16] = {0};
        ((pfnAesKey)p_akey)(ksched, tkey);

        for (int b = 0; b < 4; b++) {
            uint8_t *p = (uint8_t *)blk_va[b];
            uint32_t len = blk_len[b];
            for (int j = 0; j < 16; j++) next_iv[j] = p[len - 16u + (uint32_t)j];
            ((pfnAesCbc)p_acbc)(ksched, p, len, p, iv, 0u);
            for (int j = 0; j < 16; j++) iv[j] = next_iv[j];
            for (uint32_t off = 0; off < len; off += 128u) {
                __asm__ volatile ("dcbst 0, %0\n\ticbi 0, %0" : : "r"(p + off) : "memory");
            }
        }
        __asm__ volatile ("sync\n\tisync" ::: "memory");
        after_w = *(volatile uint32_t *)0x82000000u;
        ep_w = *(volatile uint32_t *)0x82A6FBC0u;
    }
    patch_fh1_title_code();
    fh1_record_call(0x44454352u, ph0, before_w, after_w, ep_w, start_routine);
    flush_log_to_hdd();
}

static struct detour d_startexec = {0};
extern NTSTATUS Fh1StartExecHook(HMODULE mod);
NTSTATUS Fh1StartExecHookC(HMODULE mod)
{
    typedef NTSTATUS (*fn_t)(HMODULE);
    g_fh1_stream = 0;
    uint32_t tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u;
    fh1_record_call(0x53455845 /* SEXE */, (uint32_t)(uintptr_t)mod, tid, 0u, 0u, 0u);
    if (is_retail_game_tid(tid)) g_fh1_launched = 1;
    if (tid == 0x4D5309C9u && g_pfn_mmp) {
        patch_fh1_title_code();
    }
    return ((fn_t)d_startexec.trampoline)(mod);
}

struct detour d_thread = {0};
extern NTSTATUS Fh1ThreadHook(void *r3, uint32_t r4, uint32_t r5, uint32_t r6, void *r7, void *r8, void *r9, uint32_t r10, uint32_t s1, void *s2);
void Fh1ThreadPreC(void *r8, void *r9) {
    uint32_t sr = (uint32_t)(uintptr_t)r8;
    uint32_t sc = (uint32_t)(uintptr_t)r9;
    uint32_t ep = (sr >= 0x82000000u && sr < 0x84000000u) ? sr : ((sc >= 0x82000000u && sc < 0x84000000u) ? sc : 0u);
    uint32_t tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u;
    if (g_fh1_launched && tid == 0x4D5309C9u && ep) {
        fh1_decrypt_pal_image_direct(ep);
    }
}

static struct detour d_thread255 = {0};
extern NTSTATUS Fh1Thread255Hook(void *r3, uint32_t r4, void *r5, void *r6, void *r7, void *r8, void *r9);
NTSTATUS Fh1Thread255HookC(void *r3, uint32_t r4, void *r5, void *r6, void *r7, void *r8, void *r9) {
    uint32_t sr = (uint32_t)(uintptr_t)r8;
    uint32_t tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u;
    if (g_fh1_launched && tid == 0x4D5309C9u && sr >= 0x82000000u && sr < 0x84000000u) {
        fh1_decrypt_pal_image_direct(sr);
    }
    typedef NTSTATUS (*fn_t255_t)(void *, uint32_t, void *, void *, void *, void *, void *);
    return ((fn_t255_t)d_thread255.trampoline)(r3, r4, r5, r6, r7, r8, r9);
}

static struct detour d_launch = {0};
extern void Fh1LaunchTitleHook(const char *path, uint32_t flags);
void Fh1LaunchTitleHookC(const char *path, uint32_t flags)
{
    typedef void (*fn_t)(const char *, uint32_t);
    log_xex_event(0x4C544954 /* LTIT */, flags, 0u, path);
    if (path && (path[0] == 'D' && path[1] == 'A' && path[2] == 'S' && path[3] == 'H')) {
        path = "\\Device\\CdRom0\\default.xex";
        flags = 0u;
    }
    if (path && __builtin_strlen(path) >= 9 && path[0] == '\\' && path[8] == 'C') {
        g_fh1_launched = 1;
    }
    flush_log_to_hdd();
    ((fn_t)d_launch.trampoline)(path, flags);
}

static volatile uint32_t g_hv17_dumped = 0u;
static uint32_t g_lexe_seen_hash[16] = {0};
static uint32_t g_lexe_seen_st[16]   = {0};
static uint32_t g_lexe_seen_flg[16]  = {0};
static uint32_t g_lexe_seen_hdl[16]  = {0};
static volatile uint32_t g_lexe_seen_cnt = 0u;

NTSTATUS Fh1LoadImgHookC(const char *name, uint32_t flags, uint32_t min_ver, HMODULE *mod)
{
    typedef NTSTATUS (*fn_t)(const char *, uint32_t, uint32_t, HMODULE *);
    NTSTATUS st = ((fn_t)d_loadimg.trampoline)(name, flags, min_ver, mod);
    g_fh1_stream = 0;
    uint32_t caller_lr = (uint32_t)(uintptr_t)__builtin_return_address(0);
    {
        uint32_t n0 = 0u, n1 = 0u;
        if (name) {
            const uint8_t *b = (const uint8_t *)name;
            int i = 0;
            for (; i < 4 && b[i]; i++) n0 = (n0 << 8) | b[i];
            for (; i < 8 && b[i]; i++) n1 = (n1 << 8) | b[i];
        }
        fh1_record_call(0x4C494D47 /* LIMG */, (uint32_t)st, caller_lr, min_ver, n0, n1);
    }
    if (g_dash_ready) flush_log_to_hdd();
    if (name && __builtin_strlen(name) >= 9 && name[0] == '\\' && name[8] == 'C') { /* \Device\CdRom0\default.xex */
        g_fh1_launched = 1;
        { HMODULE k = 0; XexGetModuleHandle("xboxkrnl.exe", &k); if (k) spoof_kernel_version(k); }
        uint32_t ep_va = 0u, ep_op = 0u;
        if (g_pfn_mmp) {
            uint32_t pe_ph = g_pfn_mmp((void *)0x82000000u);
            if (pe_ph && pe_ph < 0x20000000u) {
                uint8_t *pe = (uint8_t *)(0x80000000u | pe_ph);
                uint32_t lfa = (uint32_t)pe[0x3C] | ((uint32_t)pe[0x3D]<<8) | ((uint32_t)pe[0x3E]<<16) | ((uint32_t)pe[0x3F]<<24);
                if (lfa < 0x800u && pe[lfa] == 'P' && pe[lfa+1] == 'E') {
                    uint32_t rva = (uint32_t)pe[lfa+0x28] | ((uint32_t)pe[lfa+0x29]<<8) | ((uint32_t)pe[lfa+0x2A]<<16) | ((uint32_t)pe[lfa+0x2B]<<24);
                    ep_va = 0x82000000u + rva;
                    uint32_t eph = g_pfn_mmp((void *)ep_va);
                    if (eph && eph < 0x20000000u) ep_op = *(volatile uint32_t *)(0x80000000u | eph);
                }
            }
        }
        fh1_record_call(0x45505641u, (uint32_t)st, 0u, ep_va, ep_op, 0u);

        uint32_t n = g_hv17_cnt;
        if (n > 64u) n = 64u;
        if (g_hv17_dumped < n) {
            for (uint32_t i = g_hv17_dumped; i < n; i++) {
                fh1_record_call(0x48563137 /* HV17 */, g_hv17_ords[i], i, n, 0, 0);
            }
            g_hv17_dumped = n;
        }
        flush_log_to_hdd();
    }
    return st;
}

NTSTATUS Fh1LoadExecHookC(const char *name, HMODULE *mod, uint32_t flags, uint32_t min_ver)
{
    typedef NTSTATUS (*fn_t)(const char *, HMODULE *, uint32_t, uint32_t);
    uint32_t arg_flags  = (uint32_t)(uintptr_t)mod;   /* r4: dwModuleTypeFlags */
    uint32_t arg_minver = flags;                       /* r5: dwMinimumVersion */
    uint32_t arg_phnd   = min_ver;                     /* r6: PHANDLE pHandle */
    int is_facade = (name && (__builtin_strstr(name, "Facade") != 0 || __builtin_strstr(name, "facade") != 0));
    if (is_facade && g_hv17_addr) {
        uint32_t sc19_va = g_hv17_addr + 0x20u;
        if (*(volatile uint32_t *)sc19_va == 0x38000019u) {
            typedef uint32_t (*fn_sc19_t)(uint32_t);
            uint32_t r0 = ((fn_sc19_t)sc19_va)(0u);
            uint32_t r1 = ((fn_sc19_t)sc19_va)(1u);
            fh1_record_call(0x53433139u /* SC19 */, r0, r1, arg_flags, arg_minver, arg_phnd);
            flush_log_to_hdd();
        }
    }
    if (is_facade) g_in_facade = 1;
    NTSTATUS st = ((fn_t)d_loadexec.trampoline)(name, mod, flags, min_ver);
    g_in_facade = 0;
    uint32_t out_h = kptr_readable(arg_phnd) ? *(volatile uint32_t *)(uintptr_t)arg_phnd : 0u;
    if (is_facade) {
        g_xmedia_st = (uint32_t)st;
        if (st >= 0 && out_h && __builtin_strstr(name, "XMedia") != 0) g_xmedia_mod = out_h;
        log_xex_event(0x46414344u /* FACD */, (uint32_t)st, out_h, name);
        flush_log_to_hdd();
        return st;
    }
    NTSTATUS orig_st = st;
    uint32_t cur_tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u;
    if (cur_tid == 0x4D5309C9u && st == (NTSTATUS)0xC000012Bu) {
        st = 0; /* Force success for C000012B secondary module loads on FH1 */
    }
    if (name && (__builtin_strstr(name, "default.xex") != 0 || __builtin_strstr(name, "CdRom0") != 0)) {
        g_fh1_launched = 1;
    }
    uint32_t nh = 2166136261u;
    if (name) {
        for (const uint8_t *p = (const uint8_t *)name; *p; p++) {
            nh = (nh ^ *p) * 16777619u;
        }
    }
    int do_log = 0;
    uint32_t scnt = g_lexe_seen_cnt;
    if (scnt > 16u) scnt = 16u;
    for (uint32_t i = 0; i < scnt; i++) {
        if (g_lexe_seen_hash[i] == nh && g_lexe_seen_st[i] == (uint32_t)orig_st &&
            g_lexe_seen_flg[i] == arg_flags && g_lexe_seen_hdl[i] == out_h) {
            scnt = 0xFFFFFFFFu;
            break;
        }
    }
    if (scnt != 0xFFFFFFFFu && g_lexe_seen_cnt < 16u) {
        uint32_t idx = g_lexe_seen_cnt++;
        g_lexe_seen_hash[idx] = nh;
        g_lexe_seen_st[idx]   = (uint32_t)orig_st;
        g_lexe_seen_flg[idx]  = arg_flags;
        g_lexe_seen_hdl[idx]  = out_h;
        do_log = 1;
    }
    if (do_log) {
        log_xex_event(0x4C455845 /* LEXE */, (uint32_t)orig_st, arg_minver, name);
        fh1_record_call(0x4C455841u /* LEXA */, (uint32_t)st, arg_phnd, arg_flags, arg_minver, out_h);
        if (g_dash_ready) flush_log_to_hdd();
    }
    if (g_fh1_launched) {
        uint32_t n = g_hv17_cnt;
        if (n > 64u) n = 64u;
        if (g_hv17_dumped < n) {
            for (uint32_t i = g_hv17_dumped; i < n; i++) {
                fh1_record_call(0x48563137 /* HV17 */, g_hv17_ords[i], i, n, 0, 0);
            }
            g_hv17_dumped = n;
            flush_log_to_hdd();
        }
        g_fh1_launched = 2;
    }
    return st;
}

extern uint32_t xa_kcall9(const void *args, const void *fn);

static void hex8(char *dst, uint32_t v)
{
    const char *h = "0123456789ABCDEF";
    for (int i = 7; i >= 0; i--) { dst[i] = h[v & 0xF]; v >>= 4; }
}





static void flush_log_to_hdd(void)
{
    while (__sync_lock_test_and_set(&g_flush_lock, 1)) {}
    static char out[20480] = {0};
    char *p = out;
    const char *hdr = "FH1_SHIM krnl_max=00000000 xam_max=00000000 tid=00000000 cnt=00000000\r\n";
    for (int i = 0; hdr[i]; i++) *p++ = hdr[i];
    hex8(out + 18, g_fh1_log.krnl_orig_max);
    hex8(out + 35, g_fh1_log.xam_orig_max);
    hex8(out + 48, fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0);
    hex8(out + 61, g_fh1_log.count);

    uint32_t cur = g_fh1_log.count;
    if (cur > LOG_CAP) cur = LOG_CAP;
    for (uint32_t i = 0; i < cur && (p - out) < 20000; i++) {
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
        "\\Device\\Harddisk0\\Partition1\\fh1_log.txt",
        "\\Device\\Mass0\\fh1_log.txt",
        "\\Device\\Mass1\\fh1_log.txt",
        "\\Device\\Mass2\\fh1_log.txt"
    };
    static uint32_t g_log_wiped_mask = 0;
    int wrote_any = 0;
    for (int i = 0; i < 4; i++) {
        const char *path = paths[i];
        uint16_t len = (uint16_t)__builtin_strlen(path);
        ANSI_STRING as = { len, (uint16_t)(len + 1), (char *)path };
        OBJECT_ATTRIBUTES oa = { 0, &as, 0x40 };
        IO_STATUS_BLOCK iosb = {0};
        HANDLE fh = NULL;
        int64_t offset = 0;
        uint32_t disp = (g_fh1_launched && !(g_log_wiped_mask & (1u << i))) ? 5u : 3u;
        const uint32_t cargs[9] = { (uint32_t)&fh, 0x40100000, (uint32_t)&oa, (uint32_t)&iosb, 0, 0x80, 1, disp, 0x60 };
        if ((int32_t)xa_kcall9(cargs, (void *)NtCreateFile) >= 0 && fh) {
            if ((int32_t)NtWriteFile(fh, 0, 0, 0, &iosb, (void *)out, total, &offset) >= 0) {
                wrote_any = 1;
                if (g_fh1_launched) g_log_wiped_mask |= (1u << i);
            }
            NtClose(fh);
        }
    }
    if (wrote_any) {
        uint8_t smc[16] = {0};
        smc[0] = 0x99; smc[1] = 0x01; smc[2] = 0xF0;
        /* no LED lock */
    }
    __sync_lock_release(&g_flush_lock);
}

extern void Fh1SysFlushThread(void *param);
void Fh1SysFlushThreadC(void *param) {
    (void)param;
    int64_t wait = -2500000LL;
    uint32_t last_cnt = 0;
    for (;;) {
        KeDelayExecutionThread(0, 0, &wait);
        uint32_t cur_tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u;
        if (!g_fh1_launched && is_retail_game_tid(cur_tid)) g_fh1_launched = 1;
        if (g_fh1_launched) {
            if (cur_tid == 0x4D5309C9u) patch_fh1_title_code();
            static int ram_checked = 0;
            if (!ram_checked) {
                ram_checked = 1;
                typedef uint32_t (*pfnMmPhys)(void *);
                HMODULE krnl = 0; void *p_mmp = 0;
                XexGetModuleHandle("xboxkrnl.exe", &krnl);
                if (krnl) XexGetProcedureAddress(krnl, 190, &p_mmp);
                uint32_t ph0 = p_mmp ? ((pfnMmPhys)p_mmp)((void *)0x82000000u) : 0u;
                uint32_t mz0 = (ph0 && ph0 < 0x20000000u) ? *(volatile uint32_t *)(0x80000000u | ph0) : 0u;
                fh1_record_call(0x52414D43u, ph0, mz0, 0u, 0u, 0u);
            }
            if (g_fh1_log.count != last_cnt) {
                last_cnt = g_fh1_log.count;
                flush_log_to_hdd();
            }
        }
    }
}

static __attribute__((unused)) void scan_launch_refs(uint32_t start_va, uint32_t size, uint32_t l_base, uint32_t l_end,
                             uint32_t tag_dp, uint32_t tag_hk, uint32_t max_dp, uint32_t max_hk)
{
    if (!start_va || !size || !l_base || l_end <= l_base) return;
    uint32_t end_va = start_va + size;
    uint32_t n_dp = 0u, n_hk = 0u;
    uint32_t va = start_va & ~3u;
    while (va < end_va && (n_dp < max_dp || n_hk < max_hk)) {
        if (!kptr_readable(va)) {
            va = (va & ~0xFFFu) + 0x1000u;
            continue;
        }
        uint32_t page_end = (va & ~0xFFFu) + 0x1000u;
        if (page_end > end_va) page_end = end_va;
        while (va < page_end && (n_dp < max_dp || n_hk < max_hk)) {
            uint32_t w0 = *(volatile uint32_t *)(uintptr_t)va;
            if (n_dp < max_dp && w0 >= l_base && w0 < l_end) {
                fh1_record_call(tag_dp, va, w0, 0u, 0u, 0u);
                n_dp++;
            }
            if (n_hk < max_hk && (w0 >> 26) == 15u && ((w0 >> 16) & 31u) == 0u) {
                uint32_t r_hi = (w0 >> 21) & 31u;
                for (uint32_t k = 1u; k <= 3u; k++) {
                    uint32_t va2 = va + k * 4u;
                    if (va2 >= end_va) break;
                    if ((va2 & ~0xFFFu) != (va & ~0xFFFu) && !kptr_readable(va2)) break;
                    uint32_t w1 = *(volatile uint32_t *)(uintptr_t)va2;
                    uint32_t op1 = w1 >> 26;
                    if (op1 == 24u && ((w1 >> 21) & 31u) == r_hi) {
                        uint32_t tgt = ((w0 & 0xFFFFu) << 16) | (w1 & 0xFFFFu);
                        if (tgt >= l_base && tgt < l_end) {
                            fh1_record_call(tag_hk, va, w0, w1, tgt, (k << 8) | op1);
                            n_hk++;
                            break;
                        }
                    } else if (op1 == 14u && ((w1 >> 16) & 31u) == r_hi) {
                        int32_t simm = (int32_t)(int16_t)(w1 & 0xFFFFu);
                        uint32_t tgt = ((w0 & 0xFFFFu) << 16) + (uint32_t)simm;
                        if (tgt >= l_base && tgt < l_end) {
                            fh1_record_call(tag_hk, va, w0, w1, tgt, (k << 8) | op1);
                            n_hk++;
                            break;
                        }
                    }
                }
            }
            va += 4u;
        }
    }
}

static __attribute__((unused)) void dump_words(uint32_t tag, uint32_t start_va, uint32_t n_quads)
{
    for (uint32_t q = 0u; q < n_quads; q++) {
        uint32_t bva = start_va + q * 16u;
        uint32_t w0 = kptr_readable(bva)       ? *(volatile uint32_t *)(uintptr_t)bva        : 0u;
        uint32_t w1 = kptr_readable(bva + 4u)  ? *(volatile uint32_t *)(uintptr_t)(bva + 4u) : 0u;
        uint32_t w2 = kptr_readable(bva + 8u)  ? *(volatile uint32_t *)(uintptr_t)(bva + 8u) : 0u;
        uint32_t w3 = kptr_readable(bva + 12u) ? *(volatile uint32_t *)(uintptr_t)(bva + 12u): 0u;
        fh1_record_call(tag, bva, w0, w1, w2, w3);
    }
}

static __attribute__((unused)) void find_nearest_krnl_ord(uint32_t va)
{
    if (!g_krnl_exp_hdr || !kptr_readable(g_krnl_exp_hdr + 0x2Cu)) return;
    const volatile uint32_t *exp_hdr = (const volatile uint32_t *)(uintptr_t)g_krnl_exp_hdr;
    uint32_t exp_cnt  = exp_hdr[0x24u / 4u];
    uint32_t exp_base = exp_hdr[0x28u / 4u];
    const volatile uint32_t *exp_tbl = &exp_hdr[11];
    uint32_t best_ord = 0u, best_addr = 0u;
    for (uint32_t i = 0u; i < exp_cnt && i < 1200u; i++) {
        if (!kptr_readable((uint32_t)(uintptr_t)&exp_tbl[i])) break;
        uint32_t rva = exp_tbl[i];
        if (!rva) continue;
        uint32_t addr = 0x80040000u + rva;
        if (addr <= va && addr > best_addr) {
            best_addr = addr;
            best_ord = exp_base + i;
        }
    }
    fh1_record_call(0x4B4F5244u /* KORD */, va, best_ord, best_addr, va - best_addr, 0u);
}

static __attribute__((unused)) void scan_launch_refs_wide(uint32_t start_va, uint32_t size, uint32_t l_base, uint32_t l_end,
                                  uint32_t tag_hk, uint32_t max_hk)
{
    if (!start_va || !size || !l_base || l_end <= l_base) return;
    uint32_t end_va = start_va + size;
    uint32_t n_hk = 0u;
    uint32_t va = start_va & ~3u;
    while (va < end_va && n_hk < max_hk) {
        if (!kptr_readable(va)) {
            va = (va & ~0xFFFu) + 0x1000u;
            continue;
        }
        uint32_t page_end = (va & ~0xFFFu) + 0x1000u;
        if (page_end > end_va) page_end = end_va;
        while (va < page_end && n_hk < max_hk) {
            uint32_t w0 = *(volatile uint32_t *)(uintptr_t)va;
            if ((w0 >> 26) == 15u && ((w0 >> 16) & 31u) == 0u) {
                uint32_t r_hi = (w0 >> 21) & 31u;
                for (uint32_t k = 4u; k <= 8u; k++) {
                    uint32_t va2 = va + k * 4u;
                    if (va2 >= end_va) break;
                    if ((va2 & ~0xFFFu) != (va & ~0xFFFu) && !kptr_readable(va2)) break;
                    uint32_t w1 = *(volatile uint32_t *)(uintptr_t)va2;
                    uint32_t op1 = w1 >> 26;
                    if (op1 == 24u && ((w1 >> 21) & 31u) == r_hi) {
                        uint32_t tgt = ((w0 & 0xFFFFu) << 16) | (w1 & 0xFFFFu);
                        if (tgt >= l_base && tgt < l_end) {
                            fh1_record_call(tag_hk, va, w0, w1, tgt, (k << 8) | op1);
                            n_hk++;
                            break;
                        }
                    } else if (op1 == 14u && ((w1 >> 16) & 31u) == r_hi) {
                        int32_t simm = (int32_t)(int16_t)(w1 & 0xFFFFu);
                        uint32_t tgt = ((w0 & 0xFFFFu) << 16) + (uint32_t)simm;
                        if (tgt >= l_base && tgt < l_end) {
                            fh1_record_call(tag_hk, va, w0, w1, tgt, (k << 8) | op1);
                            n_hk++;
                            break;
                        }
                    }
                }
            }
            va += 4u;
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
    if (krnl) g_krnl_exp_hdr = get_xex_sec_exports((uint32_t)(uintptr_t)krnl);
    if (xam)  g_xam_exp_hdr  = get_xex_sec_exports((uint32_t)(uintptr_t)xam);

    if (krnl) {
        XexGetProcedureAddress(krnl, ORD_HalSendSMCMessage, &p_smc);
        fn_HalSendSMCMessage = (pfnHalSendSMCMessage)p_smc;
        XexGetProcedureAddress(krnl, 40 /* HalReturnToFirmware */, &g_pfn_rtf);
        void *p_mmp_early = 0;
        XexGetProcedureAddress(krnl, 190, &p_mmp_early);
        g_pfn_mmp = (pfnMmPhys)p_mmp_early;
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

    /* Defer XboxKrnlVersion=17559 until FH1 launches so 9199 plugins/games stay on 9199 */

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
    uint32_t pe_end = 0x80130000u;
    {
        volatile uint8_t *kb = (volatile uint8_t *)0x80040000u;
        uint32_t lfa = (uint32_t)kb[0x3C] | ((uint32_t)kb[0x3D]<<8) | ((uint32_t)kb[0x3E]<<16) | ((uint32_t)kb[0x3F]<<24);
        if (lfa < 0x800u && kb[lfa] == 'P' && kb[lfa+1] == 'E') {
            uint32_t soi = (uint32_t)kb[lfa+0x50] | ((uint32_t)kb[lfa+0x51]<<8) | ((uint32_t)kb[lfa+0x52]<<16) | ((uint32_t)kb[lfa+0x53]<<24);
            if (soi > 0x80000u && soi < 0x400000u) pe_end = 0x80040000u + soi;
        }
    }
    for (uint32_t va = 0x80040000u, s18 = 0, e12b = 0; va < pe_end - 16u; va += 4) {
        volatile uint32_t *pk = (volatile uint32_t *)va;
        uint32_t w0 = pk[0], w1 = pk[1];
        if (w0 == 0x38000018u && s18 < 6u) {
            fh1_record_call(0x48563853u /* HV8S */, va, w1, pk[2], pk[-1], 0u);
            s18++;
        }
        if ((w0 == 0xC000012Bu || (w0 & 0xFC00FFFFu) == 0x3800012Bu || (w0 & 0xFC00FFFFu) == 0x6000012Bu ||
             ((w0 & 0xFC1FFFFFu) == 0x3C008004u && ((w1 & 0xFFFFu) == 0x2028u || (pk[2] & 0xFFFFu) == 0x2028u || (pk[3] & 0xFFFFu) == 0x2028u))) && e12b < 10u) {
            fh1_record_call(0x45313242u /* E12B */, va, w0, w1, pk[2], 0u);
            e12b++;
        }
    }

    if (krnl) {
        void *p_li = 0, *p_le = 0;
        XexGetProcedureAddress(krnl, 408 /* XexLoadImage */, &p_li);
        XexGetProcedureAddress(krnl, 409 /* XexLoadExecutable */, &p_le);
        fh1_record_call(0x4B343038u /* K408 */, (uint32_t)(uintptr_t)p_li, (uint32_t)(uintptr_t)p_le, 0u, 0u, 0u);
        dump_words(0x4B353633u /* K563 */, 0x80075630u, 8u);
        dump_words(0x4B393134u /* K914 */, 0x80079140u, 8u);
        dump_words(0x4B354530u /* K5E0 */, 0x80075E00u, 8u);
        if (p_li) detour_install(&d_loadimg,  "XexLoadImage",      p_li, Fh1LoadImgHook);
        if (p_le) detour_install(&d_loadexec, "XexLoadExecutable", p_le, Fh1LoadExecHook);
        void *p_se = 0; XexGetProcedureAddress(krnl, 416 /* XexStartExecutable */, &p_se); if (p_se) detour_install(&d_startexec, "XexStartExecutable", p_se, Fh1StartExecHook);
    }

    if (xam) {
        uint32_t xam_base = *(volatile uint32_t *)((uint8_t *)xam + 0x18);
        uint32_t xam_size = *(volatile uint32_t *)((uint8_t *)xam + 0x20);
        g_xam_base = xam_base;
        if ((xam_base & 0xFF000000) == 0x81000000) {
            if (xam_size == 0 || xam_size > 0x400000) xam_size = 0x280000;
            g_xam_size = xam_size;
            patch_revision_mismatch_in_range(xam_base, xam_base + xam_size);
        }
        /* keep xam sec_info+0x160 untouched for Guide/XeXMenu & sc 0x17 */
    }

    if (krnl) {
        XexGetProcedureAddress(krnl, ORD_XexGetProcedureAddress, &p_getproc);
        if (p_getproc) {
            uint32_t *insns = (uint32_t *)p_getproc;
            void *inner_target = 0; (void)inner_target;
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
            void *xexp_getproc = (void *)0x80076650; (void)xexp_getproc;
            if ((w14 >> 26) == 18 && (w14 & 1)) {
                int32_t li = (int32_t)(w14 & 0x03FFFFFCu);
                if (li & 0x02000000) li -= 0x04000000;
                xexp_getproc = (void *)((uint32_t)&insns[14] + li);
            }
            for (uint32_t va = 0x80060000u; va < 0x80130000u; va += 4) {
                volatile uint32_t *p_hv17 = (volatile uint32_t *)va;
                if (p_hv17[0] == 0x38000017u && p_hv17[1] == 0x44000002u && p_hv17[2] == 0x4E800020u) {
                    g_hv17_addr = va;
                    uint32_t hv18_va = va + 0x10u;
                    uint32_t stub18_va = 0, stub17_va = 0;
                    int redirected = 0, redir18 = 0;
                    uint32_t pool_base = VA_POOL_BASE;
                    fh1_record_call(0x504F4F4C, pool_base, 38u * 4u, va, hv18_va, 0u);
                    if (*(volatile uint32_t *)hv18_va == 0x38000018u) {
                        g_hv18_addr = hv18_va;
                        volatile uint32_t *pool = (volatile uint32_t *)pool_base;
                        pool[0]  = 0x00000000u; /* +0.0f constant at 0x8012BB00 */
                        pool[1]  = 0x38600000u; pool[2]  = 0x3D608013u; pool[3]  = 0xC02BBB00u; pool[4]  = 0x4E800020u; /* 0x8012BB04: stub_miss (r3=0, f1=0.0f) */
                        pool[5]  = 0x38600000u; pool[6]  = 0x4E800020u; pool[7]  = 0x00000000u;
                        pool[8]  = 0x38600001u; pool[9]  = 0x4E800020u; /* 0x8012BB20: stub_one */
                        pool[10] = 0x2C030000u; pool[11] = 0x41820020u; pool[12] = 0x39400000u; /* 0x8012BB28: xam_2181 */
                        pool[13] = 0x91430000u; pool[14] = 0x91430004u; pool[15] = 0x91430008u;
                        pool[16] = 0x9143000Cu; pool[17] = 0x91430010u; pool[18] = 0x91430014u;
                        pool[19] = 0x38600000u; pool[20] = 0x4E800020u;
                        uint32_t hv18_tgt = (uint32_t)(uintptr_t)Fh1Hv18Hook;
                        uint32_t hv17_tgt = (uint32_t)(uintptr_t)Fh1Hv17Impl;
                        uint32_t bc_tgt   = (uint32_t)(uintptr_t)Fh1BugCheck;
                        stub18_va = VA_STUB_HV18;
                        stub17_va = VA_STUB_HV17;
                        pool[26] = 0x3D800000u | (hv18_tgt >> 16); pool[27] = 0x618C0000u | (hv18_tgt & 0xFFFFu); pool[28] = 0x7D8903A6u; pool[29] = 0x4E800420u;
                        pool[30] = 0x3D800000u | (hv17_tgt >> 16); pool[31] = 0x618C0000u | (hv17_tgt & 0xFFFFu); pool[32] = 0x7D8903A6u; pool[33] = 0x4E800420u;
                        pool[34] = 0x3D800000u | (bc_tgt   >> 16); pool[35] = 0x618C0000u | (bc_tgt   & 0xFFFFu); pool[36] = 0x7D8903A6u; pool[37] = 0x4E800420u;
                        g_xam_2181_va = VA_XAM_2181;
                        for (uint32_t o = 798u; o <= 860u; o++) g_krnl_stub_table[o - 1u] = VA_STUB_MISS;
                        g_krnl_stub_table[844u] = VA_STUB_ONE;
                        for (uint32_t off = 0; off < 0xA0u; off += 32u) __asm__ volatile ("dcbst 0, %0\n\tsync\n\ticbi 0, %0" : : "r"((uint8_t *)pool_base + off) : "memory");
                        __asm__ volatile ("sync\n\tisync" ::: "memory");
                        g_fh1_log.krnl_orig_max = expand_krnl_eat_inplace(0x80040000u, g_krnl_stub_table);
                        /* keep krnl sec_info+0x160 untouched for sc 0x17 */
                    }
                    uint32_t eb_sites[1] = { 0x800769DCu };
                    for (uint32_t k = 0; k < 1u; k++) {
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
    // detour_install(detour_install(&d_launchd_launch, "XamLoaderLaunchTitle", (void *)0x8191F498u, (const void *)Fh1LaunchTitleHook);

    if (krnl) {
        XexGetProcedureAddress(krnl, ORD_XexGetProcedureAddress, &p_getproc);
        if (p_getproc) {
            detour_install(&d_getproc, "XexGetProcedureAddress", p_getproc, (const void *)Fh1GetProcHook4D);
            void *p_mmp = 0; XexGetProcedureAddress(krnl, 190, &p_mmp); g_pfn_mmp = (pfnMmPhys)p_mmp; XexGetProcedureAddress(krnl, 354, &g_pfn_aeskey); XexGetProcedureAddress(krnl, 356, &g_pfn_aescbc);
            /* Do not hook PsCreateSystemThreadEx (ord 256): native kernel handles thread creation */
            void *p_kbugex = 0; XexGetProcedureAddress(krnl, 83, &p_kbugex);
            int st_kb = p_kbugex ? detour_install(&d_kbugex, "KeBugCheckEx", p_kbugex, (const void *)Fh1KeBugCheckExHook) : -99;
            void *p_term = 0; XexGetProcedureAddress(krnl, 26, &p_term);
            int st_tt = p_term ? detour_install(&d_termtitle, "ExTerminateTitleProcess", p_term, (const void *)Fh1TermTitleHook) : -99;
            fh1_record_call(0x46484F4Bu /* FHOK */, (uint32_t)st_kb, (uint32_t)st_tt, (uint32_t)(uintptr_t)p_kbugex, (uint32_t)(uintptr_t)p_term, 0u);
            HMODULE h_launch = 0;
            XexGetModuleHandle("launch.xex", &h_launch);
            void *p_dbg89 = 0; XexGetProcedureAddress(krnl, 89, &p_dbg89);
            uint32_t dbg89_v = (p_dbg89 && kptr_readable((uint32_t)(uintptr_t)p_dbg89)) ? *(volatile uint32_t *)(uintptr_t)p_dbg89 : 0u;
            uint32_t l_base = (h_launch && kptr_readable((uint32_t)(uintptr_t)h_launch + 0x18u)) ? *(volatile uint32_t *)((uint8_t *)h_launch + 0x18) : 0u;
            uint32_t l_size = (h_launch && kptr_readable((uint32_t)(uintptr_t)h_launch + 0x20u)) ? *(volatile uint32_t *)((uint8_t *)h_launch + 0x20) : 0u;
            fh1_record_call(0x4C4E4348u /* LNCH */, (uint32_t)(uintptr_t)h_launch, l_base, l_size, (uint32_t)(uintptr_t)p_dbg89, dbg89_v);
            if (p_dbg89) {
                uint32_t dbase = ((uint32_t)(uintptr_t)p_dbg89 - 16u) & ~3u;
                for (uint32_t off = 0u; off < 32u; off += 16u) {
                    uint32_t bva = dbase + off;
                    uint32_t w0 = kptr_readable(bva)       ? *(volatile uint32_t *)(uintptr_t)bva        : 0u;
                    uint32_t w1 = kptr_readable(bva + 4u)  ? *(volatile uint32_t *)(uintptr_t)(bva + 4u) : 0u;
                    uint32_t w2 = kptr_readable(bva + 8u)  ? *(volatile uint32_t *)(uintptr_t)(bva + 8u) : 0u;
                    uint32_t w3 = kptr_readable(bva + 12u) ? *(volatile uint32_t *)(uintptr_t)(bva + 12u): 0u;
                    fh1_record_call(0x44424738u /* DBG8 */, bva, w0, w1, w2, w3);
                }
            }
            if (l_base && l_size && l_size < 0x1000000u) {
                uint32_t l_end = l_base + l_size;
                uint32_t k_base = kptr_readable((uint32_t)(uintptr_t)krnl + 0x18u) ? *(volatile uint32_t *)((uint8_t *)krnl + 0x18) : 0x80040000u;
                uint32_t k_size = kptr_readable((uint32_t)(uintptr_t)krnl + 0x20u) ? *(volatile uint32_t *)((uint8_t *)krnl + 0x20) : 0x180000u;
                if (k_base < 0x80000000u) k_base = 0x80040000u;
                if (!k_size || k_size > 0x400000u) k_size = 0x180000u;
                (void)k_base; (void)k_size; (void)l_end;
                if (kptr_readable(0x80126720u) && kptr_readable(0x8012672Cu)) {
                    volatile uint32_t *phk = (volatile uint32_t *)(uintptr_t)0x80126720u;
                    uint32_t w0 = phk[0], w1 = phk[1], w2 = phk[2], w3 = phk[3];
                    if ((w0 >> 26) == 15u && ((w0 >> 21) & 31u) == 11u &&
                        (w1 >> 26) == 14u && ((w1 >> 16) & 31u) == 11u &&
                        w2 == 0x7D6903A6u && w3 == 0x4E800420u) {
                        int32_t simm = (int32_t)(int16_t)(w1 & 0xFFFFu);
                        uint32_t orig_tgt = ((w0 & 0xFFFFu) << 16) + (uint32_t)simm;
                        if (orig_tgt >= l_base && orig_tgt < l_end) {
                            g_orig_80126720 = orig_tgt;
                            uint32_t h_va = (uint32_t)(uintptr_t)Fh1ExcHook;
                            phk[0] = 0x3D600000u | (h_va >> 16);
                            phk[1] = 0x616B0000u | (h_va & 0xFFFFu);
                            flush_icache_word(&phk[0]);
                            flush_icache_word(&phk[1]);
                            fh1_record_call(0x4558484Bu /* EXHK */, 0x80126720u, orig_tgt, h_va, phk[0], phk[1]);
                            dump_words(0x4C444D32u /* LDM2 */, 0x91F05CE0u, 6u);
                        }
                    }
                }
            }
        }
    }

    if (krnl) {
        typedef NTSTATUS (*pfnPsCreateSystemThread)(HANDLE *, uint32_t, void *, HANDLE, void *, void (*)(void *), void *);
        void *p_ps = 0;
        XexGetProcedureAddress(krnl, 255 /* PsCreateSystemThread */, &p_ps);
        if (p_ps) {
            HANDLE sh = NULL;
            ((pfnPsCreateSystemThread)p_ps)(&sh, 0x1FFFFFu, NULL, NULL, NULL, Fh1SysFlushThread, NULL);
        }
    }
    flush_log_to_hdd();
    g_dash_ready = 1;
    /* no red ring lock */

    /* Continuously flush and emit 2-second BEAT telemetry once game launches */
    interval = -5000000LL;
    uint32_t last_cnt = 0;
    uint32_t ticks = 0;
    uint32_t beat_idx = 0xFFFFFFFFu;
    uint32_t beats_logged = 0;
    for (;;) {
        KeDelayExecutionThread(0, 0, &interval);
        uint32_t cur_tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u;
        if (!g_fh1_launched && is_retail_game_tid(cur_tid)) g_fh1_launched = 1;
        if (g_fh1_launched) {
            static int exec_logged = 0;
            if (!exec_logged && krnl) {
                exec_logged = 1;
                void *p_exmod = 0;
                XexGetProcedureAddress(krnl, 403, &p_exmod);
                uint32_t mod_ptr = (p_exmod && kptr_readable((uint32_t)(uintptr_t)p_exmod)) ? *(volatile uint32_t *)(uintptr_t)p_exmod : 0u;
                if (mod_ptr && kptr_readable(mod_ptr + 0x20u)) {
                    uint32_t ib = *(volatile uint32_t *)(uintptr_t)(mod_ptr + 0x18u);
                    uint32_t ep = *(volatile uint32_t *)(uintptr_t)(mod_ptr + 0x1Cu);
                    uint32_t sz = *(volatile uint32_t *)(uintptr_t)(mod_ptr + 0x20u);
                    uint32_t ep_w = kptr_readable(ep) ? *(volatile uint32_t *)(uintptr_t)ep : 0u;
                    fh1_record_call(0x45584543u /* EXEC */, mod_ptr, ib, sz, ep, ep_w);
                }
            }
            static int pedb_logged = 0;
            if (!pedb_logged && kptr_readable(0x82000000u) && *(volatile uint32_t *)0x82000000u == 0x4D5A9000u) {
                pedb_logged = 1;
                const volatile uint8_t *pe = (const volatile uint8_t *)0x82000000u;
                uint32_t lfa = (uint32_t)pe[0x3C] | ((uint32_t)pe[0x3D] << 8) | ((uint32_t)pe[0x3E] << 16) | ((uint32_t)pe[0x3F] << 24);
                if (lfa < 0x800u && kptr_readable(0x82000000u + ((lfa + 0x54u) & ~3u)) && pe[lfa] == 'P' && pe[lfa + 1] == 'E') {
                    uint32_t ts  = (uint32_t)pe[lfa + 8]    | ((uint32_t)pe[lfa + 9] << 8)    | ((uint32_t)pe[lfa + 10] << 16) | ((uint32_t)pe[lfa + 11] << 24);
                    uint32_t rva = (uint32_t)pe[lfa + 0x28] | ((uint32_t)pe[lfa + 0x29] << 8) | ((uint32_t)pe[lfa + 0x2A] << 16) | ((uint32_t)pe[lfa + 0x2B] << 24);
                    uint32_t sz_i = (uint32_t)pe[lfa + 0x50] | ((uint32_t)pe[lfa + 0x51] << 8) | ((uint32_t)pe[lfa + 0x52] << 16) | ((uint32_t)pe[lfa + 0x53] << 24);
                    uint32_t ep_va = 0x82000000u + rva;
                    uint32_t ep_w  = kptr_readable(ep_va) ? *(volatile uint32_t *)(uintptr_t)ep_va : 0u;
                    fh1_record_call(0x50454442u /* PEDB */, ts, ep_va, ep_w, sz_i, lfa);
                    if (cur_tid == 0x4D5309C9u) {
                        dump_words(0x43444D50u /* CDMP */, 0x82A74640u, 12u);
                        dump_words(0x44444D50u /* DDMP */, 0x83316580u, 6u);
                        dump_words(0x53314450u /* S1DP */, 0x831EDEC0u, 4u);
                        dump_words(0x53324450u /* S2DP */, 0x831ECEE0u, 4u);
                        dump_words(0x5647444Du /* VGDM */, 0x82481310u, 2u);
                        dump_words(0x4642444Du /* FBDM */, 0x82C0ADA8u, 2u);
                        dump_words(0x4352444Du /* CRDM */, 0x82A74EC0u, 3u);
                        if (kptr_readable(0x831EDEDCu) && kptr_readable(0x831EDEE8u)) {
                            volatile uint32_t *ps = (volatile uint32_t *)(uintptr_t)0x831EDEDCu;
                            uint32_t s0 = ps[0], s1 = ps[1], s2 = ps[2], s3 = ps[3];
                            if ((s0 & 0xFFFF0000u) == 0x3D600000u && (s1 & 0xFFFF0000u) == 0x616B0000u &&
                                s2 == 0x7D6903A6u && s3 == 0x4E800420u) {
                                uint32_t tgt = ((s0 & 0xFFFFu) << 16) | (s1 & 0xFFFFu);
                                if (kptr_readable(tgt)) dump_words(0x54444D50u /* TDMP */, tgt, 2u);
                                if (!kptr_readable(tgt) || tgt == 0u || tgt >= 0xFFFF0000u || tgt == VA_STUB_MISS) {
                                    uint32_t sfr = (uint32_t)(uintptr_t)Fh1SafeFailRead;
                                    ps[0] = 0x3D600000u | (sfr >> 16);
                                    ps[1] = 0x616B0000u | (sfr & 0xFFFFu);
                                    flush_icache_word(&ps[0]);
                                    flush_icache_word(&ps[1]);
                                    fh1_record_call(0x42414454u /* BADT */, 0x831EDEDCu, tgt, s0, s1, sfr);
                                }
                            }
                        }
                        patch_fh1_title_code();
                    }
                    flush_log_to_hdd();
                }

            }
            if (cur_tid == 0x4D5309C9u) patch_fh1_title_code();
            ticks++;
            int need_flush = 0;
            if ((ticks % 4u) == 0u && ticks <= 120u) {
                uint32_t secs = ticks >> 1;
                uint32_t tid = fn_XamGetCurrentTitleId ? fn_XamGetCurrentTitleId() : 0u;
                if (beats_logged < 5u || beat_idx >= LOG_CAP) {
                    uint32_t idx = g_fh1_log.count;
                    if (idx < LOG_CAP) {
                        beat_idx = idx;
                        beats_logged++;
                        fh1_record_call(0x42454154u /* BEAT */, secs, tid, g_xmedia_st, g_xmedia_mod, g_getproc_cnt);
                    }
                } else {
                    g_fh1_log.entries[beat_idx].ord = secs;
                    g_fh1_log.entries[beat_idx].lr  = tid;
                    g_fh1_log.entries[beat_idx].r3  = g_xmedia_st;
                    g_fh1_log.entries[beat_idx].r4  = g_xmedia_mod;
                    g_fh1_log.entries[beat_idx].r5  = g_getproc_cnt;
                }
                need_flush = 1;
            }
            if (g_fh1_log.count != last_cnt) {
                last_cnt = g_fh1_log.count;
                need_flush = 1;
            }
            if (need_flush) flush_log_to_hdd();
        }
    }

}


static volatile uint32_t g_fh1_tls_next = 0u;
static volatile uint32_t g_fh1_tls_vals[64] = {0};
uint32_t fh1_tls_alloc(void) {
    uint32_t idx = __sync_fetch_and_add(&g_fh1_tls_next, 1u);
    fh1_record_call(0x544C5341u, idx, (uint32_t)(uintptr_t)__builtin_return_address(0), 0u, 0u, 0u);
    return (idx < 64u) ? idx : 0xFFFFFFFFu;
}
uint32_t fh1_tls_set(uint32_t idx, uint32_t val) {
    if (idx < 64u) { g_fh1_tls_vals[idx] = val; return 1u; }
    return 0u;
}
uint32_t fh1_tls_get(uint32_t idx) {
    return (idx < 64u) ? g_fh1_tls_vals[idx] : 0u;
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
