# SPDX-License-Identifier: MIT
# Freestanding AArch64 build of the ChipSim bare-metal test.
#
#   make O=<build dir>         -> <O>/baremetal.elf, baremetal.bin  (standard suite)
#                                 <O>/baremetal-fault.elf, .bin     (fault-recovery mode)
# Normally driven by scripts/build_baremetal.sh, which builds out of tree.

CROSS_COMPILE ?= aarch64-linux-gnu-
CC      := $(CROSS_COMPILE)gcc
OBJCOPY := $(CROSS_COMPILE)objcopy
O       ?= build
SRC     := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# -mgeneral-regs-only: no FP/SIMD, so CPACR/CPTR traps never matter.
# -mstrict-align: the MMU is off, all memory is Device type, unaligned access faults.
CFLAGS := -std=gnu11 -O2 -g -Wall -Wextra -Werror \
	  -ffreestanding -fno-builtin -fno-common -fno-stack-protector -fno-pie \
	  -fno-tree-loop-distribute-patterns -fno-asynchronous-unwind-tables \
	  -march=armv8-a -mgeneral-regs-only -mstrict-align -mno-outline-atomics \
	  -I$(SRC) -I$(SRC)../include
ASFLAGS := -march=armv8-a -I$(SRC) -D__ASSEMBLY__
LDFLAGS := -nostdlib -static -no-pie -Wl,--build-id=none -Wl,--no-warn-rwx-segments -Wl,-T,$(SRC)linker.ld

C_SRCS  := main.c console.c exc.c gic.c power.c dma.c lib.c tests_platform.c tests_dma.c
S_SRCS  := start.S vectors.S
HDRS    := $(wildcard $(SRC)*.h) $(SRC)../include/chipsim_dma_regs.h

STD_OBJS   := $(addprefix $(O)/std/,$(C_SRCS:.c=.o) $(S_SRCS:.S=.o))
FAULT_OBJS := $(addprefix $(O)/fault/,$(C_SRCS:.c=.o) $(S_SRCS:.S=.o))

all: $(O)/baremetal.elf $(O)/baremetal.bin $(O)/baremetal-fault.elf $(O)/baremetal-fault.bin

$(O)/std/%.o: $(SRC)%.c $(HDRS) | $(O)/std
	$(CC) $(CFLAGS) -c $< -o $@
$(O)/fault/%.o: $(SRC)%.c $(HDRS) | $(O)/fault
	$(CC) $(CFLAGS) -DCHIPSIM_BM_FAULT_MODE -c $< -o $@
$(O)/std/%.o: $(SRC)%.S | $(O)/std
	$(CC) $(ASFLAGS) -c $< -o $@
$(O)/fault/%.o: $(SRC)%.S | $(O)/fault
	$(CC) $(ASFLAGS) -c $< -o $@

$(O)/baremetal.elf: $(STD_OBJS) $(SRC)linker.ld
	$(CC) $(LDFLAGS) $(STD_OBJS) -o $@
$(O)/baremetal-fault.elf: $(FAULT_OBJS) $(SRC)linker.ld
	$(CC) $(LDFLAGS) $(FAULT_OBJS) -o $@

# Raw image from the load address: U-Boot "go 0x41000000" jumps to its first byte.
$(O)/%.bin: $(O)/%.elf
	$(OBJCOPY) -O binary $< $@

$(O)/std $(O)/fault:
	mkdir -p $@

clean:
	rm -rf $(O)/std $(O)/fault $(O)/*.elf $(O)/*.bin

.PHONY: all clean
