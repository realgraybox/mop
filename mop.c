/*
 * Copyright (C) M. Glargaard, aka graybox
 *
 * This software is provided "as-is", without any express or implied
 * warranty. In no event will the authors be held liable for any damages
 * arising from the use of this software.
 *
 * Permission is granted to anyone to use this software for any purpose,
 * including commercial applications, and to alter it and redistribute it
 * freely, subject to the following restrictions:
 *
 * 1. The origin of this software must not be misrepresented; you must not
 *    claim that you wrote the original software. If you use this software
 *    in a product, an acknowledgment in the product documentation would
 *    be appreciated but is not required.
 *
 * 2. Altered source versions must be plainly marked as such, and must not
 *    be misrepresented as being the original software.
 *
 * 3. This notice may not be removed or altered from any source distribution.
 */

/*
 * mop.c
 *
 * Simple MIDI -> AdLib/OPL3 player using the Opal OPL3 emulator and
 * PulseAudio/PipeWire, OSS /dev/dsp or TinyALSA output.
 * 
 * # Single note
 * ./mop -b mop.bnk -p 1 -n 60 -d 1500
 * ./mop -r 00000101030F050001030F000000000001040D0700020400000001010000 -n 60 -d 1500
 * 
 * where p is program (instrument),  n note and d duration, r is the 30 byte instruction
 * 
 * # C major chord (C4, E4, G4)
 * ./mop -b mop.bnk -p 1 -n "60,64,67" -d 1500
 *
 * # G7 chord (G3, B3, D4, F4)
 * ./mop -b mop.bnk -p 1 -n "55,59,62,65" -d 1500
 *
 * # Raw hex with chord
 * ./mop -r 00000101030F050001030F000000000001040D0700020400000001010000 -n "60,64,67" -d 1500
 *
 * Usage:
 *     	mop song.mid [instruments.bnk|instruments.op3]
 *     	mop -b instruments.op3 song.mid
 *
 * Supports:
 *     	MIDI format 0/1/2, RIFF RMID
 *     	running status
 *     	note on/off
 *     	program change
 *     	controller 7  - volume
 *     	controller 11 - expression
 *     	controller 64 - sustain
 *     	controller 120/123 - all notes off
 *     	pitch bend
 *     	tempo
 *
 * Instrument bank:
 *     	Standard AdLib BNK format, or a Junglevision .op3 bank
 *     	(2- and 4-operator instruments, chosen by content, not name).
 *
 * opal:
 * 	   	https://github.com/RealBitdancer/opal (MIT)
 * mmidi (MIDI file parser):
 * 		https://github.com/realgraybox/mmidi v2 (zlib)
 * audio:
 * 		https://github.com/realgraybox/audio
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <signal.h>

#include "mmidi/mmidi.h"

#include "opal/opal.h"   /* opal/opal.c is built on its own, at -O2 (Makefile) */

typedef int Bits;

static Opal chip;

static void adlib_init(uint32_t rate) {
    opalInit(&chip, (int)rate);
}

static void adlib_write(uint32_t reg, uint8_t val) {
    opalWriteReg(&chip, (uint16_t)reg, val);
}

static void adlib_getsample(int16_t *buf, Bits n) {
    for (Bits i = 0; i < n; i++) {
        int16_t l, r;
        opalSample(&chip, &l, &r);
        buf[2 * i]     = l;
        buf[2 * i + 1] = r;
    }
}

//18 voices
#define BANK(v)    (((v) >= 9) << 8)
#define MODR(v, b) (BANK(v) + (b) + mod_base[(v) % 9])
#define CARR(v, b) (BANK(v) + (b) + car_base[(v) % 9])
#define CHR(v, b)  (BANK(v) + (b) + ((v) % 9))

#include "audio.h"

#if defined(__UCLIBC__) && (__GNUC__ < 4)
#define copysignf(x, y) ((float)copysign((double)(x), (double)(y)))
#endif

#define SAMPLE_RATE     48000	//44100
#define MAX_VOICES 		18
#define MAX_PROGRAMS    256
#define AUDIO_BUFFER    1024	//1024
#define PERC_BASE		163	// Percussion instruments start at this index in the bank
#define SYNTH_CHANNELS 	2	// physical output is always stereo

/*
 * One instrument, in OPL register values, whatever bank format it came
 * from. op[0], op[1] are the operators of the first channel (modulator,
 * carrier), op[2], op[3] those of the second channel of a 4-operator pair.
 * Each holds the values for registers 20h, 40h, 60h, 80h and E0h.
 * c0[] are the feedback/connection values (C0h) without the stereo bits.
 */
typedef struct {
    uint8_t op[4][5];
    uint8_t c0[2];
    uint8_t four_op;    /* 1: a 4-operator instrument (OPL3 only) */
    uint8_t perc_note;  /* drums: the note to play, 0 = the MIDI note */
} INSTRUMENT;

enum { R20, R40, R60, R80, RE0 };

