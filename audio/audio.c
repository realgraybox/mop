/*
 * Copyright (C) 2026 M. Glargaard, aka graybox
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
 //audio.c
#define _XOPEN_SOURCE 500
#define _POSIX_C_SOURCE 200809L

#include "audio.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#if defined(AUDIO_HAVE_OSS) || defined(AUDIO_HAVE_TINYALSA)
	#include <stdlib.h>
#endif
#ifdef AUDIO_HAVE_OSS
	#include <sys/ioctl.h>
	#include <sys/soundcard.h>
#endif
#ifdef AUDIO_HAVE_TINYALSA
	#include "asoundlib.h"
#endif
#ifdef AUDIO_HAVE_PULSE
	#include <poll.h>
	#include <stdlib.h>
	#include <sys/socket.h>
	#include <sys/un.h>
	#include <time.h>
#endif

//at main.c compile time include pcm.c (and pcm.h)
//and audio.c

static enum audio_backend current_backend = AUDIO_BACKEND_NONE;

static int audio_rate;
static int audio_channels;

#ifdef AUDIO_HAVE_OSS
static int oss_fd = -1;
static int oss_frag_bytes;          /* fragment size the driver uses (0 = unknown) */
static long long oss_written;       /* bytes written to the device since it was set up */

/*
 * Fragments to ask the OSS driver for: 0xMMMMSSSS = MMMM fragments of 2^SSSS
 * bytes. 16 x 4096 bytes is 16 x 21 ms at 48 kHz stereo. Some drivers choose
 * huge fragments by themselves (seen: ALSA's OSS emulation on Intel HDA, 32 x
 * 512 ms) and only count a fragment as queued once it is full. It is only a
 * request; drivers may round it (the same driver then gave 16 x 128 ms) or
 * ignore it.
 */
#ifndef AUDIO_OSS_FRAGMENT
#define AUDIO_OSS_FRAGMENT 0x0010000C
#endif
#endif

#ifdef AUDIO_HAVE_TINYALSA
static struct pcm *tiny_pcm;
#endif

#ifdef AUDIO_HAVE_OSS
static int audio_init_oss(int rate, int channels);
static int audio_write_oss(const int16_t *pcm, int frames);
static int audio_queued_oss(void);
static void audio_close_oss(int drain);
#endif

#ifdef AUDIO_HAVE_TINYALSA
static int audio_init_tinyalsa(int rate, int channels);
static int audio_write_tinyalsa(const int16_t *pcm, int frames);
static int audio_queued_tinyalsa(void);
static void audio_close_tinyalsa(int drain);
#endif

#if defined(AUDIO_HAVE_OSS) || defined(AUDIO_HAVE_TINYALSA)
static int rs_to_caller(long long device_frames);
#endif

#ifdef AUDIO_HAVE_PULSE
static int audio_init_pulse(int rate, int channels);
static int audio_write_pulse(const int16_t *pcm, int frames);
static int audio_queued_pulse(void);
static int audio_fragment_pulse(void);
static void audio_close_pulse(int drain);
#endif

enum audio_backend audio_get_backend(void) {
    return current_backend;
}

int audio_fragment_frames(void) {
#ifdef AUDIO_HAVE_OSS
    if (current_backend == AUDIO_BACKEND_OSS && audio_channels > 0)
        return rs_to_caller(oss_frag_bytes / (audio_channels * (int)sizeof(int16_t)));
#endif
#ifdef AUDIO_HAVE_PULSE
    if (current_backend == AUDIO_BACKEND_PULSE && audio_channels > 0)
        return audio_fragment_pulse();
#endif
    return 0;
}

int audio_init_backend(enum audio_backend backend, int rate, int channels) {
    if (rate <= 0 || channels <= 0)
        return -1;

    audio_close();
#ifdef AUDIO_HAVE_PULSE
    if (backend == AUDIO_BACKEND_PULSE)
        return audio_init_pulse(rate, channels);
#endif
#ifdef AUDIO_HAVE_OSS
    if (backend == AUDIO_BACKEND_OSS)
        return audio_init_oss(rate, channels);
#endif
#ifdef AUDIO_HAVE_TINYALSA
    if (backend == AUDIO_BACKEND_TINYALSA)
        return audio_init_tinyalsa(rate, channels);
#endif
    return -1;
}

int audio_init(int rate, int channels) {
    /*
     * Choose the desired policy here. This version tries the shared
     * sound server (PulseAudio / PipeWire) first, then OSS, then
     * TinyALSA. The last two take the device exclusively.
     */
#ifdef AUDIO_HAVE_PULSE
    if (audio_init_backend(AUDIO_BACKEND_PULSE, rate, channels) == 0)
        return 0;
#endif
#if defined(AUDIO_HAVE_PULSE) && (defined(AUDIO_HAVE_OSS) || defined(AUDIO_HAVE_TINYALSA))
    fprintf(stderr, "Audio: sound server unavailable; trying device\n");
#endif
#ifdef AUDIO_HAVE_OSS
    if (audio_init_backend(AUDIO_BACKEND_OSS, rate, channels) == 0)
        return 0;
#endif
#if defined(AUDIO_HAVE_OSS) && defined(AUDIO_HAVE_TINYALSA)
    fprintf(stderr, "Audio: OSS unavailable; trying TinyALSA\n");
#endif
#ifdef AUDIO_HAVE_TINYALSA
    if (audio_init_backend(AUDIO_BACKEND_TINYALSA, rate, channels) == 0)
        return 0;
#endif
    current_backend = AUDIO_BACKEND_NONE;
    return -1;

}

int audio_write(const int16_t *pcm, int frames) {
    if (!pcm || frames <= 0)
        return -1;

    switch (current_backend) {
#ifdef AUDIO_HAVE_PULSE
    case AUDIO_BACKEND_PULSE:
        return audio_write_pulse(pcm, frames);
#endif
#ifdef AUDIO_HAVE_OSS
    case AUDIO_BACKEND_OSS:
        return audio_write_oss(pcm, frames);
#endif
#ifdef AUDIO_HAVE_TINYALSA
    case AUDIO_BACKEND_TINYALSA:
        return audio_write_tinyalsa(pcm, frames);
#endif
    default:
        return -1;
    }
}

int audio_queued_frames(void) {
    switch (current_backend) {
#ifdef AUDIO_HAVE_OSS
    case AUDIO_BACKEND_OSS:
        return audio_queued_oss();
#endif
#ifdef AUDIO_HAVE_TINYALSA
    case AUDIO_BACKEND_TINYALSA:
        return audio_queued_tinyalsa();
#endif
#ifdef AUDIO_HAVE_PULSE
    case AUDIO_BACKEND_PULSE:
        return audio_queued_pulse();
#endif
    default:
        return -1;
    }
}

static void audio_close_mode(int drain) {
    switch (current_backend) {
#ifdef AUDIO_HAVE_PULSE
    case AUDIO_BACKEND_PULSE:
        audio_close_pulse(drain);
        break;
#endif
#ifdef AUDIO_HAVE_OSS
    case AUDIO_BACKEND_OSS:
        audio_close_oss(drain);
        break;
#endif
#ifdef AUDIO_HAVE_TINYALSA
    case AUDIO_BACKEND_TINYALSA:
        audio_close_tinyalsa(drain);
        break;
#endif
    default:
        break;
    }

    current_backend = AUDIO_BACKEND_NONE;
    audio_rate = 0;
    audio_channels = 0;
}

void audio_close(void) {
    audio_close_mode(1);
}

void audio_drop(void) {
    audio_close_mode(0);
}

