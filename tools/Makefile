# Host C11 tools and test suites for Kagamian (ESP32-P4).
#
# Targets:
#   make -C tools all    Build reusable core objects and all 8 host binaries in tools/bin/
#   make -C tools test   Build and run all 5 unit/integration test suites (-O2)
#   make -C tools asan   Build and run all 5 test suites under ASan/UBSan/LSan (tools/bin/asan/)
#   make -C tools clean  Remove tools/bin/ and any stray tools/c/*.o

CC ?= cc

STD_FLAGS  := -std=c11 -D_POSIX_C_SOURCE=200809L
WARN_FLAGS := -Wall -Wextra -Werror -Wshadow
INC_FLAGS  := -Ic

CFLAGS       := -O2 $(STD_FLAGS) $(WARN_FLAGS) $(INC_FLAGS)
ASAN_CFLAGS  := -O1 -g -fsanitize=address,undefined $(STD_FLAGS) $(WARN_FLAGS) $(INC_FLAGS)
LDFLAGS_CORE := -lpthread -lm -lcurl -ljpeg

ASAN_ENV := ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
            UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1

BIN_DIR      := bin
OBJ_DIR      := $(BIN_DIR)/obj
ASAN_DIR     := $(BIN_DIR)/asan
ASAN_OBJ_DIR := $(ASAN_DIR)/obj

# Reusable host foundation library (kag_*)
CORE_SRCS := \
	c/kag_json.c \
	c/kag_fs.c \
	c/kag_net.c \
	c/kag_media.c \
	c/kag_dsp.c \
	c/kag_client.c

CORE_HDRS := \
	c/kag_json.h \
	c/kag_fs.h \
	c/kag_net.h \
	c/kag_media.h \
	c/kag_dsp.h \
	c/kag_client.h

CORE_OBJS      := $(patsubst c/%.c,$(OBJ_DIR)/%.o,$(CORE_SRCS))
CORE_ASAN_OBJS := $(patsubst c/%.c,$(ASAN_OBJ_DIR)/%.o,$(CORE_SRCS))

# Standalone POSIX C11 binaries (zero external libs: libc only)
STANDALONE_BINS      := $(BIN_DIR)/serial-capture $(BIN_DIR)/face-cmd
STANDALONE_ASAN_BINS := $(ASAN_DIR)/serial-capture $(ASAN_DIR)/face-cmd

# Core-linked C11 host binaries
CORE_BIN_NAMES := \
	face-ctl \
	face-mcp \
	face-stream \
	face-voice \
	face-desk \
	face-bench \
	face-ruview \
	face-os

CORE_BINS      := $(addprefix $(BIN_DIR)/,$(CORE_BIN_NAMES))
CORE_ASAN_BINS := $(addprefix $(ASAN_DIR)/,$(CORE_BIN_NAMES))

ALL_BINS  := $(STANDALONE_BINS) $(CORE_BINS)
ASAN_BINS := $(STANDALONE_ASAN_BINS) $(CORE_ASAN_BINS)

# Test suites:
#   CORE_TEST_NAMES are core-linked test binaries (c/<name>.c -> bin/<name>)
#   executed from the repository root with KAG_BIN_DIR set.
CORE_TEST_NAMES := \
	test_kag_core \
	test_ctl_mcp \
	test_svd \
	test_bench

CORE_TESTS      := $(addprefix $(BIN_DIR)/,$(CORE_TEST_NAMES))
CORE_ASAN_TESTS := $(addprefix $(ASAN_DIR)/,$(CORE_TEST_NAMES))

ALL_TESTS  := $(CORE_TESTS) $(BIN_DIR)/test_serial
ASAN_TESTS := $(CORE_ASAN_TESTS) $(ASAN_DIR)/test_serial

.PHONY: all test asan clean

all: $(CORE_OBJS) $(ALL_BINS)

$(BIN_DIR) $(OBJ_DIR) $(ASAN_DIR) $(ASAN_OBJ_DIR):
	mkdir -p $@

# Core object compilation (-O2 and isolated ASan/UBSan object dirs)
$(OBJ_DIR)/%.o: c/%.c $(CORE_HDRS) | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

$(ASAN_OBJ_DIR)/%.o: c/%.c $(CORE_HDRS) | $(ASAN_OBJ_DIR)
	$(CC) $(ASAN_CFLAGS) -c -o $@ $<

# Standalone libc-only serial tools & PTY test harness
# (face-cmd links pure-POSIX kag_fs.o for O_NOFOLLOW 0600 atomic writes — still libc-only!)
$(BIN_DIR)/serial-capture: c/serial_capture.c | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $<

$(BIN_DIR)/face-cmd: c/face_cmd.c $(OBJ_DIR)/kag_fs.o c/kag_fs.h | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $< $(OBJ_DIR)/kag_fs.o

$(BIN_DIR)/test_serial: c/test_serial.c | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $<

$(ASAN_DIR)/serial-capture: c/serial_capture.c | $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -o $@ $<

$(ASAN_DIR)/face-cmd: c/face_cmd.c $(ASAN_OBJ_DIR)/kag_fs.o c/kag_fs.h | $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -o $@ $< $(ASAN_OBJ_DIR)/kag_fs.o

$(ASAN_DIR)/test_serial: c/test_serial.c | $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -o $@ $<

# Core-linked host binaries (-O2 and ASan/UBSan)
$(BIN_DIR)/face-ctl: c/face_ctl.c $(CORE_OBJS) $(CORE_HDRS) | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $< $(CORE_OBJS) $(LDFLAGS_CORE)