typedef struct {
    INSTRUMENT inst[MAX_PROGRAMS];
    int count;              /* melodic programs: 0 .. count-1 */
    int16_t drum[128];      /* drum note -> index in inst[], -1 = none */
    int has_four_op;
} BANK;

typedef struct {
    int active;
    int released;
    int channel;
    int note;
    int velocity;
    unsigned long age;
    int prog;
    int four_op;            /* this voice uses its channel and channel + 3 */
} VOICE;

static BANK bank;
static VOICE voices[MAX_VOICES];
static uint8_t four_op_mask;    /* register 104h: pairs in 4-operator mode */

static uint8_t program[16];
static uint8_t volume[16];
static uint8_t expression[16];
static uint8_t sustain[16];
static uint8_t pan[16];	//0-127

static int pitch[16];

static unsigned long voice_age;

extern const unsigned char _binary_mop_bnk_start[];
extern const unsigned char _binary_mop_bnk_end[];

static int is_percussion_channel(int ch) {	// Helper to check if a channel is percussion
    return ch == 9; // MIDI channel 10
}

/*
 * OPL2 register operator bases.
 * For channel 0:
 *     modulator = 0
 *     carrier   = 3
 * Channel 1:
 *     modulator = 1
 *     carrier   = 4
 *
 * etc.
 */

static const uint8_t mod_base[9] = {
    0, 1, 2,
    8, 9, 10,
    16, 17, 18
};

static const uint8_t car_base[9] = {
    3, 4, 5,
    11, 12, 13,
    19, 20, 21
};

// Little/big endian helpers
static uint16_t le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// OPL instrument
/*
 * OPLREGS offsets inside each 13-byte BNK operator:
 *
 * 0  ksl
 * 1  multiple
 * 2  feedback
 * 3  attack
 * 4  sustain
 * 5  eg
 * 6  decay
 * 7  release
 * 8  total level
 * 9  am
 * 10 vib
 * 11 ksr
 * 12 con
 *
 * BNK:
 *
 * 0..1       percussion / voice
 * 2..14      modulator
 * 15..27     carrier
 * 28         mod waveform
 * 29         carrier waveform
 */

static uint8_t opl_reg20(const uint8_t *o) {
    return (uint8_t)(
        ((o[9]  ? 1 : 0) << 7) |
        ((o[10] ? 1 : 0) << 6) |
        ((o[5]  ? 1 : 0) << 5) |
        ((o[11] ? 1 : 0) << 4) |
        (o[1] & 0x0f));
}

static uint8_t opl_reg40(const uint8_t *o) {
    return (uint8_t)(((o[0] & 3) << 6) | (o[8] & 0x3f));
}

static uint8_t opl_reg60(const uint8_t *o) {
    return (uint8_t)(((o[3] & 0x0f) << 4) | (o[6] & 0x0f));
}

static uint8_t opl_reg80(const uint8_t *o) {
    return (uint8_t)(((o[4] & 0x0f) << 4) | (o[7] & 0x0f));
}

static uint8_t opl_regc0(const uint8_t *o) {
    /* BNK "con" is inverted:
     * 0    -> OPL connection bit 1
     * other -> OPL connection bit 0
     */
    return (uint8_t)(((o[2] & 7) << 1) | (o[12] ? 0 : 1));
}

/* a 30-byte BNK timbre (also the -r test instrument) as an INSTRUMENT */
static void bnk_to_instrument(const uint8_t *p, INSTRUMENT *in) {
    const uint8_t *o;
    int k;

    memset(in, 0, sizeof *in);
    for (k = 0; k < 2; k++) {
        o = p + 2 + 13 * k;
        in->op[k][R20] = opl_reg20(o);
        in->op[k][R40] = opl_reg40(o);
        in->op[k][R60] = opl_reg60(o);
        in->op[k][R80] = opl_reg80(o);
        in->op[k][RE0] = p[28 + k] & 7;
    }
    in->c0[0] = opl_regc0(p + 2);
}

// BNK
/*
 * Standard AdLib BNK:
 *
 * header:
 *     1  major
 *     1  minor
 *     6  "ADLIB-"
 *     2  numUsed
 *     2  numInstruments
 *     4  offsetName
 *     4  offsetData
 *     8  reserved
 *
 * name entry:
 *     2  index
 *     1  flags
 *     9  name
 *
 * packed timbre:
 *     2  percussive / voice
 *    13  modulator OPLREGS
 *    13  carrier OPLREGS
 *     1  modulator waveform
 *     1  carrier waveform
 *
 * total = 30 bytes.
 *
 * Drums: the drum for note n (35..81) is instrument PERC_BASE + n - 35;
 * other notes play the first drum.
 */

#define BNK_HEADER_SIZE 28
#define BNK_NAME_SIZE   12
#define BNK_INST_SIZE   30

