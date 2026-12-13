# Command arbiter for QNX SDP 8.0 (docs/avionics.md): the resource manager, its client and the line
# process. Kept apart from qnx/Makefile on purpose: the monitor build neither needs nor runs this one.
# NOT yet built with a real SDP (TARGET-PENDING in docs/CLAIMS.md).
#
#   source ~/qnx800/qnxsdp-env.sh
#   make -C qnx/cg_arbiter                            # x86_64 target (QEMU / x86 board)
#   make -C qnx/cg_arbiter VARIANT=gcc_ntoaarch64le   # aarch64 target
#
# Then copy build/<variant>/arbiter/*, config/avionics/arbiter.conf, target_check.sh and a frame file
# (tests/tools/test_arbiter_formal.py frames ...) to the target and run target_check.sh there.

VARIANT ?= gcc_ntox86_64
CC := qcc -V$(VARIANT)
OUT := ../build/$(VARIANT)/arbiter

CFLAGS ?= -O2 -g
CG_CFLAGS := -std=gnu11 -Wall -Wextra -Wshadow -D_QNX_SOURCE -I../../include
LIB_SRCS := ../../arbiter/cg_arbiter.c ../../arbiter/cg_arbiter_wire.c
HDRS := ../../include/cg_arbiter.h ../../include/cg_arbiter_wire.h cg_arbiter_devctl.h ../common/cg_qnx_util.h

.PHONY: all clean
all: $(OUT)/cg_arbiter_rm $(OUT)/cg_arbiter_client $(OUT)/cg_arbiter_host

$(OUT)/cg_arbiter_rm: cg_arbiter_rm.c $(LIB_SRCS) $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(CG_CFLAGS) cg_arbiter_rm.c $(LIB_SRCS) -o $@ -lm

$(OUT)/cg_arbiter_client: cg_arbiter_client.c $(LIB_SRCS) $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(CG_CFLAGS) cg_arbiter_client.c $(LIB_SRCS) -o $@ -lm

$(OUT)/cg_arbiter_host: ../../arbiter/cg_arbiter_host.c $(LIB_SRCS) $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(CG_CFLAGS) ../../arbiter/cg_arbiter_host.c $(LIB_SRCS) -o $@ -lm

clean:
	rm -rf $(OUT)
