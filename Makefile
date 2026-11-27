# minibox - 用 C 寫的迷你 container runtime

CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -Wall -Wextra -Wshadow -Wformat=2 -D_GNU_SOURCE
LDFLAGS ?=

SRC_DIR   := src
BUILD_DIR := build
BIN       := $(BUILD_DIR)/minibox

SRCS := $(wildcard $(SRC_DIR)/*.c)
OBJS := $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(SRCS))
DEPS := $(OBJS:.o=.d)

.PHONY: all clean test

all: $(BIN)

$(BIN): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $^

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD_DIR):
	mkdir -p $@

test: $(BIN)
	bash tests/test_m1.sh $(BIN)

clean:
	rm -rf $(BUILD_DIR)

-include $(DEPS)
