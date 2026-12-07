/*
 * HOMEROOM: a slice-of-life school-day synth for the M-VAVE FM-1 (Dinghy platform).
 * Inspired by the look and feel of 4-koma school comedies; every sprite, sound and
 * tune here is original (no characters, no music from any show).
 *
 *  SOUND   6-voice FM (school bell, electric piano, nap pad, brass stab, kitty, funk
 *          bass, glockenspiel, marimba lead) + chorus + damped reverb + mini drum kit.
 *  4-KOMA  16-step sequencer in four panels: ki (setup), sho (development), ten
 *          (twist) and ketsu (punchline). The TWIST knob mutates panel three and
 *          fires a BOING at the end of the loop. The clock runs in the audio
 *          interrupt, so timing never depends on the screen.
 *  LOOK    chalkboard UI, chibi mascots that blink, bounce and open their mouths to
 *          the sound, a cat, falling sakura, a clock, a nap mode after 25 s idle.
 *
 *  PLAY page  PRESETS preset | KNOB1-4 BRIGHT SPACE CHORUS RELEASE | ALGORITHM ratio
 *  SEQ  page  PRESETS slot   | KNOB1-4 TWIST SWING DRUMS BEAT      | ALGORITHM cursor
 *  Both       SELECT tempo | SEQ page | PLAY run | REC step-record (keys write notes)
 *             EDIT rest | SEL pattern slot | LFO drums on/off | GLO school bell
 *             FX boing | HOME reset | SAVE | OCT-/OCT+ transpose
 *
 * Integers only (no float, no 64-bit division, no variable modulo). Everything that
 * makes sound lives in the audio interrupt; the main loop only edits shared bytes.
 */
#include "platform.c"
#include <stdint.h>

#define AZ_NV    6                     /* voices: lower it if the sound crackles */
#define AZ_NP    8                     /* presets */
#define AZ_BLK   8                     /* control rate: every 8 frames */
#define AZ_CHUNK 32                    /* sequencer / event resolution: 32 frames = 0.7 ms */
#define AZ_MAXN  256

/* ---------- tables (computed offline) ---------- */
static const uint32_t AZ_NOTE_INC[12] = {
    815363807u, 863847862u, 915214929u, 969636441u, 1027294024u, 1088380105u,
    1153098554u, 1221665363u, 1294309365u, 1371273005u, 1452813141u, 1539201906u };
static const uint32_t AZ_RATE[16] = {              /* one-pole per block, Q24: 1 ms .. 4 s */
    2783395, 1454770, 743876, 376155, 201677, 101143, 50648, 30407,
    19011, 12170, 7607, 4682, 3043, 1902, 1171, 761 };
static const uint16_t AZ_RATIO[16] = {
    128, 256, 384, 512, 640, 768, 896, 1024, 1280, 1536, 1792, 2048, 362, 707, 804, 1329 };
static const char *const AZ_RATIO_NAME[16] = {
    "0.5","1","1.5","2","2.5","3","3.5","4","5","6","7","8","1.41","2.76","3.14","5.19" };
static const uint16_t AZ_LPA[16] = {
    5150, 6068, 7129, 8343, 9723, 11273, 12994, 14874,
    16893, 19014, 21185, 23339, 25398, 27282, 28916, 30246 };
static const uint16_t AZ_STEP[140] = {             /* frames per 16th at 60..199 BPM */
    11025,10844,10669,10500,10336,10177,10023,9873,9728,9587,
    9450,9317,9188,9062,8939,8820,8704,8591,8481,8373,
    8269,8167,8067,7970,7875,7782,7692,7603,7517,7433,
    7350,7269,7190,7113,7037,6963,6891,6820,6750,6682,
    6615,6550,6485,6422,6361,6300,6241,6182,6125,6069,
    6014,5959,5906,5854,5803,5752,5703,5654,5606,5559,
    5512,5467,5422,5378,5335,5292,5250,5209,5168,5128,
    5088,5050,5011,4974,4937,4900,4864,4828,4793,4759,
    4725,4691,4658,4626,4594,4562,4531,4500,4470,4440,
    4410,4381,4352,4324,4295,4268,4240,4213,4187,4160,
    4134,4109,4083,4058,4034,4009,3985,3961,3938,3914,
    3891,3868,3846,3824,3802,3780,3759,3737,3716,3696,
    3675,3655,3635,3615,3595,3576,3556,3537,3519,3500,
    3482,3463,3445,3427,3410,3392,3375,3358,3341,3324,
};

/* drum beats: kick, snare, hat, tick; bit 15 = step 1 ... bit 0 = step 16 */
typedef struct { const char *name; uint16_t k, s, h, t; } AzBeat;
static const AzBeat AZ_BEAT[8] = {
    {"SCHOOL", 0x8080, 0x0808, 0xAAAA, 0x0000},
    {"RECESS", 0x8A20, 0x0808, 0xEEEE, 0x0202},
    {"LUNCH",  0x8004, 0x0808, 0xB6B6, 0x0000},
    {"SPORTS", 0x8888, 0x0808, 0xAAAA, 0x0000},
    {"NAP",    0x8000, 0x0008, 0x2222, 0x0000},
    {"CLUB",   0x9094, 0x0808, 0xFFFF, 0x0000},
    {"FESTA",  0xA0A0, 0x4848, 0xAAAA, 0x1111},
    {"OFF",    0x0000, 0x0000, 0x0000, 0x0000},
};

/* ---------- presets ---------- */
typedef struct {
    const char *name, *tag;      /* FONT_L name (capitals); speech-bubble line */
    uint8_t rm, idx, md, det;    /* mod ratio idx, FM depth (Q4 rad), depth decay idx, 2nd carrier detune */
    uint8_t a, d, r, sus;        /* envelope time idx 0..15; sustain 0..127 */
    int8_t  blip; uint8_t bd;    /* pitch blip at note start (negative swoops up); its decay time idx */
    uint8_t vib, lvl;            /* vibrato 0..127; level (128 = 1.0) */
    uint8_t bri, spc, cho;       /* knob defaults */
} AzPreset;

static const AzPreset AZ_PRESET[AZ_NP] = {
 /* name      tag            rm idx md det  a  d  r sus blip bd vib lvl bri spc cho */
 {"CHIME",   "kin-kon!",      6, 30, 11,  0, 0,13,13,  0,   0, 0,  6,19, 64, 95, 30},
 {"LUNCH",   "yum yum!",      1, 22,  6,  4, 0,12, 8,  0,   0, 0, 10,29, 60, 45, 70},
 {"NAP",     "zzz...",        3, 10, 13, 12,11,13,13,100,   0, 0, 30,20, 56, 90, 90},
 {"SPORT",   "ganbare!",      1, 45,  7,  5, 3,10, 6, 70,   0, 0, 14,28, 66, 35, 40},
 {"KITTY",   "nyaa~",         3, 36,  9,  0, 2, 9, 7, 50, -110, 9, 40,20, 64, 60, 50},
 {"CLUB",    "groovy!",       3, 40,  5,  0, 0, 8, 5,  0,   0, 0,  0,56, 55, 20, 15},
 {"CAKE",    "so sweet!",     7, 18, 12,  5, 0,14,12,  0,   0, 0, 20,25, 64, 85, 60},
 {"SUMMER",  "natsu da!",     3, 30,  8,  6, 1,11, 7, 85,   0, 0, 35,35, 62, 55, 55},
};

/* ---------- editable parameters, saved ---------- */
enum { AZ_P_BRI, AZ_P_SPC, AZ_P_CHO, AZ_P_REL, AZ_P_RATIO, AZ_NPAR };
typedef struct {
    uint32_t magic;
    uint8_t  preset, oct, page, slot;
    uint8_t  bpm;                                   /* 0..139 = 60..199 BPM */
    uint8_t  swing, twist, drumvol, beat, drums, pad0, pad1;
    uint8_t  p[AZ_NP][AZ_NPAR];
    uint8_t  pat[4][16];                            /* 0 = rest; bits 0..6 note, bit 7 accent */
} AzSettings;
#define AZ_MAGIC 0x485A4D31u                        /* "HZM1" */
static AzSettings az_set;
static volatile uint8_t az_pat[4][16];            /* live patterns, read by the audio interrupt */

