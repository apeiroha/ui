# ============================================================
# ui — 并发/协程库 (うい) build system
# ============================================================
#
# Toolchain selection (TOOLCHAIN=):
#   zig          — zig cc + musl
#   gcc          — gcc + glibc
#   gcc-musl     — gcc + musl-cross
#   clang        — clang + musl (default)
#   clang-glibc  — clang + glibc
#
# Build mode (BUILD=):
#   debug   — -O0, full debug info (default)
#   release — optimized build, strip symbols
#
# Standard (STD=):
#   c23     — ISO C23 (default)
#   gnu23   — C23 + GNU extensions
#
# Optimization notes:
#   - release: clang -O3, gcc/gcc-musl -O2, zig -O0 (LLVM PIE bug).

TOOLCHAIN ?= clang
BUILD    ?= debug
STD      ?= c23

# 每个测试目标的运行超时（秒）。超时后 timeout 返回 124，make 记为失败，
# 这样任何单个测试挂死都不会把 `make test` 拖成无限等待。
TEST_TIMEOUT ?= 60

# 禁用 make 内置隐含规则（避免 .iroha.c ↔ .iroha 循环依赖）
MAKEFLAGS += -r

ifeq ($(TOOLCHAIN), zig)
  CC       = zig cc
  _TARGET  = -target x86_64-linux-musl
  _STATIC  = -static
  _PIE     =
  _LIB     = -lpthread
  _OPT_UI  = -O0
endif

ifeq ($(TOOLCHAIN), gcc)
  CC       = x86_64-linux-gnu-gcc
  _TARGET  =
  _STATIC  = -static
  _PIE     = -fno-pie -no-pie
  _LIB     = -lpthread
  _OPT_UI  = $(if $(filter release,$(BUILD)),-O2,-O0)
endif

ifeq ($(TOOLCHAIN), gcc-musl)
  CC       = x86_64-linux-musl-gcc
  _TARGET  =
  _STATIC  = -static
  _PIE     = -fno-pie -no-pie
  _LIB     = -lpthread
  _OPT_UI  = $(if $(filter release,$(BUILD)),-O2,-O0)
endif

ifeq ($(TOOLCHAIN), clang)
  CC       = clang
  _TARGET  = -target x86_64-linux-musl
  _STATIC  = -static
  _PIE     =
  _LIB     = -lpthread
  _OPT_UI  = $(if $(filter release,$(BUILD)),-O3,-O0)
endif

ifeq ($(TOOLCHAIN), clang-glibc)
  CC       = clang
  _TARGET  =
  _STATIC  = -static
  _PIE     = -fno-pie -no-pie
  _LIB     = -lpthread
  _OPT_UI  = $(if $(filter release,$(BUILD)),-O3,-O0)
endif

_CFLAGS_COMMON = -std=$(STD) -g -Wall -Wextra -msse4.2
UI_CFLAGS = $(_TARGET) $(_STATIC) $(_OPT_UI) $(_CFLAGS_COMMON) $(_PIE) -D_GNU_SOURCE
LDFLAGS   = $(_TARGET) $(_STATIC) $(_PIE)
STRIP ?= $(if $(filter release,$(BUILD)),yes,no)

BUILD_DIR = build

# ── UI sources ──
UI_SRC     = ui.c ui_core.c ui_stack.c ui_chan.c ui_sync.c ui_io.c ui_waitq.c
UI_START   = start.c
UI_ASM     = ui_switch.S

# ── Library ──
libui: $(BUILD_DIR)/libui.a

$(BUILD_DIR)/libui.a: $(UI_SRC) $(UI_START) $(UI_ASM) ui.h ui_internal.h | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -fno-sanitize=all -c -o $(BUILD_DIR)/ui_core.o ui_core.c
	$(CC) $(UI_CFLAGS) -I. -fno-sanitize=all -c -o $(BUILD_DIR)/ui_stack.o ui_stack.c
	$(CC) $(UI_CFLAGS) -I. -fno-sanitize=all -c -o $(BUILD_DIR)/ui_chan.o ui_chan.c
	$(CC) $(UI_CFLAGS) -I. -fno-sanitize=all -c -o $(BUILD_DIR)/ui_sync.o ui_sync.c
	$(CC) $(UI_CFLAGS) -I. -fno-sanitize=all -c -o $(BUILD_DIR)/ui_io.o ui_io.c
	$(CC) $(UI_CFLAGS) -I. -fno-sanitize=all -c -o $(BUILD_DIR)/ui_waitq.o ui_waitq.c
	$(CC) $(UI_CFLAGS) -I. -fno-sanitize=all -c -o $(BUILD_DIR)/start.o start.c
	$(CC) $(_TARGET) $(_STATIC) -c -o $(BUILD_DIR)/ui_switch.o ui_switch.S
	$(AR) rcs $@ $(BUILD_DIR)/ui_core.o $(BUILD_DIR)/ui_stack.o $(BUILD_DIR)/ui_chan.o \
	          $(BUILD_DIR)/ui_sync.o $(BUILD_DIR)/ui_io.o $(BUILD_DIR)/ui_waitq.o \
	          $(BUILD_DIR)/start.o $(BUILD_DIR)/ui_switch.o