//Device choice for the device backends (OSS, TinyALSA)
#if defined(AUDIO_HAVE_OSS) || defined(AUDIO_HAVE_TINYALSA)
/*
 * Which sound card to open. In this order:
 *   1. the environment: AUDIO_TINYALSA_CARD (number or name) and
 *      AUDIO_TINYALSA_DEVICE, AUDIO_OSS_DEVICE (a path); only that one
 *   2. the default card in the ALSA configuration (/etc/asound.conf,
 *      then ~/.asoundrc): defaults.pcm.card/device, or a pcm.!default
 *      block or string naming a card or "hw:1,0"; what sound wizards
 *      such as Puppy's write
 *   3. every playback device that exists, in order
 * Card names (e.g. PCH) are looked up in /proc/asound.
 * The paths can be changed at compile time (e.g. for tests).
 *
 * Only small C library calls are used here (no sscanf, qsort or
 * directory reading): in a static build those would bring in far more
 * code than this whole section.
 */
#ifndef AUDIO_ALSA_CONF
#define AUDIO_ALSA_CONF   "/etc/asound.conf"
#endif
#ifndef AUDIO_PROC_ASOUND
#define AUDIO_PROC_ASOUND "/proc/asound"
#endif
#ifndef AUDIO_SND_DIR
#define AUDIO_SND_DIR     "/dev/snd"
#endif
#ifndef AUDIO_DEV_DIR
#define AUDIO_DEV_DIR     "/dev"
#endif

#define DEV_MAX 32                  /* devices tried at most */
#define DEV_CARDS 8                 /* cards looked for: 0..7 */
#define DEV_DEVICES 32              /* devices looked for per card: 0..31 */
#define DEV_PATH_MAX 256
#define DEV_CONF_MAX 65536          /* configuration file size read */

struct dev_id {
    int card, device;
};

static int dev_is_number(const char *s) {
    if (!*s)
        return 0;
    for (; *s; s++)
        if (*s < '0' || *s > '9')
            return 0;
    return 1;
}

/* A string of digits (dev_is_number) to int; large values give 9999. */
static int dev_number(const char *s) {
    int v = 0;

    for (; *s >= '0' && *s <= '9'; s++)
        v = v < 1000 ? v * 10 + (*s - '0') : 9999;
    return v;
}

static int dev_exists(const char *path) {
    return access(path, F_OK) == 0;
}

/* A card number, or a card name (/proc/asound/NAME -> cardN); -1 if not. */
static int dev_card_number(const char *s) {
    char path[DEV_PATH_MAX], link[64];
    ssize_t n;

    if (dev_is_number(s))
        return dev_number(s) < 32 ? dev_number(s) : -1;
    if (!*s || strchr(s, '/') || strlen(s) > 64)
        return -1;
    snprintf(path, sizeof(path), "%s/%s", AUDIO_PROC_ASOUND, s);
    n = readlink(path, link, sizeof(link) - 1);
    if (n <= 4 || strncmp(link, "card", 4) != 0)
        return -1;
    link[n] = '\0';
    return dev_is_number(link + 4) && dev_number(link + 4) < 32 ? dev_number(link + 4) : -1;
}

/* "hw:1", "hw:1,0", "plughw:CARD=PCH,DEV=0", "hw:PCH" -> card, device */
static void dev_parse_hw(const char *s, int *card, int *device) {
    char item[72];
    const char *p = strchr(s, ':');
    size_t n;
    int field = 0;

    if (!p || (strncmp(s, "hw:", 3) != 0 && strncmp(s, "plughw:", 7) != 0))
        return;
    for (p++; *p && field < 2; field++) {
        n = strcspn(p, ",");
        if (n >= sizeof(item))
            return;
        memcpy(item, p, n);
        item[n] = '\0';
        if (field == 0) {
            int c = dev_card_number(strncmp(item, "CARD=", 5) == 0 ? item + 5 : item);
            if (c < 0)
                return;
            *card = c;
            *device = 0;
        } else {
            const char *d = strncmp(item, "DEV=", 4) == 0 ? item + 4 : item;
            if (dev_is_number(d))
                *device = dev_number(d);
        }
        p += n;
        if (*p == ',')
            p++;
    }
}

/*
 * Next token of an ALSA configuration file: a word, a quoted string
 * (without its quotes), or one of { } ; , =. 0 at the end.
 */
static int dev_token(const char **pp, char *tok, size_t size) {
    const char *p = *pp;
    size_t n = 0;

    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
            p++;
        if (*p != '#')
            break;
        while (*p && *p != '\n')
            p++;
    }
    if (!*p)
        return 0;
    if (strchr("{};,=", *p)) {
        tok[0] = *p++;
        tok[1] = '\0';
    } else if (*p == '"' || *p == '\'') {
        char q = *p++;
        while (*p && *p != q) {
            if (n + 1 < size)
                tok[n++] = *p;
            p++;
        }
        if (*p)
            p++;
        tok[n] = '\0';
    } else {
        while (*p && !strchr(" \t\r\n{};,=#\"'", *p)) {
            if (n + 1 < size)
                tok[n++] = *p;
            p++;
        }
        tok[n] = '\0';
    }
    *pp = p;
    return 1;
}

/* The value after a key, skipping a "=": 1 if there is one. */
static int dev_value(const char **pp, char *tok, size_t size) {
    if (!dev_token(pp, tok, size))
        return 0;
    if (strcmp(tok, "=") == 0 && !dev_token(pp, tok, size))
        return 0;
    return strchr("{};,", tok[0]) == NULL || tok[1] != '\0';
}

/* Read one configuration file; later settings win. */
static void dev_read_conf(const char *path, int *card, int *device) {
    static char text[DEV_CONF_MAX + 1];
    char tok[128];
    const char *p;
    size_t n;
    FILE *f = fopen(path, "r");

    if (!f)
        return;
    n = fread(text, 1, DEV_CONF_MAX, f);
    fclose(f);
    text[n] = '\0';
    p = text;

    while (dev_token(&p, tok, sizeof(tok))) {
        if (strcmp(tok, "defaults.pcm.card") == 0) {
            if (dev_value(&p, tok, sizeof(tok))) {
                int c = dev_card_number(tok);
                if (c >= 0) {
                    *card = c;
                    *device = *device < 0 ? 0 : *device;
                }
            }
        } else if (strcmp(tok, "defaults.pcm.device") == 0) {
            if (dev_value(&p, tok, sizeof(tok)) && dev_is_number(tok))
                *device = dev_number(tok);
        } else if (strcmp(tok, "pcm.!default") == 0 ||
                   strcmp(tok, "pcm.default") == 0) {
            if (!dev_token(&p, tok, sizeof(tok)))
                break;
            if (strcmp(tok, "=") == 0 && !dev_token(&p, tok, sizeof(tok)))
                break;
            if (strcmp(tok, "{") != 0) {        /* pcm.!default "hw:1,0" */
                dev_parse_hw(tok, card, device);
                continue;
            }
            /* a block: card N, device N, or a "hw:..." slave */
            {
                int depth = 1, c = -1, d = -1;

                while (depth > 0 && dev_token(&p, tok, sizeof(tok))) {
                    if (strcmp(tok, "{") == 0) {
                        depth++;
                    } else if (strcmp(tok, "}") == 0) {
                        depth--;
                    } else if (strcmp(tok, "card") == 0) {
                        if (dev_value(&p, tok, sizeof(tok)))
                            c = dev_card_number(tok);
                    } else if (strcmp(tok, "device") == 0) {
                        if (dev_value(&p, tok, sizeof(tok)) && dev_is_number(tok))
                            d = dev_number(tok);
                    } else if (strncmp(tok, "hw:", 3) == 0 ||
                               strncmp(tok, "plughw:", 7) == 0) {
                        int hc = -1, hd = 0;
                        dev_parse_hw(tok, &hc, &hd);
                        if (hc >= 0) {
                            c = hc;
                            d = hd;
                        }
                    }
                }
                if (c >= 0) {
                    *card = c;
                    *device = d >= 0 ? d : 0;
                }
            }
        }
    }
}

