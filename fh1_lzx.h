static const uint8_t eb[51]={0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13,14,14,15,15,16,16,17,17,17,17,17,17,17,17,17,17,17,17,17,17,17};
static const uint32_t pb[51]={0,1,2,3,4,6,8,12,16,24,32,48,64,96,128,192,256,384,512,768,1024,1536,2048,3072,4096,6144,8192,12288,16384,24576,32768,49152,65536,98304,131072,196608,262144,393216,524288,655360,786432,917504,1048576,1179648,1310720,1441792,1572864,1703936,1835008,1966080,2097152};

typedef struct {
    uint8_t *win; uint32_t wsz, wpos, R0, R1, R2, btype, blen, brem;
    uint16_t mel; int hread;
    uint16_t pt[(1<<6)+40]; uint8_t pl[84];
    uint16_t mt[(1<<12)+1312]; uint8_t ml[720];
    uint16_t lt[(1<<12)+500]; uint8_t ll[314];
    uint16_t at[(1<<7)+16]; uint8_t al[72];
} fh1_fh1_lzx_t;

typedef struct { const uint8_t *p, *e; uint32_t bb; int bl; } bs_t;

static void ens(bs_t *b, int n) {
    while (b->bl < n) {
        uint16_t w = (b->p + 1 < b->e) ? ((uint16_t)b->p[0] | ((uint16_t)b->p[1] << 8)) : ((b->p < b->e) ? b->p[0] : 0);
        b->p += (b->p + 1 < b->e) ? 2 : (b->p < b->e ? 1 : 0);
        b->bb |= (uint32_t)w << (16 - b->bl); b->bl += 16;
    }
}
static uint32_t rbits(bs_t *b, int n) { ens(b, n); uint32_t v = b->bb >> (32 - n); b->bb <<= n; b->bl -= n; return v; }

static int mktbl(uint32_t ns, uint32_t nb, const uint8_t *l, uint16_t *t) {
    uint32_t leaf, bn = 1, fill, pos = 0, tm = 1u << nb, bm = tm >> 1, nx = bm;
    while (bn <= nb) {
        for (uint16_t s = 0; s < ns; s++) if (l[s] == bn) {
            leaf = pos; if ((pos += bm) > tm) return 1;
            fill = bm; while (fill--) t[leaf++] = s;
        }
        bm >>= 1; bn++;
    }
    if (pos != tm) {
        for (uint16_t s = pos; s < tm; s++) t[s] = 0;
        pos <<= 16; tm <<= 16; bm = 1u << 15;
        while (bn <= 16) {
            for (uint16_t s = 0; s < ns; s++) if (l[s] == bn) {
                leaf = pos >> 16;
                for (fill = 0; fill < bn - nb; fill++) {
                    if (!t[leaf]) { t[nx<<1] = t[(nx<<1)+1] = 0; t[leaf] = nx++; }
                    leaf = (t[leaf] << 1) + ((pos >> (15 - fill)) & 1);
                }
                t[leaf] = s; if ((pos += bm) > tm) return 1;
            }
            bm >>= 1; bn++;
        }
    }
    return pos != tm;
}

static uint16_t rsym(bs_t *b, const uint16_t *t, const uint8_t *l, uint32_t tb, uint32_t ms) {
    ens(b, 16); uint16_t i = t[b->bb >> (32 - tb)];
    if (i >= ms) {
        uint32_t j = 1u << (32 - tb);
        do { j >>= 1; i = (i << 1) | ((b->bb & j) ? 1 : 0); if (!j) return 0; } while ((i = t[i]) >= ms);
    }
    b->bb <<= l[i]; b->bl -= l[i]; return i;
}

static int rlens(fh1_fh1_lzx_t *st, bs_t *b, uint8_t *ls, uint32_t a, uint32_t z) {
    for (uint32_t x = 0; x < 20; x++) st->pl[x] = (uint8_t)rbits(b, 4);
    if (mktbl(20, 6, st->pl, st->pt)) return 1;
    for (uint32_t x = a; x < z; ) {
        uint16_t s = rsym(b, st->pt, st->pl, 6, 20);
        if (s == 17) { uint32_t y = rbits(b, 4) + 4; while (y--) ls[x++] = 0; }
        else if (s == 18) { uint32_t y = rbits(b, 5) + 20; while (y--) ls[x++] = 0; }
        else if (s == 19) {
            uint32_t y = rbits(b, 1) + 4; s = rsym(b, st->pt, st->pl, 6, 20);
            int c = (int)ls[x] - (int)s; if (c < 0) c += 17; while (y--) ls[x++] = (uint8_t)c;
        } else { int c = (int)ls[x] - (int)s; if (c < 0) c += 17; ls[x++] = (uint8_t)c; }
    }
    return 0;
}

