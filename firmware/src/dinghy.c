/*
 * RUKUS: aggressive pocket FM for the M-VAVE FM-1, on the Dinghy platform.
 * "Teenage electronics" look: black screen, orange bars, big blocky names.
 *
 * 4 voices. Each voice: 3-sine FM (carrier + feedback modulator + inharmonic
 * modulator) + sub + noise -> drive / fold / clip / crush -> resonant SVF -> amp.
 * Integers only (no float, no 64-bit division). All voice state is touched only
 * in the audio interrupt; the main loop talks to it through a small ring of events.
 */
#include "platform.c"
#include <stdint.h>

#define NV      4
#define NP      8
#define BLK     8                      /* control rate: every 8 frames */

/* ---------- tables (computed offline, see RULES.md: no runtime float) ---------- */
/* phase increment for MIDI notes 120..131; lower octaves are shifts of it */
static const uint32_t NOTE_INC[12] = {
    815363807u, 863847862u, 915214929u, 969636441u, 1027294024u, 1088380105u,
    1153098554u, 1221665363u, 1294309365u, 1371273005u, 1452813141u, 1539201906u };
/* envelope one-pole rate per BLK frames, Q24; times 1 ms .. 4 s */
static const uint32_t RATE[16] = {
    2783395, 1454770, 743876, 376155, 201677, 101143, 50648, 30407,
    19011, 12170, 7607, 4682, 3043, 1902, 1171, 761 };
/* modulator ratios, Q8 */
static const uint16_t RATIO[16] = {
    128, 256, 384, 512, 640, 768, 896, 1024, 1280, 1536, 1792, 2048,
    362, 707, 804, 1329 };
static const char *const RATIO_NAME[16] = {
    "0.5","1","1.5","2","2.5","3","3.5","4","5","6","7","8",
    "1.41","2.76","3.14","5.19" };

/* ---------- presets ---------- */
enum { FX_FOLD = 0, FX_CLIP = 1, FX_CRUSH = 2 };
typedef struct {
    const char *name;
    uint16_t rc;                 /* carrier ratio, Q8 */
    uint8_t  rm1, rm2;           /* modulator ratio index (rm1 is the live RATIO knob) */
    uint8_t  idx1, idx2;         /* FM depth in Q4 radians (16 = 1 rad) */
    uint8_t  fb;                 /* feedback depth, Q4 radians */
    uint8_t  a, d, r;            /* envelope time indices 0..15 */
    uint8_t  sus;                /* sustain, 0..127 */
    uint8_t  md;                 /* modulation envelope decay time index */
    uint8_t  cut, res;           /* 0..127 */
    uint8_t  cenv;               /* cutoff env amount 0..127 */
    uint8_t  drv;                /* drive 0..127 */
    uint8_t  fx;                 /* FX_* */
    uint8_t  sub, noise;         /* 0..127 */
    uint8_t  detune;             /* voice spread, 0..127 (about 0.025 % of pitch per step) */
    uint8_t  punch;              /* pitch drop amount 0..127 */
} Preset;

static const Preset PRESET[NP] = {
 /* name   rc   rm1 rm2 i1  i2 fb  a  d  r  sus md cut res cenv drv fx        sub nz det pun */
 {"BRUTE", 256,  3,  7, 70, 20, 60, 0, 9, 5, 100, 8, 70, 30, 40, 70, FX_FOLD,  90,  0,  6, 20},
 {"WASP",  256,  1, 12, 40, 30,120, 1, 8, 6,  90, 9, 60, 80, 70, 60, FX_CLIP,  30,  0, 10,  0},
 {"RIOT",  256,  2, 13, 90, 60, 50, 2, 9, 7, 110,10,127, 20,  0, 90, FX_CLIP,  20, 10, 40,  0},
 {"NAIL",  256,  7, 14,110, 40, 30, 0, 6, 4,   0, 5,127, 10,  0, 50, FX_FOLD,   0,  0,  5,  0},
 {"SCREAM",256,  6,  5,100, 80, 90, 3,10, 7, 127,11, 90, 60, 30,100, FX_FOLD,  10,  0, 20,  0},
 {"STATIC",256, 13, 15, 60,100, 20, 6,11, 9, 120,12, 80, 40, 20, 80, FX_CRUSH,  0, 60, 30,  0},
 {"KRUSH", 256,  0,  1, 60, 10, 80, 0, 7, 3,   0, 5,127,  0,  0, 60, FX_CRUSH,127, 20,  0, 90},
 {"ACID",  256,  1,  3, 30, 15, 70, 0, 9, 5,   0, 8, 20,110,127, 40, FX_CLIP,  60,  0,  4,  0},
};

