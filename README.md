https://github.com/user-attachments/assets/87c7bb41-bece-4cca-9077-bf52b81d98b6

# mop

A small, self-contained MIDI player for Linux that renders General MIDI
files through OPL3 FM synthesis — the classic AdLib / Sound Blaster sound
of DOS-era games, not sampled/wavetable playback.

It's built to be tiny. Stripped x86-64 builds come in at about
**50 KB** with OSS only, 58 KB with OSS and TinyALSA, and 66 KB with
the PulseAudio/PipeWire backend as well (the default). A static 32-bit
build linked against uClibc, with all three backends, is about 89 KB.

## Why

Most MIDI players either need a full audio/synth stack, or lean on
wavetable soundfonts to get General MIDI sound (which is a different
sound entirely — more like an SB16 AWE than a plain AdLib/SB16). This
project goes the other way: a minimal MIDI parser feeding a
cycle-accurate OPL3 emulator, with no dependencies beyond the
libraries below (all bundled) and your audio device.

## Features

- MIDI file format 0, 1 and 2, also RIFF RMID (`.rmi`), MacBinary and
  files damaged by a text-mode transfer
- Standard AdLib `.bnk` instrument banks (melodic and percussion)
- Junglevision `.op3` banks (the Windows 9x OPL3 driver format), with
  2- and 4-operator instruments and fixed-pitch drums; the format is
  told by the file's content, not its name
- Note on/off, program change, pitch bend, tempo changes
- Controllers: 7 (volume), 11 (expression), 64 (sustain), 120/123 (all notes off)
- Full 18-voice OPL3 polyphony (both register banks), with
  least-recently-released voice stealing; a 4-operator note takes one of
  the six OPL3 channel pairs, so a 4-operator bank has up to 6
  4-operator voices plus 6 2-operator ones
- Stereo panning via controller 10
- PulseAudio/PipeWire (without libpulse), OSS `/dev/dsp` and TinyALSA
  output
- A `-r`/`-n`/`-p`/`-d`/`-b` test mode for auditioning single instruments
  or chords without a MIDI file

## How it works

