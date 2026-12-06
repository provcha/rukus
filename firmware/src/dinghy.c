/*
 * AERO: a Frutiger Aero pocket synth for the M-VAVE FM-1, on the Dinghy platform.
 *
 * Sound: glassy 2-operator FM (bells, marimbas, water drops, airy pads), a soft
 * tone filter per voice, stereo chorus and a damped "lagoon" reverb on the bus.
 * Look: sky-blue gradient, glossy aqua capsules, green glass sliders, bubbles.
 * Extras: SPARKLE arpeggiator (ARP button), vibrato on the mod wheel (CC 1).
 *
 * Integers only (no float, no 64-bit division, no variable modulo). The voices and
 * effects live in the audio interrupt; the main loop talks to them through a ring
 * of events and a few volatile bytes. Every global here starts with fa_ / FA_ to
 * stay clear of the platform's names.
 */
#include "platform.c"
#include <stdint.h>

#define FA_NV    6                     /* voices: lower it if the sound crackles */
#define FA_NP    8                     /* presets */
#define FA_BLK   8                     /* control rate: every 8 frames */
#define FA_MAXN  256                   /* frames per audio call */

/* ---------- tables (computed offline) ---------- */
static const uint32_t FA_NOTE_INC[12] = {          /* notes 120..131; lower octaves shift */
    815363807u, 863847862u, 915214929u, 969636441u, 1027294024u, 1088380105u,
    1153098554u, 1221665363u, 1294309365u, 1371273005u, 1452813141u, 1539201906u };
static const uint32_t FA_RATE[16] = {              /* envelope one-pole per block, Q24, 1 ms .. 4 s */
    2783395, 1454770, 743876, 376155, 201677, 101143, 50648, 30407,
    19011, 12170, 7607, 4682, 3043, 1902, 1171, 761 };
static const uint16_t FA_RATIO[16] = {             /* modulator ratio, Q8 */
    128, 256, 384, 512, 640, 768, 896, 1024, 1280, 1536, 1792, 2048,
    362, 707, 804, 1329 };
static const char *const FA_RATIO_NAME[16] = {
    "0.5","1","1.5","2","2.5","3","3.5","4","5","6","7","8",
    "1.41","2.76","3.14","5.19" };
static const uint16_t FA_LPA[16] = {               /* tone filter, 1.2 kHz .. 18 kHz */
    5150, 6068, 7129, 8343, 9723, 11273, 12994, 14874,
    16893, 19014, 21185, 23339, 25398, 27282, 28916, 30246 };
static const uint16_t FA_ARP_MS[16] = {            /* 16th note at 60, 70 .. 210 BPM */
    250, 214, 188, 167, 150, 136, 125, 115, 107, 100, 94, 88, 83, 79, 75, 71 };
static const uint16_t FA_BDEC[4] = { 28000, 30800, 31900, 32400 };   /* blip decay per block */

/* ---------- presets ---------- */
typedef struct {
    const char *name;
    uint8_t rm;                  /* default modulator ratio index */
    uint8_t idx;                 /* FM depth, Q4 radians (16 = 1 rad) */
    uint8_t md;                  /* FM depth envelope decay, time index 0..15 */
    uint8_t det;                 /* second carrier detune, 0 = off */
    uint8_t a, d, r;             /* envelope time indices 0..15 */
    uint8_t sus;                 /* sustain 0..127 (0 = pluck) */
    int8_t  blip;                /* pitch bend at note start, -127..127 (negative = swoops up) */
    uint8_t bd;                  /* blip decay 0..3 (slow to fast = 3..0) */
    uint8_t vib;                 /* vibrato 0..127 */
    uint8_t lvl;                 /* level, 128 = 1.0 */
    uint8_t bri, spc, cho;       /* knob defaults */
} FaPreset;