static void fh1_fh1_lzx_init(fh1_fh1_lzx_t *st, uint8_t *w, uint32_t wsz) {
    memset(st, 0, sizeof(*st)); st->win = w; st->wsz = wsz;
    uint32_t ps = (wsz >= 0x200000u) ? 50 : (wsz >= 0x100000u) ? 42 : (wsz >= 0x80000u) ? 38 : (wsz >= 0x40000u) ? 36 : (wsz >= 0x20000u) ? 34 : 32;
    st->mel = 256 + (ps << 3); st->R0 = st->R1 = st->R2 = 1;
}

static int fh1_fh1_lzx_dec(fh1_fh1_lzx_t *st, const uint8_t *in, uint32_t ilen, uint8_t *out, uint32_t olen) {
    bs_t b = { in, in + ilen, 0, 0 };
    if (!st->hread) { if (rbits(&b, 1)) { rbits(&b, 16); rbits(&b, 16); } st->hread = 1; }
    uint32_t togo = olen, wp = st->wpos;
    while (togo > 0) {
        if (st->brem == 0) {
            if (st->btype == 3 && (st->blen & 1) && b.p < b.e) b.p++;
            st->btype = rbits(&b, 3);
            st->brem = st->blen = (rbits(&b, 16) << 8) | rbits(&b, 8);
            if (st->btype == 2) {
                for (int i = 0; i < 8; i++) st->al[i] = (uint8_t)rbits(&b, 3);
                if (mktbl(8, 7, st->al, st->at)) return -1;
            }
            if (st->btype == 1 || st->btype == 2) {
                if (rlens(st, &b, st->ml, 0, 256) || rlens(st, &b, st->ml, 256, st->mel) || mktbl(656, 12, st->ml, st->mt)) return -2;
                if (rlens(st, &b, st->ll, 0, 249) || mktbl(250, 12, st->ll, st->lt)) return -3;
            } else if (st->btype == 3) {
                ens(&b, 16); if (b.bl > 16) b.p -= 2; b.bb = 0; b.bl = 0;
                if (b.p + 12 > b.e) return -4;
                st->R0 = b.p[0]|(b.p[1]<<8)|(b.p[2]<<16)|(b.p[3]<<24); b.p += 4;
                st->R1 = b.p[0]|(b.p[1]<<8)|(b.p[2]<<16)|(b.p[3]<<24); b.p += 4;
                st->R2 = b.p[0]|(b.p[1]<<8)|(b.p[2]<<16)|(b.p[3]<<24); b.p += 4;
            } else return -5;
        }
        uint32_t run = st->brem > togo ? togo : st->brem; togo -= run; st->brem -= run;
        if (st->btype == 3) { memcpy(&st->win[wp], b.p, run); b.p += run; wp += run; }
        else while (run > 0) {
            uint16_t me = rsym(&b, st->mt, st->ml, 12, 656);
            if (me < 256) { st->win[wp++] = (uint8_t)me; run--; }
            else {
                me -= 256; uint32_t mlen = me & 7;
                if (mlen == 7) mlen += rsym(&b, st->lt, st->ll, 12, 250);
                mlen += 2; uint32_t moff = me >> 3;
                if (moff > 2) {
                    uint8_t ex = eb[moff]; uint32_t vb = 0, ab = 0;
                    if (st->btype == 2 && ex >= 3) { vb = rbits(&b, ex - 3) << 3; ab = rsym(&b, st->at, st->al, 7, 8); }
                    else if (ex > 0) vb = rbits(&b, ex);
                    moff = pb[moff] - 2 + vb + ab; st->R2 = st->R1; st->R1 = st->R0; st->R0 = moff;
                } else if (moff == 0) moff = st->R0;
                else if (moff == 1) { moff = st->R1; st->R1 = st->R0; st->R0 = moff; }
                else { moff = st->R2; st->R2 = st->R0; st->R0 = moff; }
                uint32_t dst = wp, src = (wp >= moff) ? (wp - moff) : (st->wsz + wp - moff);
                run -= mlen;
                while (mlen--) { st->win[dst++] = st->win[src++]; if (src == st->wsz) src = 0; }
                wp = dst;
            }
        }
    }
    uint32_t s = (wp == 0 ? st->wsz : wp) - olen;
    memcpy(out, &st->win[s], olen);
    if (wp == st->wsz) wp = 0;
    st->wpos = wp; return 0;
}

static uint32_t rd32(const uint8_t *p) { return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }
static uint16_t rd16(const uint8_t *p) { return ((uint16_t)p[0]<<8)|p[1]; }

int main(void) {