/* ---------- editable parameters, saved per preset ---------- */
enum { P_FM, P_CUT, P_DRV, P_DEC, P_RATIO, P_FB, NPAR };
typedef struct {
    uint32_t magic;
    uint8_t  preset, oct, fxo, pad;          /* fxo: 0 = preset's own, 1..3 = forced FX_x + 1 */
    uint8_t  p[NP][NPAR];
} Settings;
#define MAGIC 0x52554B32u                    /* "RUK2" */
static Settings RK;

static void params_default(int i)
{
    RK.p[i][P_FM]    = 64;
    RK.p[i][P_CUT]   = PRESET[i].cut;
    RK.p[i][P_DRV]   = PRESET[i].drv;
    RK.p[i][P_DEC]   = 64;
    RK.p[i][P_RATIO] = PRESET[i].rm1;
    RK.p[i][P_FB]    = 64;
}
static void settings_defaults(void)
{
    RK.magic = MAGIC; RK.preset = 0; RK.oct = 2; RK.fxo = 0; RK.pad = 0;
    for (int i = 0; i < NP; i++) params_default(i);
}

/* ---------- shared with the audio interrupt ---------- */
typedef struct { uint8_t type, note, vel, src; } Ev;     /* type 1 = on, 2 = off, 3 = all off */
static Ev ev_q[32];
static volatile uint8_t ev_head, ev_tail;
static volatile uint8_t v_active;                         /* voices sounding (written by ISR) */
static volatile uint8_t cur_preset;
static volatile uint8_t cur_p[NPAR];                      /* live knob values of the current preset */
static volatile uint8_t cur_fx;

static void ev_push(uint8_t type, uint8_t note, uint8_t vel, uint8_t src)
{
    uint8_t h = ev_head, n = (uint8_t)((h + 1) & 31);
    if (n == ev_tail) return;                             /* full: drop */
    ev_q[h].type = type; ev_q[h].note = note; ev_q[h].vel = vel; ev_q[h].src = src;
    ev_head = n;
}

/* ---------- DSP helpers ---------- */
/* sine of a 32-bit phase, Q15, parabola + one refinement (about -60 dB error) */
static inline int32_t sin_q15(uint32_t ph)
{
    int32_t u = (int32_t)ph >> 16;                        /* -32768..32767 = -pi..pi */
    int32_t au = u < 0 ? -u : u;
    int32_t y = (u * (32768 - au)) >> 13;                 /* 4u(1-|u|) */
    if (y > 32767) y = 32767;
    if (y < -32767) y = -32767;
    int32_t ay = y < 0 ? -y : y;
    y += (7373 * (((y * ay) >> 15) - y)) >> 15;           /* refine, P = 0.225 */
    return y;
}
static inline int32_t clampi(int32_t v, int32_t lo, int32_t hi)
{ return v < lo ? lo : (v > hi ? hi : v); }

static inline int32_t fold_q15(int32_t v)                 /* triangle wavefolder */
{
    int32_t m = (v + 32768) & 131071;
    if (m > 65535) m = 131071 - m;
    return m - 32768;
}

#define PHI_K  1304            /* Q4 radians -> phase units per Q15 sample: 2^32/(2pi)/32768/16 */

typedef struct {
    uint32_t phC, phM1, phM2, phS;
    uint32_t incC, incM1, incM2, incS;
    int32_t  env, me, pe;                  /* amp env Q24, mod env Q24, pitch drop Q15 */
    int32_t  lp, bp, fb1;
    int32_t  hold;                         /* crush sample-and-hold */
    uint8_t  state;                        /* 0 idle, 1 attack, 2 decay/sus, 3 release */
    uint8_t  src, note, vel;
    uint32_t age;
} Voice;
static Voice VOX[NV];
static uint32_t v_clock, rk_noise = 0x1234567u;