static const FaPreset FA_PRESET[FA_NP] = {
 /* name      rm idx md det  a  d  r sus blip bd vib lvl bri spc cho */
 {"AQUA",      3, 14, 11, 10, 9, 12,12, 90,   0, 0, 14,37, 64, 70, 80},
 {"BUBBLE",    7, 40,  4,  0, 0,  6, 7,  0, -90, 1,  0,122, 64, 55, 40},
 {"SKY",       1, 10, 12, 14,11, 13,13,100,   0, 0, 40,40, 56, 90, 90},
 {"GLASS",     6, 34, 11,  0, 0, 13,13,  0,   0, 0,  8,39, 64, 80, 45},
 {"DROPLET",   1, 28,  3,  0, 0,  4, 9,  0, -127, 2,  0,120, 60,100, 30},
 {"VISTA",     3, 24, 10,  4, 3, 12,13, 60,   0, 0, 10,45, 70, 95, 70},
 {"LAGOON",   12, 30,  9,  3, 0, 11, 8, 30,   0, 0, 18,51, 58, 60, 85},
 {"BREEZE",    1, 18,  8,  6, 4, 10, 9,110,   0, 0, 60,35, 62, 70, 90},
};

/* ---------- editable parameters, saved per preset ---------- */
enum { FA_P_BRI, FA_P_SPC, FA_P_CHO, FA_P_REL, FA_P_RATIO, FA_NPAR };
typedef struct {
    uint32_t magic;
    uint8_t  preset, oct, arp_on, arp_rate;
    uint8_t  p[FA_NP][FA_NPAR];
} FaSettings;
#define FA_MAGIC 0x41455231u                       /* "AER1" */
static FaSettings fa_set;

static void fa_params_default(int i)
{
    fa_set.p[i][FA_P_BRI]   = FA_PRESET[i].bri;
    fa_set.p[i][FA_P_SPC]   = FA_PRESET[i].spc;
    fa_set.p[i][FA_P_CHO]   = FA_PRESET[i].cho;
    fa_set.p[i][FA_P_REL]   = 64;
    fa_set.p[i][FA_P_RATIO] = FA_PRESET[i].rm;
}
static void fa_settings_defaults(void)
{
    fa_set.magic = FA_MAGIC; fa_set.preset = 0; fa_set.oct = 2;
    fa_set.arp_on = 0; fa_set.arp_rate = 6;
    for (int i = 0; i < FA_NP; i++) fa_params_default(i);
}

/* ---------- shared with the audio interrupt ---------- */
typedef struct { uint8_t type, note, vel, src; } FaEv;     /* 1 on, 2 off, 3 all off */
static FaEv fa_q[32];
static volatile uint8_t fa_qh, fa_qt;
static volatile uint8_t fa_active;                          /* voices sounding (set by the ISR) */
static volatile uint8_t fa_cur;                             /* current preset */
static volatile uint8_t fa_cp[FA_NPAR];                     /* live knob values */
static volatile uint8_t fa_mw;                              /* mod wheel, 0..127 */

static void fa_push(uint8_t type, uint8_t note, uint8_t vel, uint8_t src)
{
    uint8_t h = fa_qh, n = (uint8_t)((h + 1) & 31);
    if (n == fa_qt) return;
    fa_q[h].type = type; fa_q[h].note = note; fa_q[h].vel = vel; fa_q[h].src = src;
    fa_qh = n;
}

/* ---------- DSP helpers ---------- */
static inline int32_t fa_clamp(int32_t v, int32_t lo, int32_t hi)
{ return v < lo ? lo : (v > hi ? hi : v); }

static inline int32_t fa_sin(uint32_t ph)           /* Q15 sine of a 32-bit phase */
{
    int32_t u = (int32_t)ph >> 16;
    int32_t au = u < 0 ? -u : u;
    int32_t y = (u * (32768 - au)) >> 13;
    if (y > 32767) y = 32767;
    if (y < -32767) y = -32767;
    int32_t ay = y < 0 ? -y : y;
    y += (7373 * (((y * ay) >> 15) - y)) >> 15;
    return y;
}

#define FA_PHI_K 1304                               /* Q4 radians -> phase units per Q15 sample */