/* The ALSA default card and device; card -1 if none is set. */
static void dev_alsa_default(int *card, int *device) {
    char path[DEV_PATH_MAX];
    const char *home = getenv("HOME");

    *card = -1;
    *device = -1;
    dev_read_conf(AUDIO_ALSA_CONF, card, device);
    if (home && *home) {
        snprintf(path, sizeof(path), "%s/.asoundrc", home);
        dev_read_conf(path, card, device);
    }
    if (*card >= 0 && *device < 0)
        *device = 0;
}

#endif

#ifdef AUDIO_HAVE_TINYALSA
static int dev_add(struct dev_id *list, int n, int max, int card, int device) {
    int i;

    if (card < 0 || device < 0 || n >= max)
        return n;
    for (i = 0; i < n; i++)
        if (list[i].card == card && list[i].device == device)
            return n;
    list[n].card = card;
    list[n].device = device;
    return n + 1;
}

/* The cards and devices to try, best first. */
static int tiny_candidates(struct dev_id *list, int max) {
    const char *env = getenv("AUDIO_TINYALSA_CARD");
    const char *envdev = getenv("AUDIO_TINYALSA_DEVICE");
    char path[DEV_PATH_MAX];
    int n = 0, card, device, c, d;

    if ((env && *env) || (envdev && *envdev)) {
        card = env && *env ? dev_card_number(env) : 0;
        device = envdev && dev_is_number(envdev) ? dev_number(envdev) : 0;
        if (card < 0) {
            fprintf(stderr, "TinyALSA: AUDIO_TINYALSA_CARD=%s: no such card\n", env);
            return 0;
        }
        return dev_add(list, 0, max, card, device);
    }

    dev_alsa_default(&card, &device);
    n = dev_add(list, n, max, card, device);

    /* the playback devices that exist, in order (pcmC<card>D<device>p) */
    for (c = 0; c < DEV_CARDS; c++)
        for (d = 0; d < DEV_DEVICES && n < max; d++) {
            snprintf(path, sizeof(path), "%s/pcmC%dD%dp", AUDIO_SND_DIR, c, d);
            if (dev_exists(path))
                n = dev_add(list, n, max, c, d);
        }
    if (n == 0)
        n = dev_add(list, n, max, 0, 0);    /* nothing found: try the first */
    return n;
}
#endif

#ifdef AUDIO_HAVE_OSS
/* Open the OSS device to use; its path in path. -1 after a message. */
static int oss_open_device(char *path, size_t size) {
    const char *env = getenv("AUDIO_OSS_DEVICE");
    int cards[DEV_CARDS + 2];
    char first_err[DEV_PATH_MAX + 64] = "";
    int card, device, nc = 0, i, k, fd;

    if (env && *env) {
        snprintf(path, size, "%s", env);
        fd = open(path, O_WRONLY);
        if (fd < 0)
            fprintf(stderr, "OSS: open %s: %s\n", path, strerror(errno));
        return fd;
    }

    /*
     * ALSA's OSS emulation: card 0 is /dev/dsp, card N is /dev/dspN.
     * The configured card first, then /dev/dsp, then the others.
     */
    dev_alsa_default(&card, &device);
    if (card > 0 && card < DEV_CARDS)
        cards[nc++] = card;
    for (i = 0; i < DEV_CARDS; i++) {
        for (k = 0; k < nc && cards[k] != i; k++)
            ;
        if (k == nc)
            cards[nc++] = i;
    }

    for (i = 0; i < nc; i++) {
        if (cards[i] == 0)
            snprintf(path, size, "%s/dsp", AUDIO_DEV_DIR);
        else
            snprintf(path, size, "%s/dsp%d", AUDIO_DEV_DIR, cards[i]);
        if (cards[i] > 0 && !dev_exists(path))
            continue;
        fd = open(path, O_WRONLY);
        if (fd >= 0)
            return fd;
        if (!first_err[0])
            snprintf(first_err, sizeof(first_err), "%s: %s", path, strerror(errno));
    }
    fprintf(stderr, "OSS: open %s; AUDIO_OSS_DEVICE chooses the device\n",
            first_err[0] ? first_err : "/dev/dsp: no device");
    return -1;
}
#endif

//Resampler for the device backends (OSS, TinyALSA)
#if defined(AUDIO_HAVE_OSS) || defined(AUDIO_HAVE_TINYALSA)
/*
 * A device may refuse the caller's rate: OSS then offers another one,
 * TinyALSA's hardware may run at 48000 Hz only. The audio is then
 * resampled linearly to the device rate. Only one backend is open at
 * a time, so one state is enough.
 */
#define RS_OUT_SAMPLES 8192         /* int16 values per device write */
#define RS_MAX_CHANNELS 8

static int rs_in_rate;              /* rate the caller writes at */
static int rs_out_rate;             /* rate the device runs at */
static uint32_t rs_step;            /* in/out rate, 16.16 fixed point */
static uint32_t rs_pos;             /* position, 16.16, from rs_prev */
static int16_t rs_prev[RS_MAX_CHANNELS];
static int16_t rs_out[RS_OUT_SAMPLES];

/* Device frames (at the device rate) in the caller's frames */
static int rs_to_caller(long long device_frames) {
    if (device_frames <= 0)
        return 0;
    if (rs_out_rate <= 0 || rs_out_rate == rs_in_rate)
        return (int)device_frames;
    return (int)(device_frames * rs_in_rate / rs_out_rate);
}

static void rs_init(int in_rate, int out_rate) {
    rs_in_rate = in_rate;
    rs_out_rate = out_rate;
    rs_step = (uint32_t)(((uint64_t)in_rate << 16) / (uint64_t)out_rate);
    rs_pos = 0;
    memset(rs_prev, 0, sizeof(rs_prev));
}

/* Write frames through the resampler; sink() gets device-rate samples. */
static int rs_write(const int16_t *pcm, int frames, int ch,
                    int (*sink)(const int16_t *pcm, size_t samples)) {
    const uint32_t n = (uint32_t)frames;
    size_t used = 0;

    if (frames <= 0)
        return 0;
    if (rs_out_rate == rs_in_rate)
        return sink(pcm, (size_t)frames * (size_t)ch);

    /*
     * Linear interpolation. Frame 0 is the last frame of the previous
     * call (rs_prev), frames 1..n are this call's input.
     */
    while ((rs_pos >> 16) < n) {
        uint32_t idx = rs_pos >> 16;
        int32_t f = (int32_t)(rs_pos & 0xFFFFu);
        const int16_t *a = idx == 0 ? rs_prev : pcm + (size_t)(idx - 1) * ch;
        const int16_t *b = pcm + (size_t)idx * ch;
        int c;

        for (c = 0; c < ch; c++)
            rs_out[used++] = (int16_t)(a[c] + (((int32_t)b[c] - a[c]) * f >> 16));

        if (used + (size_t)ch > RS_OUT_SAMPLES) {
            if (sink(rs_out, used) < 0)
                return -1;
            used = 0;
        }
        rs_pos += rs_step;
    }
    rs_pos -= n << 16;
    memcpy(rs_prev, pcm + (size_t)(n - 1) * ch, (size_t)ch * sizeof(*pcm));

    return used ? sink(rs_out, used) : 0;
}
#endif

//OSS backend
#ifdef AUDIO_HAVE_OSS
static int write_all(int fd, const void *data, size_t bytes) {
    const unsigned char *p = data;

    while (bytes != 0) {
        ssize_t n = write(fd, p, bytes);

        if (n > 0) {
            p += n;
            bytes -= (size_t)n;
            continue;
        }

        if (n < 0 && errno == EINTR)
            continue;

        return -1;
    }

    return 0;
}

