# minibox - 用 C 寫的迷你 container runtime

CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -Wall -Wextra -Wshadow -Wformat=2 -D_GNU_SOURCE
LDFLAGS ?=

SRC_DIR   := src
BUILD_DIR := build
BIN       := $(BUILD_DIR)/minibox
PROBE     := $(BUILD_DIR)/secprobe
IMGPROBE  := $(BUILD_DIR)/imgprobe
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

# 不經過網路測試 tar、JSON、SHA-256 的小程式
$(IMGPROBE): tests/imgprobe.c $(BUILD_DIR)/tar.o $(BUILD_DIR)/json.o \
		$(BUILD_DIR)/sha256.o $(BUILD_DIR)/util.o
	$(CC) $(CFLAGS) -I$(SRC_DIR) $(LDFLAGS) -o $@ $^

test: $(BIN) $(PROBE) $(IMGPROBE)
	bash tests/test_m1.sh $(BIN)
	bash tests/test_m2.sh $(BIN) $(ROOTFS)
	bash tests/test_m3.sh $(BIN) $(ROOTFS)
	bash tests/test_m4.sh $(BIN) $(ROOTFS)
	bash tests/test_m5.sh $(BIN) $(ROOTFS)
	bash tests/test_m6.sh $(BIN) $(ROOTFS)
	bash tests/test_security.sh $(BIN) $(ROOTFS) $(PROBE)
	bash tests/test_oci.sh $(BIN) $(ROOTFS) $(IMGPROBE)

# 下載 Alpine minirootfs 給 --rootfs 使用（已存在就略過）
rootfs:
	bash scripts/get-rootfs.sh $(ROOTFS)

clean:
	rm -rf $(BUILD_DIR)

-include $(DEPS)
