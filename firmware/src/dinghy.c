/* SPDX-License-Identifier: GPL-3.0-only */
/* AZU-SYNTH 0.2 - a playful FM-1 instrument built on Dinghy.
 * Only this application file is changed; platform.c and the kit stay intact.
 *
 * Keyboard-page encoders:
 *   KNOB 1  WAVE     SINE / TRIANGLE / PULSE / SAW
 *   KNOB 2  TONE     low-pass brightness, audible on every note
 *   KNOB 3  VIB      internal 5.5 Hz vibrato, not dependent on a MIDI wheel
 *   KNOB 4  TAIL     note release time
 *
 * Four voices, MIDI, transport, clock, backup, mirror and VIBE LINK remain.
 * The chip has no FPU and no libgcc: integers only, no float, no 64-bit division.
 */
#include <stdint.h>
static void app_idle(void);
static void clock_rt(uint32_t st);
#define LCD_IDLE app_idle
#define MIDI_RT_HOOK(st) clock_rt(st)
#define LCD_MIRROR 1
#ifndef APP_NAME
#define APP_NAME "AZU-SYNTH"
#endif
#include "platform.c"
#if BOARD_SMK37
#include "smk_wheel.h"
#endif

/* ---- sound */
#define NV 4u
static struct {
    volatile uint32_t inc;
    volatile int32_t gate;
    int32_t amp;
    int32_t filt;
    uint32_t ph, age;
    uint8_t note;
} voice[NV];

static volatile int32_t wheel_q12;
static volatile uint32_t click_on;
static uint32_t click_left, click_wait, click_inc, click_ph, vib_ph;

/* Parameters are stored in flash too. All four have an audible job on FM-1. */
static volatile uint8_t wave = 0;         /* 0 sine, 1 triangle, 2 pulse, 3 saw */
static volatile uint8_t tone = 96;        /* 0 dark -> 127 bright */
static volatile uint8_t vibrato = 0;      /* 0 off -> 127 about half a semitone */
static volatile uint8_t release = 96;     /* 0 short -> 127 long tail */

static int32_t sine(uint32_t ph)
{
    int32_t x = (int32_t)ph >> 16, ax = x < 0 ? -x : x, y, ay;
    y = (x * (32768 - ax)) >> 13;
    ay = y < 0 ? -y : y;
    y += ((((y * ay) >> 15) - y) * 7373) >> 15;
    return y > 32767 ? 32767 : y < -32767 ? -32767 : y;
}

/* Four inexpensive oscillator shapes, all in signed Q15. */
static int32_t wave_sample(uint32_t ph, uint32_t shape)
{
    uint32_t x;
    switch (shape & 3u) {
    case 0:
        return sine(ph);
    case 1:                         /* triangle */
        x = ph >> 16;
        return x < 32768u
            ? -32767 + (int32_t)(x * 2u)
            : 98303 - (int32_t)(x * 2u);
    case 2:                         /* pulse / square */
        return (ph & 0x80000000u) ? -32767 : 32767;
    default:                        /* saw */
        return (int32_t)(ph >> 16) - 32768;
    }
}

/* 24 times a quarter while the transport runs. */
static void app_tick(uint32_t tick, uint32_t ofs)
{
    if (tick % 24u || !click_on) return;
    click_wait = ofs;
    click_left = 265;
    click_ph = 0;
    click_inc = tick % 96u ? 155826907u : 233740360u;
}
#define CLOCK_TICK(tick, ofs) app_tick(tick, ofs)
#include "kit_clock.h"

static void play(uint32_t note, uint32_t vel);
static void stop(uint32_t note);
static void all_off(void);
#define MIDI_NOTE(on, note, vel) ((on) ? play(note, vel) : stop(note))
#define MIDI_PANIC() all_off()
#include "kit_midi.h"