static int audio_init_oss(int rate, int channels) {
    int fd;
    int format = AFMT_S16_LE;
    int actual_channels = channels;
    int actual_rate = rate;
    char path[DEV_PATH_MAX];

    fd = oss_open_device(path, sizeof(path));
    if (fd < 0)
        return -1;

    if (ioctl(fd, SNDCTL_DSP_RESET, 0) < 0)
        goto fail;

    /* Must come before the format is set. Failing is not an error. */
    {
        int frag = AUDIO_OSS_FRAGMENT;
        (void)ioctl(fd, SNDCTL_DSP_SETFRAGMENT, &frag);
    }

    if (ioctl(fd, SNDCTL_DSP_SETFMT, &format) < 0)
        goto fail;

    if (format != AFMT_S16_LE) {
        fprintf(stderr, "OSS: device rejected S16_LE\n");
        goto fail;
    }

    if (ioctl(fd, SNDCTL_DSP_CHANNELS, &actual_channels) < 0)
        goto fail;

    if (actual_channels != channels) {
        fprintf(stderr, "OSS: requested %d channels, got %d\n",
                channels, actual_channels);
        goto fail;
    }

    if (ioctl(fd, SNDCTL_DSP_SPEED, &actual_rate) < 0)
        goto fail;

    /* the device chose another rate: resample to it, or give up */
    if (actual_rate <= 0 ||
        (actual_rate != rate && channels > RS_MAX_CHANNELS)) {
        fprintf(stderr, "OSS: requested %d Hz, got %d Hz\n",
                rate, actual_rate);
        goto fail;
    }
    rs_init(rate, actual_rate);

    oss_fd = fd;
    audio_rate = rate;
    audio_channels = actual_channels;
    current_backend = AUDIO_BACKEND_OSS;
    oss_written = 0;
    oss_frag_bytes = 0;
    {
        audio_buf_info bi;
        if (ioctl(fd, SNDCTL_DSP_GETOSPACE, &bi) == 0 && bi.fragsize > 0)
            oss_frag_bytes = bi.fragsize;
    }

    if (actual_rate != rate)
        fprintf(stderr, "Audio: OSS %s, %d Hz (resampled to %d Hz), "
                "%d channel(s), S16_LE\n", path, rate, actual_rate,
                audio_channels);
    else
        fprintf(stderr, "Audio: OSS %s, %d Hz, %d channel(s), S16_LE\n",
                path, audio_rate, audio_channels);
    if (oss_frag_bytes > actual_rate * audio_channels * 2 / 10)
        fprintf(stderr, "OSS: the driver uses large fragments (%.0f ms); "
                "the output delay is higher\n",
                oss_frag_bytes * 1000.0 / (actual_rate * audio_channels * 2));
#if defined(AUDIO_DEBUG) || defined(DEBUG_TIMING)
    {
        audio_buf_info bi;
        if (ioctl(fd, SNDCTL_DSP_GETOSPACE, &bi) == 0) {
            int bytes = bi.fragstotal * bi.fragsize;
            fprintf(stderr, "DEBUG_TIMING: OSS buffer %d fragments x %d bytes = %d bytes = %.1f ms\n",
                    bi.fragstotal, bi.fragsize, bytes,
                    bytes * 1000.0 / (actual_rate * audio_channels * 2));
        } else {
            fprintf(stderr, "DEBUG_TIMING: OSS SNDCTL_DSP_GETOSPACE failed: %s\n", strerror(errno));
        }
    }
#endif

    return 0;

fail:
    fprintf(stderr, "OSS: unsupported audio configuration\n");
    close(fd);
    return -1;
}

static int oss_write_raw(const int16_t *pcm, size_t samples) {
    if (write_all(oss_fd, pcm, samples * sizeof(*pcm)) < 0)
        return -1;
    oss_written += (long long)(samples * sizeof(*pcm));
    return 0;
}

static int audio_write_oss(const int16_t *pcm, int frames) {
    if (oss_fd < 0)
        return -1;
    return rs_write(pcm, frames, audio_channels, oss_write_raw);
}

/*
 * Frames written but not yet played, or -1 if the driver cannot tell.
 * Many drivers only update this once per fragment. Some only count full
 * fragments: the part of a fragment still being filled is missing from
 * their report. It is added here, so the result is never less than what is
 * really queued; with drivers that do count it, it is up to one fragment
 * more (see audio_fragment_frames).
 */
static int audio_queued_oss(void) {
    int bytes = 0;
    long long b;

    if (oss_fd < 0 || audio_channels <= 0)
        return -1;
    if (ioctl(oss_fd, SNDCTL_DSP_GETODELAY, &bytes) < 0)
        return -1;
    b = bytes < 0 ? 0 : bytes;
    if (oss_frag_bytes > 0) {
        b += oss_written % oss_frag_bytes;
        if (b > oss_written)
            b = oss_written;
    }
    return rs_to_caller(b / (audio_channels * (long long)sizeof(int16_t)));
}

static void audio_close_oss(int drain) {
    if (oss_fd >= 0) {
        (void)ioctl(oss_fd, drain ? SNDCTL_DSP_SYNC : SNDCTL_DSP_RESET, 0);
        close(oss_fd);
        oss_fd = -1;
    }
    oss_frag_bytes = 0;
    oss_written = 0;
}
#endif
//TinyALSA backend
#ifdef AUDIO_HAVE_TINYALSA
/*
 * TinyALSA opens the hardware directly (no ALSA plug layer), so only
 * rates the chip supports natively work. If the requested rate is
 * refused, open at a common rate and resample (rs_write) to it.
 */

static char tiny_err[160];         /* first open error, shown if all fail */

static struct pcm *tiny_open(int card, int device, int rate, int channels) {
    struct pcm_config config = {
        .channels = (unsigned int)channels,
        .rate = (unsigned int)rate,
        .format = PCM_FORMAT_S16_LE,
        .period_size = 1024,
        .period_count = 4,
        .start_threshold = 0,
        .stop_threshold = 0,
        .silence_threshold = 0
    };
    struct pcm *p = pcm_open((unsigned int)card, (unsigned int)device,
                             PCM_OUT, &config);

    if (p && !pcm_is_ready(p)) {
        if (!tiny_err[0])
            snprintf(tiny_err, sizeof(tiny_err), "hw:%d,%d %d Hz: %s",
                     card, device, rate, pcm_get_error(p));
        pcm_close(p);
        p = NULL;
    }
    return p;
}

static int audio_init_tinyalsa(int rate, int channels) {
    static const int fallback[] = { 48000, 44100 };
    struct dev_id cand[DEV_MAX];
    int out_rate = rate, n, k, card = 0, device = 0;
    size_t i;

    tiny_err[0] = '\0';
    tiny_pcm = NULL;
    n = tiny_candidates(cand, DEV_MAX);
    if (n == 0)
        return -1;                      /* tiny_candidates said why */
    for (k = 0; !tiny_pcm && k < n; k++) {
        card = cand[k].card;
        device = cand[k].device;
        out_rate = rate;
        tiny_pcm = tiny_open(card, device, rate, channels);
        for (i = 0; !tiny_pcm && channels <= RS_MAX_CHANNELS &&
                    i < sizeof(fallback) / sizeof(fallback[0]); i++) {
            if (fallback[i] == rate)
                continue;
            out_rate = fallback[i];
            tiny_pcm = tiny_open(card, device, out_rate, channels);
        }
    }
    if (!tiny_pcm) {
        fprintf(stderr, "TinyALSA: could not open a device (%s); "
                "AUDIO_TINYALSA_CARD chooses the card\n",
                tiny_err[0] ? tiny_err : "no playback device found");
        return -1;
    }

    rs_init(rate, out_rate);

    audio_rate = rate;
    audio_channels = channels;
    current_backend = AUDIO_BACKEND_TINYALSA;

    if (out_rate != rate)
        fprintf(stderr, "Audio: TinyALSA hw:%d,%d, %d Hz (resampled to %d Hz), "
                "%d channel(s), S16_LE\n", card, device, rate, out_rate,
                channels);
    else
        fprintf(stderr, "Audio: TinyALSA hw:%d,%d, %d Hz, %d channel(s), "
                "S16_LE\n", card, device, rate, channels);
#if defined(AUDIO_DEBUG) || defined(DEBUG_TIMING)
    fprintf(stderr, "DEBUG_TIMING: TinyALSA buffer %u frames = %.1f ms\n",
            pcm_get_buffer_size(tiny_pcm), pcm_get_buffer_size(tiny_pcm) * 1000.0 / out_rate);
#endif

    return 0;
}