- **MIDI parsing** — the parser of [mmidi](https://github.com/realgraybox/mmidi)
  v2 (v2.1.1, zlib). mop loads the file with `mm_load_file()` and reads
  the events, sorted and with tempo applied, with `mm_get_event()`. mop
  never calls mmidi's synthesizer, so the linker drops it and only the
  parser (about 4 KB) ends up in the binary.
- **FM synthesis** — [Opal](https://github.com/RealBitdancer/opal) 2.0.2,
  a cycle-accurate OPL2/OPL3 (YMF262) emulator in C11. The C port is
  MIT; the emulation core is the public-domain Opal by Shayde/Reality.
  Opal 3.0 and later are a rewrite: with mop's register writes it sounds
  the same (4-operator instruments included) but runs about 1.4 times
  as many instructions, which on one older machine took mop from 6% to
  21% CPU. So mop stays on 2.0.2.
- **Audio output** — [audio](https://github.com/realgraybox/audio):
  one file with PulseAudio/PipeWire, OSS and TinyALSA backends.
- **Instrument banks** — AdLib BNK and Junglevision OP3, both turned into
  OPL register values at load time. With a 4-operator instrument mop
  puts a channel pair into 4-operator mode (register 104h) for the note,
  and back to two 2-operator channels when the pair is needed for one.
  Volume and velocity scale every operator that is heard (each carrier).

## Building

```sh
make                                   # Pulse, OSS and TinyALSA
make AUDIO="-DAUDIO_HAVE_OSS"          # OSS only
make AUDIO="-DAUDIO_HAVE_OSS -DAUDIO_HAVE_TINYALSA"
```

With several backends, `audio_init()` tries them in the order Pulse,
OSS, TinyALSA. See [audio/README.md](audio/README.md) for the card
choice (`AUDIO_TINYALSA_CARD`, `AUDIO_OSS_DEVICE`) and Pulse settings.
The Pulse stream buffer is 300 ms with a 20 ms server period, so that a
busy desktop doesn't cause underruns; set `PULSE=...` to change it, e.g.
`make PULSE="-DAUDIO_PULSE_LATENCY_MS=150 -DAUDIO_PULSE_PERIOD_MS=20"`.
On i386 the Makefile links statically.

## Usage

```sh
# Play a MIDI file with an external instrument bank
./mop song.mid instruments.bnk
./mop -b instruments.bnk song.mid
./mop -b fat4.op3 song.mid

# Play a MIDI file using the built-in bank
./mop song.mid
```

### Instrument test mode

```sh
# Single note: program 1 from mop.bnk, note 60 (middle C), 1500ms
./mop -b mop.bnk -p 1 -n 60 -d 1500

# The same from the built-in bank
./mop -p 1 -n 60 -d 1500

# C major chord (C4, E4, G4)
./mop -b mop.bnk -p 1 -n "60,64,67" -d 1500

# G7 chord (G3, B3, D4, F4)
./mop -b mop.bnk -p 1 -n "55,59,62,65" -d 1500

# Raw 30-byte AdLib instrument, as hex, with a chord
./mop -r 00000101030F050001030F000000000001040D0700020400000001010000 -n "60,64,67" -d 1500
```

| Flag | Meaning |
|------|---------|
| `-w <file>` | Write a WAV file (`-` = stdout) instead of playing, as fast as the machine renders |
| `-b <file>` | Load instrument bank from a `.bnk` or `.op3` file (default: the built-in bank) |
| `-p <n>` | Program (instrument) number from the bank |
| `-r <hex>` | Raw 30-byte AdLib instrument definition (60 hex chars) |
| `-n <note[,note...]>` | Note (or comma-separated chord) as a MIDI note number |
| `-d <ms>` | Note duration in milliseconds |

## Limitations

- No SysEx or meta-event handling beyond tempo (the parser skips
  lyrics, text and markers)
- No aftertouch, RPN pitch-bend range (fixed at ±2 semitones) or
  modulation wheel
- 18-voice polyphony ceiling — dense arrangements will still steal voices
- No General MIDI loudness normalization; playback volume follows
  whatever each file's CC7/velocity data specifies

## Built-in instrument bank

`mop.bnk`, compiled into the binary, is the General MIDI bank of the
Miles Audio Interface Library (AIL) as shipped with Star Control 3
(Legend Entertainment, 1996): the "Fat Man" 2-operator set by
George Sanger's Team Fat, which many AIL games used (Albion, Settlers 2,
Sensible Soccer and others). It was taken from `sc3.opl` in
[adlmidi](https://github.com/bisqwit/adlmidi/tree/master/fm_banks/opl_files)
and converted to BNK with OPL3 Bank Editor 1.5.1. libADLMIDI lists it
as "AIL (The Fat Man 2op set, default AIL)"; OPL3 Bank Editor's
`fat2.op3` holds the same set.

The bank has no stated license, and mop's zlib license does not cover it:
anyone who needs a bank with clear terms can load another with `-b`
or replace `mop.bnk` before building.

## License

mop's source is licensed under the zlib license, see
[LICENSE](LICENSE). The built-in bank is not; see above.

Bundled dependencies carry their own licenses:

- [mmidi](https://github.com/realgraybox/mmidi) — zlib, `mmidi/LICENSE`
- [Opal](https://github.com/RealBitdancer/opal) — MIT, `opal/LICENSE`
  and `opal/THIRD_PARTY_LICENSES.md`
- [audio](https://github.com/realgraybox/audio) — zlib; its TinyALSA
  part (`audio/pcm.c`, `pcm.h`, `asoundlib.h`) is BSD-3-Clause,
  Copyright 2011 The Android Open Source Project

A binary built with TinyALSA must carry the BSD notice from
`audio/pcm.c` in its documentation, and every binary the MIT notice from
`opal/LICENSE`.

## Acknowledgments

- Shayde of Reality, for the original public-domain Opal core
- [RealBitdancer](https://github.com/RealBitdancer/opal) for Opal