static uint32_t note_inc(int note)
{
    note = clampi(note, 12, 131);
    return NOTE_INC[note % 12] >> (10 - note / 12);
}

static void voice_on(uint8_t note, uint8_t vel, uint8_t src)
{
    int k = -1;
    for (int i = 0; i < NV; i++) if (VOX[i].state == 0) { k = i; break; }
    if (k < 0) {                                          /* steal: quietest releasing, else oldest */
        int32_t best = 0x7FFFFFFF;
        for (int i = 0; i < NV; i++)
            if (VOX[i].state == 3 && VOX[i].env < best) { best = VOX[i].env; k = i; }
        if (k < 0) {
            uint32_t oldest = 0xFFFFFFFFu;
            for (int i = 0; i < NV; i++) if (VOX[i].age < oldest) { oldest = VOX[i].age; k = i; }
        }
    }
    const Preset *P = &PRESET[cur_preset];
    Voice *v = &VOX[k];
    uint32_t inc = note_inc(note);
    int32_t det = (int32_t)(P->detune * ((k & 1) ? 1 : -1));       /* spread voices a little */
    inc += (uint32_t)((int32_t)(inc >> 12) * det);
    v->incC  = (uint32_t)(((uint64_t)inc * P->rc) >> 8);
    v->incS  = v->incC >> 1;
    v->phC = 0; v->phS = 0;
    v->phM1 = 0; v->phM2 = 0x40000000u;
    v->env = 0; v->me = 1 << 24; v->state = 1;
    v->pe = (P->punch * 32767) >> 7;
    v->fb1 = 0; v->lp = 0; v->bp = 0; v->hold = 0;
    v->src = src; v->note = note; v->vel = vel; v->age = ++v_clock;
}

static void voice_off(uint8_t src)
{
    for (int i = 0; i < NV; i++)
        if (VOX[i].state && VOX[i].state < 3 && VOX[i].src == src) VOX[i].state = 3;
}

static void drain_events(void)
{
    while (ev_tail != ev_head) {
        Ev e = ev_q[ev_tail];
        ev_tail = (uint8_t)((ev_tail + 1) & 31);
        if (e.type == 1) voice_on(e.note, e.vel, e.src);
        else if (e.type == 2) voice_off(e.src);
        else for (int i = 0; i < NV; i++) if (VOX[i].state) VOX[i].state = 3;
    }
}