static int tiny_write_raw(const int16_t *pcm, size_t samples) {
    if (pcm_write(tiny_pcm, pcm,
                  (unsigned int)(samples * sizeof(*pcm))) < 0) {
        fprintf(stderr, "TinyALSA: pcm_write: %s\n", pcm_get_error(tiny_pcm));
        return -1;
    }
    return 0;
}

static int audio_write_tinyalsa(const int16_t *pcm, int frames) {
    if (!tiny_pcm)
        return -1;
    return rs_write(pcm, frames, audio_channels, tiny_write_raw);
}

/* Frames written but not yet played. 0 before the stream has started and
 * after an underrun (the kernel then refuses the query; nothing is queued). */
static int audio_queued_tinyalsa(void) {
    long delay;

    if (!tiny_pcm)
        return -1;
    delay = pcm_get_delay(tiny_pcm);
    return delay < 0 ? 0 : rs_to_caller(delay);
}

static void audio_close_tinyalsa(int drain) {
    if (tiny_pcm) {
        if (drain)
            (void)pcm_drain(tiny_pcm);  /* close alone drops queued audio */
        pcm_close(tiny_pcm);
        tiny_pcm = NULL;
    }
}
#endif
//PulseAudio backend (native protocol, no libpulse)
#ifdef AUDIO_HAVE_PULSE
/*
 * Talks the PulseAudio native protocol directly over its Unix socket.
 * The same protocol is served by PipeWire (pipewire-pulse), so this
 * works on both. The sound device stays shared with other programs.
 *
 * Nothing is linked: only socket(), connect(), send(), recv(), poll()
 * and getenv() are used, so the program can still be linked statically
 * (glibc or musl). No getpwuid(), so no NSS issues with static glibc.
 *
 * Optional compile-time settings:
 *   -DAUDIO_PULSE_APP_NAME="\"mygame\""  name shown in the mixer
 *   -DAUDIO_PULSE_LATENCY_MS=50          target buffer length
 *   -DAUDIO_PULSE_PERIOD_MS=20           server takes this much at a time
 *                                        (default: the server decides)
 */
#ifndef AUDIO_PULSE_APP_NAME
#define AUDIO_PULSE_APP_NAME "audio"
#endif
#ifndef AUDIO_PULSE_LATENCY_MS
#define AUDIO_PULSE_LATENCY_MS 50
#endif

#define PULSE_VERSION                   32u
#define PULSE_CMD_ERROR                 0u
#define PULSE_CMD_REPLY                 2u
#define PULSE_CMD_CREATE_PLAYBACK       3u
#define PULSE_CMD_DELETE_PLAYBACK       4u
#define PULSE_CMD_AUTH                  8u
#define PULSE_CMD_SET_CLIENT_NAME       9u
#define PULSE_CMD_DRAIN_PLAYBACK        12u
#define PULSE_CMD_GET_PLAYBACK_LATENCY  14u
#define PULSE_CMD_REQUEST               61u
#define PULSE_CMD_PLAYBACK_KILLED       64u
#define PULSE_CONTROL                   0xFFFFFFFFu
#define PULSE_INVALID                   0xFFFFFFFFu
#define PULSE_COOKIE_LEN                256
#define PULSE_SAMPLE_S16LE              3
#define PULSE_VOLUME_NORM               0x10000u
#define PULSE_MAX_CHUNK                 65536u
#define PULSE_RX_MAX                    65536u
#define PULSE_LATENCY_POLL_MS           10.0    /* ask the server this often */
#ifndef AUDIO_PULSE_STALL_MS
#define AUDIO_PULSE_STALL_MS            2000    /* no room for this long: give up */
#endif

static int pulse_fd = -1;
static uint32_t pulse_version;          /* negotiated protocol version */
static uint32_t pulse_tag;              /* next request tag */
static uint32_t pulse_channel = PULSE_INVALID;
static size_t pulse_requested;          /* bytes the server asked for */
static int pulse_dead;
static int pulse_stalled;              /* a write gave up: the server is not playing */
static uint32_t pulse_sink_bytes;       /* the server's own buffer (configured) */
/* audio_queued_pulse(): last answer to the latency query */
static int pulse_lat_ok;                /* the server answers it */
static int pulse_lat_have;
static int pulse_lat_playing;
static double pulse_lat_wall;           /* ms, when it came */
static long long pulse_lat_bytes;       /* queued then, in bytes */
static long long pulse_sent;            /* bytes sent since */
static unsigned char pulse_rx[PULSE_RX_MAX];
static size_t pulse_rx_len;

/* Outgoing "tagstruct" (PulseAudio's typed serialisation format). */
struct pulse_ts {
    unsigned char b[1024];
    size_t n;
    int err;
};

static void ts_raw(struct pulse_ts *t, const void *p, size_t n) {
    if (t->err || n > sizeof(t->b) - t->n) {
        t->err = 1;
        return;
    }
    memcpy(t->b + t->n, p, n);
    t->n += n;
}

static void ts_byte(struct pulse_ts *t, unsigned v) {
    unsigned char c = (unsigned char)v;
    ts_raw(t, &c, 1);
}

static void ts_be32(struct pulse_ts *t, uint32_t v) {
    unsigned char c[4];
    c[0] = (unsigned char)(v >> 24);
    c[1] = (unsigned char)(v >> 16);
    c[2] = (unsigned char)(v >> 8);
    c[3] = (unsigned char)v;
    ts_raw(t, c, 4);
}

static void ts_u32(struct pulse_ts *t, uint32_t v) { ts_byte(t, 'L'); ts_be32(t, v); }
static void ts_u8(struct pulse_ts *t, unsigned v)  { ts_byte(t, 'B'); ts_byte(t, v); }
static void ts_bool(struct pulse_ts *t, int v)     { ts_byte(t, v ? '1' : '0'); }

static void ts_timeval(struct pulse_ts *t, uint32_t sec, uint32_t usec) {
    ts_byte(t, 'T');
    ts_be32(t, sec);
    ts_be32(t, usec);
}

static void ts_str(struct pulse_ts *t, const char *s) {
    if (!s) {
        ts_byte(t, 'N');
        return;
    }
    ts_byte(t, 't');
    ts_raw(t, s, strlen(s) + 1);
}

static void ts_arb(struct pulse_ts *t, const void *p, uint32_t n) {
    ts_byte(t, 'x');
    ts_be32(t, n);
    ts_raw(t, p, n);
}

/* A proplist holding one string property. */
static void ts_proplist1(struct pulse_ts *t, const char *key, const char *val) {
    uint32_t n = (uint32_t)strlen(val) + 1;

    ts_byte(t, 'P');
    ts_str(t, key);
    ts_u32(t, n);
    ts_arb(t, val, n);
    ts_str(t, NULL);
}

static void ts_command(struct pulse_ts *t, uint32_t cmd) {
    t->n = 0;
    t->err = 0;
    ts_u32(t, cmd);
    ts_u32(t, pulse_tag);
}