static const uint8_t AZ_PAT0[4][16] = {
    { 60,64,67,64, 69,67,64,62, 60,64,67,72, 71,67,64,60 },
    { 48,0,48,55, 53,0,53,57, 55,0,55,59, 60,0,55,48 },
    { 72,67,64,67, 71,67,62,67, 69,65,62,65, 67,64,60,0 },
    { 60,0,0,67, 0,64,0,0, 69,0,67,0, 64,0,62,60 },
};

static void az_params_default(int i)
{
    az_set.p[i][AZ_P_BRI] = AZ_PRESET[i].bri; az_set.p[i][AZ_P_SPC] = AZ_PRESET[i].spc;
    az_set.p[i][AZ_P_CHO] = AZ_PRESET[i].cho; az_set.p[i][AZ_P_REL] = 64;
    az_set.p[i][AZ_P_RATIO] = AZ_PRESET[i].rm;
}
static void az_pattern_default(int s)
{
    for (int i = 0; i < 16; i++) az_pat[s][i] = AZ_PAT0[s][i];
}
static void az_pat_to_set(void)
{
    for (int s = 0; s < 4; s++) for (int i = 0; i < 16; i++) az_set.pat[s][i] = az_pat[s][i];
}
static void az_set_to_pat(void)
{
    for (int s = 0; s < 4; s++) for (int i = 0; i < 16; i++) az_pat[s][i] = az_set.pat[s][i];
}
static void az_defaults(void)
{
    az_set.magic = AZ_MAGIC; az_set.preset = 0; az_set.oct = 2; az_set.page = 0; az_set.slot = 0;
    az_set.bpm = 60; az_set.swing = 20; az_set.twist = 40; az_set.drumvol = 80;
    az_set.beat = 0; az_set.drums = 1; az_set.pad0 = 0; az_set.pad1 = 0;
    for (int i = 0; i < AZ_NP; i++) az_params_default(i);
    for (int s = 0; s < 4; s++) az_pattern_default(s);
}

/* ---------- shared with the audio interrupt ---------- */
typedef struct { uint8_t type, note, vel, src; } AzEv;   /* 1 on, 2 off, 3 all off, 4 play, 5 stop, 6 bell, 7 boing */
static AzEv az_q[32];
static volatile uint8_t az_qh, az_qt;
static volatile uint8_t az_active, az_cur, az_mw;
static volatile uint8_t az_cp[AZ_NPAR];
static volatile uint8_t az_seq_on, az_bpm, az_swing, az_twist, az_drumvol, az_beat, az_drums, az_slot, az_oct;
static volatile uint8_t az_step, az_step_n, az_twist_n, az_boing_n, az_bell_n;   /* ISR -> screen */
static volatile uint16_t az_lvl;                                                 /* peak of the last call */
static volatile uint32_t az_cpu;                                                 /* worst call, per cent of the budget */

static void az_push(uint8_t type, uint8_t note, uint8_t vel, uint8_t src)
{
    uint8_t h = az_qh, n = (uint8_t)((h + 1) & 31);
    if (n == az_qt) return;
    az_q[h].type = type; az_q[h].note = note; az_q[h].vel = vel; az_q[h].src = src;
    az_qh = n;
}

