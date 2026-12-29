# src/encode — native encoder (libplhenc.a) + encbench bench.
ROOT    := $(abspath ../..)
OUT     := $(ROOT)/build/encode
CC      ?= cc
CORE_PKGS := libva libva-drm libdrm
HAVE_GBM  := $(shell pkg-config --exists gbm && echo 1 || echo 0)
GBM_CFLAGS := $(if $(filter 1,$(HAVE_GBM)),$(shell pkg-config --cflags gbm),)
GBM_LIBS   := $(if $(filter 1,$(HAVE_GBM)),$(shell pkg-config --libs gbm),)
HARDEN_CFLAGS  := -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 -Wformat -Wformat-security
HARDEN_LDFLAGS := -pie -Wl,-z,relro,-z,now
CFLAGS  += -std=c11 -O2 -g -Wall -Wextra -fPIC -Iinclude $(shell pkg-config --cflags $(CORE_PKGS))
EXE_CFLAGS := $(filter-out -fPIC,$(CFLAGS)) $(HARDEN_CFLAGS) -fPIE
LDLIBS  += $(shell pkg-config --libs $(CORE_PKGS)) -lm -ldl

LIBSRC  := plh_enc.c vaapi/va_enc.c nvenc/nvenc_enc.c software/sw_enc.c bitstream/plh_hdr.c
LIBOBJ  := $(patsubst %.c,$(OUT)/obj/%.o,$(LIBSRC))

.PHONY: all test clean
MINGW   ?= x86_64-w64-mingw32-gcc
PECFLAGS := -O2 -std=c11 -Wall -Wextra
CLIENT  := ../bridge/client/plh_client.c

ENC_EXE_OBJS := $(OUT)/obj/bench/encbench.o $(OUT)/obj/tests/test_api.o \
                $(OUT)/obj/tests/plh-enctest.o $(OUT)/obj/client/plh_client.o
ENC_PE_OBJS  := $(OUT)/obj-pe/tests/plh-enctest.o $(OUT)/obj-pe/client/plh_client.o

all: $(OUT)/libplhenc.a $(if $(filter 1,$(HAVE_GBM)),$(OUT)/encbench,) $(OUT)/test_api $(OUT)/plh-enctest $(OUT)/plh-enctest.exe

$(OUT)/obj/tests/plh-enctest.o: tests/plh-enctest.c
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -O2 -g -Wall -Wextra $(HARDEN_CFLAGS) -fPIE -MMD -MP -c $< -o $@

$(OUT)/obj/client/plh_client.o: $(CLIENT)
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -O2 -g -Wall -Wextra $(HARDEN_CFLAGS) -fPIE -MMD -MP -c $< -o $@

$(OUT)/plh-enctest: $(OUT)/obj/tests/plh-enctest.o $(OUT)/obj/client/plh_client.o
	@mkdir -p $(dir $@)
	$(CC) $(HARDEN_LDFLAGS) $^ -lpthread -o $@

$(OUT)/obj-pe/tests/plh-enctest.o: tests/plh-enctest.c
	@mkdir -p $(dir $@)
	$(MINGW) $(PECFLAGS) -MMD -MP -c $< -o $@

$(OUT)/obj-pe/client/plh_client.o: $(CLIENT)
	@mkdir -p $(dir $@)
	$(MINGW) $(PECFLAGS) -MMD -MP -c $< -o $@

$(OUT)/plh-enctest.exe: $(OUT)/obj-pe/tests/plh-enctest.o $(OUT)/obj-pe/client/plh_client.o
	@mkdir -p $(dir $@)
	$(MINGW) $(PECFLAGS) $^ -lws2_32 -o $@

$(OUT)/obj/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(HARDEN_CFLAGS) -MMD -MP -c $< -o $@

$(OUT)/libplhenc.a: $(LIBOBJ)
	@mkdir -p $(dir $@)
	ar rcs $@ $^

$(OUT)/obj/bench/encbench.o: bench/encbench.c
	@mkdir -p $(dir $@)
	$(CC) $(EXE_CFLAGS) $(GBM_CFLAGS) -MMD -MP -c $< -o $@

$(OUT)/encbench: $(OUT)/obj/bench/encbench.o $(OUT)/libplhenc.a
	@mkdir -p $(dir $@)
	$(CC) $(HARDEN_LDFLAGS) $< $(OUT)/libplhenc.a $(LDLIBS) $(GBM_LIBS) -o $@

$(OUT)/obj/tests/test_api.o: tests/test_api.c
	@mkdir -p $(dir $@)
	$(CC) $(EXE_CFLAGS) -MMD -MP -c $< -o $@

$(OUT)/test_api: $(OUT)/obj/tests/test_api.o $(OUT)/libplhenc.a
	@mkdir -p $(dir $@)
	$(CC) $(HARDEN_LDFLAGS) $< $(OUT)/libplhenc.a $(LDLIBS) -o $@

test: all
	$(OUT)/test_api
	./tests/run-tests.sh $(OUT)
	./tests/run-size-tests.sh native

clean:
	rm -rf $(OUT)

# ---- N3: amfrt64.dll (public AMF API, PE) + SimpleEncoder test client (mingw g++) ----
MINGWXX ?= x86_64-w64-mingw32-g++
AMFFLAGS := -std=gnu++17 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-overloaded-virtual -Wno-delete-non-virtual-dtor -D_Static_assert=static_assert
$(OUT)/amf/client.o: ../bridge/client/plh_client.c
	@mkdir -p $(dir $@)
	$(MINGW) -std=c11 -O2 -Wall -MMD -MP -c $< -o $@

$(OUT)/amf/amfrt64.dll: amf/amfrt.cpp $(OUT)/amf/client.o
	@mkdir -p $(dir $@)
	$(MINGWXX) $(AMFFLAGS) -shared -static -I. -MMD -MP -MF $(OUT)/amf/amfrt64.d $< $(OUT)/amf/client.o -o $@ -lws2_32 -lole32

$(OUT)/amf/amf-simple.exe: tests/amf-simple.cpp
	@mkdir -p $(dir $@)
	$(MINGWXX) $(AMFFLAGS) -static -MMD -MP -MF $(OUT)/amf/amf-simple.d $< -o $@ -ld3d11

amf: $(OUT)/amf/amfrt64.dll $(OUT)/amf/amf-simple.exe
.PHONY: amf

$(OUT)/amf/amf-sizes.exe: tests/amf-sizes.cpp
	@mkdir -p $(dir $@)
	$(MINGWXX) $(AMFFLAGS) -static -MMD -MP -MF $(OUT)/amf/amf-sizes.d $< -o $@ -ld3d11
amf: $(OUT)/amf/amf-sizes.exe

# Size changes through amfrt64.dll under Wine, private bridge (about 6 min): make -C src/encode test-sizes
test-sizes: all amf
	./tests/run-size-tests.sh amf
.PHONY: test-sizes

DEPS := $(LIBOBJ:.o=.d) $(ENC_EXE_OBJS:.o=.d) $(ENC_PE_OBJS:.o=.d) \
        $(OUT)/amf/client.d $(OUT)/amf/amfrt64.d $(OUT)/amf/amf-simple.d $(OUT)/amf/amf-sizes.d
-include $(DEPS)