typedef struct {
    uint32_t phM, phA, phB, incA, incB;
    int32_t  env, me, pe, ag, lp;                   /* amp env Q24, depth env Q24, blip Q15, amp Q23, tone */
    uint8_t  state, src, note, vel;                 /* state: 0 idle, 1 attack, 2 decay/sustain, 3 release */
    uint32_t age;
} FaVoice;
static FaVoice fa_v[FA_NV];
static uint32_t fa_clock, fa_lfo_ph, fa_cho_ph;

static uint32_t fa_note_inc(int note)
{
    note = fa_clamp(note, 12, 131);
    return FA_NOTE_INC[note % 12] >> (10 - note / 12);
}

static void fa_voice_on(uint8_t note, uint8_t vel, uint8_t src)
{
    int k = -1;
    for (int i = 0; i < FA_NV; i++) if (fa_v[i].state == 0) { k = i; break; }
    if (k < 0) {
        int32_t best = 0x7FFFFFFF;
        for (int i = 0; i < FA_NV; i++)
            if (fa_v[i].state == 3 && fa_v[i].env < best) { best = fa_v[i].env; k = i; }
        if (k < 0) {
            uint32_t oldest = 0xFFFFFFFFu;
            for (int i = 0; i < FA_NV; i++) if (fa_v[i].age < oldest) { oldest = fa_v[i].age; k = i; }
        }
    }
    const FaPreset *P = &FA_PRESET[fa_cur];
    FaVoice *v = &fa_v[k];
    uint32_t inc = fa_note_inc(note);
    uint32_t d = (inc >> 12) * P->det;
    v->incA = inc - d; v->incB = inc + d;
    v->phM = 0; v->phA = 0; v->phB = 0x10000000u;
    v->env = 0; v->me = 1 << 24; v->state = 1;
    v->pe = 32767; v->lp = 0; v->ag = 0;
    v->src = src; v->note = note; v->vel = vel; v->age = ++fa_clock;
}

static void fa_voice_off(uint8_t src)
{
    for (int i = 0; i < FA_NV; i++)
        if (fa_v[i].state && fa_v[i].state < 3 && fa_v[i].src == src) fa_v[i].state = 3;
}

static void fa_drain(void)
{
    while (fa_qt != fa_qh) {
        FaEv e = fa_q[fa_qt];
        fa_qt = (uint8_t)((fa_qt + 1) & 31);
        if (e.type == 1) fa_voice_on(e.note, e.vel, e.src);
        else if (e.type == 2) fa_voice_off(e.src);
        else for (int i = 0; i < FA_NV; i++) if (fa_v[i].state) fa_v[i].state = 3;
    }
}

/* ---------- effects: chorus + damped reverb ---------- */
#define FA_CHO_N 1024
#define FA_COMB_MAX 1536
#define FA_AP_MAX 400
static int16_t fa_cbuf[FA_CHO_N] __attribute__((section(".pool")));
static int16_t fa_comb[4][FA_COMB_MAX] __attribute__((section(".pool")));
static int16_t fa_ap[2][FA_AP_MAX] __attribute__((section(".pool")));
static const uint16_t FA_COMB_LEN[4] = { 1031, 1153, 1307, 1427 };
static const uint16_t FA_AP_LEN[2] = { 225, 337 };
static uint32_t fa_cw;
static uint16_t fa_ci[4], fa_ai[2];
static int32_t fa_clp[4];
static int32_t fa_mono[FA_MAXN];

#define FA_RV_FB   28000                            /* reverb feedback, Q15 (about 1.3 s) */
#define FA_RV_DAMP 11000                            /* damping filter, Q15 */

static inline int16_t fa_s16(int32_t v) { return (int16_t)fa_clamp(v, -32767, 32767); }