$(BUILD_DIR)/start.o: start.c ui.h ui_internal.h | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -fno-sanitize=all -c -o $@ start.c

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

# ── Tests ──
TEST_UI_SRC = tests/test_ui.c
TEST_C8_SRC = tests/test_c8_race.c
TEST_P0_SRC = tests/test_p0.c
TEST_UDP_SRC = tests/test_udp_echo.c
TEST_IOPARK_SRC = tests/test_sched_iopark.c
TEST_WRITEV_SRC = tests/test_writev.c
TEST_OVERFLOW_SRC = tests/test_stack_overflow.c

$(BUILD_DIR)/test_ui: $(TEST_UI_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)
ifneq ($(STRIP),no)
	strip $@
endif

test-ui: $(BUILD_DIR)/test_ui
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_ui

$(BUILD_DIR)/test_c8_race: $(TEST_C8_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-c8-race: $(BUILD_DIR)/test_c8_race
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_c8_race

$(BUILD_DIR)/test_p0: $(TEST_P0_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-p0: $(BUILD_DIR)/test_p0
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_p0

$(BUILD_DIR)/test_p0_asan: $(TEST_P0_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) -O1 -g -fsanitize=address -fno-omit-frame-pointer -D_GNU_SOURCE \
	  $(_CFLAGS_COMMON) -I. -o $@ $^ $(_PIE) $(_LIB) -fsanitize=address

test-p0-asan: $(BUILD_DIR)/test_p0_asan
	ASAN_OPTIONS=abort_on_error=1:halt_on_error=1 timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_p0_asan

$(BUILD_DIR)/test_udp_echo: $(TEST_UDP_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-udp-echo: $(BUILD_DIR)/test_udp_echo
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_udp_echo

$(BUILD_DIR)/test_writev: $(TEST_WRITEV_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-writev: $(BUILD_DIR)/test_writev
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_writev

$(BUILD_DIR)/test_sched_iopark: $(TEST_IOPARK_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-sched-iopark: $(BUILD_DIR)/test_sched_iopark
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_sched_iopark

TEST_GORO_LOCAL_SRC = tests/test_goro_local.c

$(BUILD_DIR)/test_goro_local: $(TEST_GORO_LOCAL_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-goro-local: $(BUILD_DIR)/test_goro_local
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_goro_local

TEST_SPAWN_STEAL_SRC = tests/test_spawn_steal.c

$(BUILD_DIR)/test_spawn_steal: $(TEST_SPAWN_STEAL_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-spawn-steal: $(BUILD_DIR)/test_spawn_steal
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_spawn_steal

TEST_LIFO_SLOT_SRC = tests/test_lifo_slot.c

$(BUILD_DIR)/test_lifo_slot: $(TEST_LIFO_SLOT_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-lifo-slot: $(BUILD_DIR)/test_lifo_slot
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_lifo_slot

TEST_CHANOK_SRC = tests/test_chan_recv_ok.c

$(BUILD_DIR)/test_chan_recv_ok: $(TEST_CHANOK_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-chan-recv-ok: $(BUILD_DIR)/test_chan_recv_ok
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_chan_recv_ok

$(BUILD_DIR)/test_stack_overflow: $(TEST_OVERFLOW_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-stack-overflow: $(BUILD_DIR)/test_stack_overflow
	@out=$$(timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_stack_overflow 2>&1); rc=$$?; \
	  echo "$$out" | grep -q "ui stack overflow: exceeded 8MB limit" && \
	  [ "$$rc" -eq 1 ] && \
	  echo "  TEST: 8MB overflow clean report (guard page) ... PASS" || \
	  { echo "$$out"; echo "  TEST: 8MB overflow clean report (guard page) ... FAIL (rc=$$rc)"; exit 1; }

TEST_IDLEWAIT_SRC = tests/test_idle_wait.c

$(BUILD_DIR)/test_idle_wait: $(TEST_IDLEWAIT_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-idle-wait: $(BUILD_DIR)/test_idle_wait
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_idle_wait

TEST_POLLADD_SRC = tests/test_polladd_degraded.c

$(BUILD_DIR)/test_polladd_degraded: $(TEST_POLLADD_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-polladd-degraded: $(BUILD_DIR)/test_polladd_degraded
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_polladd_degraded

TEST_AUDIT_SRC = tests/test_audit.c

$(BUILD_DIR)/test_audit: $(TEST_AUDIT_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -DUI_DEBUG_FOREIGN_DRAIN -DUI_DEBUG_RECVBATCH -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-audit: $(BUILD_DIR)/test_audit
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_audit

TEST_CYCLE_SRC = tests/test_cycle_stress.c

$(BUILD_DIR)/test_cycle_stress: $(TEST_CYCLE_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-cycle-stress: $(BUILD_DIR)/test_cycle_stress
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_cycle_stress

TEST_SPAWN_API_SRC = tests/test_spawn_api.c

$(BUILD_DIR)/test_spawn_api: $(TEST_SPAWN_API_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -DUI_DEBUG_GORO_LIMIT -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-spawn-api: $(BUILD_DIR)/test_spawn_api
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_spawn_api

TEST_STACK_POLICY_SRC = tests/test_stack_policy.c

$(BUILD_DIR)/test_stack_policy: $(TEST_STACK_POLICY_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-stack-policy: $(BUILD_DIR)/test_stack_policy
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_stack_policy

TEST_STACK_TRIM_SRC = tests/test_stack_trim.c

$(BUILD_DIR)/test_stack_trim: $(TEST_STACK_TRIM_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -DUI_DEBUG_STACK_TRIM -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-stack-trim: $(BUILD_DIR)/test_stack_trim
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_stack_trim

TEST_GORO_VMA_SRC = tests/test_goro_vma.c

$(BUILD_DIR)/test_goro_vma: $(TEST_GORO_VMA_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-goro-vma: $(BUILD_DIR)/test_goro_vma
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_goro_vma

TEST_RUNTIME_CONFIG_SRC = tests/test_runtime_config.c

$(BUILD_DIR)/test_runtime_config: $(TEST_RUNTIME_CONFIG_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-runtime-config: $(BUILD_DIR)/test_runtime_config
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_runtime_config

TEST_RUN_REENTRANT_SRC = tests/test_run_reentrant.c

$(BUILD_DIR)/test_run_reentrant: $(TEST_RUN_REENTRANT_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

test-run-reentrant: $(BUILD_DIR)/test_run_reentrant
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_run_reentrant

TEST_SPLICE_SRC = tests/test_splice.c

$(BUILD_DIR)/test_splice: $(TEST_SPLICE_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -o $@ $^ $(LDFLAGS) $(_LIB)

$(BUILD_DIR)/test_splice_asan: $(TEST_SPLICE_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) -O1 -g -fsanitize=address -fno-omit-frame-pointer -D_GNU_SOURCE \
	  $(_CFLAGS_COMMON) -I. -o $@ $^ $(_PIE) $(_LIB) -fsanitize=address

test-splice: $(BUILD_DIR)/test_splice
	timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_splice

test-splice-asan: $(BUILD_DIR)/test_splice_asan
	ASAN_OPTIONS=abort_on_error=1:halt_on_error=1 timeout $(TEST_TIMEOUT) ./$(BUILD_DIR)/test_splice_asan

# ── Benchmarks ──
# The benchmark driver lives in tests/bench.{c,h}: a Go-style harness
# that picks the iteration count, warms up, repeats the measurement and
# keeps every sample so the collector can compute a distribution.
UI_BENCH_SRC = tests/bench.c
UI_BENCH_HDR = tests/bench.h

$(BUILD_DIR)/bench_ui: tests/bench_ui.c $(UI_BENCH_SRC) $(UI_BENCH_HDR) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -Itests -o $@ tests/bench_ui.c $(UI_BENCH_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o $(LDFLAGS) $(_LIB)
ifneq ($(STRIP),no)
	strip $@
endif

bench-ui: $(BUILD_DIR)/bench_ui
	./$(BUILD_DIR)/bench_ui

$(BUILD_DIR)/bench_ui_io: tests/bench_ui_io.c $(UI_BENCH_SRC) $(UI_BENCH_HDR) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -Itests -o $@ tests/bench_ui_io.c $(UI_BENCH_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o $(LDFLAGS) $(_LIB)
ifneq ($(STRIP),no)
	strip $@
endif

bench-ui-io: $(BUILD_DIR)/bench_ui_io
	./$(BUILD_DIR)/bench_ui_io

$(BUILD_DIR)/bench_stack: tests/bench_stack.c $(UI_BENCH_SRC) $(UI_BENCH_HDR) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -Itests -o $@ tests/bench_stack.c $(UI_BENCH_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o $(LDFLAGS) $(_LIB)
ifneq ($(STRIP),no)
	strip $@
endif

bench-stack: $(BUILD_DIR)/bench_stack
	./$(BUILD_DIR)/bench_stack

$(BUILD_DIR)/bench_idle: tests/bench_idle.c $(UI_BENCH_SRC) $(UI_BENCH_HDR) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o | $(BUILD_DIR)
	$(CC) $(UI_CFLAGS) -I. -Itests -o $@ tests/bench_idle.c $(UI_BENCH_SRC) $(UI_SRC) $(UI_ASM) $(BUILD_DIR)/start.o $(LDFLAGS) $(_LIB)
ifneq ($(STRIP),no)
	strip $@
endif

bench-idle: $(BUILD_DIR)/bench_idle
	./$(BUILD_DIR)/bench_idle

# Build the benchmark binaries without running them (CI-friendly).
bench-build: $(BUILD_DIR)/bench_ui $(BUILD_DIR)/bench_ui_io $(BUILD_DIR)/bench_stack $(BUILD_DIR)/bench_idle

# Collect a benchmark record as JSON.  Every metric keeps its samples,
# so the record carries a median, a spread and a stability figure
# instead of a single number.  Set BASE_DIR=<other build dir> to also
# measure that build on this machine and attach it as the run's
# baseline (same-machine A/B); build it first.
bench-json: $(BUILD_DIR)/bench_ui $(BUILD_DIR)/bench_ui_io $(BUILD_DIR)/bench_stack $(BUILD_DIR)/bench_idle
	node scripts/bench_collect.mjs --bin-dir $(BUILD_DIR) --iters 2 --count 6 \
		--out bench-output.json \
		$(if $(BASE_DIR),--base-bin-dir $(BASE_DIR),)

# Say whether the difference between two benchmark records is real.
#   make bench-stat [BENCH_HEAD=bench-output.json] [BENCH_BASE=bench-base.json]
# With no BENCH_BASE the record's own embedded baseline is used (the A/B
# mode of bench_collect.mjs).  Add MARKDOWN=1 for the job-summary table.
BENCH_HEAD ?= bench-output.json
bench-stat:
	node scripts/benchstat.mjs $(if $(BENCH_BASE),$(BENCH_BASE) ,)$(BENCH_HEAD) \
		$(if $(MARKDOWN),--markdown,)

# ── Web dashboard (web/) ──
# Solid 2 + TypeScript app; locally driven by bun, CI uses node/npm.
web-install:
	cd web && bun install

web-build:
	cd web && bun run build

web-test:
	cd web && bun run test

# ── Perf profiling ──
.PHONY: bench-ui-perf
bench-ui-perf:
	@echo "Usage: scripts/perf-ui.sh <command>"
	@echo ""

# ── Aggregate ──
.PHONY: all test test-ui test-c8-race test-p0 test-p0-asan test-udp-echo \
        test-sched-iopark test-spawn-steal test-goro-local test-lifo-slot \
        test-stack-overflow \
        test-polladd-degraded test-audit test-cycle-stress test-spawn-api \
        test-run-reentrant test-stack-policy test-stack-trim test-goro-vma \
        test-runtime-config test-splice test-splice-asan \
        bench-ui bench-ui-io bench-stack bench-idle bench-json bench-stat bench-build \
        web-install web-build web-test libui clean

test: test-ui test-c8-race test-p0 test-udp-echo test-writev test-sched-iopark \
       test-spawn-steal test-goro-local test-idle-wait test-stack-overflow \
       test-polladd-degraded \
       test-audit test-cycle-stress test-spawn-api test-run-reentrant \
       test-stack-policy test-stack-trim test-goro-vma test-runtime-config \
       test-splice

all: libui

clean:
	rm -rf $(BUILD_DIR)