/* ---------- DSP helpers ---------- */
static uint32_t az_rng = 0x2545F491u;
static uint32_t az_mrng = 0x9E3779B9u;
static inline uint32_t az_mrnd(void) { az_mrng ^= az_mrng << 13; az_mrng ^= az_mrng >> 17; az_mrng ^= az_mrng << 5; return az_mrng; }
static inline uint32_t az_rnd(void) { az_rng ^= az_rng << 13; az_rng ^= az_rng >> 17; az_rng ^= az_rng << 5; return az_rng; }
static inline int32_t az_clamp(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline int32_t az_sin(uint32_t ph)
{
    int32_t u = (int32_t)ph >> 16, au = u < 0 ? -u : u;
    int32_t y = (u * (32768 - au)) >> 13;
    if (y > 32767) y = 32767;
    if (y < -32767) y = -32767;
    int32_t ay = y < 0 ? -y : y;
    y += (7373 * (((y * ay) >> 15) - y)) >> 15;
    return y;
}
#define AZ_PHI_K 1304

typedef struct {
    uint32_t phM, phA, phB, incA, incB;
    int32_t  env, me, pe, ag, lp;
    uint8_t  state, src, note, vel, ps;
    uint32_t age;
} AzVoice;
static AzVoice az_v[AZ_NV];
static uint32_t az_clock, az_lfo_ph, az_cho_ph;

static uint32_t az_note_inc(int note)
{
    note = az_clamp(note, 12, 131);
    return AZ_NOTE_INC[note % 12] >> (10 - note / 12);
}

static void az_voice_on(uint8_t note, uint8_t vel, uint8_t src, uint8_t ps)
{
    int k = -1;
    for (int i = 0; i < AZ_NV; i++) if (az_v[i].state == 0) { k = i; break; }
    if (k < 0) {
        int32_t best = 0x7FFFFFFF;
        for (int i = 0; i < AZ_NV; i++)
            if (az_v[i].state == 3 && az_v[i].env < best) { best = az_v[i].env; k = i; }
        if (k < 0) {
            uint32_t oldest = 0xFFFFFFFFu;
            for (int i = 0; i < AZ_NV; i++) if (az_v[i].age < oldest) { oldest = az_v[i].age; k = i; }
        }
    }
    const AzPreset *P = &AZ_PRESET[ps];
    AzVoice *v = &az_v[k];
    uint32_t inc = az_note_inc(note);
    uint32_t d = (inc >> 12) * P->det;
    v->incA = inc - d; v->incB = inc + d;
    v->phM = 0; v->phA = 0; v->phB = 0x10000000u;
    v->env = 0; v->me = 1 << 24; v->pe = 1 << 24; v->state = 1;
    v->lp = 0; v->ag = 0;
    v->src = src; v->note = note; v->vel = vel; v->ps = ps; v->age = ++az_clock;
}
static void az_voice_off(uint8_t src)
{
    for (int i = 0; i < AZ_NV; i++)
        if (az_v[i].state && az_v[i].state < 3 && az_v[i].src == src) az_v[i].state = 3;
}

/* ---------- drums, boing, bell, sequencer (all in the audio interrupt) ---------- */
typedef struct { int32_t env, pe; uint32_t ph; uint8_t on; } AzDrum;
static AzDrum az_kick, az_snare, az_hat, az_tick;
static int32_t az_nprev;
static struct { int32_t env; uint32_t ph, lph; uint8_t on; } az_boing;

static int32_t az_next, az_left, az_gate, az_prevnote;
static int32_t az_bell_i = 4, az_bell_left;
static const uint8_t AZ_BELL_NOTES[4] = { 68, 66, 64, 59 };   /* the public-domain chime phrase */
#define AZ_SEQ_SRC  210
#define AZ_BELL_SRC 220

static void az_fire(void)
{
    uint8_t st = (uint8_t)az_next;
    az_step = st; az_step_n++;
    int32_t dur = AZ_STEP[az_bpm < 140 ? az_bpm : 139];
    uint8_t v = az_pat[az_slot & 3][st];
    int note = v & 0x7F, tw = az_twist, rest = 0;
    if (note) {
        note += ((int)az_oct - 2) * 12;
        if (st >= 8 && st < 12 && tw && (int)(az_rnd() & 127) < tw) {      /* ten: the twist */
            az_twist_n++;
            switch (az_rnd() & 3) {
                case 0: note += 12; break;
                case 1: note += 7; break;
                case 2: rest = 1; break;
                default: note = (int)az_prevnote; break;
            }
        }
        if (!rest) {
            az_voice_off(AZ_SEQ_SRC);
            note = az_clamp(note, 0, 127);
            az_voice_on((uint8_t)note, (v & 0x80) ? 120 : 90, AZ_SEQ_SRC, az_cur);
            az_prevnote = note; az_gate = (dur * 3) >> 2;
        }
    }
    if (st == 15 && tw && (int)(az_rnd() & 255) < tw) {                     /* ketsu: the punchline */
        az_boing.env = 1 << 24; az_boing.ph = 0; az_boing.lph = 0; az_boing.on = 1; az_boing_n++;
    }
    if (az_drums) {
        const AzBeat *b = &AZ_BEAT[az_beat & 7];
        int bit = 15 - st;
        if ((b->k >> bit) & 1) { az_kick.env = 1 << 24; az_kick.pe = 1 << 24; az_kick.on = 1; }
        if ((b->s >> bit) & 1) { az_snare.env = 1 << 24; az_snare.on = 1; }
        if ((b->h >> bit) & 1) { az_hat.env = 1 << 24; az_hat.on = 1; }
        if ((b->t >> bit) & 1) { az_tick.env = 1 << 24; az_tick.on = 1; az_tick.ph = 0; }
    }
    int32_t delta = (dur * az_swing) >> 9;
    az_left += (st & 1) ? dur - delta : dur + delta;
    az_next = (st + 1) & 15;
}

static void az_drain(void)
{
    while (az_qt != az_qh) {
        AzEv e = az_q[az_qt];
        az_qt = (uint8_t)((az_qt + 1) & 31);
        if (e.type == 1) az_voice_on(e.note, e.vel, e.src, az_cur);
        else if (e.type == 2) az_voice_off(e.src);
        else if (e.type == 3) { for (int i = 0; i < AZ_NV; i++) if (az_v[i].state) az_v[i].state = 3; }
        else if (e.type == 4) { az_next = 0; az_left = 0; az_seq_on = 1; }
        else if (e.type == 5) { az_seq_on = 0; az_voice_off(AZ_SEQ_SRC); }
        else if (e.type == 6) { az_bell_i = 0; az_bell_left = 0; az_bell_n++; }
        else if (e.type == 7) { az_boing.env = 1 << 24; az_boing.ph = 0; az_boing.lph = 0; az_boing.on = 1; az_boing_n++; }
    }
}

/* ---------- effects: chorus + damped reverb ---------- */
#define AZ_CHO_N 1024
#define AZ_COMB_MAX 1536
#define AZ_AP_MAX 400
static int16_t az_cbuf[AZ_CHO_N] __attribute__((section(".pool")));
static int16_t az_comb[4][AZ_COMB_MAX] __attribute__((section(".pool")));
static int16_t az_ap[2][AZ_AP_MAX] __attribute__((section(".pool")));
static const uint16_t AZ_COMB_LEN[4] = { 1031, 1153, 1307, 1427 };
static const uint16_t AZ_AP_LEN[2] = { 225, 337 };
static uint32_t az_cw;
static uint16_t az_ci[4], az_ai[2];
static int32_t az_clp[4];
static int32_t az_mono[AZ_CHUNK], az_dr[AZ_CHUNK];
#define AZ_RV_FB   28000
#define AZ_RV_DAMP 11000
static inline int16_t az_s16(int32_t v) { return (int16_t)az_clamp(v, -32767, 32767); }

typedef struct {
    uint32_t rA, rD, rR, rM, rB, rm;
    int32_t sus, idxe, lpa, blipv, vibd, lvl;
    int det;
} AzVp;
static void az_vparams(int ps, AzVp *o)
{
    const AzPreset *P = &AZ_PRESET[ps];
    int live = (ps == az_cur);
    int32_t kBri = live ? az_cp[AZ_P_BRI] : P->bri, kRel = live ? az_cp[AZ_P_REL] : 64;
    int ri = live ? (az_cp[AZ_P_RATIO] & 15) : P->rm;
    int rsh = az_clamp((kRel - 64) >> 4, -4, 3);
    o->rA = AZ_RATE[P->a];
    o->rD = AZ_RATE[az_clamp(P->d + rsh, 0, 15)];
    o->rR = AZ_RATE[az_clamp(P->r + rsh, 0, 15)];
    o->rM = AZ_RATE[az_clamp(P->md + (rsh >> 1), 0, 15)];
    o->rB = AZ_RATE[P->bd & 15];
    o->rm = AZ_RATIO[ri];
    o->sus = (int32_t)P->sus << 24 >> 7;
    o->idxe = (P->idx * kBri) >> 6;
    o->lpa = AZ_LPA[kBri >> 3];
    o->blipv = P->blip * 16;
    o->vibd = (P->vib + (live ? az_mw : 0)) * 2;
    o->lvl = P->lvl;
    o->det = P->det != 0;
}

/* one chunk of AZ_CHUNK frames: sequencer, voices, drums, boing, effects */
static void az_chunk(int32_t *out)
{
    const int n = AZ_CHUNK;
    /* sequencer clock, gate and the school bell */
    if (az_seq_on) {
        while (az_left <= 0) az_fire();
        az_left -= n;
        if (az_gate > 0) { az_gate -= n; if (az_gate <= 0) az_voice_off(AZ_SEQ_SRC); }
    }
    if (az_bell_i < 4) {
        az_bell_left -= n;
        if (az_bell_left <= 0) {
            az_voice_on(AZ_BELL_NOTES[az_bell_i], 100, (uint8_t)(AZ_BELL_SRC + az_bell_i), 0);
            az_bell_i++; az_bell_left += 18522;
        }
    }
    const AzPreset *Pc = &AZ_PRESET[az_cur];
    (void)Pc;
    int32_t kSpc = az_cp[AZ_P_SPC], kCho = az_cp[AZ_P_CHO];
    for (int i = 0; i < n; i++) { az_mono[i] = 0; az_dr[i] = 0; }

    int act = 0;
    for (int vi = 0; vi < AZ_NV; vi++) {
        AzVoice *v = &az_v[vi];
        if (!v->state) continue;
        act++;
        AzVp vp; az_vparams(v->ps, &vp);
        int32_t velg = 9000 + v->vel * 110;
        for (int b = 0; b < n; b += AZ_BLK) {
            if (v->state == 1) {
                v->env += (int32_t)(((int64_t)((3 << 23) - v->env) * vp.rA) >> 24);
                if (v->env >= (1 << 24)) { v->env = 1 << 24; v->state = 2; }
            } else if (v->state == 2) {
                int32_t tgt = vp.sus ? vp.sus : -(1 << 20);
                v->env += (int32_t)(((int64_t)(tgt - v->env) * vp.rD) >> 24);
                if (v->env <= 0) { v->env = 0; v->state = 0; break; }
            } else {
                v->env += (int32_t)(((int64_t)(-(1 << 20) - v->env) * vp.rR) >> 24);
                if (v->env <= 0) { v->env = 0; v->state = 0; break; }
            }
            v->me += (int32_t)(((int64_t)(-(1 << 20) - v->me) * vp.rM) >> 24);
            if (v->me < 0) v->me = 0;
            v->pe += (int32_t)(((int64_t)(-(1 << 20) - v->pe) * vp.rB) >> 24);
            if (v->pe < 0) v->pe = 0;

            int32_t g = ((az_sin(az_lfo_ph) * vp.vibd) >> 15) + (((v->pe >> 9) * vp.blipv) >> 15);
            uint32_t iA = v->incA + (uint32_t)((int32_t)(v->incA >> 13) * g);
            uint32_t iB = v->incB + (uint32_t)((int32_t)(v->incB >> 13) * g);
            uint32_t iM = (uint32_t)(((uint64_t)iA * vp.rm) >> 8);
            int32_t me15 = v->me >> 9;
            int32_t kfac = 4096 + ((me15 * 3) >> 2);
            uint32_t k = (uint32_t)((((vp.idxe * kfac) >> 15) * AZ_PHI_K) * 2);
            int32_t e15 = v->env >> 9;
            if (e15 > 32767) e15 = 32767;
            int32_t tgt23 = ((((e15 * velg) >> 15) * vp.lvl) >> 7) << 8;
            int32_t step = (tgt23 - v->ag) >> 3;
            for (int j = 0; j < AZ_BLK; j++) {
                v->phM += iM; v->phA += iA; v->phB += iB;
                uint32_t mo = (uint32_t)az_sin(v->phM) * k;
                int32_t s = az_sin(v->phA + mo);
                if (vp.det) s = (s + az_sin(v->phB + mo)) >> 1;
                v->lp += ((s - v->lp) * vp.lpa) >> 15;
                v->ag += step;
                az_mono[b + j] += (v->lp * (v->ag >> 8)) >> 15;
            }
        }
    }
    az_active = (uint8_t)act;
    az_lfo_ph += (uint32_t)4051488 * (n / AZ_BLK);

    /* boing: a sine with a wobbling, settling pitch */
    if (az_boing.on) {
        for (int b = 0; b < n; b += AZ_BLK) {
            az_boing.env += (int32_t)(((int64_t)(-(1 << 20) - az_boing.env) * AZ_RATE[10]) >> 24);
            if (az_boing.env <= 0) { az_boing.env = 0; az_boing.on = 0; break; }
            az_boing.lph += 7800000u;
            int32_t w = ((az_sin(az_boing.lph) * (az_boing.env >> 9)) >> 15);       /* +-32767 */
            uint32_t inc = 29217000u + (uint32_t)((29217000 >> 13) * ((w * 4000) >> 15));
            int32_t amp = az_boing.env >> 9;
            for (int j = 0; j < AZ_BLK; j++) {
                az_boing.ph += inc;
                int32_t s = az_sin(az_boing.ph) + (az_sin(az_boing.ph * 2u) >> 2);
                az_mono[b + j] += (s * amp) >> 17;
            }
        }
    }

    /* drums: dry, added after the reverb */
    int32_t dv = az_drumvol;
    if (az_kick.on || az_snare.on || az_hat.on || az_tick.on) {
        for (int b = 0; b < n; b += AZ_BLK) {
            int32_t ke = 0, sne = 0, he = 0, te = 0;
            uint32_t kinc = 0;
            if (az_kick.on) {
                az_kick.env += (int32_t)(((int64_t)(-(1 << 20) - az_kick.env) * AZ_RATE[9]) >> 24);
                az_kick.pe += (int32_t)(((int64_t)(-(1 << 20) - az_kick.pe) * AZ_RATE[5]) >> 24);
                if (az_kick.env <= 0) { az_kick.env = 0; az_kick.on = 0; }
                if (az_kick.pe < 0) az_kick.pe = 0;
                ke = az_kick.env >> 9;
                kinc = 4870000u + (uint32_t)((((az_kick.pe >> 8) * 9) >> 0) * 19);   /* ~50 Hz + a drop from ~150 Hz */
            }
            if (az_snare.on) {
                az_snare.env += (int32_t)(((int64_t)(-(1 << 20) - az_snare.env) * AZ_RATE[7]) >> 24);
                if (az_snare.env <= 0) { az_snare.env = 0; az_snare.on = 0; }
                sne = az_snare.env >> 9;
            }
            if (az_hat.on) {
                az_hat.env += (int32_t)(((int64_t)(-(1 << 20) - az_hat.env) * AZ_RATE[4]) >> 24);
                if (az_hat.env <= 0) { az_hat.env = 0; az_hat.on = 0; }
                he = az_hat.env >> 9;
            }
            if (az_tick.on) {
                az_tick.env += (int32_t)(((int64_t)(-(1 << 20) - az_tick.env) * AZ_RATE[5]) >> 24);
                if (az_tick.env <= 0) { az_tick.env = 0; az_tick.on = 0; }
                te = az_tick.env >> 9;
            }
            for (int j = 0; j < AZ_BLK; j++) {
                int32_t nz = (int32_t)(az_rnd() >> 17) - 16384;                  /* +-16384 */
                int32_t hp = nz - az_nprev; az_nprev = nz;                       /* crude high-pass */
                int32_t s = 0;
                if (ke) { az_kick.ph += kinc; s += (az_sin(az_kick.ph) * ke) >> 15; }
                if (sne) { az_snare.ph += 17500000u; s += ((hp * sne) >> 16) + ((az_sin(az_snare.ph) * sne) >> 17); }
                if (he) s += (hp * he) >> 17;
                if (te) { az_tick.ph += 107000000u; s += (az_sin(az_tick.ph) * te) >> 17; }
                az_dr[b + j] = (s * dv) >> 9;
            }
        }
    }

    /* chorus + reverb per frame, then the soft limiter */
    int32_t peak = 0;
    for (int i = 0; i < n; i++) {
        int32_t x = az_clamp(az_mono[i], -32767, 32767);
        int32_t ax = x < 0 ? -x : x; if (ax > peak) peak = ax;
        az_cbuf[az_cw & (AZ_CHO_N - 1)] = (int16_t)x;
        az_cho_ph += 43826;
        int32_t lf = (az_sin(az_cho_ph) * kCho) >> 8;
        int32_t dl = (440 << 8) + lf, dr = (440 << 8) - lf;
        int32_t il = dl >> 8, fl = dl & 255, ir = dr >> 8, fr = dr & 255;
        int32_t l0 = az_cbuf[(az_cw - il) & (AZ_CHO_N - 1)], l1 = az_cbuf[(az_cw - il - 1) & (AZ_CHO_N - 1)];
        int32_t r0 = az_cbuf[(az_cw - ir) & (AZ_CHO_N - 1)], r1 = az_cbuf[(az_cw - ir - 1) & (AZ_CHO_N - 1)];
        az_cw++;
        int32_t tl = (l0 * (256 - fl) + l1 * fl) >> 8, tr = (r0 * (256 - fr) + r1 * fr) >> 8;
        int32_t yl = x + ((tl * kCho) >> 8), yr = x + ((tr * kCho) >> 8);

        int32_t rin = (yl + yr) >> 3, cs[4];
        for (int c = 0; c < 4; c++) {
            int32_t y = az_comb[c][az_ci[c]];
            az_clp[c] += ((y - az_clp[c]) * AZ_RV_DAMP + 16384) >> 15;
            az_comb[c][az_ci[c]] = az_s16(rin + ((az_clp[c] * AZ_RV_FB + 16384) >> 15));
            if (++az_ci[c] >= AZ_COMB_LEN[c]) az_ci[c] = 0;
            cs[c] = y;
        }
        int32_t wl = (cs[0] + cs[1] + cs[2] + cs[3]) >> 1, wr = (cs[0] - cs[1] + cs[2] - cs[3]) >> 1;
        for (int a = 0; a < 2; a++) {
            int32_t in = a ? wr : wl, d = az_ap[a][az_ai[a]];
            int32_t w = az_clamp(in + (d >> 1), -32767, 32767);
            az_ap[a][az_ai[a]] = (int16_t)w;
            if (++az_ai[a] >= AZ_AP_LEN[a]) az_ai[a] = 0;
            int32_t o = d - (w >> 1);
            if (a) wr = o; else wl = o;
        }
        yl += ((wl * kSpc) >> 7) + az_dr[i];
        yr += ((wr * kSpc) >> 7) + az_dr[i];
        yl = az_clamp(yl, -32767, 32767); yr = az_clamp(yr, -32767, 32767);
        int32_t l2 = (yl * yl) >> 15, r2 = (yr * yr) >> 15;
        out[2 * i]     += yl + (yl >> 1) - (((l2 * yl) >> 15) >> 1);
        out[2 * i + 1] += yr + (yr >> 1) - (((r2 * yr) >> 15) >> 1);
    }
    if (peak > (int32_t)az_lvl) az_lvl = (uint16_t)peak;
}

static void app_audio(int32_t *out, uint32_t n)
{
#ifdef FM1_TICKS_PER_US
    uint32_t t0 = fm1_ticks();
#endif
    if (n > AZ_MAXN) n = AZ_MAXN;
    az_drain();
    az_lvl = 0;
    for (uint32_t o = 0; o + AZ_CHUNK <= n; o += AZ_CHUNK) az_chunk(out + 2 * o);
#ifdef FM1_TICKS_PER_US
    uint32_t us = (fm1_ticks() - t0) / FM1_TICKS_PER_US;
    uint32_t pc = (us * 100) / 5805;
    if (pc > az_cpu) az_cpu = pc;
#endif
}

/* ======================================================================== */
/*                                 SCREEN                                   */
/* ======================================================================== */
#define AZ_SH   60                                  /* one strip: 240 x 60 */
static int az_cvw = 240, az_cvh = AZ_SH;
static void az_begin(void) { cv_begin(240, AZ_SH, C_BLACK); }
static void az_r(int x, int y, int w, int h, uint16_t c)       /* clipped rectangle */
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > az_cvw) w = az_cvw - x;
    if (y + h > az_cvh) h = az_cvh - y;
    if (w > 0 && h > 0) cv_rect(x, y, w, h, c);
}
static void az_disc(int cx, int cy, int r, uint16_t c)
{
    for (int dy = -r; dy <= r; dy++) {
        int w = 0;
        while ((w + 1) * (w + 1) <= r * r - dy * dy) w++;
        az_r(cx - w, cy + dy, 2 * w + 1, 1, c);
    }
}
static void az_line(int x0, int y0, int x1, int y1, uint16_t c)
{
    x0 = az_clamp(x0, 0, 239); x1 = az_clamp(x1, 0, 239);
    y0 = az_clamp(y0, 0, AZ_SH - 1); y1 = az_clamp(y1, 0, AZ_SH - 1);
    cv_line(x0, y0, x1, y1, c);
}