static void app_audio(int32_t *out, uint32_t n)
{
    uint32_t v, i, scale, tone_q8, release_q15, vib_depth;
    int32_t pitch, vol;

    clock_audio(n);
    pitch = bend_q12() + wheel_q12;

    /* The vibrato is generated here, so it works from the FM-1 keys alone.
     * An incoming MIDI mod wheel can increase it, but is not required. */
    vib_ph += 137130000u;                  /* about 5.5 Hz at 256-frame audio blocks */
    vib_depth = (uint32_t)vibrato + (uint32_t)midi_mod;
    if (vib_depth > 127u) vib_depth = 127u;
    pitch += (sine(vib_ph) * (int32_t)vib_depth) >> 11;

    scale = pitch_q16(pitch);
    vol = midi_vol_q15();

    /* Q8 one-pole filter coefficient: 4/256 (dark) to 254/256 (bright). */
    tone_q8 = 4u + (((uint32_t)tone * 250u) >> 7);

    /* Exponential release: roughly a few milliseconds through a few seconds. */
    release_q15 = 2u + ((((127u - (uint32_t)release) * (127u - (uint32_t)release)) * 1200u) >> 14);

    for (v = 0; v < NV; v++) {
        uint32_t ph = voice[v].ph;
        uint32_t step = (uint32_t)(((uint64_t)voice[v].inc * scale) >> 16);
        int32_t amp = voice[v].amp, g = voice[v].gate;
        int32_t filt = voice[v].filt;

        if (!amp && !g) {
            voice[v].filt = 0;
            continue;
        }

        for (i = 0; i < n; i++) {
            int32_t sample;

            if (amp < g) {
                amp += 48;                 /* about 4 ms attack */
                if (amp > g) amp = g;
            } else if (amp > g) {
                int32_t drop = (amp * (int32_t)release_q15) >> 15;
                if (drop < 1) drop = 1;
                amp -= drop;
                if (amp < g) amp = g;
            }

            ph += step;
            sample = (wave_sample(ph, wave) * amp) >> 15;

            /* Brightness is an actual per-voice low-pass, not just a display value. */
            filt += ((sample - filt) * (int32_t)tone_q8) >> 8;
            sample = (filt * vol) >> 15;

            out[2u * i] += sample;
            out[2u * i + 1u] += sample;
        }

        voice[v].ph = ph;
        voice[v].amp = amp;
        voice[v].filt = filt;
    }

    for (i = 0; i < n && click_left; i++) {
        int32_t sample;
        if (click_wait) {
            click_wait--;
            continue;
        }
        click_ph += click_inc;
        sample = sine(click_ph) * (int32_t)click_left / 1060;
        out[2u * i] += sample;
        out[2u * i + 1u] += sample;
        click_left--;
    }
}
/* ---- notes */
static const uint32_t INC_C9[12] = {
    815363807u, 863847862u, 915214929u, 969636441u,
    1027294024u, 1088380105u, 1153098554u, 1221665363u,
    1294309365u, 1371273005u, 1452813141u, 1539201906u
};
static uint32_t ages, last_note = 255;

static void play(uint32_t note, uint32_t vel)
{
    uint32_t v, pick = 0, best = 0xFFFFFFFFu;
    if (note > 127u || !vel) return;

    for (v = 0; v < NV; v++) {
        uint32_t score = voice[v].note == note && voice[v].gate ? 0u
                       : voice[v].gate ? 0x80000000u + voice[v].age
                       : (uint32_t)voice[v].amp + 1u;
        if (score < best) {
            best = score;
            pick = v;
        }
    }

    voice[pick].note = (uint8_t)note;
    voice[pick].age = ++ages;
    voice[pick].inc = INC_C9[note % 12u] >> (10u - note / 12u);
    voice[pick].gate = (int32_t)(vel * 64u);
    last_note = note;
}

static void stop(uint32_t note)
{
    uint32_t v;
    for (v = 0; v < NV; v++)
        if (voice[v].note == note)
            voice[v].gate = 0;
}

static void all_off(void)
{
    uint32_t v;
    for (v = 0; v < NV; v++)
        voice[v].gate = 0;
}

static int quiet(void)
{
    uint32_t v;
    for (v = 0; v < NV; v++)
        if (voice[v].gate || voice[v].amp) return 0;
    return 1;
}