static int load_bnk_memory(const uint8_t *buf, size_t size) {
    const uint8_t *hdr;
    const uint8_t *names;
    const uint8_t *data;
    uint16_t num_instruments;
    uint32_t offset_name;
    uint32_t offset_data;
    size_t names_size;
    size_t data_size;
    size_t i;
    int count = 0;
    int n;

    if (size < BNK_HEADER_SIZE)
        return -1;

    hdr = buf;

    if (memcmp(hdr + 2, "ADLIB-", 6) != 0)
        return -1;

    num_instruments = le16(hdr + 10);
    offset_name = le32(hdr + 12);
    offset_data = le32(hdr + 16);

    names_size = (size_t)num_instruments * BNK_NAME_SIZE;
    data_size = (size_t)num_instruments * BNK_INST_SIZE;

    if ((size_t)offset_name > size ||
        names_size > size - (size_t)offset_name)
        return -1;

    if ((size_t)offset_data > size ||
        data_size > size - (size_t)offset_data)
        return -1;

    names = buf + offset_name;
    data = buf + offset_data;

    memset(&bank, 0, sizeof bank);
    for (i = 0; i < num_instruments && count < MAX_PROGRAMS; i++) {
        const uint8_t *entry;
        uint16_t midi_index;
        entry = names + i * BNK_NAME_SIZE;
        midi_index = le16(entry);

        if (midi_index >= num_instruments)
            continue;

        // HMI version 0.0 banks such as melodic.bnk have valid instruments with flags == 0
        if ((hdr[0] == 0 && hdr[1] == 0) || entry[2] != 0) {
            bnk_to_instrument(data + (size_t)midi_index * BNK_INST_SIZE, &bank.inst[count]);
            count++;
        }
    }
    bank.count = count;
    for (n = 0; n < 128; n++) {
        int prog = n >= 35 && n <= 81 ? PERC_BASE + n - 35 : PERC_BASE;
        bank.drum[n] = (int16_t)(prog < count ? prog : 0);
    }
    return count ? 0 : -1;
}

// OP3
/*
 * Junglevision patch file (.op3), as written by the Windows 9x OPL3
 * drivers and OPL3 Bank Editor:
 *
 * header:
 *    32  "Junglevision Patch File\x1a", zero padded
 *     2  melodic count
 *     2  percussion count
 *     2  first melodic program
 *     2  first drum note
 *
 * then the melodic and the percussion records, 24 bytes each:
 *     1  0 = 2-operator, 1 = 4-operator
 *     1  drums: the note to play the drum at
 *     5  operator 1: 20h, 40h, 60h, 80h, E0h
 *     1  C0h of the first channel (feedback, connection 1)
 *     5  operator 2
 *     5  operator 3
 *     1  C0h of the second channel (connection 2)
 *     5  operator 4
 *
 * Melodic program p is record p - first melodic; the drum for note n is
 * percussion record n - first drum note. In mop's bank the melodic
 * programs are 0..127 and the drums follow from 128.
 */

#define OP3_HEADER_SIZE 40
#define OP3_INST_SIZE   24

static void op3_to_instrument(const uint8_t *p, INSTRUMENT *in) {
    memset(in, 0, sizeof *in);
    memcpy(in->op[0], p + 2, 5);
    in->c0[0] = p[7] & 0x0f;
    memcpy(in->op[1], p + 8, 5);
    memcpy(in->op[2], p + 13, 5);
    in->c0[1] = p[18] & 0x0f;
    memcpy(in->op[3], p + 19, 5);
    in->four_op = p[0] == 1;
    in->perc_note = p[1] & 0x7f;
}

static int load_op3_memory(const uint8_t *buf, size_t size) {
    static const char magic[] = "Junglevision Patch File\x1a";
    unsigned melodic, percussion, first_melodic, first_drum, i;
    const uint8_t *p;

    if (size < OP3_HEADER_SIZE || memcmp(buf, magic, sizeof magic - 1) != 0)
        return -1;

    melodic = le16(buf + 32);
    percussion = le16(buf + 34);
    first_melodic = le16(buf + 36);
    first_drum = le16(buf + 38);

    if (first_melodic + melodic > 128 || first_drum + percussion > 128 ||
        (size - OP3_HEADER_SIZE) / OP3_INST_SIZE < melodic + percussion)
        return -1;

    memset(&bank, 0, sizeof bank);
    memset(bank.drum, 0xff, sizeof bank.drum);      /* -1: no drum */

    p = buf + OP3_HEADER_SIZE;
    for (i = 0; i < melodic; i++, p += OP3_INST_SIZE)
        op3_to_instrument(p, &bank.inst[first_melodic + i]);
    for (i = 0; i < percussion; i++, p += OP3_INST_SIZE) {
        op3_to_instrument(p, &bank.inst[128 + first_drum + i]);
        bank.drum[first_drum + i] = (int16_t)(128 + first_drum + i);
    }
    for (i = 0; i < MAX_PROGRAMS; i++)
        bank.has_four_op |= bank.inst[i].four_op;

    bank.count = 128;
    return melodic + percussion ? 0 : -1;
}