/* ---------- the audio interrupt ---------- */
static void fa_render(int32_t *out, uint32_t n)
{
    if (n > FA_MAXN) n = FA_MAXN;
    fa_drain();
    const FaPreset *P = &FA_PRESET[fa_cur];
    int32_t kBri = fa_cp[FA_P_BRI], kSpc = fa_cp[FA_P_SPC], kCho = fa_cp[FA_P_CHO];
    int32_t kRel = fa_cp[FA_P_REL];
    uint32_t rm = FA_RATIO[fa_cp[FA_P_RATIO] & 15];

    int rsh = fa_clamp((kRel - 64) >> 4, -4, 3);
    uint32_t rA = FA_RATE[P->a], rD = FA_RATE[fa_clamp(P->d + rsh, 0, 15)];
    uint32_t rR = FA_RATE[fa_clamp(P->r + rsh, 0, 15)], rM = FA_RATE[fa_clamp(P->md + (rsh >> 1), 0, 15)];
    int32_t sus = (int32_t)P->sus << 24 >> 7;
    int32_t idxe = (P->idx * kBri) >> 6;
    int32_t lpa = FA_LPA[kBri >> 3];
    int32_t blipv = P->blip * 16;
    int32_t vibd = (P->vib + fa_mw) * 2;
    uint32_t bdec = FA_BDEC[P->bd & 3];
    int det = P->det != 0;

    for (uint32_t i = 0; i < n; i++) fa_mono[i] = 0;

    int act = 0;
    for (int vi = 0; vi < FA_NV; vi++) {
        FaVoice *v = &fa_v[vi];
        if (!v->state) continue;
        act++;
        int32_t velg = 9000 + v->vel * 110;
        for (uint32_t b = 0; b < n; b += FA_BLK) {
            /* ---- control rate ---- */
            if (v->state == 1) {
                v->env += (int32_t)(((int64_t)((3 << 23) - v->env) * rA) >> 24);
                if (v->env >= (1 << 24)) { v->env = 1 << 24; v->state = 2; }
            } else if (v->state == 2) {
                int32_t tgt = sus ? sus : -(1 << 20);
                v->env += (int32_t)(((int64_t)(tgt - v->env) * rD) >> 24);
                if (v->env <= 0) { v->env = 0; v->state = 0; break; }
            } else {
                v->env += (int32_t)(((int64_t)(-(1 << 20) - v->env) * rR) >> 24);
                if (v->env <= 0) { v->env = 0; v->state = 0; break; }
            }
            v->me += (int32_t)(((int64_t)(-(1 << 20) - v->me) * rM) >> 24);
            if (v->me < 0) v->me = 0;
            v->pe = (int32_t)(((int64_t)v->pe * bdec) >> 15);

            int32_t g = ((fa_sin(fa_lfo_ph) * vibd) >> 15) + ((v->pe * blipv) >> 15);
            uint32_t iA = v->incA + (uint32_t)((int32_t)(v->incA >> 13) * g);
            uint32_t iB = v->incB + (uint32_t)((int32_t)(v->incB >> 13) * g);
            uint32_t iM = (uint32_t)(((uint64_t)iA * rm) >> 8);
            int32_t me15 = v->me >> 9;                              /* 0..32768 */
            int32_t kfac = 4096 + ((me15 * 3) >> 2);
            uint32_t k = (uint32_t)((((idxe * kfac) >> 15) * FA_PHI_K) * 2);
            int32_t e15 = v->env >> 9;
            if (e15 > 32767) e15 = 32767;
            int32_t tgt23 = ((((e15 * velg) >> 15) * P->lvl) >> 7) << 8;
            int32_t step = (tgt23 - v->ag) >> 3;

            /* ---- audio rate ---- */
            for (int j = 0; j < FA_BLK; j++) {
                v->phM += iM; v->phA += iA; v->phB += iB;
                uint32_t mo = (uint32_t)fa_sin(v->phM) * k;
                int32_t s = fa_sin(v->phA + mo);
                if (det) s = (s + fa_sin(v->phB + mo)) >> 1;
                v->lp += ((s - v->lp) * lpa) >> 15;
                v->ag += step;
                fa_mono[b + j] += (v->lp * (v->ag >> 8)) >> 15;
            }
        }
    }
    fa_active = (uint8_t)act;
    fa_lfo_ph += (uint32_t)4051488 * (n / FA_BLK);

    /* ---- chorus + reverb, per frame ---- */
    int32_t cg = kCho;                                              /* chorus mix, /256 */
    int32_t sg = kSpc;                                              /* reverb mix, /128 */
    for (uint32_t i = 0; i < n; i++) {
        int32_t x = fa_clamp(fa_mono[i], -32767, 32767);
        fa_cbuf[fa_cw & (FA_CHO_N - 1)] = (int16_t)x;
        fa_cho_ph += 43826;
        int32_t lf = (fa_sin(fa_cho_ph) * kCho) >> 8;               /* +-16k = +-64 samples, Q8 */
        int32_t dl = (440 << 8) + lf, dr = (440 << 8) - lf;
        int32_t il = dl >> 8, fl = dl & 255, ir = dr >> 8, fr = dr & 255;
        int32_t l0 = fa_cbuf[(fa_cw - il) & (FA_CHO_N - 1)], l1 = fa_cbuf[(fa_cw - il - 1) & (FA_CHO_N - 1)];
        int32_t r0 = fa_cbuf[(fa_cw - ir) & (FA_CHO_N - 1)], r1 = fa_cbuf[(fa_cw - ir - 1) & (FA_CHO_N - 1)];
        fa_cw++;
        int32_t tl = (l0 * (256 - fl) + l1 * fl) >> 8;
        int32_t tr = (r0 * (256 - fr) + r1 * fr) >> 8;
        int32_t yl = x + ((tl * cg) >> 8), yr = x + ((tr * cg) >> 8);

        /* reverb: four damped combs, then an allpass per side */
        int32_t rin = (yl + yr) >> 3;
        int32_t cs[4];
        for (int c = 0; c < 4; c++) {
            int32_t y = fa_comb[c][fa_ci[c]];
            fa_clp[c] += ((y - fa_clp[c]) * FA_RV_DAMP + 16384) >> 15;
            fa_comb[c][fa_ci[c]] = fa_s16(rin + ((fa_clp[c] * FA_RV_FB + 16384) >> 15));
            if (++fa_ci[c] >= FA_COMB_LEN[c]) fa_ci[c] = 0;
            cs[c] = y;
        }
        int32_t wl = (cs[0] + cs[1] + cs[2] + cs[3]) >> 1;
        int32_t wr = (cs[0] - cs[1] + cs[2] - cs[3]) >> 1;
        for (int a = 0; a < 2; a++) {
            int32_t in = a ? wr : wl;
            int32_t d = fa_ap[a][fa_ai[a]];
            int32_t w = fa_clamp(in + (d >> 1), -32767, 32767);
            fa_ap[a][fa_ai[a]] = (int16_t)w;
            if (++fa_ai[a] >= FA_AP_LEN[a]) fa_ai[a] = 0;
            int32_t o = d - (w >> 1);
            if (a) wr = o; else wl = o;
        }
        yl += (wl * sg) >> 7;
        yr += (wr * sg) >> 7;

        /* soft limiter: 1.5x - 0.5x^3 */
        yl = fa_clamp(yl, -32767, 32767); yr = fa_clamp(yr, -32767, 32767);
        int32_t l2 = (yl * yl) >> 15, r2 = (yr * yr) >> 15;
        out[2 * i]     += yl + (yl >> 1) - (((l2 * yl) >> 15) >> 1);
        out[2 * i + 1] += yr + (yr >> 1) - (((r2 * yr) >> 15) >> 1);
    }
}
static void app_audio(int32_t *out, uint32_t n) { fa_render(out, n); }

