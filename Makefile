-include Makefile.local

CFLAGS := -O2 -Wall -Wextra
CFLAGS += -I./include/
LDFLAGS := -llog

BIN_DIR := bin
SRC_DIR := src
COMPAT_DIR := $(BIN_DIR)/compat

OBJS =
OBJS += $(sort $(patsubst %.c,%.o,$(wildcard $(SRC_DIR)/*.c)))
COMPAT_OBJS := $(patsubst $(SRC_DIR)/%.c,$(COMPAT_DIR)/%.o,$(sort $(wildcard $(SRC_DIR)/*.c)))
HEADERS := $(wildcard include/*.h)

.PHONY: all clean su su-compat

all: su

clean:
	$(RM) $(OBJS) $(COMPAT_OBJS) $(BIN_DIR)/su $(BIN_DIR)/su-compat

su: $(BIN_DIR)/su

su-compat: $(BIN_DIR)/su-compat

$(BIN_DIR)/su: $(OBJS) | $(BIN_DIR)
	$(CC) -o $@ $^ $(LDFLAGS) $(EXTRA_LDFLAGS)

$(BIN_DIR)/su-compat: $(COMPAT_OBJS) | $(BIN_DIR)
	$(CC) -o $@ $^ $(LDFLAGS) $(EXTRA_LDFLAGS)

$(BIN_DIR) $(COMPAT_DIR):
	mkdir -p $@

%.o: %.c $(HEADERS)
	$(CC) -o $@ $< -c $(CFLAGS) $(EXTRA_CFLAGS)

$(COMPAT_DIR)/%.o: $(SRC_DIR)/%.c $(HEADERS) | $(COMPAT_DIR)
	$(CC) -o $@ $< -c $(CFLAGS) $(EXTRA_CFLAGS) -DSU_COMPAT_PTY=1
