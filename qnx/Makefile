# Builds cg_monitor, cg_replay, cg_runcheck and the unit tests for QNX SDP 8.0 with qcc.
# Built with QNX SDP 8.0 (qcc 12.2.0) on a Windows host on 2026-12-13: see docs/qnx_qemu_run.md.
#
#   source ~/qnx800/qnxsdp-env.sh            # Linux/macOS host (qnxsdp-env.bat on Windows)
#   make -C qnx                              # x86_64 target (QEMU / x86 board)
#   make -C qnx VARIANT=gcc_ntoaarch64le     # aarch64 target (e.g. Raspberry Pi 4)
#   make -C qnx tests                        # unit tests for the target
#   make -C qnx DEMO_SHUTDOWN=1              # accept SHUTDOWN from the session owner (isolated tests)
#   make -C qnx ACCEPT_IO_CONNECT=1          # only if the day-1 probe shows name_open needs it
#   make -C qnx TEST_FAIL_TIMER=1            # test build: start-up must fail without a timer (T04)
#
# Changing a flag rebuilds everything: the flags are recorded in $(OUT)/build.flags and every object
# depends on that file. Changing a header rebuilds everything too: qcc writes no -MMD dependency files,
# so every object and program depends on every header (an incremental build once kept an object
# compiled against an older struct layout, and a unit test failed until a clean build).

VARIANT ?= gcc_ntox86_64
DEMO_SHUTDOWN ?= 0
ACCEPT_IO_CONNECT ?= 0
TEST_FAIL_TIMER ?= 0

CC := qcc -V$(VARIANT)
OUT := build/$(VARIANT)

CFLAGS ?= -O2 -g
# project flags are kept apart so that `make CFLAGS=...` cannot drop the include path
CG_CFLAGS := -std=gnu11 -Wall -Wextra -Wshadow -D_QNX_SOURCE -I../include -MMD -MP
ALL_CFLAGS = $(CFLAGS) $(CG_CFLAGS)
MONITOR_DEFS := -DCG_ENABLE_DEMO_SHUTDOWN=$(DEMO_SHUTDOWN) -DCG_ACCEPT_IO_CONNECT=$(ACCEPT_IO_CONNECT) \
                -DCG_TEST_FAIL_TIMER=$(TEST_FAIL_TIMER)

CORE_SRCS := ../core/cg_events.c ../core/cg_sequence.c ../core/cg_clock.c ../core/cg_config.c \
             ../core/cg_alignment.c ../core/cg_core.c ../core/cg_dispatch.c ../core/cg_log.c ../core/cg_async_log.c \
             ../core/cg_time.c ../core/cg_sha256.c ../core/cg_summary.c ../core/cg_runio.c \
             ../core/cg_client.c ../core/cg_client_fsm.c ../core/cg_budget.c ../core/cg_calib.c \
             ../core/cg_generation.c ../simulator/cg_scenario.c ../replay/cg_scenario_io.c \
             ../replay/cg_batcher.c ../core/cg_ring.c
CORE_OBJS := $(patsubst ../%.c,$(OUT)/obj/%.o,$(CORE_SRCS))
STAMP := $(OUT)/build.flags

TESTS := protocol sequence clock alignment core dispatch config scenario time client summary p1 swiss budget log \
         lifecycle client_fsm generation split_fuzz wire_fuzz ring async_log
TEST_BINS := $(addprefix $(OUT)/test_,$(TESTS))

.PHONY: all tests clean FORCE
all: $(OUT)/cg_monitor $(OUT)/cg_replay $(OUT)/cg_runcheck $(OUT)/cg_monotime
tests: $(TEST_BINS) $(OUT)/cg_replay_ring_fault

# rewritten only when the flags actually change
$(STAMP): FORCE
	@mkdir -p $(OUT)
	@echo '$(CC) $(ALL_CFLAGS) $(MONITOR_DEFS)' > $(STAMP).new
	@# no cmp: the SDP's Windows host tools do not ship it (only cat/mv/rm); compare with the shell
	@if [ -f $(STAMP) ] && [ "$$(cat $(STAMP).new)" = "$$(cat $(STAMP))" ]; then rm -f $(STAMP).new; else mv $(STAMP).new $(STAMP); fi

$(OUT)/obj/%.o: ../%.c $(STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -c $< -o $@

$(OUT)/cg_monitor: cg_monitor/cg_monitor.c $(CORE_OBJS) $(STAMP)
	$(CC) $(ALL_CFLAGS) $(MONITOR_DEFS) cg_monitor/cg_monitor.c $(CORE_OBJS) -o $@

$(OUT)/cg_replay: cg_replay/cg_replay.c $(CORE_OBJS) $(STAMP)
	$(CC) $(ALL_CFLAGS) cg_replay/cg_replay.c $(CORE_OBJS) -o $@

# test build: a client that corrupts the shared ring after 9 batches (the monitor must survive it)
$(OUT)/cg_replay_ring_fault: cg_replay/cg_replay.c $(CORE_OBJS) $(STAMP)
	$(CC) $(ALL_CFLAGS) -DCG_TEST_RING_FAULT=1 cg_replay/cg_replay.c $(CORE_OBJS) -o $@

$(OUT)/cg_runcheck: ../tools/cg_runcheck.c $(CORE_OBJS) $(STAMP)
	$(CC) $(ALL_CFLAGS) ../tools/cg_runcheck.c $(CORE_OBJS) -o $@

$(OUT)/cg_monotime: ../tools/cg_monotime.c $(STAMP)
	$(CC) $(ALL_CFLAGS) $< -o $@

$(OUT)/test_%: ../tests/unit/test_%.c $(CORE_OBJS) $(STAMP)
	$(CC) $(ALL_CFLAGS) -I../tests/unit $< $(CORE_OBJS) -o $@

-include $(CORE_OBJS:.o=.d)

# after every rule, so that each recipe's own first prerequisite stays $<
HEADERS := $(wildcard ../include/*.h ../tests/unit/*.h common/*.h cg_arbiter/*.h)
$(CORE_OBJS) $(TEST_BINS) $(OUT)/cg_monitor $(OUT)/cg_replay $(OUT)/cg_replay_ring_fault $(OUT)/cg_runcheck \
  $(OUT)/cg_monotime: $(HEADERS)

clean:
	rm -rf build