/* palette */
#define C_SKIN   RGB(255, 224, 196)
#define C_DARK   RGB(40, 30, 40)
#define C_NAVY   RGB(52, 70, 140)
#define C_NAVY2  RGB(80, 100, 170)
#define C_RED    RGB(230, 70, 80)
#define C_PINK   RGB(255, 170, 190)
#define C_BOARD  RGB(28, 78, 58)
#define C_BOARD2 RGB(36, 92, 68)
#define C_CHALK  RGB(236, 242, 230)
#define C_CHALKD RGB(110, 150, 130)
#define C_YELLOW RGB(255, 230, 120)
#define C_BLUEC  RGB(150, 210, 255)
#define C_WOOD   RGB(170, 115, 60)
#define C_WOOD2  RGB(120, 78, 40)
#define C_WALL   RGB(255, 244, 214)
#define C_PAPER  RGB(252, 249, 238)

static uint16_t az_sky(int y)
{
    int t = (y * 17) >> 4; if (t > 255) t = 255;
    return RGB(120 + ((90 * t) >> 8), 190 + ((50 * t) >> 8), 250 - ((10 * t) >> 8));
}

/* animation state (main loop only) */
static uint32_t az_tick_n, az_now;
static uint8_t  az_bounce, az_asleep;
static uint32_t az_blink_until, az_next_blink, az_shock_until, az_boing_until, az_last_in;
static char     az_bubble[28];
static uint32_t az_bubble_until;
static int16_t  az_px[8], az_py[8];
static int16_t  az_cat_x = 170; static int8_t az_cat_dir = 1;