/* ---------- screen: sky, glossy capsules, glass sliders, bubbles ---------- */
#define FA_WHITE  RGB(255, 255, 255)
#define FA_SHADOW RGB(0, 70, 120)
#define FA_AQUA   RGB(0, 150, 200)
#define FA_AQUA_L RGB(70, 205, 235)
#define FA_TRACK  RGB(10, 80, 140)
#define FA_GREEN  RGB(70, 205, 60)
#define FA_GREEN_L RGB(150, 250, 110)
#define FA_RING   RGB(235, 250, 255)
enum { FA_D_HEAD = 1, FA_D_BAR1 = 2, FA_D_BAR2 = 4, FA_D_FOOT = 8, FA_D_ALL = 15 };
static uint8_t fa_dirty = FA_D_ALL;
static const char *const FA_PAR_NAME[4] = { "BRIGHT", "SPACE", "CHORUS", "RELEASE" };

static void fa_put_num(char *d, int v)
{
    char t[6]; int n = 0;
    if (v < 0) { *d++ = '-'; v = -v; }
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 5);
    while (n) *d++ = t[--n];
    *d = 0;
}
static uint16_t fa_sky(int y)
{
    int t = (y * 17) >> 4; if (t > 255) t = 255;
    return RGB(30 + ((110 * t) >> 8), 140 + ((85 * t) >> 8), 225 + ((10 * t) >> 8));
}
static void fa_bg(int y0, int h)
{
    cv_begin(240, h, C_BLACK);
    for (int y = 0; y < h; y += 4) cv_rect(0, y, 240, 4, fa_sky(y0 + y));
}
static void fa_bubble(int cx, int cy, int r)
{
    for (int dy = -r; dy <= r; dy++) {
        int w = 0;
        while ((w + 1) * (w + 1) <= r * r - dy * dy) w++;
        if (dy == -r || dy == r) cv_rect(cx - w, cy + dy, 2 * w + 1, 1, FA_RING);
        else { cv_rect(cx - w, cy + dy, 2, 1, FA_RING); cv_rect(cx + w - 1, cy + dy, 2, 1, FA_RING); }
    }
    cv_rect(cx - r / 2, cy - r / 2, 2, 2, FA_WHITE);
}
#define fa_text(x, y, f, s, c) do { cv_text((x) + 1, (y) + 1, f, s, FA_SHADOW); cv_text((x), (y), f, s, c); } while (0)
static void fa_slider(int y, int slot)
{
    char b[8];
    int val = fa_set.p[fa_set.preset][slot];
    fa_text(10, y, &FONT_S, FA_PAR_NAME[slot], FA_WHITE);
    fa_put_num(b, val);
    fa_text(196, y, &FONT_S, b, FA_WHITE);
    int fw = (val * 220) / 127;
    cv_rect(9, y + 17, 222, 14, FA_RING);                       /* glass rim */
    cv_rect(10, y + 18, 220, 12, FA_TRACK);
    if (fw > 0) {
        cv_rect(10, y + 18, fw, 6, FA_GREEN_L);
        cv_rect(10, y + 24, fw, 6, FA_GREEN);
        if (fw > 8) cv_rect(13, y + 19, fw - 6, 2, FA_WHITE);  /* gloss */
    }
}
static void fa_draw(void)
{
    char b[24]; int x;
    if (fa_dirty & FA_D_HEAD) {
        fa_bg(0, 56);
        cv_rect(6, 8, 228, 42, FA_RING);
        cv_rect(7, 9, 226, 40, FA_AQUA);
        cv_rect(7, 9, 226, 18, FA_AQUA_L);                      /* gloss on the upper half */
        cv_rect(12, 11, 216, 2, FA_WHITE);
        fa_put_num(b, fa_set.preset + 1);
        fa_text(16, 18, &FONT_L, b, FA_WHITE);
        fa_text(52, 18, &FONT_L, FA_PRESET[fa_set.preset].name, FA_WHITE);
        fa_bubble(214, 26, 9); fa_bubble(196, 38, 4);
        cv_blit(0, 0);
    }
    if (fa_dirty & FA_D_BAR1) {
        fa_bg(56, 64);
        fa_slider(2, FA_P_BRI); fa_slider(32, FA_P_SPC);
        cv_blit(0, 56);
    }
    if (fa_dirty & FA_D_BAR2) {
        fa_bg(120, 64);
        fa_slider(2, FA_P_CHO); fa_slider(32, FA_P_REL);
        cv_blit(0, 120);
    }
    if (fa_dirty & FA_D_FOOT) {
        fa_bg(184, 56);
        x = cv_text(10, 8, &FONT_S, "RATIO ", FA_WHITE);
        fa_text(x, 8, &FONT_S, FA_RATIO_NAME[fa_set.p[fa_set.preset][FA_P_RATIO] & 15], FA_GREEN_L);
        x = cv_text(120, 8, &FONT_S, "OCT ", FA_WHITE);
        fa_put_num(b, (int)fa_set.oct - 2);
        fa_text(x, 8, &FONT_S, b, FA_GREEN_L);
        x = cv_text(10, 32, &FONT_S, "SPARKLE ", FA_WHITE);
        if (fa_set.arp_on) {
            fa_put_num(b, 60 + 10 * fa_set.arp_rate);
            fa_text(x, 32, &FONT_S, b, FA_GREEN_L);
        } else fa_text(x, 32, &FONT_S, "OFF", FA_RING);
        fa_bubble(214, 34, 8); fa_bubble(228, 20, 4);
        cv_blit(0, 184);
    }
    fa_dirty = 0;
}

