# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Michal Kwolek

NAME    := hwstrain
VERSION := $(shell sed -n 's/^\#define PROG_VERSION "\(.*\)"/\1/p' src/engine.h)

CC      ?= gcc
NASM    ?= nasm
CFLAGS  ?= -O2 -g
# Required flags, kept separate so that `make CFLAGS=...` cannot drop them:
# -march=x86-64: the C code must run on any x86-64 CPU; SIMD lives in the asm kernels.
# -ffp-contract=off: the C reference must not fuse x*x - c into an FMA.
REQ_CFLAGS := -std=gnu11 -Wall -Wextra -march=x86-64 -ffp-contract=off -pthread
LDLIBS  += -lm -pthread

SRC := main engine workers calibrate selftest detect monitor report reference util
OBJ := $(SRC:%=build/%.o) build/kernels.o
HDR := $(wildcard src/*.h)

all: $(NAME)

$(NAME): $(OBJ)
	$(CC) $(REQ_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

build/%.o: src/%.c $(HDR) | build
	$(CC) $(REQ_CFLAGS) $(CFLAGS) -c -o $@ $<

build/kernels.o: src/kernels.asm | build
	$(NASM) -f elf64 -g -o $@ $<

build:
	mkdir -p build

# fully static binary for distribution (runs on any x86-64 Linux distribution)
static: $(OBJ)
	$(CC) $(REQ_CFLAGS) $(CFLAGS) -static -o $(NAME)-static $(OBJ) $(LDLIBS)
	strip $(NAME)-static

# checks: SIMD kernels vs. C reference, and instruction encodings per variant
check: $(NAME)
	./$(NAME) selftest
	./tools/check-encodings.sh build/kernels.o

dist: static
	rm -rf dist && mkdir -p dist/$(NAME)-$(VERSION)
	cp $(NAME)-static dist/$(NAME)-$(VERSION)/$(NAME)
	cp README.md LICENSE dist/$(NAME)-$(VERSION)/
	tar -C dist -czf dist/$(NAME)-$(VERSION)-linux-x86_64.tar.gz $(NAME)-$(VERSION)

clean:
	rm -rf build dist $(NAME) $(NAME)-static

.PHONY: all static check dist clean