static void az_say(const char *s, uint32_t ms)
{
    int i = 0;
    while (s[i] && i < 27) { az_bubble[i] = s[i]; i++; }
    az_bubble[i] = 0; az_bubble_until = az_now + ms;
}

static void az_put_num(char *d, int v)
{
    char t[6]; int n = 0;
    if (v < 0) { *d++ = '-'; v = -v; }
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 5);
    while (n) *d++ = t[--n];
    *d = 0;
}
static void az_note_name(int note, char *b)
{
    static const char *const nm[12] = { "C","C#","D","D#","E","F","F#","G","G#","A","A#","B" };
    const char *s = nm[note % 12]; int i = 0;
    while (*s) b[i++] = *s++;
    b[i++] = (char)('0' + (note / 12 - 1)); b[i] = 0;
}

/* a chibi head: style 0 twin buns, 1 long hair, 2 bob + bow. eyes 0 open 1 blink 2 asleep 3 shocked. mouth 0..2 */
static void az_head(int cx, int cy, uint16_t hair, int style, int eyes, int mouth)
{
    az_disc(cx, cy, 12, hair);
    if (style == 0) { az_disc(cx - 11, cy - 9, 4, hair); az_disc(cx + 11, cy - 9, 4, hair); }
    else if (style == 1) { az_r(cx - 13, cy, 5, 22, hair); az_r(cx + 9, cy, 5, 22, hair); }
    else { az_r(cx - 13, cy, 4, 12, hair); az_r(cx + 10, cy, 4, 12, hair); az_r(cx + 4, cy - 13, 8, 5, C_RED); az_r(cx + 7, cy - 12, 2, 3, C_PINK); }
    az_disc(cx, cy + 1, 10, C_SKIN);
    az_r(cx - 10, cy - 9, 20, 5, hair);
    az_r(cx - 6, cy - 5, 4, 3, hair); az_r(cx + 3, cy - 5, 4, 3, hair);
    int ey = cy + 1;
    if (eyes == 0) { az_r(cx - 4, ey, 2, 3, C_DARK); az_r(cx + 3, ey, 2, 3, C_DARK); }
    else if (eyes == 3) {
        az_r(cx - 6, ey - 1, 5, 6, C_CHALK); az_r(cx + 2, ey - 1, 5, 6, C_CHALK);
        az_r(cx - 4, ey + 1, 2, 2, C_DARK); az_r(cx + 3, ey + 1, 2, 2, C_DARK);
        az_r(cx + 10, cy - 4, 2, 4, C_BLUEC);
    } else { az_r(cx - 5, ey + 1, 4, 1, C_DARK); az_r(cx + 2, ey + 1, 4, 1, C_DARK); }
    az_r(cx - 8, cy + 4, 3, 2, C_PINK); az_r(cx + 6, cy + 4, 3, 2, C_PINK);
    if (mouth == 0) az_r(cx - 1, cy + 6, 3, 1, C_DARK);
    else if (mouth == 1) az_r(cx - 1, cy + 5, 3, 2, C_DARK);
    else { az_r(cx - 2, cy + 5, 5, 4, C_DARK); az_r(cx - 1, cy + 7, 3, 1, C_PINK); }
}
static void az_body(int cx, int top, int arms_up)
{
    az_r(cx - 8, top, 16, 14, C_NAVY);
    az_r(cx - 4, top, 8, 3, C_CHALK); az_r(cx - 1, top + 3, 3, 3, C_RED);
    az_r(cx - 10, top + 14, 20, 6, C_NAVY2);
    az_r(cx - 6, top + 20, 4, 8, C_SKIN); az_r(cx + 3, top + 20, 4, 8, C_SKIN);
    az_r(cx - 7, top + 27, 5, 2, C_DARK); az_r(cx + 3, top + 27, 5, 2, C_DARK);
    if (arms_up) { az_r(cx - 13, top - 6, 4, 12, C_NAVY); az_r(cx + 10, top - 6, 4, 12, C_NAVY); }
    else { az_r(cx - 12, top + 1, 4, 11, C_NAVY); az_r(cx + 9, top + 1, 4, 11, C_NAVY); }
}
static void az_cat(int x, int y, int dir, int frame, int asleep)
{
    uint16_t fur = RGB(255, 190, 110), dk = RGB(190, 120, 60);
    if (asleep) {
        az_disc(x, y - 6, 9, fur); az_disc(x + dir * 9, y - 6, 5, fur);
        az_r(x + dir * 9 - 3, y - 8, 7, 1, C_DARK);
        az_r(x - 4, y - 14, 3, 2, dk); az_r(x + 2, y - 14, 3, 2, dk);
        return;
    }
    az_r(x - 9, y - 9, 18, 8, fur); az_disc(x - 9, y - 5, 4, fur); az_disc(x + 9, y - 5, 4, fur);
    az_r(x - 4, y - 9, 2, 8, dk); az_r(x + 1, y - 9, 2, 8, dk);
    int hx = x + dir * 10, hy = y - 13;
    az_disc(hx, hy, 6, fur);
    az_r(hx - 5, hy - 9, 3, 4, fur); az_r(hx + 3, hy - 9, 3, 4, fur);
    az_r(hx - 4, hy - 8, 1, 2, C_PINK); az_r(hx + 4, hy - 8, 1, 2, C_PINK);
    az_r(hx - 3, hy - 1, 2, 2, C_DARK); az_r(hx + 2, hy - 1, 2, 2, C_DARK);
    az_r(hx - 1, hy + 2, 2, 1, C_RED);
    int sw = (frame & 2) ? 4 : -2;
    az_line(x - dir * 9, y - 6, x - dir * 15, y - 14 + sw, fur);
    az_line(x - dir * 9, y - 7, x - dir * 15, y - 15 + sw, fur);
    int lf = frame & 1;
    az_r(x - 8, y - 2, 3, 2 + lf, dk); az_r(x + 5, y - 2, 3, 3 - lf, dk);
    az_r(x - 2, y - 2, 3, 3 - lf, dk); az_r(x + 1, y - 2, 3, 2 + lf, dk);
}
static void az_bubble_draw(int x, int y, const char *s)
{
    int w = text_w(&FONT_S, s) + 10;
    x -= w;                                          /* x is the right edge */
    if (x < 130) x = 130;
    az_r(x, y, w, 20, C_DARK); az_r(x + 1, y + 1, w - 2, 18, C_CHALK);
    az_r(x + 8, y + 20, 6, 3, C_DARK); az_r(x + 9, y + 19, 4, 3, C_CHALK);
    cv_text(x + 5, y + 2, &FONT_S, s, C_DARK);
}

