# src/bridge/Makefile — plh-bridge daemon + client library + tools/tests. Owner: capture.
# Called from the root: make -C src/bridge (ROOT = repository root).
ROOT  ?= $(abspath ../..)
B     := $(ROOT)/build/bridge
CC    ?= cc
MINGW ?= x86_64-w64-mingw32-gcc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra
HARDEN_CFLAGS  := -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 -Wformat -Wformat-security
HARDEN_LDFLAGS := -pie -Wl,-z,relro,-z,now
PECFLAGS := -O2 -std=c11 -Wall -Wextra

SERVICE_SRCS :=
SERVICE_PKGS :=
SERVICE_LIBS :=
SERVICE_CFLAGS :=
SERVICE_WL_PROTOCOLS :=
# each module may provide src/<module>/service.mk (see src/bridge/README.md)
-include $(wildcard $(ROOT)/src/*/service.mk)

BRIDGE_REL_SRCS := src/bridge/bridge.c $(SERVICE_SRCS)
WLGEN_H := $(patsubst %.xml,$(B)/gen/%-client-protocol.h,$(notdir $(SERVICE_WL_PROTOCOLS)))
WLGEN_C := $(patsubst %.xml,$(B)/gen/%-protocol.c,$(notdir $(SERVICE_WL_PROTOCOLS)))
BRIDGE_OBJS := $(patsubst %.c,$(B)/obj/%.o,$(BRIDGE_REL_SRCS)) $(patsubst $(B)/gen/%.c,$(B)/obj/gen/%.o,$(WLGEN_C))
PKG_CFLAGS := $(if $(SERVICE_PKGS),$(shell pkg-config --cflags $(sort $(SERVICE_PKGS))))
PKG_LIBS   := $(if $(SERVICE_PKGS),$(shell pkg-config --libs $(sort $(SERVICE_PKGS))))
vpath %.xml $(sort $(dir $(addprefix $(ROOT)/,$(SERVICE_WL_PROTOCOLS))))

TOOL_OBJS := \
	$(B)/obj/src/capture/tools/vout-probe.o \
	$(B)/obj/src/capture/tools/plh-captest.o \
	$(B)/obj/src/capture/tools/plh-vout-test.o \
	$(B)/obj/src/bridge/client/plh_client.o \
	$(B)/obj/src/bridge/tests/proto-sizes.o \
	$(B)/obj/src/capture/tools/test_token.o

PE_OBJS := \
	$(B)/obj-pe/src/capture/tools/plh-captest.o \
	$(B)/obj-pe/src/bridge/client/plh_client.o \
	$(B)/obj-pe/src/bridge/tests/proto-sizes.o \
	$(B)/obj-pe/src/bridge/tests/afunix-probe.o

all: $(B)/plh-bridge $(B)/plh-captest $(B)/plh-captest.exe $(B)/proto-sizes $(B)/proto-sizes.exe $(B)/afunix-probe.exe $(B)/vout-probe $(B)/plh-vout-test dxgi-proxy

native: $(B)/plh-bridge $(B)/plh-captest $(B)/proto-sizes $(B)/vout-probe $(B)/plh-vout-test
.PHONY: native dxgi-proxy

dxgi-proxy:
	$(MAKE) -C $(ROOT)/src/capture/dxgi ROOT=$(ROOT)

.SECONDARY: $(WLGEN_C) $(WLGEN_H)

$(B)/gen/%-client-protocol.h: %.xml
	@mkdir -p $(dir $@)
	wayland-scanner client-header $< $@
$(B)/gen/%-protocol.c: %.xml
	@mkdir -p $(dir $@)
	wayland-scanner private-code $< $@

$(B)/obj/gen/%.o: $(B)/gen/%.c | $(WLGEN_H)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(HARDEN_CFLAGS) -fPIE $(PKG_CFLAGS) -I$(B)/gen -MMD -MP -c $< -o $@

$(B)/obj/%.o: $(ROOT)/%.c | $(WLGEN_H)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(HARDEN_CFLAGS) -fPIE $(SERVICE_CFLAGS) $(PKG_CFLAGS) -I$(B)/gen -MMD -MP -c $< -o $@

$(B)/obj-pe/%.o: $(ROOT)/%.c
	@mkdir -p $(dir $@)
	$(MINGW) $(PECFLAGS) -MMD -MP -c $< -o $@

$(B)/plh-bridge: $(BRIDGE_OBJS)
	@mkdir -p $(B)
	$(CC) $(CFLAGS) $(HARDEN_LDFLAGS) -o $@ $(BRIDGE_OBJS) $(PKG_LIBS) $(SERVICE_LIBS)

$(B)/vout-probe: $(B)/obj/src/capture/tools/vout-probe.o $(B)/obj/gen/zkde-screencast-unstable-v1-protocol.o
	@mkdir -p $(B)
	$(CC) $(CFLAGS) $(HARDEN_LDFLAGS) -o $@ $^ $(shell pkg-config --libs wayland-client libpipewire-0.3)

$(B)/plh-captest: $(B)/obj/src/capture/tools/plh-captest.o $(B)/obj/src/bridge/client/plh_client.o
	@mkdir -p $(B)
	$(CC) $(CFLAGS) $(HARDEN_LDFLAGS) -o $@ $^ -lpthread

$(B)/plh-vout-test: $(B)/obj/src/capture/tools/plh-vout-test.o $(B)/obj/src/bridge/client/plh_client.o
	@mkdir -p $(B)
	$(CC) $(CFLAGS) $(HARDEN_LDFLAGS) -o $@ $^ -lpthread

$(B)/plh-captest.exe: $(B)/obj-pe/src/capture/tools/plh-captest.o $(B)/obj-pe/src/bridge/client/plh_client.o
	@mkdir -p $(B)
	$(MINGW) $(PECFLAGS) -o $@ $^ -lws2_32

$(B)/proto-sizes: $(B)/obj/src/bridge/tests/proto-sizes.o
	@mkdir -p $(B)
	$(CC) $(CFLAGS) $(HARDEN_LDFLAGS) -o $@ $^

$(B)/proto-sizes.exe: $(B)/obj-pe/src/bridge/tests/proto-sizes.o
	@mkdir -p $(B)
	$(MINGW) $(PECFLAGS) -o $@ $^

$(B)/test-token: $(B)/obj/src/capture/tools/test_token.o $(B)/obj/src/capture/portal_token.o
	@mkdir -p $(B)
	$(CC) $(CFLAGS) $(HARDEN_LDFLAGS) -o $@ $^

$(B)/afunix-probe.exe: $(B)/obj-pe/src/bridge/tests/afunix-probe.o
	@mkdir -p $(B)
	$(MINGW) $(PECFLAGS) -o $@ $^ -lws2_32

test: all $(B)/test-token
	$(ROOT)/src/bridge/tests/run-bridge-tests.sh $(B)

clean:
	rm -rf $(B)

.PHONY: all test clean

DEPS := $(sort $(BRIDGE_OBJS:.o=.d) $(TOOL_OBJS:.o=.d) $(PE_OBJS:.o=.d))
-include $(DEPS)