/* ---------- control ---------- */
static void fa_apply(void)
{
    for (int i = 0; i < FA_NPAR; i++) fa_cp[i] = fa_set.p[fa_set.preset][i];
    fa_cur = fa_set.preset;
}

#define FA_ARP_SRC 200

static void app_main(void)
{
    if (settings_load(&fa_set, sizeof fa_set) != 0 || fa_set.magic != FA_MAGIC ||
        fa_set.preset >= FA_NP || fa_set.oct > 4 || fa_set.arp_rate > 15)
        fa_settings_defaults();
    fa_apply();

    uint32_t held = 0, last_ui = 0, last_change = 0;
    uint32_t arp_next = 0, arp_off = 0;
    uint8_t keynote[27];
    uint8_t arp_snd = 0, arp_last = 0, arp_pos = 0;
    int need_save = 0;

    for (;;) {
        platform_poll();
        uint32_t now = fm1_ms;

        /* keys */
        uint32_t down = fm1_input_note_edges(), keys = fm1_in.notes;
        for (int k = 0; k < 27; k++) {
            uint32_t bit = 1u << k;
            if (down & bit) {
                int n = 53 + k + ((int)fa_set.oct - 2) * 12;
                keynote[k] = (uint8_t)fa_clamp(n, 0, 127);
                if (!fa_set.arp_on) fa_push(1, keynote[k], 100, (uint8_t)k);
                held |= bit;
            }
            if ((held & bit) && !(keys & bit)) {
                if (!fa_set.arp_on) fa_push(2, keynote[k], 0, (uint8_t)k);
                held &= ~bit;
            }
        }

        /* sparkle arpeggiator: held keys up, then an octave higher */
        if (fa_set.arp_on && held) {
            uint32_t iv = FA_ARP_MS[fa_set.arp_rate];
            if ((int32_t)(now - arp_next) >= 0) {
                if (arp_snd) fa_push(2, arp_last, 0, FA_ARP_SRC);
                uint8_t list[27]; int cnt = 0;
                for (int k = 0; k < 27; k++) if (held & (1u << k)) list[cnt++] = keynote[k];
                if (arp_pos >= 2 * cnt) arp_pos = 0;
                int n = (arp_pos < cnt) ? list[arp_pos] : list[arp_pos - cnt] + 12;
                arp_pos++;
                arp_last = (uint8_t)fa_clamp(n, 0, 127);
                fa_push(1, arp_last, 100, FA_ARP_SRC);
                arp_snd = 1; arp_next = now + iv; arp_off = now + ((iv * 3) >> 2);
            } else if (arp_snd && (int32_t)(now - arp_off) >= 0) {
                fa_push(2, arp_last, 0, FA_ARP_SRC); arp_snd = 0;
            }
        } else if (arp_snd) {
            fa_push(2, arp_last, 0, FA_ARP_SRC); arp_snd = 0; arp_pos = 0;
            arp_next = now;
        } else if (!held) {
            arp_pos = 0; arp_next = now;
        }

        /* MIDI */
        uint8_t st, d1, d2;
        while (midi_get(&st, &d1, &d2)) {
            uint8_t t = st & 0xF0;
            if (t == 0x90 && d2) fa_push(1, d1, d2, (uint8_t)(64 + (d1 & 127)));
            else if (t == 0x80 || t == 0x90) fa_push(2, d1, 0, (uint8_t)(64 + (d1 & 127)));
            else if (t == 0xB0) {
                int slot = -1;
                if (d1 == 123 || d1 == 120) fa_push(3, 0, 0, 0);
                else if (d1 == 1) fa_mw = d2;
                else if (d1 == 74) slot = FA_P_BRI;
                else if (d1 == 91) slot = FA_P_SPC;
                else if (d1 == 93) slot = FA_P_CHO;
                if (slot >= 0) {
                    fa_set.p[fa_set.preset][slot] = d2; fa_cp[slot] = d2;
                    fa_dirty |= (slot < FA_P_CHO) ? FA_D_BAR1 : FA_D_BAR2;
                }
            }
        }

        /* buttons */
        uint32_t rel, pr = fm1_input_edges(&rel);
        if (pr & (1u << BTN_OCT_DOWN)) { if (fa_set.oct > 0) fa_set.oct--; fa_dirty |= FA_D_FOOT; need_save = 1; last_change = now; }
        if (pr & (1u << BTN_OCT_UP))   { if (fa_set.oct < 4) fa_set.oct++; fa_dirty |= FA_D_FOOT; need_save = 1; last_change = now; }
        if (pr & (1u << BTN_ARP)) {
            fa_set.arp_on ^= 1;
            if (!fa_set.arp_on) { fa_push(3, 0, 0, 0); held = 0; }
            fa_dirty |= FA_D_FOOT; need_save = 1; last_change = now;
        }
        if (pr & (1u << BTN_HOME)) { fa_params_default(fa_set.preset); fa_apply(); fa_dirty = FA_D_ALL; need_save = 1; last_change = now; }
        if (pr & (1u << BTN_SAVE)) { need_save = 1; last_change = now - 2000; }
        fm1_led_key(BTN_ARP, fa_set.arp_on);

        /* encoders */
        int d = fm1_enc_take(ENC_PRESETS);
        if (d) {
            fa_set.preset = (uint8_t)((fa_set.preset + FA_NP + (d > 0 ? 1 : FA_NP - 1)) % FA_NP);
            fa_apply(); fa_dirty = FA_D_ALL; need_save = 1; last_change = now;
        }
        static const uint8_t enc[4] = { ENC_KNOB1, ENC_KNOB2, ENC_KNOB3, ENC_KNOB4 };
        for (int i = 0; i < 4; i++) {
            d = fm1_enc_take(enc[i]);
            if (d) {
                fa_set.p[fa_set.preset][i] = (uint8_t)fa_clamp(fa_set.p[fa_set.preset][i] + d * 2, 0, 127);
                fa_cp[i] = fa_set.p[fa_set.preset][i];
                fa_dirty |= (i < 2) ? FA_D_BAR1 : FA_D_BAR2; need_save = 1; last_change = now;
            }
        }
        d = fm1_enc_take(ENC_ALGORITHM);
        if (d) {
            fa_set.p[fa_set.preset][FA_P_RATIO] = (uint8_t)fa_clamp(fa_set.p[fa_set.preset][FA_P_RATIO] + (d > 0 ? 1 : -1), 0, 15);
            fa_cp[FA_P_RATIO] = fa_set.p[fa_set.preset][FA_P_RATIO];
            fa_dirty |= FA_D_FOOT; need_save = 1; last_change = now;
        }
        d = fm1_enc_take(ENC_SELECT);
        if (d) {
            fa_set.arp_rate = (uint8_t)fa_clamp((int)fa_set.arp_rate + (d > 0 ? 1 : -1), 0, 15);
            fa_dirty |= FA_D_FOOT; need_save = 1; last_change = now;
        }

        if (fa_dirty && now - last_ui >= 30) { fa_draw(); last_ui = now; }

        if (need_save && now - last_change >= 2000 && fa_active == 0 && !held) {
            settings_save(&fa_set, sizeof fa_set);
            need_save = 0;
        }
    }
}
