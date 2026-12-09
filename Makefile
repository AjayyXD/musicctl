CC       ?= cc
AR       ?= ar
CFLAGS   ?= -std=c11 -O2 -Wall -Wextra
PREFIX   ?= /usr/local

# Appended even if CPPFLAGS is given on the command line, so
# `make CPPFLAGS=-DMC_TIMEOUT_MS=3000` keeps working.
override CPPFLAGS += -Iinclude

BUILD := build
LIB   := $(BUILD)/libmusic_control.a
BIN   := $(BUILD)/musicctl

all: $(LIB) $(BIN)

$(LIB): $(BUILD)/music_control.o
	$(AR) rcs $@ $^

$(BIN): $(BUILD)/musicctl.o $(LIB)
	$(CC) $(CFLAGS) -o $@ $(BUILD)/musicctl.o $(LIB)

$(BUILD)/%.o: src/%.c include/music_control.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $@

install: $(BIN)
	install -Dm755 $(BIN) $(DESTDIR)$(PREFIX)/bin/musicctl

clean:
	rm -rf $(BUILD)

.PHONY: all install clean