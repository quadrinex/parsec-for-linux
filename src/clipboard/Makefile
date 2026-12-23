# src/clipboard/Makefile — Windows clipboard gateway (plh-clipsync.exe). Owner: eclaireur.
# Called from the root: make -C src/clipboard (ROOT = repository root).
ROOT     ?= $(abspath ../..)
B        := $(ROOT)/build/clipboard
MINGW    ?= x86_64-w64-mingw32-gcc
PECFLAGS := -std=c11 -O2 -Wall -Wextra -MMD -MP -DPLH_CLIP_BRIDGE -I$(ROOT)/src/bridge
CLIENT   := $(ROOT)/src/bridge/client/plh_client.c
OBJS     := $(B)/plh-clipsync.o $(B)/plh_client.o
DEPS     := $(OBJS:.o=.d)

all: $(B)/plh-clipsync.exe

$(B)/plh-clipsync.o: plh-clipsync.c
	@mkdir -p $(B)
	$(MINGW) $(PECFLAGS) -c -o $@ $<

$(B)/plh_client.o: $(CLIENT)
	@mkdir -p $(B)
	$(MINGW) $(PECFLAGS) -c -o $@ $<

$(B)/plh-clipsync.exe: $(OBJS)
	@mkdir -p $(B)
	$(MINGW) -o $@ $(OBJS) -lws2_32 -luser32

-include $(DEPS)

clean:
	rm -rf $(B)

.PHONY: all clean
