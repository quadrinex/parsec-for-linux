# Root Makefile: delegates to each module (each has its own local Makefile).
MODULES := src/bridge src/capture src/encode src/input src/audio src/clipboard
MINGW_CC ?= x86_64-w64-mingw32-gcc

.PHONY: all native amf runtime test test-full clean $(MODULES)

all: $(MODULES) amf runtime

# Builds native Linux binaries only (used with prebuilt PE DLLs/EXEs from a release tarball).
native:
	$(MAKE) -C src/bridge native

amf: src/encode
	$(MAKE) -C src/encode amf

runtime: build/runtime/winctl.exe

build/runtime/winctl.exe: runtime/tools/winctl.c
	@mkdir -p $(dir $@)
	$(MINGW_CC) -O2 -Wall -Wextra -municode -o $@ $<

$(MODULES):
	@if [ -f $@/Makefile ]; then $(MAKE) -C $@; else echo "[skip] $@ : no Makefile"; fi

test: all
	@if [ -f tests/Makefile ]; then $(MAKE) -C tests; else echo "tests/Makefile absent"; exit 1; fi

# Criterion 5: everything, intrusive tests included, fails on any SKIP.
test-full: all
	$(MAKE) -C tests test-full

clean:
	@for m in $(MODULES) tests; do [ -f $$m/Makefile ] && $(MAKE) -C $$m clean || true; done
	rm -rf build