$(ASAN_DIR)/face-ctl: c/face_ctl.c $(CORE_ASAN_OBJS) $(CORE_HDRS) | $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -o $@ $< $(CORE_ASAN_OBJS) $(LDFLAGS_CORE)

$(BIN_DIR)/face-mcp: c/face_mcp.c $(CORE_OBJS) $(CORE_HDRS) | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $< $(CORE_OBJS) $(LDFLAGS_CORE)

$(ASAN_DIR)/face-mcp: c/face_mcp.c $(CORE_ASAN_OBJS) $(CORE_HDRS) | $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -o $@ $< $(CORE_ASAN_OBJS) $(LDFLAGS_CORE)

$(BIN_DIR)/face-stream: c/face_stream.c $(CORE_OBJS) $(CORE_HDRS) | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $< $(CORE_OBJS) $(LDFLAGS_CORE)

$(ASAN_DIR)/face-stream: c/face_stream.c $(CORE_ASAN_OBJS) $(CORE_HDRS) | $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -o $@ $< $(CORE_ASAN_OBJS) $(LDFLAGS_CORE)

$(BIN_DIR)/face-voice: c/face_voice.c $(CORE_OBJS) $(CORE_HDRS) | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $< $(CORE_OBJS) $(LDFLAGS_CORE)

$(ASAN_DIR)/face-voice: c/face_voice.c $(CORE_ASAN_OBJS) $(CORE_HDRS) | $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -o $@ $< $(CORE_ASAN_OBJS) $(LDFLAGS_CORE)

$(BIN_DIR)/face-desk: c/face_desk.c $(CORE_OBJS) $(CORE_HDRS) | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $< $(CORE_OBJS) $(LDFLAGS_CORE)

$(ASAN_DIR)/face-desk: c/face_desk.c $(CORE_ASAN_OBJS) $(CORE_HDRS) | $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -o $@ $< $(CORE_ASAN_OBJS) $(LDFLAGS_CORE)

$(BIN_DIR)/face-bench: c/face_bench.c $(CORE_OBJS) $(CORE_HDRS) | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $< $(CORE_OBJS) $(LDFLAGS_CORE)

$(ASAN_DIR)/face-bench: c/face_bench.c $(CORE_ASAN_OBJS) $(CORE_HDRS) | $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -o $@ $< $(CORE_ASAN_OBJS) $(LDFLAGS_CORE)

$(BIN_DIR)/face-ruview: c/face_ruview.c $(CORE_OBJS) $(CORE_HDRS) | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $< $(CORE_OBJS) $(LDFLAGS_CORE)

$(ASAN_DIR)/face-ruview: c/face_ruview.c $(CORE_ASAN_OBJS) $(CORE_HDRS) | $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -o $@ $< $(CORE_ASAN_OBJS) $(LDFLAGS_CORE)

$(BIN_DIR)/face-os: c/face_os.c $(CORE_OBJS) $(CORE_HDRS) | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $< $(CORE_OBJS) $(LDFLAGS_CORE)

$(ASAN_DIR)/face-os: c/face_os.c $(CORE_ASAN_OBJS) $(CORE_HDRS) | $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -o $@ $< $(CORE_ASAN_OBJS) $(LDFLAGS_CORE)

# Core-linked tests
$(BIN_DIR)/test_bench $(ASAN_DIR)/test_bench: c/face_bench.c

$(BIN_DIR)/test_%: c/test_%.c $(CORE_OBJS) $(CORE_HDRS) | $(BIN_DIR)
	$(CC) $(CFLAGS) -o $@ $< $(CORE_OBJS) $(LDFLAGS_CORE)

$(ASAN_DIR)/test_%: c/test_%.c $(CORE_ASAN_OBJS) $(CORE_HDRS) | $(ASAN_DIR)
	$(CC) $(ASAN_CFLAGS) -o $@ $< $(CORE_ASAN_OBJS) $(LDFLAGS_CORE)

test: $(ALL_BINS) $(ALL_TESTS)
	@for t in $(CORE_TESTS); do \
		echo "=== Running $$t ==="; \
		(cd .. && KAG_BIN_DIR=tools/$(BIN_DIR) tools/$$t) || exit 1; \
	done
	@echo "=== Running $(BIN_DIR)/test_serial ==="
	./$(BIN_DIR)/test_serial ./$(BIN_DIR)/serial-capture ./$(BIN_DIR)/face-cmd

asan: $(ASAN_BINS) $(ASAN_TESTS)
	@for t in $(CORE_ASAN_TESTS); do \
		echo "=== Running $$t (ASan/UBSan/LSan) ==="; \
		(cd .. && $(ASAN_ENV) KAG_BIN_DIR=tools/$(ASAN_DIR) tools/$$t) || exit 1; \
	done
	@echo "=== Running $(ASAN_DIR)/test_serial (ASan/UBSan/LSan) ==="
	$(ASAN_ENV) ./$(ASAN_DIR)/test_serial ./$(ASAN_DIR)/serial-capture ./$(ASAN_DIR)/face-cmd

clean:
	rm -rf $(BIN_DIR) c/*.o

# Ensure `make clean all test asan` (including with -j) always runs clean first
ifneq ($(filter clean,$(MAKECMDGOALS)),)
$(BIN_DIR) $(OBJ_DIR) $(ASAN_DIR) $(ASAN_OBJ_DIR) \
$(CORE_OBJS) $(CORE_ASAN_OBJS) $(ALL_BINS) $(ASAN_BINS) \
$(ALL_TESTS) $(ASAN_TESTS): clean
endif

# Avoid interleaved output when both `test` and `asan` run under parallel make
ifneq ($(filter test,$(MAKECMDGOALS)),)
ifneq ($(filter asan,$(MAKECMDGOALS)),)
asan: test
endif
endif
