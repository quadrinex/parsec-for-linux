# service.mk — "clipboard" service (0x05) linked into plh-bridge (included by src/bridge/Makefile).
# Paths are relative to the repository root.
CLIP_DIR := src/clipboard
SERVICE_SRCS += $(CLIP_DIR)/clip_service.c
SERVICE_CFLAGS += -I$(ROOT)/src/bridge
SERVICE_LIBS += -lpthread