static int az_eyes(void)
{
    if (az_asleep) return 2;
    if (az_now < az_shock_until || az_now < az_boing_until) return 3;
    if (az_now < az_blink_until) return 1;
    return 0;
}
static int az_mouth(void)
{
    if (az_now < az_shock_until || az_now < az_boing_until) return 2;
    int l = az_lvl;
    return l > 9000 ? 2 : (l > 2500 ? 1 : 0);
}

/* ---- PLAY page strips ---- */
static void az_play_s0(void)
{
    az_begin();
    for (int y = 0; y < AZ_SH; y += 4) az_r(0, y, 240, 4, az_sky(y));
    char b[8];
    az_r(10, 0, 2, 10, C_WOOD2); az_r(152, 0, 2, 10, C_WOOD2);
    az_r(4, 10, 156, 44, C_WOOD2); az_r(6, 12, 152, 40, C_WOOD);
    az_r(8, 14, 148, 4, RGB(205, 150, 90));
    az_put_num(b, az_set.preset + 1);
    cv_text(132, 14, &FONT_S, "#", C_YELLOW); cv_text(142, 14, &FONT_S, b, C_YELLOW);
    if (text_w(&FONT_L, AZ_PRESET[az_set.preset].name) <= 118) cv_text(12, 20, &FONT_L, AZ_PRESET[az_set.preset].name, C_CHALK);
    else cv_text(12, 28, &FONT_S, AZ_PRESET[az_set.preset].name, C_CHALK);
    /* school clock: second and minute hands from the uptime */
    int cx = 200, cy = 31;
    az_disc(cx, cy, 24, C_WOOD2); az_disc(cx, cy, 21, C_CHALK);
    for (int h = 0; h < 12; h++) {
        uint32_t ph = (uint32_t)h * 357913941u;
        int tx = cx + ((az_sin(ph) * 18) >> 15), ty = cy - ((az_sin(ph + 0x40000000u) * 18) >> 15);
        az_r(tx - 1, ty - 1, 2, 2, C_DARK);
    }
    uint32_t sp = az_now * 71583u, mp = az_now * 1193u;
    az_line(cx, cy, cx + ((az_sin(mp) * 11) >> 15), cy - ((az_sin(mp + 0x40000000u) * 11) >> 15), C_DARK);
    az_line(cx, cy, cx + ((az_sin(sp) * 17) >> 15), cy - ((az_sin(sp + 0x40000000u) * 17) >> 15), C_RED);
    az_r(cx - 1, cy - 1, 3, 3, C_DARK);
    for (int i = 0; i < 8; i++) { az_r(az_px[i], az_py[i], 4, 3, C_PINK); az_r(az_px[i] + 1, az_py[i], 2, 1, C_CHALK); }
    cv_blit(0, 0);
}
static void az_play_s1(void)
{
    az_begin();
    az_r(0, 0, 240, 46, C_WALL); az_r(0, 44, 240, 3, C_WOOD2); az_r(0, 47, 240, 13, C_WOOD);
    for (int x = 20; x < 240; x += 52) az_r(x, 49, 26, 1, C_WOOD2);
    az_r(8, 6, 28, 22, RGB(255, 205, 215)); az_r(10, 8, 24, 18, RGB(255, 235, 240));
    az_r(100, 4, 40, 6, C_CHALKD);
    int bo = az_bounce, eyes = az_eyes(), mouth = az_mouth();
    int base = az_asleep ? 4 : 0;
    az_body(52, 29 + base - bo / 2, bo > 0);
    az_head(52, 16 + base - bo, RGB(110, 70, 50), 0, eyes, mouth);
    az_body(112, 29 + base - (bo > 1 ? 1 : 0), 0);
    az_head(112, 16 + base - (bo > 1 ? 1 : 0), RGB(60, 50, 80), 1, eyes, mouth);
    az_cat(az_cat_x, 54, az_cat_dir, (int)(az_tick_n & 3), az_asleep);
    if (az_asleep) {
        int zy = 10 - (int)((az_tick_n >> 1) & 7);
        cv_text(66, zy + 2, &FONT_S, "z", C_DARK); cv_text(76, zy - 2, &FONT_S, "Z", C_DARK);
        cv_text(126, zy + 2, &FONT_S, "z", C_DARK);
    }
    if (az_now < az_bubble_until) az_bubble_draw(236, 2, az_bubble);
    cv_blit(0, 60);
}
static void az_chalk_row(int y, const char *name, int val, uint16_t col)
{
    char b[8];
    cv_text(12, y, &FONT_S, name, C_CHALK);
    for (int x = 96; x < 200; x += 6) az_r(x, y + 8, 3, 2, C_CHALKD);
    int fw = (val * 104) / 127;
    az_r(96, y + 7, fw, 4, col);
    az_disc(96 + fw, y + 9, 4, C_YELLOW);
    az_put_num(b, val);
    cv_text(208, y, &FONT_S, b, C_YELLOW);
}
static void az_board_frame(int top, int bottom)
{
    az_r(0, 0, 240, 60, C_BOARD);
    az_r(0, 0, 6, 60, C_WOOD); az_r(234, 0, 6, 60, C_WOOD);
    az_r(6, 0, 2, 60, C_WOOD2); az_r(232, 0, 2, 60, C_WOOD2);
    if (top) az_r(0, 0, 240, 4, C_WOOD);
    if (bottom) { az_r(0, 52, 240, 8, C_WOOD); az_r(0, 52, 240, 2, C_WOOD2); az_r(30, 54, 18, 3, C_CHALK); az_r(58, 54, 8, 3, C_PINK); }
}
static void az_play_s2(void)
{
    az_begin(); az_board_frame(1, 0);
    az_chalk_row(6, "BRIGHT", az_set.p[az_set.preset][AZ_P_BRI], C_PINK);
    az_chalk_row(26, "SPACE", az_set.p[az_set.preset][AZ_P_SPC], C_BLUEC);
    az_chalk_row(44, "CHORUS", az_set.p[az_set.preset][AZ_P_CHO], C_PINK);
    cv_blit(0, 120);
}
static void az_play_s3(void)
{
    char b[16]; int x;
    az_begin(); az_board_frame(0, 1);
    az_chalk_row(0, "RELEASE", az_set.p[az_set.preset][AZ_P_REL], C_BLUEC);
    x = cv_text(12, 20, &FONT_S, "ratio ", C_CHALK);
    x = cv_text(x, 20, &FONT_S, AZ_RATIO_NAME[az_set.p[az_set.preset][AZ_P_RATIO] & 15], C_YELLOW);
    x = cv_text(x + 14, 20, &FONT_S, "oct ", C_CHALK);
    az_put_num(b, (int)az_set.oct - 2); cv_text(x, 20, &FONT_S, b, C_YELLOW);
    cv_text(184, 20, &FONT_S, az_seq_on ? "PLAY" : "stop", az_seq_on ? C_PINK : C_CHALKD);
    az_put_num(b, 60 + az_set.bpm); x = cv_text(12, 36, &FONT_S, b, C_YELLOW);
    x = cv_text(x, 36, &FONT_S, " bpm  ", C_CHALK);
#ifdef FM1_TICKS_PER_US
    x = cv_text(x, 36, &FONT_S, "cpu ", C_CHALK);
    az_put_num(b, (int)az_cpu); x = cv_text(x, 36, &FONT_S, b, az_cpu > 85 ? C_RED : C_YELLOW);
    cv_text(x, 36, &FONT_S, "%", C_CHALK);
#else
    cv_text(x, 36, &FONT_S, AZ_BEAT[az_set.beat & 7].name, C_CHALKD);
#endif
    cv_blit(0, 180);
}

