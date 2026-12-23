# src/clipboard/Makefile — Windows clipboard gateway (plh-clipsync.exe). Owner: eclaireur.
# Called from the root: make -C src/clipboard (ROOT = repository root).
ROOT     ?= $(abspath ../..)
B        := $(ROOT)/build/clipboard
MINGW    ?= x86_64-w64-mingw32-gcc
PECFLAGS := -std=c11 -O2 -Wall -Wextra

all: $(B)/plh-clipsync.exe

$(B)/plh-clipsync.exe: plh-clipsync.c
	@mkdir -p $(B)
	$(MINGW) $(PECFLAGS) -o $@ $< -luser32

clean:
	rm -rf $(B)

.PHONY: all clean