static int load_bank_memory(const uint8_t *buf, size_t size) {
    if (load_op3_memory(buf, size) == 0)
        return 0;
    return load_bnk_memory(buf, size);
}

static int load_bank(const char *filename) {
    FILE *fp;
    uint8_t *buf;
    long len;
    int ret;
    fp = fopen(filename, "rb");
    if (!fp) {
        perror(filename);
        return -1;
    }
    if (fseek(fp, 0, SEEK_END) < 0) {
        fclose(fp);
        return -1;
    }
    len = ftell(fp);
    if (len < 0) {
        fclose(fp);
        return -1;
    }
    rewind(fp);
    buf = malloc((size_t)len);
    if (!buf) {
        fclose(fp);
        return -1;
    }
    if (fread(buf, 1, (size_t)len, fp) != (size_t)len) {
        free(buf);
        fclose(fp);
        return -1;
    }
    fclose(fp);
    ret = load_bank_memory(buf, (size_t)len);
    free(buf);
    return ret;
}

static int pan_to_stereo_mode(uint8_t pan_val) {
    if (pan_val < 48)
        return 1; // left only
    if (pan_val > 80)
        return 2; // right only
    return 3;     // center (both)
}

/* registers of operator k (0..3) of a voice: operators 2 and 3 are the
   modulator and carrier of the second channel of the pair (voice + 3) */
static unsigned op_reg(int voice, int k, unsigned reg) {
    int ch = voice + (k >= 2 ? 3 : 0);
    return BANK(ch) + reg + ((k & 1) ? car_base : mod_base)[ch % 9];
}

static void load_opl_instrument(int voice, int prog, int channel) {
    static const uint8_t regs[5] = { 0x20, 0x40, 0x60, 0x80, 0xe0 };
    const INSTRUMENT *in;
    int k, r, n, mode;
    uint8_t stereo = 0;

    if (prog < 0 || prog >= MAX_PROGRAMS)
        prog = 0;
    in = &bank.inst[prog];
    n = voices[voice].four_op ? 4 : 2;

    for (k = 0; k < n; k++)
        for (r = 0; r < 5; r++)
            adlib_write(op_reg(voice, k, regs[r]), in->op[k][r]);

    // Add stereo select bits based on channel pan
    mode = pan_to_stereo_mode(pan[channel]);
    if (mode & 1) stereo |= 0x10; // left
    if (mode & 2) stereo |= 0x20; // right
    adlib_write(CHR(voice, 0xc0), (in->c0[0] & 0x0f) | stereo);
    if (n == 4)
        adlib_write(CHR(voice + 3, 0xc0), (in->c0[1] & 0x0f) | stereo);
}

// OPL note frequency
static void note_frequency(int note, int bend, int *fnum, int *block) {
    double semitones;
    double freq;
    int b;
    int f;

    semitones = ((double)note - 69.0) / 12.0;

    // Pitch bend range = +/- 2 semitones
    semitones += ((double)bend / 8192.0) * (2.0 / 12.0);
    freq = 440.0 * pow(2.0, semitones);

	// opl frequency:  f = fnum * 2^block * INTFREQU / 2^20
    // Choose the lowest block that gives a valid 10-bit fnum
    b = 0;

    for (;;) {
        double x;
        x = freq * 1048576.0 / (49715.9027777778 * (double)(1 << b));
        f = (int)(x + 0.5);
        if (f <= 1023 || b >= 7)
            break;

        b++;
    }

    if (f < 0)
        f = 0;

    if (f > 1023)
        f = 1023;

    *fnum = f;
    *block = b;
}

/* the note a voice sounds at: drums with a fixed note (.op3) use it */
static int voice_pitch_note(int voice) {
    const INSTRUMENT *in = &bank.inst[voices[voice].prog];
    if (is_percussion_channel(voices[voice].channel) && in->perc_note)
        return in->perc_note;
    return voices[voice].note;
}

static void opl_note(int voice, int note, int bend, int on) {
    int fnum;
    int block;

    note_frequency(note, bend, &fnum, &block);
    adlib_write(CHR(voice, 0xa0), fnum & 0xff);
    adlib_write(CHR(voice, 0xb0), ((fnum >> 8) & 3) | ((block & 7) << 2) | (on ? 0x20 : 0));
}

static void voice_key(int voice, int on) {
    opl_note(voice, voice_pitch_note(voice), pitch[voices[voice].channel], on);
}

/*
 * Which operators are heard (carriers), as a bit mask of op[]:
 *   2-op:  connection 0: FM, op 1 -> op 2      carrier 2
 *          connection 1: AM, op 1 + op 2       carriers 1, 2
 *   4-op (connection of the first channel, of the second):
 *          0,0: 1 -> 2 -> 3 -> 4               carrier 4
 *          1,0: 1 + (2 -> 3 -> 4)              carriers 1, 4
 *          0,1: (1 -> 2) + (3 -> 4)            carriers 2, 4
 *          1,1: 1 + (2 -> 3) + 4               carriers 1, 3, 4
 */