/* ---- SEQ page: four stacked panels, the 4-koma ---- */
static const char *const AZ_PANEL[4] = { "KI", "SHO", "TEN", "KETSU" };
static void az_seq_panel(int pn, int cursor, int rec)
{
    az_begin();
    az_r(0, 0, 240, 60, C_DARK);
    az_r(3, 3, 234, 54, C_PAPER);
    cv_text(8, 4, &FONT_S, AZ_PANEL[pn], C_CHALKD);
    int playing_here = az_seq_on && ((az_step >> 2) == pn);
    int cur_step = az_seq_on ? az_step : -1;
    for (int c = 0; c < 4; c++) {
        int idx = pn * 4 + c, x = 8 + c * 38;
        uint8_t v = az_pat[az_set.slot & 3][idx];
        int on = (idx == cur_step);
        az_r(x, 22, 35, 32, on ? C_YELLOW : RGB(238, 236, 224));
        if (rec && idx == cursor) { az_r(x, 22, 35, 2, C_RED); az_r(x, 52, 35, 2, C_RED); az_r(x, 22, 2, 32, C_RED); az_r(x + 33, 22, 2, 32, C_RED); }
        if (v & 0x7F) {
            char nb[6]; az_note_name(v & 0x7F, nb);
            cv_text(x + 4, 24, &FONT_S, nb, C_DARK);
            int hgt = ((v & 0x7F) - 36) >> 2; hgt = az_clamp(hgt, 0, 8);
            az_r(x + 6, 51 - hgt, 22, 3, (v & 0x80) ? C_RED : C_NAVY2);
        } else cv_text(x + 10, 24, &FONT_S, "-", C_CHALKD);
    }
    /* the face of this panel's character */
    int eyes = 0, mouth = 0, fx = 205, fy = 33;
    uint16_t hair = (pn == 0) ? RGB(110, 70, 50) : (pn == 1) ? RGB(60, 50, 80) : (pn == 2) ? RGB(150, 90, 60) : RGB(90, 60, 100);
    int bounce = playing_here ? 2 : 0;
    if (az_asleep) eyes = 2;
    else if (az_now < az_blink_until) eyes = 1;
    if (pn == 2 && az_now < az_shock_until) { eyes = 3; mouth = 2; }
    if (pn == 3 && az_now < az_boing_until) { eyes = 3; mouth = 2; }
    if (pn == 3 && az_seq_on && (az_step & 15) == 15) mouth = 1;
    if (playing_here && !(az_now < az_shock_until)) mouth = (az_lvl > 2500) ? 1 : 0;
    az_head(fx, fy - bounce, hair, pn % 3, eyes, mouth);
    if (pn == 2 && az_now < az_shock_until) cv_text(168, 6, &FONT_S, "?!", C_RED);
    if (pn == 3 && az_now < az_boing_until) cv_text(160, 6, &FONT_S, "BOING!", C_RED);
    char b[10];
    if (pn == 0) { b[0] = (char)('A' + (az_set.slot & 3)); b[1] = ' '; az_put_num(b + 2, 60 + az_set.bpm); cv_text(160, 4, &FONT_S, b, C_DARK);
           if (rec) cv_text(60, 4, &FONT_S, "REC", C_RED); }
    else if (pn == 1) { az_put_num(b, az_set.swing); cv_text(80, 4, &FONT_S, "swing", C_CHALKD); cv_text(130, 4, &FONT_S, b, C_DARK); }
    else if (pn == 2) { az_put_num(b, az_set.twist); cv_text(80, 4, &FONT_S, "twist", C_CHALKD); cv_text(130, 4, &FONT_S, b, C_DARK); }
    else { cv_text(60, 4, &FONT_S, AZ_BEAT[az_set.beat & 7].name, C_NAVY2); az_put_num(b, az_set.drumvol); cv_text(130, 4, &FONT_S, b, C_DARK); }
    cv_blit(0, pn * AZ_SH);
}

/* ---------- control ---------- */
static void az_apply(void)
{
    for (int i = 0; i < AZ_NPAR; i++) az_cp[i] = az_set.p[az_set.preset][i];
    az_cur = az_set.preset;
}
static void az_sync_seq(void)
{
    az_bpm = az_set.bpm; az_swing = az_set.swing; az_twist = az_set.twist; az_drumvol = az_set.drumvol;
    az_beat = az_set.beat; az_drums = az_set.drums; az_slot = az_set.slot; az_oct = az_set.oct;
}

/* dirty strips: bit n = strip n */
static uint8_t az_dirty = 15;
static uint32_t az_last_change; static int az_need_save;
static uint32_t az_held;
static uint8_t az_keynote[27];
static uint8_t az_rec, az_cursor;
static uint8_t az_seen_step, az_seen_twist, az_seen_boing, az_seen_bell;
static int az_last_panel = -1;

static void az_touch(void) { az_last_change = az_now; az_need_save = 1; }
static void az_wake(void)
{
    az_last_in = az_now;
    if (az_asleep) { az_asleep = 0; az_say("!", 900); az_dirty = 15; }
}

static void az_write_step(uint8_t value)
{
    uint8_t idx = az_seq_on ? (uint8_t)(az_step & 15) : (uint8_t)(az_cursor & 15);
    az_pat[az_set.slot & 3][idx] = value;
    if (!az_seq_on) az_cursor = (uint8_t)((az_cursor + 1) & 15);
    az_dirty |= 15; az_touch();
}