/* ---------- the audio interrupt ---------- */
static void app_audio(int32_t *out, uint32_t n)
{
    drain_events();
    const Preset *P = &PRESET[cur_preset];
    int32_t kFM  = cur_p[P_FM], kCut = cur_p[P_CUT], kDrv = cur_p[P_DRV];
    int32_t kDec = cur_p[P_DEC], kFb = cur_p[P_FB];
    uint32_t rm1 = RATIO[cur_p[P_RATIO] & 15], rm2 = RATIO[P->rm2 & 15];
    int fx = cur_fx;

    /* block-constant settings */
    int dsh = clampi((kDec - 64) >> 3, -4, 4);
    int ti_d = clampi(P->d + dsh, 0, 15), ti_m = clampi(P->md + dsh, 0, 15);
    uint32_t rA = RATE[P->a], rD = RATE[ti_d], rR = RATE[P->r], rM = RATE[ti_m];
    int32_t sus = (int32_t)P->sus << 24 >> 7;                     /* Q24 */
    int32_t gain = 256 + kDrv * 24;                               /* drive gain, Q8 */
    int32_t q  = 30000 - clampi(P->res, 0, 120) * 215;
    int32_t idx1b = (P->idx1 * kFM) >> 6, idx2b = (P->idx2 * kFM) >> 6;
    int32_t fbk = ((P->fb * kFb) >> 6) * PHI_K;
    int32_t subl = P->sub << 8, noil = P->noise << 7;
    int crush_mask = (1 << (kDrv >> 5)) - 1;                      /* hold 1, 2, 4 or 8 frames */
    int bypass = (kCut >= 127);

    int act = 0;
    for (int i = 0; i < NV; i++) {
        Voice *v = &VOX[i];
        if (!v->state) continue;
        act++;
        int32_t velg = 12000 + (v->vel * 60);                     /* per-voice level, Q15 */
        for (uint32_t b = 0; b < n; b += BLK) {
            /* ---- control rate ---- */
            int32_t diff;
            if (v->state == 1) {
                diff = (3 << 23) - v->env;
                v->env += (int32_t)(((int64_t)diff * rA) >> 24);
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
            v->pe = (v->pe * 30000) >> 15;

            int32_t me15 = v->me >> 9;                            /* 0..32768 */
            uint32_t incC = v->incC + (v->incC >> 11) * (uint32_t)((v->pe * 7) >> 7);
            uint32_t incM1 = (uint32_t)(((uint64_t)incC * rm1) >> 8);
            uint32_t incM2 = (uint32_t)(((uint64_t)incC * rm2) >> 8);
            uint32_t incS = incC >> 1;
            /* FM depth follows the mod envelope: bright attack, darker tail */
            int32_t k1 = ((idx1b * (8192 + (me15 >> 1))) >> 15) * PHI_K * 2;
            int32_t k2 = ((idx2b * (8192 + (me15 >> 1))) >> 15) * PHI_K * 2;
            int32_t c = clampi((kCut << 8) + ((me15 * P->cenv) >> 6), 0, 32767);
            int32_t f = clampi(150 + ((c * c) >> 15), 150, 30000);
            int32_t ag = (v->env >> 9);                           /* amp, Q15 */
            if (ag > 32767) ag = 32767;
            ag = (ag * velg) >> 15;

            /* ---- audio rate ---- */
            for (int j = 0; j < BLK; j++) {
                v->phC += incC; v->phM1 += incM1; v->phM2 += incM2; v->phS += incS;
                int32_t m1 = sin_q15(v->phM1 + (uint32_t)v->fb1 * (uint32_t)fbk);
                v->fb1 = m1;
                int32_t m2 = sin_q15(v->phM2);
                int32_t s = sin_q15(v->phC + (uint32_t)m1 * (uint32_t)k1 + (uint32_t)m2 * (uint32_t)k2);
                s += (sin_q15(v->phS) * subl) >> 15;
                rk_noise ^= rk_noise << 13; rk_noise ^= rk_noise >> 17; rk_noise ^= rk_noise << 5;
                s += (((int32_t)(rk_noise >> 16) - 32768) * noil) >> 15;

                int32_t d = (s * gain) >> 8;                      /* drive */
                if (fx == FX_FOLD)       d = fold_q15(d);
                else if (fx == FX_CLIP)  d = clampi(d, -24000, 24000);
                else {                                            /* crush: hold + 6-bit */
                    if ((j & crush_mask) == 0) v->hold = d & ~0x3FF;
                    d = clampi(v->hold, -32000, 32000);
                }
                int32_t y;
                if (bypass) y = d;
                else {
                    v->lp = clampi(v->lp + ((f * v->bp) >> 15), -40000, 40000);
                    int32_t hp = clampi(d - v->lp - ((q * v->bp) >> 15), -65535, 65535);
                    v->bp = clampi(v->bp + ((f * hp) >> 15), -65535, 65535);
                    y = v->lp;
                }
                out[2 * (b + j)]     += (y * ag) >> 16;
                out[2 * (b + j) + 1] += (y * ag) >> 16;
            }
        }
    }
    v_active = (uint8_t)act;
}

/* ---------- screen ---------- */
#define ORANGE RGB(255, 90, 0)
#define GREY   RGB(60, 60, 64)
#define CYAN   RGB(0, 220, 200)
enum { D_HEAD = 1, D_BAR1 = 2, D_BAR2 = 4, D_FOOT = 8, D_ALL = 15 };
static uint8_t dirty = D_ALL;
static const char *const PAR_NAME[4] = { "FM", "CUT", "DRIVE", "DECAY" };
static const char *const FX_NAME[3] = { "FOLD", "CLIP", "CRUSH" };

static void put_num(char *d, int v)
{
    char t[6]; int n = 0;
    if (v < 0) { *d++ = '-'; v = -v; }
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 5);
    while (n) *d++ = t[--n];
    *d = 0;
}
static void draw_bar(int y, int slot)
{
    char b[16];
    int val = RK.p[RK.preset][slot];
    cv_text(8, y, &FONT_S, PAR_NAME[slot], C_WHITE);
    put_num(b, val);
    cv_text(200, y, &FONT_S, b, ORANGE);
    cv_rect(8, y + 20, 224, 6, GREY);
    cv_rect(8, y + 20, (val * 224) / 127, 6, ORANGE);
}
static void ui_draw(void)
{
    char b[24];
    if (dirty & D_HEAD) {
        cv_begin(240, 56, C_BLACK);
        cv_rect(0, 0, 240, 3, ORANGE);
        put_num(b, RK.preset + 1);
        cv_text(8, 14, &FONT_L, b, ORANGE);
        cv_text(56, 14, &FONT_L, PRESET[RK.preset].name, C_WHITE);
        cv_blit(0, 0);
    }
    if (dirty & D_BAR1) {
        cv_begin(240, 64, C_BLACK);
        draw_bar(2, P_FM);  draw_bar(34, P_CUT);
        cv_blit(0, 64);
    }
    if (dirty & D_BAR2) {
        cv_begin(240, 64, C_BLACK);
        draw_bar(2, P_DRV); draw_bar(34, P_DEC);
        cv_blit(0, 128);
    }
    if (dirty & D_FOOT) {
        cv_begin(240, 48, C_BLACK);
        int x = cv_text(8, 4, &FONT_S, "RATIO ", C_WHITE);
        cv_text(x, 4, &FONT_S, RATIO_NAME[RK.p[RK.preset][P_RATIO] & 15], CYAN);
        x = cv_text(120, 4, &FONT_S, "FB ", C_WHITE);
        put_num(b, RK.p[RK.preset][P_FB]);
        cv_text(x, 4, &FONT_S, b, CYAN);
        x = cv_text(8, 26, &FONT_S, "OCT ", C_WHITE);
        put_num(b, (int)RK.oct - 2);
        x = cv_text(x, 26, &FONT_S, b, CYAN);
        x = cv_text(120, 26, &FONT_S, "FX ", C_WHITE);
        cv_text(x, 26, &FONT_S, FX_NAME[cur_fx], ORANGE);
        cv_blit(0, 192);
    }
    dirty = 0;
}