static unsigned carriers(const INSTRUMENT *in, int four_op) {
    static const uint8_t four[4] = { 0x8, 0x9, 0xa, 0xd };
    int c1 = in->c0[0] & 1, c2 = in->c0[1] & 1;
    if (four_op)
        return four[c1 | c2 << 1];
    return c1 ? 0x3 : 0x2;
}

// Volume
static void set_volume(int voice) {
    const INSTRUMENT *in;
    unsigned mask;
    int amp, k;

    in = &bank.inst[voices[voice].prog];

    if (is_percussion_channel(voices[voice].channel)) {
        // Percussion: ignore channel volume/expression, use velocity only,
        // with a slight boost to match melodic instruments.
        int vel = voices[voice].velocity; // 0..127
        // Map 1..127 -> ~64..127 to keep drums present even at low velocity
        amp = 60 + (vel * 63) / 127;
    } else {
        amp = volume[voices[voice].channel];
        amp = amp * expression[voices[voice].channel] / 127;
        amp = amp * voices[voice].velocity / 127;
    }

    // Convert amplitude to additional TL attenuation on every carrier
    mask = carriers(in, voices[voice].four_op);
    for (k = 0; k < 4; k++) {
        int level;
        if (!(mask & (1u << k)))
            continue;
        level = in->op[k][R40] & 63;
        level += (127 - amp) * 63 / 127;
        if (level > 63)
            level = 63;
        adlib_write(op_reg(voice, k, 0x40), (in->op[k][R40] & 0xc0) | level);
    }
}

// Voices
static int find_voice(int channel, int note) {
    int i;

    for (i = 0; i < MAX_VOICES; i++) {
        if (voices[i].active &&
            voices[i].channel == channel &&
            voices[i].note == note)
            return i;
    }
    return -1;
}

static void voice_free(int v) {
    voice_key(v, 0);
    voices[v].active = 0;
    voices[v].released = 0;
    voices[v].age = ++voice_age;   // age now = time of release
}

/*
 * 4-operator voices. OPL3 pairs channel c with c + 3 for c = 0, 1, 2 of
 * each register bank (channels 0-2 and 9-11 here). While a pair is in
 * 4-operator mode (its bit in 104h) the voice lives in its first channel;
 * the second channel belongs to that voice.
 */
static int pair_first(int ch) {
    int i = ch % 9;
    return i < 3 ? ch : i < 6 ? ch - 3 : -1;
}

static unsigned pair_bit(int first) {
    return 1u << ((first >= 9 ? 3 : 0) + first % 9);
}

static void set_four_op(int first, int on) {
    uint8_t m = on ? four_op_mask | pair_bit(first) : four_op_mask & ~pair_bit(first);
    if (m != four_op_mask) {
        four_op_mask = m;
        adlib_write(0x104, m);
    }
}

/* the voice that has channel ch: the pair's first channel in 4-op mode */
static int channel_owner(int ch) {
    int first = pair_first(ch);
    if (first >= 0 && (four_op_mask & pair_bit(first)))
        return first;
    return ch;
}

/* 1 if voice a should be taken before voice b: silent first (longest
   silent), then sustain-held ones, then the oldest */
static int take_before(int a, int b) {
    if (voices[a].active != voices[b].active)
        return !voices[a].active;
    if (!voices[a].active)
        return voices[a].age < voices[b].age;
    if (voices[a].released != voices[b].released)
        return voices[a].released > voices[b].released;
    return voices[a].age < voices[b].age;
}

static void take(int v) {
    if (voices[v].active)
        voice_free(v);
}

static int alloc_voice(int four_op) {
    int i, best = -1;

    if (four_op) {
        /* a pair: judged by the more recently used of its two channels */
        static const int firsts[6] = { 0, 1, 2, 9, 10, 11 };
        int best_keep = -1;
        for (i = 0; i < 6; i++) {
            int a = channel_owner(firsts[i]), b = channel_owner(firsts[i] + 3);
            int keep = take_before(a, b) ? b : a;   /* the one we'd rather keep */
            if (best < 0 || take_before(keep, best_keep)) {
                best = firsts[i];
                best_keep = keep;
            }
        }
        take(channel_owner(best));
        take(channel_owner(best + 3));
        voices[best + 3].active = 0;
        set_four_op(best, 1);
        return best;
    }

    /* with 4-op instruments in the bank, keep pairs free for them while
       the six channels outside pairs (6-8, 15-17) have room */
    int spare = 0;
    if (bank.has_four_op)
        for (i = 0; i < MAX_VOICES; i++)
            if (pair_first(i) < 0 && !voices[i].active)
                spare = 1;
    for (i = 0; i < MAX_VOICES; i++) {
        int v = channel_owner(i);
        if (spare && pair_first(i) >= 0)
            continue;
        if (best < 0 || take_before(v, best))
            best = v;
    }

    // debug
    // if (voices[best].active) fprintf(stderr, "steal voice %d\n", best);

    take(best);
    if (voices[best].four_op) {
        /* the pair goes back to two 2-op channels: hand out its first */
        voices[best].four_op = 0;
        set_four_op(best, 0);
    }
    return best;
}