static void az_input(void)
{
    az_now = fm1_ms;
    uint32_t down = fm1_input_note_edges(), keys = fm1_in.notes;
    if (down) az_wake();
    for (int k = 0; k < 27; k++) {
        uint32_t bit = 1u << k;
        if (down & bit) {
            int n = 53 + k;
            az_keynote[k] = (uint8_t)az_clamp(n + ((int)az_set.oct - 2) * 12, 0, 127);
            az_push(1, az_keynote[k], 100, (uint8_t)k);
            az_held |= bit; az_bounce = 3;
            if (az_rec) az_write_step((uint8_t)(n > 127 ? 127 : n));
        }
        if ((az_held & bit) && !(keys & bit)) { az_push(2, az_keynote[k], 0, (uint8_t)k); az_held &= ~bit; }
    }

    uint8_t st, d1, d2;
    while (midi_get(&st, &d1, &d2)) {
        uint8_t t = st & 0xF0; az_wake();
        if (t == 0x90 && d2) { az_push(1, d1, d2, (uint8_t)(64 + (d1 & 127))); az_bounce = 3; }
        else if (t == 0x80 || t == 0x90) az_push(2, d1, 0, (uint8_t)(64 + (d1 & 127)));
        else if (t == 0xB0) {
            int slot = -1;
            if (d1 == 123 || d1 == 120) az_push(3, 0, 0, 0);
            else if (d1 == 1) az_mw = d2;
            else if (d1 == 74) slot = AZ_P_BRI; else if (d1 == 91) slot = AZ_P_SPC; else if (d1 == 93) slot = AZ_P_CHO;
            if (slot >= 0) { az_set.p[az_set.preset][slot] = d2; az_cp[slot] = d2; az_dirty |= 12; }
        }
    }

    uint32_t rel, pr = fm1_input_edges(&rel);
    if (pr) az_wake();
    if (pr & (1u << BTN_OCT_DOWN)) { if (az_set.oct > 0) az_set.oct--; az_oct = az_set.oct; az_dirty |= 8; az_touch(); }
    if (pr & (1u << BTN_OCT_UP))   { if (az_set.oct < 4) az_set.oct++; az_oct = az_set.oct; az_dirty |= 8; az_touch(); }
    if (pr & (1u << BTN_SEQ)) { az_set.page ^= 1; az_dirty = 15; az_touch(); }
    if (pr & (1u << BTN_PLAY)) {
        if (az_seq_on) { az_push(5, 0, 0, 0); az_say("stop", 700); } else { az_push(4, 0, 0, 0); az_say("go!", 700); }
        az_dirty = 15;
    }
    if (pr & (1u << BTN_REC)) { az_rec ^= 1; az_say(az_rec ? "rec!" : "ok", 700); az_dirty = 15; }
    if (pr & (1u << BTN_EDIT)) { if (az_rec) az_write_step(0); }
    if (pr & (1u << BTN_SEL)) { az_set.slot = (uint8_t)((az_set.slot + 1) & 3); az_slot = az_set.slot; az_dirty = 15; az_touch(); }
    if (pr & (1u << BTN_LFO)) { az_set.drums ^= 1; az_drums = az_set.drums; az_say(az_set.drums ? "drums!" : "no drums", 800); az_dirty = 15; az_touch(); }
    if (pr & (1u << BTN_GLO)) { az_push(6, 0, 0, 0); az_say("ding-dong", 2600); }
    if (pr & (1u << BTN_FX))  { az_push(7, 0, 0, 0); }
    if (pr & (1u << BTN_HOME)) {
        if (az_set.page) az_pattern_default(az_set.slot & 3); else az_params_default(az_set.preset);
        az_apply(); az_say("reset", 800); az_dirty = 15; az_touch();
    }
    if (pr & (1u << BTN_SAVE)) { az_need_save = 1; az_last_change = az_now - 2000; az_say("saved", 800); }
    fm1_led_key(BTN_PLAY, az_seq_on); fm1_led_key(BTN_REC, az_rec);
    fm1_led_key(BTN_SEQ, az_set.page); fm1_led_key(BTN_LFO, az_set.drums);

    int d = fm1_enc_take(ENC_PRESETS);
    if (d) {
        az_wake();
        if (az_set.page) { az_set.slot = (uint8_t)((az_set.slot + 4 + (d > 0 ? 1 : 3)) & 3); az_slot = az_set.slot; }
        else {
            az_set.preset = (uint8_t)((az_set.preset + AZ_NP + (d > 0 ? 1 : AZ_NP - 1)) % AZ_NP);
            az_apply(); az_say(AZ_PRESET[az_set.preset].tag, 1400);
        }
        az_dirty = 15; az_touch();
    }
    static const uint8_t enc[4] = { ENC_KNOB1, ENC_KNOB2, ENC_KNOB3, ENC_KNOB4 };
    for (int i = 0; i < 4; i++) {
        d = fm1_enc_take(enc[i]);
        if (!d) continue;
        az_wake();
        if (az_set.page) {
            uint8_t *t = i == 0 ? &az_set.twist : i == 1 ? &az_set.swing : i == 2 ? &az_set.drumvol : &az_set.beat;
            int step = (i == 3) ? 1 : 2, mx = (i == 3) ? 7 : 127;
            *t = (uint8_t)az_clamp((int)*t + d * step, 0, mx);
            az_sync_seq(); az_dirty |= 15;
        } else {
            az_set.p[az_set.preset][i] = (uint8_t)az_clamp(az_set.p[az_set.preset][i] + d * 2, 0, 127);
            az_cp[i] = az_set.p[az_set.preset][i]; az_dirty |= 12;
        }
        az_touch();
    }
    d = fm1_enc_take(ENC_ALGORITHM);
    if (d) {
        az_wake();
        if (az_set.page) { az_cursor = (uint8_t)((az_cursor + 16 + (d > 0 ? 1 : 15)) & 15); az_dirty |= 15; }
        else {
            az_set.p[az_set.preset][AZ_P_RATIO] = (uint8_t)az_clamp(az_set.p[az_set.preset][AZ_P_RATIO] + (d > 0 ? 1 : -1), 0, 15);
            az_cp[AZ_P_RATIO] = az_set.p[az_set.preset][AZ_P_RATIO]; az_dirty |= 8;
        }
        az_touch();
    }
    d = fm1_enc_take(ENC_SELECT);
    if (d) {
        az_wake();
        az_set.bpm = (uint8_t)az_clamp((int)az_set.bpm + d * 2, 0, 139); az_bpm = az_set.bpm;
        az_dirty |= 15; az_touch();
    }
}

static void az_animate(void)
{
    az_tick_n++;
    if (az_bounce) az_bounce--;
    if (az_now >= az_next_blink) { az_blink_until = az_now + 140; az_next_blink = az_now + 2200 + (az_mrnd() & 2047); }
    for (int i = 0; i < 8; i++) {
        az_py[i] += 1 + (i & 1); az_px[i] += (int16_t)(((int)((az_tick_n + i * 5) & 15) < 8) ? 1 : -1);
        if (az_py[i] > AZ_SH) { az_py[i] = 0; az_px[i] = (int16_t)(az_mrnd() % 150); }
    }
    if (az_asleep) az_cat_x = 190;
    else {
        az_cat_x += az_cat_dir * 2;
        if (az_cat_x > 220) az_cat_dir = -1; else if (az_cat_x < 150) az_cat_dir = 1;
    }
    /* things the audio interrupt did */
    if (az_seen_step != az_step_n) { az_seen_step = az_step_n; if (!az_asleep) az_bounce = 3; }
    if (az_seen_twist != az_twist_n) { az_seen_twist = az_twist_n; az_shock_until = az_now + 700; }
    if (az_seen_boing != az_boing_n) { az_seen_boing = az_boing_n; az_boing_until = az_now + 900; az_say("BOING!", 900); }
    if (az_seen_bell != az_bell_n) { az_seen_bell = az_bell_n; }
    if (!az_asleep && az_now - az_last_in > 25000 && !az_seq_on && az_active == 0) { az_asleep = 1; az_say("zzz...", 4000); az_dirty = 15; }
}

static void app_main(void)
{
    if (settings_load(&az_set, sizeof az_set) != 0 || az_set.magic != AZ_MAGIC ||
        az_set.preset >= AZ_NP || az_set.oct > 4 || az_set.bpm > 139 || az_set.beat > 7)
        az_defaults();
    else az_set_to_pat();
    az_apply(); az_sync_seq();
    for (int i = 0; i < 8; i++) { az_px[i] = (int16_t)(i * 19); az_py[i] = (int16_t)(i * 7); }
    az_now = fm1_ms; az_last_in = az_now; az_next_blink = az_now + 1500;
    uint32_t last_anim = 0, last_cpu = 0;

    for (;;) {
        platform_poll();
        az_input();
        if (az_now - last_anim >= 80) {
            last_anim = az_now; az_animate();
            if (az_set.page) {
                int ph = az_seq_on ? (az_step >> 2) : -1;
                if (ph >= 0) az_dirty |= (uint8_t)(1u << ph);
                if (ph != az_last_panel) { if (az_last_panel >= 0) az_dirty |= (uint8_t)(1u << az_last_panel); az_last_panel = ph; }
                if (az_now < az_shock_until + 90) az_dirty |= 4;
                if (az_now < az_boing_until + 90) az_dirty |= 8;
            } else az_dirty |= 3;
            if (az_set.page == 0 && az_now - last_cpu >= 1000) { last_cpu = az_now; az_dirty |= 8; az_cpu = az_cpu * 3 / 4; }
            if (az_bubble_until && az_now >= az_bubble_until) { az_bubble_until = 0; az_dirty |= 15; }
        }
        for (int s = 0; s < 4 && az_dirty; s++) {
            if (!(az_dirty & (1u << s))) continue;
            az_dirty &= (uint8_t)~(1u << s);
            if (az_set.page) az_seq_panel(s, az_cursor, az_rec);
            else if (s == 0) az_play_s0(); else if (s == 1) az_play_s1(); else if (s == 2) az_play_s2(); else az_play_s3();
            platform_poll(); az_input();
        }
        if (az_need_save && az_now - az_last_change >= 2000 && az_active == 0 && !az_held && !az_seq_on) {
            az_pat_to_set();
            settings_save(&az_set, sizeof az_set);
            az_need_save = 0;
        }
    }
}