static uint32_t pulse_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int pulse_rx_u32(size_t *pos, uint32_t *v) {
    if (*pos + 5 > pulse_rx_len || pulse_rx[*pos] != 'L')
        return -1;
    *v = pulse_be32(pulse_rx + *pos + 1);
    *pos += 5;
    return 0;
}

/* Reply fields: a type byte, then big-endian data. */
static const unsigned char *pulse_rx_take(size_t *pos, unsigned char type, size_t n) {
    const unsigned char *p;

    if (*pos + 1 + n > pulse_rx_len || pulse_rx[*pos] != type)
        return NULL;
    p = pulse_rx + *pos + 1;
    *pos += 1 + n;
    return p;
}

/* 'U' (usec), 'R' (u64) and 'r' (s64) all carry 8 bytes */
static int pulse_rx_u64(size_t *pos, unsigned char type, uint64_t *v) {
    const unsigned char *p = pulse_rx_take(pos, type, 8);

    if (!p)
        return -1;
    *v = ((uint64_t)pulse_be32(p) << 32) | pulse_be32(p + 4);
    return 0;
}

static int pulse_rx_bool(size_t *pos, int *v) {
    if (*pos < pulse_rx_len && pulse_rx[*pos] == '1') {
        *v = 1;
    } else if (*pos < pulse_rx_len && pulse_rx[*pos] == '0') {
        *v = 0;
    } else {
        return -1;
    }
    (*pos)++;
    return 0;
}

/* skip a string: 't' text NUL, or 'N' for none */
static int pulse_rx_skip_str(size_t *pos) {
    if (*pos < pulse_rx_len && pulse_rx[*pos] == 'N') {
        (*pos)++;
        return 0;
    }
    if (*pos >= pulse_rx_len || pulse_rx[*pos] != 't')
        return -1;
    while (++*pos < pulse_rx_len)
        if (pulse_rx[*pos] == 0) {
            (*pos)++;
            return 0;
        }
    return -1;
}

