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

# mmidi is used only as a MIDI file parser: leave out its OSS player,
# effects, sample models and built-in bank, and keep one synth voice.
MMIDI   = -DMM_NO_OSS -DMM_NO_REVERB -DMM_NO_CHORUS -DMM_NO_MODELS -DMAXVOICE=1

CFLAGS  ?= -Os -std=gnu99 -Wall -Wextra -Wshadow -Wno-deprecated-declarations \
           -ffunction-sections -fdata-sections
CPPFLAGS += -I. -I./audio $(AUDIO) $(MMIDI)

LDFLAGS ?= $(STATIC) -Wl,--gc-sections,--sort-common,-s,-z,noexecstack
LDLIBS  = -lm

TARGET  = mop
BANK    = mop.bnk
BANKOBJ = mop_bnk.o

SRCS    = mop.c audio/audio.c audio/pcm.c mmidi/mmidi.c mmidi/mmmodel.c
HDRS    = audio/audio.h audio/pcm.h mmidi/mmidi.h mmidi/mmmodel.h opal/opal.h opal/opal.c

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS) $(BANKOBJ)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(SRCS) $(BANKOBJ) $(LDLIBS)

# The symbol names (_binary_mop_bnk_start/_end) come from the input file
# name, not the output name.
$(BANKOBJ): $(BANK)
	$(OBJCOPY) -I binary -O $(ELF_FORMAT) -B $(ELF_ARCH) \
		--add-section .note.GNU-stack=/dev/null $< $@

clean:
	rm -f $(TARGET) $(BANKOBJ) *.o