#include "kit_link.h"
#include "kit_mirror.h"
#define BACKUP_STOP() (all_off(), clock_stop())
#include "kit_backup.h"

/* ---- persistent settings */
#define SET_VER 4u
static struct {
    uint8_t oct, ch, ver, sync_int, tempo, click, link, pad;
    uint8_t tone, release, vibrato, wave;
} set = {0, 0, SET_VER, 0, 120, 0, 0, 0, 96, 96, 0, 0};

static void set_check(void)
{
    if ((int8_t)set.oct < -2 || (int8_t)set.oct > 2) set.oct = 0;
    if (set.ch > 16u) set.ch = 0;
    if (set.tempo < 40u || set.tempo > 240u) set.tempo = 120;
    set.sync_int &= 1u;
    set.click &= 1u;
    if (set.link > 1u) set.link = 0;
    if (set.tone > 127u) set.tone = 127u;
    if (set.release > 127u) set.release = 96u;
    if (set.vibrato > 127u) set.vibrato = 127u;
    if (set.wave > 3u) set.wave = 0;
}

static void set_load(void)
{
    if (settings_load(&set, sizeof set)) {
        struct { uint8_t oct, ch; } old;
        uint8_t oct = 0, ch = 0;

        /* The first public Dinghy settings record was only octave + channel. */
        if (!settings_load(&old, sizeof old)) {
            oct = old.oct;
            ch = old.ch;
        }

        set.oct = oct;
        set.ch = ch;
        set.ver = SET_VER;
        set.sync_int = 0;
        set.tempo = 120;
        set.click = 0;
        set.link = 0;
        set.tone = 96;
        set.release = 96;
        set.vibrato = 0;
        set.wave = 0;
    } else if (set.ver == 3u) {
        /* Upgrade the previous AZU-SYNTH draft without losing its global settings.
         * v3 tone/decay were 0..255; v4 controls are 0..127. */
        set.tone = (uint8_t)(set.tone >> 1);
        set.release = (uint8_t)(127u - (set.release >> 1));
        set.vibrato = 0;                    /* v3 vibrato needed a MIDI mod wheel */
        if (set.wave > 3u) set.wave = 0;
        set.ver = SET_VER;
    } else if (set.ver != SET_VER) {
        set.ver = SET_VER;
        set.tone = 96;
        set.release = 96;
        set.vibrato = 0;
        set.wave = 0;
    }

    set_check();
    tone = set.tone;
    release = set.release;
    vibrato = set.vibrato;
    wave = set.wave;
}

/* ---- screen */
#define C_BG RGB(43, 76, 72)
#define C_ACC RGB(255, 190, 202)
#define C_KEY RGB(244, 230, 202)
#define C_OFF RGB(155, 190, 178)
#define C_TXT RGB(255, 244, 218)
#define C_DARK RGB(34, 57, 55)
#define C_PANEL RGB(61, 95, 88)
#define C_BAR RGB(255, 209, 135)
#define KEY0 53u

static int black(uint32_t note)
{
    return (0x54Au >> (note % 12u)) & 1u;
}

static char *put(char *p, const char *a)
{
    while (*a) *p++ = *a++;
    *p = 0;
    return p;
}

