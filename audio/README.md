# audio
Single-file audio abstraction (audio.c).
PulseAudio/PipeWire, OSS and TinyALSA backends.
Compile-time backend selection.

Contract:
    Signed 16-bit little-endian PCM
    Interleaved stereo (2 channels)
    frames is the number of stereo frames, not bytes

Backend selection
Control backends at compile time:

    -DAUDIO_HAVE_PULSE – enable the shared sound-server backend
    -DAUDIO_HAVE_OSS – enable OSS
    -DAUDIO_HAVE_TINYALSA – enable TinyALSA

audio_init() tries them in this order: Pulse, OSS, TinyALSA.

Pulse backend
OSS and TinyALSA open the sound card directly, so other programs
cannot play while yours runs. The Pulse backend instead sends audio
to the desktop sound server, which mixes it with every other program.

It speaks the PulseAudio native protocol itself over the server's
Unix socket. PipeWire serves the same protocol (pipewire-pulse), so
it works on both. No libpulse, libpipewire or alsa-lib is linked,
and the program can still be linked with -static (glibc or musl).

Socket lookup: $PULSE_SERVER (unix: paths only), $PULSE_RUNTIME_PATH,
$XDG_RUNTIME_DIR/pulse/native, /run/user/<uid>/pulse/native,
/var/run/pulse/native.

Optional settings:

    -DAUDIO_PULSE_APP_NAME="\"name\"" – name shown in the volume mixer
    -DAUDIO_PULSE_LATENCY_MS=50 – server-side buffer length
    -DAUDIO_PULSE_PERIOD_MS=20 – how much the server takes at a time
        (default: the server decides from the buffer length)
    -DAUDIO_PULSE_STALL_MS=2000 – how long a write waits for room

audio_write() waits only until the server has room for more audio,
the same way a write to /dev/dsp waits. If the server takes nothing
for AUDIO_PULSE_STALL_MS, it is not playing - typically another
program has the sound card to itself (an old SDL 1 player using ALSA
or OSS directly) - and audio_write() fails instead of waiting forever.
audio_close() then skips playing out the buffer, which would also wait
forever.

Output delay
    audio_queued_frames() – frames written but not yet played, in the
        caller's frames (at the caller's rate, also when resampling),
        or -1 if the backend cannot tell
    audio_fragment_frames() – the OSS fragment, or the part the Pulse
        server keeps itself, in caller frames; 0 if none
A program that times pictures to the sound (a music visualiser, a
player with a moving cursor) uses these: what is heard now is what
was written audio_queued_frames() ago. Many OSS drivers only update
the delay once per fragment, so smooth it.

OSS fragments: audio.c asks for 16 fragments of 4096 bytes (about
21 ms at 48 kHz stereo; -DAUDIO_OSS_FRAGMENT=0xMMMMSSSS to change).
Some drivers pick huge fragments by themselves - ALSA's OSS emulation
on Intel HDA chose 32 x 512 ms, and after the request 16 x 128 ms -
and only count a fragment as queued once it is full. audio.c then
adds the part being filled, so audio_queued_frames() is never less
than what is really queued; with drivers that do count it, it can be
up to one fragment more. A program that keeps only a little audio
queued should therefore keep audio_fragment_frames() more than it
aims for, or the device may run dry while a fragment is filling.
-DAUDIO_DEBUG (or -DDEBUG_TIMING) prints the buffer the driver chose.

Pulse delay: audio_queued_frames() asks the server (the latency query
libpulse uses) at most every 10 ms and counts from its answer in
between. The server's buffer has two parts: the stream buffer, where
writes go, and the part it keeps itself in front of the device
(audio_fragment_frames()). A write waits when the stream buffer is
full. With the default settings the server splits
AUDIO_PULSE_LATENCY_MS about in half between them (PipeWire: 50 ms
gives about 28 + 22 ms), so a program that keeps a target amount
queued and must not wait in audio_write() needs
AUDIO_PULSE_LATENCY_MS well above target + audio_fragment_frames().
With AUDIO_PULSE_PERIOD_MS set, the server keeps only that much itself
and the whole AUDIO_PULSE_LATENCY_MS is stream buffer, which gives a
lower delay for the same room: midiero keeps 70 ms + one period queued
with -DAUDIO_PULSE_LATENCY_MS=120 -DAUDIO_PULSE_PERIOD_MS=20.

Closing
    audio_close() – plays out the buffered audio, then closes
    audio_drop()  – discards the buffered audio and closes at once

Sample rates
The caller's rate is always kept: if a device can't run at it,
audio.c resamples (linear) to the rate the device runs at.
    Pulse – the sound server resamples
    OSS – the device may offer another rate; audio.c resamples to it
    TinyALSA – opens the hardware directly, so only rates the sound
        chip supports natively work. If the requested rate is refused,
        the device is opened at 48000 Hz (or 44100 Hz) and audio.c
        resamples to it

Sound card
Pulse plays on the card the sound server uses. OSS and TinyALSA open
a card themselves; audio.c picks it in this order:
    1. the environment, if set (then only that one):
           AUDIO_TINYALSA_CARD=1 (a number, or a name such as PCH)
           AUDIO_TINYALSA_DEVICE=0
           AUDIO_OSS_DEVICE=/dev/dsp1
    2. the default card in the ALSA configuration, /etc/asound.conf
       then ~/.asoundrc: defaults.pcm.card and defaults.pcm.device,
       or a pcm.!default block or string naming a card or "hw:1,0".
       Sound wizards (such as Puppy's) write this.
    3. every playback device that exists, cards 0-7, in order
       (/dev/snd/pcmC*D*p for TinyALSA, /dev/dsp, /dev/dsp1 ... for OSS)
ALSA's OSS emulation names card N /dev/dspN (card 0 is /dev/dsp).
The line "Audio: TinyALSA hw:1,0, ..." or "Audio: OSS /dev/dsp1, ..."
says which device was opened.

Example: wavplay
examples/wavplay.c is a small WAV player built on audio.c. It plays
uncompressed PCM WAV (8 or 16 bit, mono or stereo, any rate) and
doubles as a test tool for each backend.

    cc -O2 -DAUDIO_HAVE_PULSE -DAUDIO_HAVE_OSS -DAUDIO_HAVE_TINYALSA \
       -I. examples/wavplay.c audio.c pcm.c -o wavplay -static

    ./wavplay file.wav               # normal backend order
    ./wavplay -b pulse file.wav      # force one backend
    ./wavplay -b oss - < file.wav    # read from stdin

Ctrl-C stops playback at once (audio_drop); a second Ctrl-C kills it.
