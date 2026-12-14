CC      ?= gcc
OBJCOPY ?= objcopy

TARGET_MACHINE := $(shell $(CC) -dumpmachine)

ifeq ($(findstring x86_64,$(TARGET_MACHINE)),x86_64)
ELF_FORMAT = elf64-x86-64
ELF_ARCH   = i386:x86-64
else ifneq ($(findstring i386,$(TARGET_MACHINE)),)
ELF_FORMAT = elf32-i386
ELF_ARCH   = i386
STATIC = -static
else ifneq ($(findstring i686,$(TARGET_MACHINE)),)
ELF_FORMAT = elf32-i386
ELF_ARCH   = i386
else
$(error Unsupported target: $(TARGET_MACHINE))
endif

# Audio backends (audio/README.md). With several, audio_init() tries them in
# the order Pulse, OSS, TinyALSA. AUDIO_HAVE_PULSE talks to PulseAudio or
# PipeWire over its socket, without libpulse, so a static build still works.
AUDIO   ?= -DAUDIO_HAVE_PULSE -DAUDIO_HAVE_OSS -DAUDIO_HAVE_TINYALSA

# Pulse buffer. The 50 ms default left mop at the edge of underruns: the
# server keeps part of it, so a stall of 30 ms already ran the stream dry.
# With a 20 ms server period ("early requests") the whole 300 ms is mop's
# stream buffer, which rode out 200 ms stalls in tests. A music player
# loses nothing by it: Ctrl-C discards the buffer (audio_drop).
PULSE   ?= -DAUDIO_PULSE_LATENCY_MS=300 -DAUDIO_PULSE_PERIOD_MS=20 \
           -DAUDIO_PULSE_APP_NAME='"mop"'

# mmidi is used only as a MIDI file parser: leave out its OSS player,
# effects, sample models and built-in bank, and keep one synth voice.
MMIDI   = -DMM_NO_OSS -DMM_NO_REVERB -DMM_NO_CHORUS -DMM_NO_MODELS -DMAXVOICE=1

CFLAGS  ?= -Os -std=gnu99 -Wall -Wextra -Wshadow -Wno-deprecated-declarations \
           -ffunction-sections -fdata-sections
CPPFLAGS += -I. -I./audio $(AUDIO) $(PULSE) $(MMIDI)

# Opal is compiled on its own at -O2: Opal 4 is many small functions per
# operator per sample, and at -Os they are not inlined, which made it
# take 1.7 times as long (more on slow 32-bit machines).
OPAL_CFLAGS ?= -O2

LDFLAGS ?= $(STATIC) -Wl,--gc-sections,--sort-common,-s,-z,noexecstack
LDLIBS  = -lm

TARGET  = mop
BANK    = mop.bnk
BANKOBJ = mop_bnk.o
OPALOBJ = mop_opal.o

SRCS    = mop.c audio/audio.c audio/pcm.c mmidi/mmidi.c mmidi/mmmodel.c
HDRS    = audio/audio.h audio/pcm.h mmidi/mmidi.h mmidi/mmmodel.h opal/opal.h opal/opal.c

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS) $(BANKOBJ) $(OPALOBJ)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(SRCS) $(OPALOBJ) $(BANKOBJ) $(LDLIBS)

$(OPALOBJ): opal/opal.c opal/opal.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OPAL_CFLAGS) -c -o $@ opal/opal.c

# The symbol names (_binary_mop_bnk_start/_end) come from the input file
# name, not the output name.
$(BANKOBJ): $(BANK)
	$(OBJCOPY) -I binary -O $(ELF_FORMAT) -B $(ELF_ARCH) \
		--add-section .note.GNU-stack=/dev/null $< $@

clean:
	rm -f $(TARGET) $(BANKOBJ) *.o
