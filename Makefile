# logagent — build, test and sanitize.
#
# -Werror is on by default. A warning in C is usually a bug that has not
# happened yet, and the ones this catches (sign compare, implicit conversion,
# shadowing) are exactly the ones that turn into a 3am pager.

CC      ?= cc
CSTD    := -std=c11

# Feature-test macros. mmap/madvise/sysconf(_SC_NPROCESSORS_ONLN) sit outside
# strict POSIX, and each libc hides them behind a different macro. Getting this
# wrong is why "it compiles on my machine" happens.
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
FEATURES := -D_DARWIN_C_SOURCE
# LeakSanitizer is Linux-only; asking for it on macOS aborts the run.
ASAN_OPTIONS := detect_stack_use_after_return=1
else
FEATURES := -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE
ASAN_OPTIONS := detect_leaks=1:detect_stack_use_after_return=1
endif
WARN    := -Wall -Wextra -Werror -Wshadow -Wconversion -Wsign-conversion \
           -Wpointer-arith -Wstrict-prototypes -Wmissing-prototypes \
           -Wno-unused-parameter
OPT     ?= -O2

# -MMD -MP emits a .d file per object listing the headers it included, so
# editing a header rebuilds everything that uses it. Without this, changing a
# struct in a header leaves stale objects compiled against the old layout — the
# two halves of the program then disagree about where fields live, and the
# result is memory corruption that looks nothing like a build problem.
DEPFLAGS := -MMD -MP
CFLAGS   := $(CSTD) $(WARN) $(OPT) $(FEATURES) $(DEPFLAGS) -pthread
LDFLAGS  := -pthread

SRC_DIR   := src
BUILD_DIR := build
TEST_DIR  := tests

LIB_SRCS := $(SRC_DIR)/spsc_ring.c $(SRC_DIR)/arena.c $(SRC_DIR)/hashmap.c \
            $(SRC_DIR)/parser.c $(SRC_DIR)/histogram.c $(SRC_DIR)/agent.c
MAIN_SRC := $(SRC_DIR)/main.c
TEST_SRC := $(TEST_DIR)/test_all.c

LIB_OBJS := $(LIB_SRCS:$(SRC_DIR)/%.c=$(BUILD_DIR)/%.o)
MAIN_OBJ := $(BUILD_DIR)/main.o

BIN       := $(BUILD_DIR)/logagent
TEST_BIN  := $(BUILD_DIR)/test_all

SAMPLE    := sample/app.log

.PHONY: all test run bench sample clean help \
        test-asan test-ubsan test-tsan check

all: $(BIN)

help:
	@echo "make            build build/logagent"
	@echo "make test       build and run the unit tests"
	@echo "make check      tests under Address+UB and Thread sanitizers"
	@echo "make run        build, generate a sample log, and analyse it"
	@echo "make bench      throughput on a larger generated file"
	@echo "make clean      remove build artefacts"

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BIN): $(LIB_OBJS) $(MAIN_OBJ)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

HEADERS := $(wildcard $(SRC_DIR)/*.h)

# The single-command builds below compile every translation unit at once, so
# they need an explicit header dependency: there are no .o files to invalidate.
$(TEST_BIN): $(TEST_SRC) $(LIB_SRCS) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ $(LDFLAGS)

test: $(TEST_BIN)
	@./$(TEST_BIN)

# ---------------------------------------------------------------------------
# Sanitizers.
#
# ASan and UBSan compose; TSan must be built separately (it is incompatible with
# ASan and needs its own instrumentation of every memory access).
#
# TSan is the one that matters here: a data race in a lock-free ring buffer
# passes an ordinary test run every single time, right up until production.
# ---------------------------------------------------------------------------
test-asan: $(TEST_SRC) $(LIB_SRCS) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CSTD) $(WARN) -O1 -g $(FEATURES) -pthread \
	      -fsanitize=address,undefined -fno-omit-frame-pointer \
	      $(filter %.c,$^) -o $(BUILD_DIR)/test_asan
	@ASAN_OPTIONS=$(ASAN_OPTIONS) ./$(BUILD_DIR)/test_asan

test-ubsan: $(TEST_SRC) $(LIB_SRCS) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CSTD) $(WARN) -O1 -g $(FEATURES) -pthread \
	      -fsanitize=undefined -fno-sanitize-recover=all \
	      $(filter %.c,$^) -o $(BUILD_DIR)/test_ubsan
	@./$(BUILD_DIR)/test_ubsan

test-tsan: $(TEST_SRC) $(LIB_SRCS) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CSTD) $(WARN) -O1 -g $(FEATURES) -pthread \
	      -fsanitize=thread \
	      $(filter %.c,$^) -o $(BUILD_DIR)/test_tsan
	@./$(BUILD_DIR)/test_tsan

check: test test-asan test-tsan
	@echo "all sanitizer runs clean"

# ---------------------------------------------------------------------------

sample: $(SAMPLE)

$(SAMPLE):
	@mkdir -p sample
	@python3 tools/generate_log.py 200000 > $@
	@echo "wrote $@"

run: $(BIN) $(SAMPLE)
	./$(BIN) --verbose --top 12 $(SAMPLE)

bench: $(BIN)
	@mkdir -p sample
	@python3 tools/generate_log.py 2000000 > sample/bench.log
	@ls -lh sample/bench.log | awk '{print "input: " $$5}'
	@for t in 1 2 4 8; do \
	  printf "threads=%-2s " $$t; \
	  ./$(BIN) -t $$t -n 0 sample/bench.log 2>/dev/null \
	    | grep 'throughput' | sed 's/^ *//'; \
	done

clean:
	rm -rf $(BUILD_DIR) sample

# Pull in the generated header dependencies. The leading '-' keeps a clean tree
# (no .d files yet) from being an error.
-include $(LIB_OBJS:.o=.d) $(MAIN_OBJ:.o=.d)