static void note_on(int channel, int note, int velocity) {
    int v;
    int prog;
    int four_op;

    v = find_voice(channel, note);

    if (v >= 0) {
        voice_key(v, 0);
        voices[v].active = 0;
    }

	if (is_percussion_channel(channel)) {
		// Ignore program[channel]
		prog = bank.drum[note & 127];
        if (prog < 0)
            return;         // no drum for this note in the bank
    } else {
        prog = program[channel];
    }
    if (prog >= MAX_PROGRAMS)
        prog = 0;

    four_op = bank.inst[prog].four_op;
    v = alloc_voice(four_op);

    voices[v].active = 1;
    voices[v].released = 0;
    voices[v].channel = channel;
    voices[v].note = note;
    voices[v].velocity = velocity;
    voices[v].age = ++voice_age;
    voices[v].prog = prog;
    voices[v].four_op = four_op;

    load_opl_instrument(v, prog, channel);
    set_volume(v);
    voice_key(v, 1);
}

static void note_off(int channel, int note) {
    int v;
    v = find_voice(channel, note);

    if (v < 0)
        return;

    if (sustain[channel] >= 64) {
        voices[v].released = 1;
        return;
    }
    voice_key(v, 0);
    voices[v].active = 0;
}

static void release_sustain(int channel) {
    int i;

    for (i = 0; i < MAX_VOICES; i++) {
        if (voices[i].active && voices[i].channel == channel && voices[i].released) {
            voice_key(i, 0);
            voices[i].active = 0;
        }
    }
}

static void all_notes_off(int channel) {
    int i;
    for (i = 0; i < MAX_VOICES; i++) {
        if (voices[i].active && voices[i].channel == channel) {
            voice_key(i, 0);
            voices[i].active = 0;
        }
    }
}

static void set_pitch(int channel, int value) {
    int i;
    pitch[channel] = value - 8192;
    for (i = 0; i < MAX_VOICES; i++) {
        if (voices[i].active && voices[i].channel == channel) {
            voice_key(i, 1);
        }
    }
}

/* one channel message from mmidi: status 0x80..0xEF, data bytes d1, d2 */
static void process_event(int status, int d1, int d2) {
    int ch = status & 15;

    switch (status & 0xf0) {
    case 0x90:
        if (d2)
            note_on(ch, d1, d2);
        else
            note_off(ch, d1);
        break;
    case 0x80:
        note_off(ch, d1);
        break;
    case 0xc0:
        if (!is_percussion_channel(ch)) {
            program[ch] = (uint8_t)d1;
            if (program[ch] >= bank.count)
                program[ch] = 0;
        }
        break;
    case 0xb0:
        switch (d1) {
        case 7:  volume[ch] = (uint8_t)d2; break;
        case 10: pan[ch] = (uint8_t)d2; break;
        case 11: expression[ch] = (uint8_t)d2; break;
        case 64:
            sustain[ch] = (uint8_t)d2;
            if (d2 < 64)
                release_sustain(ch);
            break;
        case 120:
        case 123:
            all_notes_off(ch);
            break;
        }
        break;
    case 0xe0:
        set_pitch(ch, d1 | (d2 << 7));   /* 0..16383 */
        break;
    }
}

// Initial state
static void init_state(void) {
    int i;

    memset(voices, 0, sizeof(voices));
    four_op_mask = 0;

    for (i = 0; i < 16; i++) {
        program[i] = 0;
        volume[i] = 127;
        expression[i] = 127;
        sustain[i] = 0;
        pitch[i] = 0;
        pan[i] = 64; // default center
    }
}

static volatile sig_atomic_t stop_requested;

/*
 * -w file: write a 16-bit stereo WAV file instead of playing, as fast as
 * the machine renders. The sizes in the header are filled in at the end;
 * on a pipe or /dev/null they stay at their maximum.
 */
static FILE *wav_fp;
static uint32_t wav_bytes;

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void wav_header(uint32_t data_bytes) {
    uint8_t h[44];
    memcpy(h, "RIFF\0\0\0\0WAVEfmt \x10\0\0\0\x01\0\x02\0", 24);
    put32(h + 24, SAMPLE_RATE);
    put32(h + 28, SAMPLE_RATE * 4);
    memcpy(h + 32, "\x04\0\x10\0data", 8);
    put32(h + 40, data_bytes);
    put32(h + 4, data_bytes + 36 < data_bytes ? 0xffffffffu : data_bytes + 36);
    fwrite(h, 1, sizeof h, wav_fp);
}