static char *put_u(char *p, uint32_t v)
{
    char b[10];
    uint32_t n = 0;
    do {
        b[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (n) *p++ = b[--n];
    *p = 0;
    return p;
}

static char *put_bpm(char *p, uint32_t bpm10)
{
    p = put_u(p, bpm10 / 10u);
    *p++ = '.';
    *p++ = (char)('0' + bpm10 % 10u);
    return put(p, " BPM");
}

static const char *const WAVE_NAME[4] = {"SINE", "TRI", "PULSE", "SAW"};

static void draw_head(void)
{
    lcd_fill(0, 0, 240, 240, C_BG);
    cv_begin(240, 64, C_BG);
    cv_line(8, 58, 232, 58, C_ACC);
    /* Small chalk-like stars in the corners. */
    cv_line(13, 7, 13, 23, C_ACC);
    cv_line(5, 15, 21, 15, C_ACC);
    cv_line(220, 7, 220, 23, C_BAR);
    cv_line(212, 15, 228, 15, C_BAR);
    cv_blit(0, 0);
    draw_text_box(0, 12, 240, &FONT_L, "AZU-SYNTH", C_TXT, 1);
    draw_text_box(0, 43, 240, &FONT_S, "AFTER SCHOOL SOUND LAB", C_ACC, 1);
}

static void draw_controls(void)
{
    static const char *const LABEL[4] = {"WAVE", "TONE", "VIB", "TAIL"};
    char value[8];
    uint32_t i, bar, val;

    cv_begin(240, 48, C_BG);
    for (i = 0; i < 4u; i++) {
        int32_t x = 6 + (int32_t)i * 59;
        cv_rect(x, 0, 55, 47, C_PANEL);
        cv_text(x + 4, 1, &FONT_S, LABEL[i], C_TXT);

        if (i == 0u) {
            cv_text(x + 4, 17, &FONT_S, WAVE_NAME[wave & 3u], C_BAR);
            bar = 12u * ((uint32_t)wave + 1u);
        } else {
            val = i == 1u ? tone : i == 2u ? vibrato : release;
            value[0] = 0;
            put_u(value, val);
            cv_text(x + 4, 17, &FONT_S, value, C_BAR);
            bar = (val * 48u) / 127u;
        }

        cv_rect(x + 4, 38, 47, 4, C_DARK);
        if (bar) cv_rect(x + 4, 38, (int32_t)bar, 4, C_ACC);
    }
    cv_blit(0, 66);
}

static void draw_note(void)
{
    static const char *const NAME[12] = {
        "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
    };
    char s[8] = "-";
    if (last_note < 128u) {
        char *p = put(s, NAME[last_note % 12u]);
        if (last_note >= 12u)
            *p++ = (char)('0' + last_note / 12u - 1u), *p = 0;
    }
    draw_text_box(0, 114, 240, &FONT_L, s, C_TXT, 1);
}

static void draw_keys(uint32_t lit)
{
    uint32_t k, w = 0;
    cv_begin(240, 56, C_BG);

    for (k = 0; k < 27u; k++) {
        if (!black(KEY0 + k)) {
            cv_rect(8 + (int32_t)w * 14, 0, 13, 56,
                    lit >> k & 1u ? C_ACC : C_KEY);
            w++;
        }
    }

    for (k = 0, w = 0; k < 27u; k++) {
        if (black(KEY0 + k))
            cv_rect(8 + (int32_t)w * 14 - 5, 0, 9, 34,
                    lit >> k & 1u ? C_ACC : C_DARK);
        else
            w++;
    }

    cv_blit(0, 162);
}

static void draw_status(int32_t oct, uint32_t ch)
{
    char s[24], *p = put(s, "OCT ");
    *p++ = oct < 0 ? '-' : '+';
    *p++ = (char)('0' + (oct < 0 ? -oct : oct));
    p = put(p, "  MIDI ");
    if (ch) {
        p = put(p, "CH ");
        put_u(p, ch);
    } else {
        put(p, "OMNI");
    }
    draw_text_box(0, 220, 240, &FONT_S, s, C_OFF, 1);
}

static void draw_midi(uint32_t src, uint32_t bpm10, uint32_t ext, uint32_t run)
{
    char s[40], *p = s;
    *p = 0;
    if (src) p = put(p, src == 2u ? "TRS IN  " : "USB IN  ");
    p = put(p, ext ? "SYNC " : run ? "PLAY " : "READY ");
    put_bpm(p, ext ? (bpm10 + 5u) / 10u * 10u : bpm10);
    draw_text_box(0, 146, 240, &FONT_S, s, run ? C_TXT : C_OFF, 1);
}

static void draw_global(void)
{
    char s[40], *p;
    lcd_fill(0, 66, 240, 154, C_BG);
    draw_text_box(0, 70, 240, &FONT_S, "GLOBAL SETTINGS", C_ACC, 1);

    p = put(s, "K1 MIDI CH   ");
    if (set.ch) put_u(p, set.ch);
    else put(p, "OMNI");
    draw_text_box(0, 94, 240, &FONT_S, s, C_TXT, 1);

    draw_text_box(0, 114, 240, &FONT_S,
                  set.sync_int ? "K2 SYNC  INTERNAL" : "K2 SYNC  AUTO", C_TXT, 1);

    p = put(s, "K3 TEMPO  ");
    put_u(p, set.tempo);
    draw_text_box(0, 134, 240, &FONT_S, s, C_TXT, 1);

    draw_text_box(0, 154, 240, &FONT_S,
                  set.click ? "K4 CLICK  ON" : "K4 CLICK  OFF", C_TXT, 1);

#if !BOARD_SMK37
    p = put(s, "SEL VIBE LINK  ");
    put(p, LINK_NAME[link_mode % 3u]);
    draw_text_box(0, 174, 240, &FONT_S, s, C_TXT, 1);
#endif
    draw_text_box(0, 196, 240, &FONT_S, "REC = TAP   GLO = BACK", C_OFF, 1);
}

/* ---- MIDI polling while the LCD DMA is running */
static uint32_t idle_ok;

static void app_idle(void)
{
    if (idle_ok) midi_poll(1);
}

static void app_main(void)
{
    uint32_t prev = 0, k, t_change = 0, dirty = 0;
    uint32_t lit_drawn = ~0u, note_drawn = ~0u, status_drawn = ~0u;
    uint32_t midi_drawn = ~0u, page = 0, page_drawn = ~0u;
    uint32_t controls_drawn = ~0u;
    uint8_t held[27] = {0};

#if BOARD_SMK37
    static const uint8_t WHITE[16] = {
        0, 2, 4, 6, 7, 9, 11, 12, 14, 16, 18, 19, 21, 23, 24, 26
    };
    uint8_t pad_note[16] = {0}, ext_note[FM1_NKEY] = {0};
    smk_pw_t wheel = {0};
    smk_pad_events = 1;
#endif

    set_load();
    midi_ch = set.ch;
    clk_tempo = set.tempo;
    clock_set_sync(set.sync_int);
    click_on = set.click;
    link_set(set.link);

    draw_head();

    for (;;) {
        uint32_t keys, down, up, rel, b, lit = 0, st;
        int32_t oct = (int8_t)set.oct, e;
        uint32_t base = (uint32_t)((int32_t)KEY0 + 12 * oct);

        if (mirror_poll()) {
            draw_head();
            lit_drawn = note_drawn = status_drawn = midi_drawn = page_drawn = ~0u;
            controls_drawn = ~0u;
        }

        if (backup_poll()) {
            platform_poll();
            continue;
        }

        platform_poll();
        clock_poll();

        if (link_mode == 2u) {
            int32_t o = oct;
            if (link_control(&o)) {
                draw_head();
                lit_drawn = note_drawn = status_drawn = midi_drawn = page_drawn = ~0u;
                controls_drawn = ~0u;
                prev = fm1_in.notes;
            }
            if (o != oct) {
                set.oct = (uint8_t)o;
                dirty = 1;
                t_change = fm1_ms;
            }
            set.link = link_mode;
            midi_poll(0);
            all_off();
            continue;
        }

        keys = fm1_in.notes;
        down = keys & ~prev;
        up = prev & ~keys;
        prev = keys;

        for (k = 0; k < 27u; k++) {
#if BOARD_SMK37
            uint32_t vel = fm1_in.key_vel[SMK_KEY_F3 + k];
#else
            uint32_t vel = 100;
#endif
            if (down >> k & 1u) {
                held[k] = (uint8_t)(base + k);
                key_note(1, held[k], vel);
            }
            if (up >> k & 1u)
                key_note(0, held[k], 0);
        }

#if BOARD_SMK37
        while ((e = smk_extkey_take()) >= 0) {
            uint32_t key = (uint32_t)e >> 8, vel = (uint32_t)e & 0x7Fu;
            if (key >= FM1_NKEY) continue;
            if (vel) {
                ext_note[key] = (uint8_t)(base + key - SMK_KEY_F3);
                key_note(1, ext_note[key], vel);
            } else if (ext_note[key]) {
                key_note(0, ext_note[key], 0);
                ext_note[key] = 0;
            }
        }

        while ((e = smk_pad_take()) >= 0) {
            uint32_t pad = ((uint32_t)e >> 8) & 15u;
            uint32_t vel = (uint32_t)e & 0x7Fu;
            uint32_t w = pad < 8u ? pad + 8u : pad - 8u;
            if (vel) {
                pad_note[pad] = (uint8_t)(base + WHITE[w]);
                key_note(1, pad_note[pad], vel);
            } else if (pad_note[pad]) {
                key_note(0, pad_note[pad], 0);
                pad_note[pad] = 0;
            }
        }

        wheel_q12 = smk_pw_bend(&wheel, fm1_in.wheel[0], fm1_ms);
#endif

        b = fm1_input_edges(&rel);
        link_buttons(b, rel);
        link_master();

        if (b & (1u << BTN_OCT_DOWN) && oct > -2) {
            set.oct = (uint8_t)(oct - 1);
            dirty = 1;
            t_change = fm1_ms;
        }
        if (b & (1u << BTN_OCT_UP) && oct < 2) {
            set.oct = (uint8_t)(oct + 1);
            dirty = 1;
            t_change = fm1_ms;
        }
        if (b & (1u << BTN_PLAY)) clock_toggle();
        if (b & (1u << BTN_GLO)) page ^= 1u;
        if (b & (1u << BTN_HOME)) page = 0;

        if ((e = link_enc_take(ENC_PRESETS)) != 0) {
            int32_t c = (int32_t)set.ch + e;
            set.ch = (uint8_t)(c < 0 ? 0 : c > 16 ? 16 : c);
            dirty = 1;
            t_change = fm1_ms;
            page_drawn = ~0u;
        }

        if (page == 0u) {
            int32_t c;
            uint32_t changed = 0;

            /* K1: step through oscillator shapes, including backwards. */
            if ((e = link_enc_take(ENC_KNOB1)) != 0) {
                c = ((int32_t)wave + e) % 4;
                if (c < 0) c += 4;
                wave = (uint8_t)c;
                changed = 1;
            }
            /* K2: filter brightness. */
            if ((e = link_enc_take(ENC_KNOB2)) != 0) {
                c = (int32_t)tone + e;
                tone = (uint8_t)(c < 0 ? 0 : c > 127 ? 127 : c);
                changed = 1;
            }
            /* K3: internal vibrato depth; it works without an external wheel. */
            if ((e = link_enc_take(ENC_KNOB3)) != 0) {
                c = (int32_t)vibrato + e;
                vibrato = (uint8_t)(c < 0 ? 0 : c > 127 ? 127 : c);
                changed = 1;
            }
            /* K4: release tail from a short pluck to a long lingering note. */
            if ((e = link_enc_take(ENC_KNOB4)) != 0) {
                c = (int32_t)release + e;
                release = (uint8_t)(c < 0 ? 0 : c > 127 ? 127 : c);
                changed = 1;
            }

            if (changed) {
                set.wave = wave;
                set.tone = tone;
                set.vibrato = vibrato;
                set.release = release;
                dirty = 1;
                t_change = fm1_ms;
                controls_drawn = ~0u;
            }
        }

        if (page == 1u) {
            int32_t c;
            uint32_t chg = 0;

            if ((e = link_enc_take(ENC_KNOB1)) != 0) {
                c = (int32_t)set.ch + e;
                set.ch = (uint8_t)(c < 0 ? 0 : c > 16 ? 16 : c);
                chg = 1;
            }
            if ((e = link_enc_take(ENC_KNOB2)) != 0) {
                set.sync_int = e > 0;
                clock_set_sync(set.sync_int);
                chg = 1;
            }
            if ((e = link_enc_take(ENC_KNOB3)) != 0) {
                c = (int32_t)set.tempo + e;
                set.tempo = (uint8_t)(c < 40 ? 40 : c > 240 ? 240 : c);
                clk_tempo = set.tempo;
                chg = 1;
            }
            if ((e = link_enc_take(ENC_KNOB4)) != 0) {
                set.click = e > 0;
                click_on = set.click;
                chg = 1;
            }
            if (b & (1u << BTN_REC)) {
                clock_tap();
                set.tempo = (uint8_t)clk_tempo;
                chg = 1;
            }
            if (b & (1u << BTN_SEL)) {
                link_set(link_mode + 1u);
                set.link = link_mode;
                chg = 1;
            }

            if (chg) {
                dirty = 1;
                t_change = fm1_ms;
                page_drawn = ~0u;
            }
            if (link_mode == 2u) {
                all_off();
                continue;
            }
        }

        midi_ch = set.ch;
        midi_poll(0);

        oct = (int8_t)set.oct;
        base = (uint32_t)((int32_t)KEY0 + 12 * oct);

        for (k = 0; k < NV; k++) {
            if (voice[k].gate && voice[k].note >= base && voice[k].note < base + 27u)
                lit |= 1u << (voice[k].note - base);
        }

        for (k = 0; k < 27u; k++)
            fm1_led_key(KEY_LED(k), lit >> k & 1u);

        fm1_led_key(BTN_OCT_DOWN, oct < 0);
        fm1_led_key(BTN_OCT_UP, oct > 0);
        fm1_led_key(BTN_GLO, page == 1u);

        {
            static uint32_t beat_seen, beat_t;
            if (clk_ui_beat != beat_seen) {
                beat_seen = clk_ui_beat;
                beat_t = fm1_ms;
            }
            fm1_led_key(BTN_PLAY, clk_run && fm1_ms - beat_t > 90u);
        }

#if BOARD_SMK37
        for (k = 0; k < 16u; k++) {
            uint32_t w = k < 8u ? k + 8u : k - 8u;
            uint32_t on = lit >> WHITE[w] & 1u;
            padled_set(k, on ? 90 : 4, on ? 60 : 2, on ? 128 : 8);
        }
        padled_flush();
#endif

        idle_ok = 1;

        if (page != (page_drawn & 0xFFu) || page_drawn == ~0u) {
            page_drawn = page;
            if (page == 1u) {
                draw_global();
            } else {
                lcd_fill(0, 66, 240, 154, C_BG);
                lit_drawn = note_drawn = midi_drawn = ~0u;
                controls_drawn = ~0u;
            }
        }

        if (page == 0u) {
            if (controls_drawn != ((uint32_t)wave | ((uint32_t)tone << 8) |
                                   ((uint32_t)vibrato << 16) | ((uint32_t)release << 24))) {
                controls_drawn = (uint32_t)wave | ((uint32_t)tone << 8) |
                                 ((uint32_t)vibrato << 16) | ((uint32_t)release << 24);
                draw_controls();
            }
            if (lit != lit_drawn) {
                lit_drawn = lit;
                draw_keys(lit);
            }
            if (last_note != note_drawn) {
                note_drawn = last_note;
                draw_note();
            }
            if ((st = midi_src | clock_bpm10() << 2 | (uint32_t)clk_ext() << 14 | clk_run << 15) != midi_drawn) {
                midi_drawn = st;
                draw_midi(midi_src, clock_bpm10(), (uint32_t)clk_ext(), clk_run);
            }
        }

        if ((st = (uint32_t)(oct + 2) | (uint32_t)set.ch << 4) != status_drawn) {
            status_drawn = st;
            draw_status(oct, set.ch);
        }

        idle_ok = 0;

        if (dirty && quiet() && !clk_run && fm1_ms - t_change > 2000u) {
            set_check();
            settings_save(&set, sizeof set);
            dirty = 0;
        }
    }
}