static int pulse_send_all(const void *data, size_t bytes) {
    const unsigned char *p = data;

    while (bytes != 0) {
        ssize_t n = send(pulse_fd, p, bytes, MSG_NOSIGNAL);

        if (n > 0) {
            p += n;
            bytes -= (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        return -1;
    }
    return 0;
}

static int pulse_recv_all(void *data, size_t bytes) {
    unsigned char *p = data;

    while (bytes != 0) {
        ssize_t n = recv(pulse_fd, p, bytes, 0);

        if (n > 0) {
            p += n;
            bytes -= (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        return -1;              /* error or server closed */
    }
    return 0;
}

/* Every packet: 5 big-endian u32 (length, channel, offset hi/lo, flags). */
static int pulse_send_packet(uint32_t channel, const void *p, size_t n) {
    unsigned char hdr[20];
    uint32_t v[5];
    int i;

    v[0] = (uint32_t)n;
    v[1] = channel;
    v[2] = v[3] = v[4] = 0;     /* offset 0, seek relative */
    for (i = 0; i < 5; i++) {
        hdr[i * 4 + 0] = (unsigned char)(v[i] >> 24);
        hdr[i * 4 + 1] = (unsigned char)(v[i] >> 16);
        hdr[i * 4 + 2] = (unsigned char)(v[i] >> 8);
        hdr[i * 4 + 3] = (unsigned char)v[i];
    }
    if (pulse_send_all(hdr, sizeof(hdr)) < 0 || pulse_send_all(p, n) < 0)
        return -1;
    return 0;
}

/*
 * Read one packet. Returns 1 if a control packet is now in pulse_rx,
 * 0 if something else was skipped, -1 on error.
 * Asynchronous server messages (buffer requests, stream killed) are
 * handled here.
 */
static int pulse_read_packet(void) {
    unsigned char hdr[20];
    uint32_t len, channel, cmd, tag, ch, bytes;
    size_t pos = 0;

    pulse_rx_len = 0;
    if (pulse_recv_all(hdr, sizeof(hdr)) < 0)
        return -1;

    len = pulse_be32(hdr);
    channel = pulse_be32(hdr + 4);

    if (channel != PULSE_CONTROL || len > PULSE_RX_MAX) {
        while (len != 0) {
            uint32_t n = len < PULSE_RX_MAX ? len : PULSE_RX_MAX;
            if (pulse_recv_all(pulse_rx, n) < 0)
                return -1;
            len -= n;
        }
        return 0;
    }

    if (pulse_recv_all(pulse_rx, len) < 0)
        return -1;
    pulse_rx_len = len;

    if (pulse_rx_u32(&pos, &cmd) < 0 || pulse_rx_u32(&pos, &tag) < 0)
        return 1;

    if (cmd == PULSE_CMD_REQUEST) {
        if (pulse_rx_u32(&pos, &ch) == 0 && pulse_rx_u32(&pos, &bytes) == 0 &&
            ch == pulse_channel)
            pulse_requested += bytes;
    } else if (cmd == PULSE_CMD_PLAYBACK_KILLED) {
        if (pulse_rx_u32(&pos, &ch) == 0 && ch == pulse_channel)
            pulse_dead = 1;
    }
    return 1;
}

/* Send a command built with ts_command() and wait for its reply. */
static int pulse_request(struct pulse_ts *t, size_t *pos) {
    uint32_t tag = pulse_tag++;

    if (t->err)
        return -1;
    if (pulse_send_packet(PULSE_CONTROL, t->b, t->n) < 0)
        return -1;

    for (;;) {
        uint32_t cmd, rtag, error = 0;
        size_t p = 0;
        int r = pulse_read_packet();

        if (r < 0)
            return -1;
        if (r == 0 || pulse_rx_u32(&p, &cmd) < 0 || pulse_rx_u32(&p, &rtag) < 0)
            continue;
        if (rtag != tag)
            continue;
        if (cmd == PULSE_CMD_REPLY) {
            *pos = p;
            return 0;
        }
        if (cmd == PULSE_CMD_ERROR)
            (void)pulse_rx_u32(&p, &error);
        fprintf(stderr, "Pulse: server refused request (error %u)\n",
                (unsigned)error);
        return -1;
    }
}

/* Read every packet already waiting. With timeout -1, wait for one. */
static int pulse_poll_input(int timeout) {
    for (;;) {
        struct pollfd pfd;
        int r;

        pfd.fd = pulse_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        r = poll(&pfd, 1, timeout);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0)
            return 0;
        if (pulse_read_packet() < 0)
            return -1;
        timeout = 0;
    }
}

static int pulse_try_socket(const char *path) {
    struct sockaddr_un sa;
    int fd;

    if (!path || !*path || strlen(path) >= sizeof(sa.sun_path))
        return -1;

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);

    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, path, strlen(path) + 1);

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int pulse_connect(void) {
    char path[256];
    const char *s;
    int fd;

    /* PULSE_SERVER=unix:/path or /path (first entry only; no TCP) */
    s = getenv("PULSE_SERVER");
    if (s) {
        size_t n;
        if (strncmp(s, "unix:", 5) == 0)
            s += 5;
        n = strcspn(s, " ");
        if (s[0] == '/' && n < sizeof(path)) {
            memcpy(path, s, n);
            path[n] = '\0';
            if ((fd = pulse_try_socket(path)) >= 0)
                return fd;
        }
    }

    if ((s = getenv("PULSE_RUNTIME_PATH")) != NULL) {
        snprintf(path, sizeof(path), "%s/native", s);
        if ((fd = pulse_try_socket(path)) >= 0)
            return fd;
    }
    if ((s = getenv("XDG_RUNTIME_DIR")) != NULL) {
        snprintf(path, sizeof(path), "%s/pulse/native", s);
        if ((fd = pulse_try_socket(path)) >= 0)
            return fd;
    }
    snprintf(path, sizeof(path), "/run/user/%u/pulse/native",
             (unsigned)getuid());
    if ((fd = pulse_try_socket(path)) >= 0)
        return fd;

    return pulse_try_socket("/var/run/pulse/native");   /* system mode */
}

static int pulse_read_cookie_file(const char *path, unsigned char *cookie) {
    int fd, ok;

    if (!path)
        return -1;
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ok = read(fd, cookie, PULSE_COOKIE_LEN) == PULSE_COOKIE_LEN;
    close(fd);
    return ok ? 0 : -1;
}

/*
 * The cookie is only needed if the server does not accept us from the
 * Unix credentials (same uid), which the kernel passes automatically.
 * PipeWire ignores it. Missing cookie: send zeros.
 */
static void pulse_load_cookie(unsigned char *cookie) {
    char path[256];
    const char *s;

    if (pulse_read_cookie_file(getenv("PULSE_COOKIE"), cookie) == 0)
        return;
    if ((s = getenv("XDG_CONFIG_HOME")) != NULL) {
        snprintf(path, sizeof(path), "%s/pulse/cookie", s);
        if (pulse_read_cookie_file(path, cookie) == 0)
            return;
    }
    if ((s = getenv("HOME")) != NULL) {
        snprintf(path, sizeof(path), "%s/.config/pulse/cookie", s);
        if (pulse_read_cookie_file(path, cookie) == 0)
            return;
        snprintf(path, sizeof(path), "%s/.pulse-cookie", s);
        if (pulse_read_cookie_file(path, cookie) == 0)
            return;
    }
    memset(cookie, 0, PULSE_COOKIE_LEN);
}

static void pulse_reset(void) {
    if (pulse_fd >= 0)
        close(pulse_fd);
    pulse_fd = -1;
    pulse_channel = PULSE_INVALID;
    pulse_requested = 0;
    pulse_dead = 0;
    pulse_stalled = 0;
    pulse_tag = 0;
    pulse_sink_bytes = 0;
    pulse_lat_ok = 0;
    pulse_lat_have = 0;
    pulse_sent = 0;
}

static int audio_init_pulse(int rate, int channels) {
    unsigned char cookie[PULSE_COOKIE_LEN];
    struct pulse_ts t;
    size_t pos;
    uint32_t v, index, missing, tlength, minreq = PULSE_INVALID;
    uint32_t maxlength, prebuf;
    uint64_t sink_usec;
    int i, early = 0;

    if (channels > 32)
        return -1;

    pulse_reset();
    pulse_fd = pulse_connect();
    if (pulse_fd < 0) {
        fprintf(stderr, "Pulse: no PulseAudio/PipeWire socket found\n");
        return -1;
    }

    /* AUTH: our version (no shm/memfd flags) + cookie */
    pulse_load_cookie(cookie);
    ts_command(&t, PULSE_CMD_AUTH);
    ts_u32(&t, PULSE_VERSION);
    ts_arb(&t, cookie, PULSE_COOKIE_LEN);
    if (pulse_request(&t, &pos) < 0 || pulse_rx_u32(&pos, &v) < 0) {
        fprintf(stderr, "Pulse: authentication failed\n");
        goto fail;
    }
    v &= 0xFFFFu;
    pulse_version = v < PULSE_VERSION ? v : PULSE_VERSION;
    if (pulse_version < 13) {
        fprintf(stderr, "Pulse: server protocol %u too old\n", (unsigned)v);
        goto fail;
    }

    ts_command(&t, PULSE_CMD_SET_CLIENT_NAME);
    ts_proplist1(&t, "application.name", AUDIO_PULSE_APP_NAME);
    if (pulse_request(&t, &pos) < 0)
        goto fail;

    /* buffer target, in bytes, frame aligned */
    tlength = (uint32_t)((uint64_t)rate * AUDIO_PULSE_LATENCY_MS / 1000);
    if (tlength == 0)
        tlength = 1;
    tlength *= (uint32_t)channels * 2u;

#if defined(AUDIO_PULSE_PERIOD_MS) && AUDIO_PULSE_PERIOD_MS > 0
    /* "early requests": the server keeps only minreq itself and asks
       for more whenever that much has played; tlength stays ours */
    if (pulse_version >= 14) {
        early = 1;
        minreq = (uint32_t)((uint64_t)rate * AUDIO_PULSE_PERIOD_MS / 1000);
        if (minreq == 0)
            minreq = 1;
        minreq *= (uint32_t)channels * 2u;
    }
#endif

    ts_command(&t, PULSE_CMD_CREATE_PLAYBACK);
    ts_byte(&t, 'a');                           /* sample spec */
    ts_byte(&t, PULSE_SAMPLE_S16LE);
    ts_byte(&t, (unsigned)channels);
    ts_be32(&t, (uint32_t)rate);
    ts_byte(&t, 'm');                           /* channel map */
    ts_byte(&t, (unsigned)channels);
    for (i = 0; i < channels; i++) {
        if (channels == 1)
            ts_byte(&t, 0);                     /* mono */
        else if (channels == 2)
            ts_byte(&t, 1u + (unsigned)i);      /* front left/right */
        else
            ts_byte(&t, 12u + (unsigned)i);     /* aux0.. */
    }
    ts_u32(&t, PULSE_INVALID);                  /* sink index: default */
    ts_str(&t, NULL);                           /* sink name: default */
    ts_u32(&t, PULSE_INVALID);                  /* maxlength */
    ts_bool(&t, 0);                             /* corked */
    ts_u32(&t, tlength);                        /* tlength */
    ts_u32(&t, PULSE_INVALID);                  /* prebuf */
    ts_u32(&t, minreq);                         /* minreq */
    ts_u32(&t, 0);                              /* sync id */
    ts_byte(&t, 'v');                           /* volume */
    ts_byte(&t, (unsigned)channels);
    for (i = 0; i < channels; i++)
        ts_be32(&t, PULSE_VOLUME_NORM);
    for (i = 0; i < 7; i++)                     /* v12: no_remap .. variable_rate */
        ts_bool(&t, 0);
    ts_bool(&t, 0);                             /* v13: start muted */
    ts_bool(&t, !early);                        /* adjust latency */
    ts_proplist1(&t, "media.name", "playback");
    if (pulse_version >= 14) {
        ts_bool(&t, 0);                         /* volume set */
        ts_bool(&t, early);                     /* early requests */
    }
    if (pulse_version >= 15) {
        ts_bool(&t, 0);                         /* muted set */
        ts_bool(&t, 0);                         /* don't inhibit suspend */
        ts_bool(&t, 0);                         /* fail on suspend */
    }
    if (pulse_version >= 17)
        ts_bool(&t, 0);                         /* relative volume */
    if (pulse_version >= 18)
        ts_bool(&t, 0);                         /* passthrough */
    if (pulse_version >= 21)
        ts_u8(&t, 0);                           /* no format list */

    if (pulse_request(&t, &pos) < 0 ||
        pulse_rx_u32(&pos, &pulse_channel) < 0 ||
        pulse_rx_u32(&pos, &index) < 0 ||
        pulse_rx_u32(&pos, &missing) < 0) {
        fprintf(stderr, "Pulse: could not create playback stream\n");
        goto fail;
    }
    pulse_requested = missing;

    /* What the server granted. Not needed for playing, so a reply
       that parses differently only loses audio_fragment_frames(). */
    tlength = minreq = 0;
    if (pulse_rx_u32(&pos, &maxlength) == 0 &&
        pulse_rx_u32(&pos, &tlength) == 0 &&
        pulse_rx_u32(&pos, &prebuf) == 0 &&
        pulse_rx_u32(&pos, &minreq) == 0 &&
        pulse_rx_take(&pos, 'a', 6) &&                  /* sample spec */
        pos + 2 <= pulse_rx_len && pulse_rx[pos] == 'm' &&
        pulse_rx_take(&pos, 'm', 1u + pulse_rx[pos + 1]) &&  /* channel map */
        pulse_rx_u32(&pos, &v) == 0 &&                  /* sink index */
        pulse_rx_skip_str(&pos) == 0 &&                 /* sink name */
        pulse_rx_bool(&pos, &i) == 0 &&                 /* suspended */
        pulse_rx_u64(&pos, 'U', &sink_usec) == 0) {     /* sink latency */
        uint64_t b = sink_usec * (uint64_t)rate / 1000000u;
        pulse_sink_bytes = (uint32_t)(b * (uint64_t)channels * 2u);
    }
    pulse_lat_ok = 1;
#if defined(AUDIO_DEBUG) || defined(DEBUG_TIMING)
    fprintf(stderr, "DEBUG_TIMING: Pulse stream buffer %.1f ms (asked %d ms), "
            "server buffer %.1f ms, requests every %.1f ms%s\n",
            tlength * 1000.0 / ((double)rate * channels * 2), AUDIO_PULSE_LATENCY_MS,
            pulse_sink_bytes * 1000.0 / ((double)rate * channels * 2),
            minreq * 1000.0 / ((double)rate * channels * 2),
            early ? " (early requests)" : "");
#endif

    audio_rate = rate;
    audio_channels = channels;
    current_backend = AUDIO_BACKEND_PULSE;

    fprintf(stderr, "Audio: Pulse %d Hz, %d channel(s), S16_LE\n",
            rate, channels);
    return 0;

fail:
    pulse_reset();
    return -1;
}

/*
 * Blocks only until the server has room (like write() on /dev/dsp),
 * never on the device itself, and fails if the server takes nothing for
 * AUDIO_PULSE_STALL_MS.
 */
static double pulse_now_ms(void);

static int audio_write_pulse(const int16_t *pcm, int frames) {
    const unsigned char *p = (const unsigned char *)pcm;
    size_t frame = (size_t)audio_channels * sizeof(*pcm);
    size_t bytes = (size_t)frames * frame;
    double waiting = -1;

    if (pulse_fd < 0)
        return -1;

    while (bytes != 0) {
        size_t n;

        if (pulse_poll_input(pulse_requested ? 0 : 100) < 0) {
            fprintf(stderr, "Pulse: connection lost\n");
            return -1;
        }
        if (pulse_dead) {
            fprintf(stderr, "Pulse: stream was killed by the server\n");
            return -1;
        }
        if (pulse_requested == 0) {
            /* The server asks for more as it plays. If it doesn't, it
             * isn't playing: typically another program has the sound
             * card to itself, and the server can't open it. */
            double now = pulse_now_ms();
            if (waiting < 0)
                waiting = now;
            else if (now - waiting > AUDIO_PULSE_STALL_MS) {
                fprintf(stderr, "Pulse: the server is not playing "
                        "(is another program using the sound card?)\n");
                pulse_stalled = 1;      /* a drain would wait forever too */
                return -1;
            }
            continue;
        }
        waiting = -1;

        n = bytes;
        if (n > pulse_requested)
            n = pulse_requested;
        if (n > PULSE_MAX_CHUNK)
            n = PULSE_MAX_CHUNK;
        n -= n % frame;
        if (n == 0)
            n = frame;

        if (pulse_send_packet(pulse_channel, p, n) < 0) {
            fprintf(stderr, "Pulse: connection lost\n");
            return -1;
        }
        p += n;
        bytes -= n;
        pulse_sent += (long long)n;
        pulse_requested = n < pulse_requested ? pulse_requested - n : 0;
    }
    return 0;
}

#ifndef CLOCK_MONOTONIC         /* old uclibc */
#define CLOCK_MONOTONIC CLOCK_REALTIME
#endif

static double pulse_now_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/*
 * Ask the server how much of ours it has not played yet: what is in
 * the device and its own buffers (a time) plus what waits in our
 * stream (write index - read index, bytes). libpulse asks the same.
 */
static int pulse_query_latency(void) {
    struct pulse_ts t;
    struct timespec rt;
    size_t pos, frame = (size_t)audio_channels * 2u;
    uint64_t sink_usec, source_usec, w, r;
    int playing;
    long long q;

    clock_gettime(CLOCK_REALTIME, &rt);
    ts_command(&t, PULSE_CMD_GET_PLAYBACK_LATENCY);
    ts_u32(&t, pulse_channel);
    ts_timeval(&t, (uint32_t)rt.tv_sec, (uint32_t)(rt.tv_nsec / 1000));
    if (pulse_request(&t, &pos) < 0 ||
        pulse_rx_u64(&pos, 'U', &sink_usec) < 0 ||
        pulse_rx_u64(&pos, 'U', &source_usec) < 0 ||
        pulse_rx_bool(&pos, &playing) < 0 ||
        !pulse_rx_take(&pos, 'T', 8) ||                 /* our time */
        !pulse_rx_take(&pos, 'T', 8) ||                 /* server time */
        pulse_rx_u64(&pos, 'r', &w) < 0 ||
        pulse_rx_u64(&pos, 'r', &r) < 0)
        return -1;

    q = (long long)(sink_usec * (uint64_t)audio_rate / 1000000u) * (long long)frame;
    if ((int64_t)(w - r) > 0)
        q += (long long)(int64_t)(w - r);
    pulse_lat_bytes = q;
    pulse_lat_playing = playing;
    pulse_lat_wall = pulse_now_ms();
    pulse_lat_have = 1;
    pulse_sent = 0;
    return 0;
}

/*
 * A query is a round trip, so ask at most every PULSE_LATENCY_POLL_MS
 * and count from the last answer in between.
 */
static int audio_queued_pulse(void) {
    long long frame, q;
    double now;

    if (pulse_fd < 0 || pulse_dead || !pulse_lat_ok || audio_channels <= 0)
        return -1;

    now = pulse_now_ms();
    if (!pulse_lat_have || now - pulse_lat_wall >= PULSE_LATENCY_POLL_MS) {
        if (pulse_query_latency() < 0) {
            if (pulse_fd >= 0 && !pulse_dead)
                fprintf(stderr, "Pulse: no latency report; the output delay is unknown\n");
            pulse_lat_ok = 0;
            return -1;
        }
        now = pulse_lat_wall;
    }

    frame = audio_channels * 2LL;
    q = (pulse_lat_bytes + pulse_sent) / frame;
    if (pulse_lat_playing)
        q -= (long long)((now - pulse_lat_wall) * audio_rate / 1000.0);
    if (q < 0)
        q = 0;
    return q > 0x7fffffffLL ? 0x7fffffff : (int)q;
}

/* the part the server keeps itself; see audio_fragment_frames() */
static int audio_fragment_pulse(void) {
    return (int)(pulse_sink_bytes / (uint32_t)(audio_channels * 2));
}

static void audio_close_pulse(int drain) {
    struct pulse_ts t;
    size_t pos;

    if (pulse_fd < 0)
        return;

    if (pulse_channel != PULSE_INVALID && !pulse_dead) {
        int ok = 1;

        /* play out what is buffered, like SNDCTL_DSP_SYNC; not when
           the server has stopped playing, or the drain never ends */
        if (drain && !pulse_stalled) {
            ts_command(&t, PULSE_CMD_DRAIN_PLAYBACK);
            ts_u32(&t, pulse_channel);
            ok = pulse_request(&t, &pos) == 0;
        }
        /* deleting the stream discards anything still queued */
        if (ok) {
            ts_command(&t, PULSE_CMD_DELETE_PLAYBACK);
            ts_u32(&t, pulse_channel);
            (void)pulse_request(&t, &pos);
        }
    }
    pulse_reset();
}
#endif