static int output_open(const char *wav) {
    if (!wav)
        return audio_init(SAMPLE_RATE, 2);
    wav_fp = !strcmp(wav, "-") ? stdout : fopen(wav, "wb");
    if (!wav_fp) {
        perror(wav);
        return -1;
    }
    wav_header(0xffffffffu - 36);
    return 0;
}

static int output_write(const int16_t *buf, int frames) {
    size_t i, n = (size_t)frames * 2;
    uint8_t le[AUDIO_BUFFER * 4];

    if (!wav_fp)
        return audio_write(buf, frames);
    for (i = 0; i < n; i++) {           /* WAV is little-endian */
        le[2 * i] = (uint8_t)buf[i];
        le[2 * i + 1] = (uint8_t)((uint16_t)buf[i] >> 8);
    }
    if (fwrite(le, 2, n, wav_fp) != n)
        return -1;
    wav_bytes += (uint32_t)(n * 2);
    return frames;
}

static void output_close(int drop) {
    if (!wav_fp) {
        if (drop)
            audio_drop();
        else
            audio_close();
        return;
    }
    if (wav_fp != stdout && fseek(wav_fp, 0, SEEK_SET) == 0)
        wav_header(wav_bytes);
    if (wav_fp != stdout)
        fclose(wav_fp);
    wav_fp = NULL;
}

static void on_signal(int sig) {
    (void)sig;
    stop_requested = 1;
}

static void render_samples(uint64_t samples) {
    while (samples && !stop_requested) {
        int16_t buffer[AUDIO_BUFFER * 2];
        size_t n = samples > AUDIO_BUFFER ? AUDIO_BUFFER : (size_t)samples;

        adlib_getsample(buffer, n);
        if (output_write(buffer, (int)n) < 0) {
            perror(wav_fp ? "write" : "audio_write");
            output_close(1);
            exit(1);
        }
        samples -= n;
    }
}

static void reset_channels(void) {
    int i;
    for (i = 0; i < MAX_VOICES; i++)
        if (voices[i].active)
            voice_free(i);   // keys off + clears the voice as in the allocator
    init_state();            // program/volume/expression/sustain/pitch/pan back to defaults
    adlib_write(0x104, 0);   // no 4-operator pairs
}

static void render_until(double seconds, uint64_t *rendered) {
    uint64_t target = (uint64_t)(seconds * SAMPLE_RATE + 0.5);
    if (target > *rendered) {
        render_samples(target - *rendered);
        *rendered = target;
    }
}

/* play the events mmidi parsed: times are in seconds with tempo applied */
static void play(mm_synth *song) {
    uint64_t rendered = 0;
    int i, n = mm_event_count(song);
    mm_event e;

    for (i = 0; i < n && !stop_requested; i++) {
        if (mm_get_event(song, i, &e) < 0)
            break;
        render_until(e.time, &rendered);
        if (e.status == 0xfe)            /* format 2: next sequence starts */
            reset_channels();
        else if (e.status < 0xf0)        /* 0xff = tempo, already applied */
            process_event(e.status, e.d1, e.d2);
    }
    render_until(mm_song_length(song), &rendered);   /* to the end-of-track */
    render_samples((uint64_t)SAMPLE_RATE * 2);       /* release tails */
}

static int parse_note_list(const char *str, int *notes, int max_notes) {
    int count = 0;
    while (*str && count < max_notes) {
        while (*str == ',' || *str == ' ') str++; // skip separators
        if (!*str) break;

        char *end;
        long val = strtol(str, &end, 10);
        if (end == str) break; // no digit found

        notes[count++] = (int)val;
        str = end;
    }
    return count;
}

/* test mode: bank.inst[0] played on MIDI channel 1 at full volume and
   velocity, held for duration_ms, then 500 ms of release */
static void test_play_notes(const int *notes, int note_count, int duration_ms) {
    int i;

    init_state();
    for (i = 0; i < note_count; i++)
        note_on(0, notes[i], 127);
    render_samples((uint64_t)duration_ms * SAMPLE_RATE / 1000);
    for (i = 0; i < note_count; i++)
        note_off(0, notes[i]);
    render_samples((uint64_t)500 * SAMPLE_RATE / 1000);
}

