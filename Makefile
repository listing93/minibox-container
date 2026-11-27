# minibox - 用 C 寫的迷你 container runtime

CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -Wall -Wextra -Wshadow -Wformat=2 -D_GNU_SOURCE
LDFLAGS ?=

SRC_DIR   := src
BUILD_DIR := build
BIN       := $(BUILD_DIR)/minibox
PROBE     := $(BUILD_DIR)/secprobe
ROOTFS    := rootfs/alpine

SRCS := $(wildcard $(SRC_DIR)/*.c)
OBJS := $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(SRCS))
DEPS := $(OBJS:.o=.d)

.PHONY: all clean test rootfs

all: $(BIN)

$(BIN): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD_DIR):
	mkdir -p $@

# 測試 seccomp 用的小程式（直接發出系統呼叫）
$(PROBE): tests/secprobe.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $<

test: $(BIN) $(PROBE)
	bash tests/test_m1.sh $(BIN)
	bash tests/test_m2.sh $(BIN) $(ROOTFS)
	bash tests/test_m3.sh $(BIN) $(ROOTFS)
	bash tests/test_m4.sh $(BIN) $(ROOTFS)
	bash tests/test_m5.sh $(BIN) $(ROOTFS)
	bash tests/test_m6.sh $(BIN) $(ROOTFS)
	bash tests/test_security.sh $(BIN) $(ROOTFS) $(PROBE)

# 下載 Alpine minirootfs 給 --rootfs 使用（已存在就略過）
rootfs:
	bash scripts/get-rootfs.sh $(ROOTFS)

clean:
	rm -rf $(BUILD_DIR)

-include $(DEPS)