/* ---------- control ---------- */
static void apply_preset(void)
{
    for (int i = 0; i < NPAR; i++) cur_p[i] = RK.p[RK.preset][i];
    cur_fx = RK.fxo ? (uint8_t)(RK.fxo - 1) : PRESET[RK.preset].fx;
    cur_preset = RK.preset;
}

static void app_main(void)
{
    if (settings_load(&RK, sizeof RK) != 0 || RK.magic != MAGIC || RK.preset >= NP || RK.oct > 4)
        settings_defaults();
    apply_preset();

    uint32_t held = 0, last_ui = 0, last_change = 0;
    uint8_t keynote[27];
    int need_save = 0;

    for (;;) {
        platform_poll();

        /* keys */
        uint32_t down = fm1_input_note_edges(), keys = fm1_in.notes;
        for (int k = 0; k < 27; k++) {
            uint32_t bit = 1u << k;
            if (down & bit) {
                int n = 53 + k + ((int)RK.oct - 2) * 12;
                keynote[k] = (uint8_t)clampi(n, 0, 127);
                ev_push(1, keynote[k], 100, (uint8_t)k);
                held |= bit;
            }
            if ((held & bit) && !(keys & bit)) {
                ev_push(2, keynote[k], 0, (uint8_t)k);
                held &= ~bit;
            }
        }

        /* MIDI */
        uint8_t st, d1, d2;
        while (midi_get(&st, &d1, &d2)) {
            uint8_t t = st & 0xF0;
            if (t == 0x90 && d2) ev_push(1, d1, d2, (uint8_t)(64 + (d1 & 127)));
            else if (t == 0x80 || t == 0x90) ev_push(2, d1, 0, (uint8_t)(64 + (d1 & 127)));
            else if (t == 0xB0) {
                if (d1 == 123 || d1 == 120) ev_push(3, 0, 0, 0);
                else if (d1 == 1)  { RK.p[RK.preset][P_FM]  = d2; cur_p[P_FM]  = d2; dirty |= D_BAR1; }
                else if (d1 == 74) { RK.p[RK.preset][P_CUT] = d2; cur_p[P_CUT] = d2; dirty |= D_BAR1; }
            }
        }

        /* buttons */
        uint32_t rel, pr = fm1_input_edges(&rel);
        if (pr & (1u << BTN_OCT_DOWN)) { if (RK.oct > 0) RK.oct--; dirty |= D_FOOT; need_save = 1; last_change = fm1_ms; }
        if (pr & (1u << BTN_OCT_UP))   { if (RK.oct < 4) RK.oct++; dirty |= D_FOOT; need_save = 1; last_change = fm1_ms; }
        if (pr & (1u << BTN_FX)) {                   /* preset's own -> FOLD -> CLIP -> CRUSH */
            RK.fxo = (uint8_t)((RK.fxo + 1) & 3); apply_preset();
            dirty |= D_FOOT; need_save = 1; last_change = fm1_ms;
        }
        if (pr & (1u << BTN_HOME)) {                 /* factory reset of this preset */
            params_default(RK.preset); apply_preset();
            dirty = D_ALL; need_save = 1; last_change = fm1_ms;
        }
        if (pr & (1u << BTN_SAVE)) { need_save = 1; last_change = fm1_ms - 2000; }
        fm1_led_key(BTN_FX, RK.fxo != 0);

        /* encoders */
        int d = fm1_enc_take(ENC_PRESETS);
        if (d) {
            RK.preset = (uint8_t)((RK.preset + NP + (d > 0 ? 1 : NP - 1)) % NP);
            apply_preset(); dirty = D_ALL; need_save = 1; last_change = fm1_ms;
        }
        static const uint8_t enc[4] = { ENC_KNOB1, ENC_KNOB2, ENC_KNOB3, ENC_KNOB4 };
        for (int i = 0; i < 4; i++) {
            d = fm1_enc_take(enc[i]);
            if (d) {
                RK.p[RK.preset][i] = (uint8_t)clampi(RK.p[RK.preset][i] + d * 2, 0, 127);
                cur_p[i] = RK.p[RK.preset][i];
                dirty |= (i < 2) ? D_BAR1 : D_BAR2; need_save = 1; last_change = fm1_ms;
            }
        }
        d = fm1_enc_take(ENC_ALGORITHM);             /* modulator ratio */
        if (d) {
            RK.p[RK.preset][P_RATIO] = (uint8_t)clampi(RK.p[RK.preset][P_RATIO] + (d > 0 ? 1 : -1), 0, 15);
            cur_p[P_RATIO] = RK.p[RK.preset][P_RATIO];
            dirty |= D_FOOT; need_save = 1; last_change = fm1_ms;
        }
        d = fm1_enc_take(ENC_SELECT);                /* feedback */
        if (d) {
            RK.p[RK.preset][P_FB] = (uint8_t)clampi(RK.p[RK.preset][P_FB] + d * 2, 0, 127);
            cur_p[P_FB] = RK.p[RK.preset][P_FB];
            dirty |= D_FOOT; need_save = 1; last_change = fm1_ms;
        }

        /* screen: at most every 30 ms */
        if (dirty && fm1_ms - last_ui >= 30) { ui_draw(); last_ui = fm1_ms; }

        /* save 2 s after the last change, only when silent */
        if (need_save && fm1_ms - last_change >= 2000 && v_active == 0 && !held) {
            settings_save(&RK, sizeof RK);
            need_save = 0;
        }
    }
}
