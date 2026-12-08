VERSION := 0.1.0
PACKAGE := speaker-tune
CC ?= gcc
CFLAGS ?= -O3 -fno-math-errno -fno-trapping-math -Wall -Wextra -Werror
LDFLAGS ?=
LDLIBS ?= -lexpat -lm
PREFIX ?= /usr/local
LIBDIR ?= $(PREFIX)/lib
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share
PYTHON ?= python3

BUILD_DIR := build
PLUGIN := $(BUILD_DIR)/speaker_tune.so
SRCS := src/speaker_tune_ladspa.c src/speaker_tune_dsp.c src/speaker_tune_fft.c src/speaker_tune_xml.c
HDRS := src/ladspa_abi.h src/speaker_tune_dsp.h src/speaker_tune_fft.h src/speaker_tune_tables.h src/speaker_tune_xml.h
OBJS := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SRCS))

.PHONY: all check install dist clean

all: $(PLUGIN)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.c $(HDRS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -pthread -fPIC -fvisibility=hidden -c $< -o $@

$(PLUGIN): $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -shared $(OBJS) $(LDLIBS) -o $@

check: $(PLUGIN)
	$(PYTHON) tests/test_speaker_tune.py $(PLUGIN)

install: $(PLUGIN)
	install -Dm755 $(PLUGIN) $(DESTDIR)$(LIBDIR)/ladspa/speaker_tune.so
	install -Dm755 tools/speaker-tune-ctl.py $(DESTDIR)$(BINDIR)/speaker-tune-ctl
	install -Dm755 tools/speaker-tune-sof-tplg.py $(DESTDIR)$(BINDIR)/speaker-tune-sof-tplg
	install -Dm644 tools/speaker-tune-volume-sync.lua $(DESTDIR)$(DATADIR)/wireplumber/scripts/speaker-tune-volume-sync.lua
	install -Dm644 examples/60-speaker-tune.conf $(DESTDIR)$(DATADIR)/speaker-tune/examples/60-speaker-tune.conf
	install -Dm644 examples/calibration.xml $(DESTDIR)$(DATADIR)/speaker-tune/examples/calibration.xml

dist:
	mkdir -p dist
	tar --sort=name --owner=0 --group=0 --numeric-owner \
	  --exclude='./.git' --exclude='./build' --exclude='./dist' \
	  --exclude='./result*' --exclude='__pycache__' \
	  --transform='s,^\.,$(PACKAGE)-$(VERSION),' \
	  -czf dist/$(PACKAGE)-$(VERSION).tar.gz .

clean:
	rm -f $(PLUGIN) $(OBJS)
	rmdir $(BUILD_DIR) 2>/dev/null || true