static int parse_hex_byte(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_raw_hex(const char *str, uint8_t out[30]) {
    if (strlen(str) < 60) return -1;
    for (int i = 0; i < 30; i++) {
        int hi = parse_hex_byte(str[i * 2]);
        int lo = parse_hex_byte(str[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

static void usage(const char *argv0) {
    fprintf(stderr,
        "usage: %s song.mid [bank.bnk|bank.op3]\n"
        "       %s [-b bank.bnk|.op3] [-w out.wav] song.mid\n"
        "       %s [-b bank.bnk|.op3] [-w out.wav] -p prog [-n note[,note...]] [-d ms]\n"
        "       %s [-w out.wav] -r hex60 [-n note[,note...]] [-d ms]\n"
        "  -w file  write a WAV file (- = stdout) instead of playing\n",
        argv0, argv0, argv0, argv0);
}

static int load_builtin_bank(void) {
    size_t size = (size_t)(_binary_mop_bnk_end - _binary_mop_bnk_start);
    return load_bnk_memory(_binary_mop_bnk_start, size);
}

static void finish_audio(void) {
    output_close(stop_requested);   /* Ctrl-C: stop now, don't play out the buffer */
}

// Main
int main(int argc, char **argv) {
    int chord_notes[MAX_VOICES];
    int chord_count = 0;
    int test_mode = 0;
    int test_note = 60;        // Default Middle C (C4)
    int test_duration = 1000;  // 1 second sustain
    int test_prog = -1;
    const char *bnk_file = NULL;
    const char *wav_file = NULL;
    const char *files[2];
    int nfiles = 0;
    uint8_t raw_data[30];
    int have_raw = 0;
    struct sigaction sa;
    int i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) {
            const char *arg = argv[++i];
            if (strchr(arg, ',')) {
                chord_count = parse_note_list(arg, chord_notes, MAX_VOICES);
            } else {
                test_note = atoi(arg);
                chord_count = 0; // Single note mode
            }
            test_mode = 1;
        } else if (!strcmp(argv[i], "-d") && i + 1 < argc) {
            test_duration = atoi(argv[++i]);
            test_mode = 1;
        } else if (!strcmp(argv[i], "-p") && i + 1 < argc) {
            test_prog = atoi(argv[++i]);
            test_mode = 1;
        } else if (!strcmp(argv[i], "-w") && i + 1 < argc) {
            wav_file = argv[++i];
        } else if (!strcmp(argv[i], "-b") && i + 1 < argc) {
            bnk_file = argv[++i];
        } else if (!strcmp(argv[i], "-r") && i + 1 < argc) {
            if (parse_raw_hex(argv[++i], raw_data) < 0) {
                fprintf(stderr, "Invalid hex string (must be 60 hex characters for 30 bytes)\n");
                return 1;
            }
            have_raw = 1;
            test_mode = 1;
        } else if (argv[i][0] == '-' || nfiles == 2) {
            usage(argv[0]);
            return 1;
        } else {
            files[nfiles++] = argv[i];
        }
    }

    if (test_mode ? nfiles != 0 : (nfiles < 1 || (nfiles == 2 && bnk_file))) {
        usage(argv[0]);
        return 1;
    }
    if (!test_mode && nfiles == 2)
        bnk_file = files[1];

    if (!have_raw) {
        if (bnk_file ? load_bank(bnk_file) < 0 : load_builtin_bank() < 0) {
            fprintf(stderr, "Could not load bank %s\n", bnk_file ? bnk_file : "(built-in)");
            return 1;
        }
    }

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sa.sa_flags = SA_RESETHAND;     /* a second Ctrl-C kills at once */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (test_mode) {
        INSTRUMENT inst;

        if (have_raw) {
            bnk_to_instrument(raw_data, &inst);
        } else if (test_prog >= 0 && test_prog < bank.count) {
            inst = bank.inst[test_prog];
        } else {
            fprintf(stderr, "Program %d not in bank %s (0..%d); use -p or -r\n",
                    test_prog, bnk_file ? bnk_file : "(built-in)", bank.count - 1);
            return 1;
        }
        if (output_open(wav_file) < 0) {
            fprintf(stderr, wav_file ? "Unable to open %s\n" : "Unable to initialize audio\n", wav_file);
            return 1;
        }
        adlib_init(SAMPLE_RATE);
        adlib_write(0x105, 0x01); // OPL3 mode

        memset(&bank, 0, sizeof bank);
        bank.inst[0] = inst;
        bank.count = 1;
        bank.has_four_op = inst.four_op;
        if (chord_count > 0)
            test_play_notes(chord_notes, chord_count, test_duration);
        else
            test_play_notes(&test_note, 1, test_duration);

        finish_audio();
        return 0;
    }

    /* MIDI file: format 0/1/2, RIFF RMID, MacBinary and text-damaged files
       are all handled by mmidi. Only its parser is used: mop never calls
       mm_render(), so mmidi's synthesizer is dropped by --gc-sections. */
    mm_synth *song = mm_create(SAMPLE_RATE);
    if (!song || mm_load_file(song, files[0]) < 0) {
        fprintf(stderr, "Could not load MIDI file %s\n", files[0]);
        mm_free(song);
        return 1;
    }

    if (output_open(wav_file) < 0) {
        fprintf(stderr, wav_file ? "Unable to open %s\n" : "Unable to initialize audio\n", wav_file);
        mm_free(song);
        return 1;
    }

    init_state();
    adlib_init(SAMPLE_RATE);
    adlib_write(0x105, 0x01);

    play(song);

    finish_audio();
    mm_free(song);
    return 0;
}
