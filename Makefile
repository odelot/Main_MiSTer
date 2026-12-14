# makefile to fail if any command in pipe is failed.
SHELL = /bin/bash -o pipefail

MAKEFLAGS += "-j $(shell nproc)"

# using gcc version 10.2.1
BASE    = arm-none-linux-gnueabihf

CC      = $(BASE)-gcc
LD      = $(BASE)-ld
STRIP   = $(BASE)-strip

ifeq ($(V),1)
	Q :=
else
	Q := @
endif

INCLUDE	= -I./
INCLUDE	+= -I./lib/libco
INCLUDE	+= -I./lib/miniz
INCLUDE	+= -I./lib/md5
INCLUDE += -I./lib/lzma
INCLUDE += -I./lib/zstd/lib
INCLUDE += -I./lib/libchdr/include
INCLUDE += -I./lib/bluetooth
INCLUDE += -I./lib/serial_server/library

# rcheevos (optional — run lib/rcheevos/setup.sh to download)
RCHEEVOS_DIR = ./lib/rcheevos
ifneq ($(wildcard $(RCHEEVOS_DIR)/include/rc_client.h),)
  INCLUDE += -I$(RCHEEVOS_DIR)/include -I$(RCHEEVOS_DIR)/src -I$(RCHEEVOS_DIR)/src/rcheevos
  RCHEEVOS_DFLAGS = -DHAS_RCHEEVOS=1
  # ra_eval_yield.cpp hooks the per-trigger evaluation (no library patch)
  RCHEEVOS_LFLAGS = -Wl,--wrap=rc_evaluate_trigger -Wl,--wrap=rc_evaluate_lboard
  RCHEEVOS_SRC = \
    $(RCHEEVOS_DIR)/src/rc_client.c \
    $(RCHEEVOS_DIR)/src/rc_compat.c \
    $(RCHEEVOS_DIR)/src/rc_util.c \
    $(RCHEEVOS_DIR)/src/rcheevos/alloc.c \
    $(RCHEEVOS_DIR)/src/rcheevos/condition.c \
    $(RCHEEVOS_DIR)/src/rcheevos/condset.c \
    $(RCHEEVOS_DIR)/src/rcheevos/consoleinfo.c \
    $(RCHEEVOS_DIR)/src/rcheevos/format.c \
    $(RCHEEVOS_DIR)/src/rcheevos/lboard.c \
    $(RCHEEVOS_DIR)/src/rcheevos/memref.c \
    $(RCHEEVOS_DIR)/src/rcheevos/operand.c \
    $(RCHEEVOS_DIR)/src/rcheevos/rc_validate.c \
    $(RCHEEVOS_DIR)/src/rcheevos/richpresence.c \
    $(RCHEEVOS_DIR)/src/rcheevos/runtime.c \
    $(RCHEEVOS_DIR)/src/rcheevos/runtime_progress.c \
    $(RCHEEVOS_DIR)/src/rcheevos/trigger.c \
    $(RCHEEVOS_DIR)/src/rcheevos/value.c \
    $(RCHEEVOS_DIR)/src/rapi/rc_api_common.c \
    $(RCHEEVOS_DIR)/src/rapi/rc_api_info.c \
    $(RCHEEVOS_DIR)/src/rapi/rc_api_runtime.c \
    $(RCHEEVOS_DIR)/src/rapi/rc_api_user.c \
    $(RCHEEVOS_DIR)/src/rhash/md5.c \
    $(RCHEEVOS_DIR)/src/rhash/hash.c \
    $(RCHEEVOS_DIR)/src/rhash/hash_disc.c \
    $(RCHEEVOS_DIR)/src/rhash/hash_encrypted.c \
    $(RCHEEVOS_DIR)/src/rhash/hash_rom.c \
    $(RCHEEVOS_DIR)/src/rhash/hash_zip.c \
    $(RCHEEVOS_DIR)/src/rhash/cdreader.c \
    $(RCHEEVOS_DIR)/src/rhash/aes.c
  $(info rcheevos library found — building with RetroAchievements support)
else
  RCHEEVOS_DFLAGS =
  RCHEEVOS_LFLAGS =
  RCHEEVOS_SRC =
  $(info rcheevos library not found — run lib/rcheevos/setup.sh to enable)
endif

BUILDDIR = bin

PRJ = MiSTer
C_SRC =   $(wildcard *.c) \
          $(wildcard ./lib/miniz/*.c) \
          $(wildcard ./lib/md5/*.c) \
          $(wildcard ./lib/lzma/*.c) \
					$(wildcard ./lib/zstd/lib/common/*.c) \
					$(wildcard ./lib/zstd/lib/decompress/*.c) \
          $(wildcard ./lib/libchdr/*.c) \
          lib/libco/arm.c \
          $(RCHEEVOS_SRC)

CPP_SRC = $(wildcard *.cpp) \
          $(wildcard ./lib/serial_server/library/*.cpp) \
          $(wildcard ./support/*/*.cpp)

IMG =     $(wildcard *.png)

IMLIB2_LIB  = -Llib/imlib2 -lfreetype -lbz2 -lpng16 -lz -lImlib2

OBJ	= $(C_SRC:%.c=$(BUILDDIR)/%.c.o) $(CPP_SRC:%.cpp=$(BUILDDIR)/%.cpp.o) $(IMG:%.png=$(BUILDDIR)/%.png.o)
DEP	= $(C_SRC:%.c=$(BUILDDIR)/%.c.d) $(CPP_SRC:%.cpp=$(BUILDDIR)/%.cpp.d)

DFLAGS	= $(INCLUDE) $(RCHEEVOS_DFLAGS) -D_7ZIP_ST -DPACKAGE_VERSION=\"1.3.3\" -DHAVE_LROUND -DHAVE_STDINT_H -DHAVE_STDLIB_H -DHAVE_SYS_PARAM_H -DENABLE_64_BIT_WORDS=0 -D_FILE_OFFSET_BITS=64 -D_LARGEFILE64_SOURCE -DVDATE=\"`date +"%y%m%d"`\"
CFLAGS	= $(DFLAGS) -Wall -Wextra -Wno-strict-aliasing -Wno-stringop-overflow -Wno-stringop-truncation -Wno-format-truncation -Wno-psabi -Wno-restrict -c
LFLAGS	= -lc -lstdc++ -lm -lrt $(IMLIB2_LIB) -Llib/bluetooth -lbluetooth -lpthread -rdynamic $(RCHEEVOS_LFLAGS)

OUTPUT_FILTER = sed -e 's/\(.[a-zA-Z]\+\):\([0-9]\+\):\([0-9]\+\):/\1(\2,\ \3):/g'

ifneq ($(DEBUG),1)
	CFLAGS += -O3
else
	CFLAGS += -O0 -g -fomit-frame-pointer
endif

ifeq ($(PROFILING),1)
	DFLAGS += -DPROFILING
endif

$(BUILDDIR)/$(PRJ): $(OBJ)
	$(Q)$(info $@)
	$(Q)$(CC) -o $@ $+ $(LFLAGS)
	$(Q)cp $@ $@.elf
ifneq ($(DEBUG),1)
	$(Q)$(STRIP) $@
endif

.PHONY: clean
clean:
	$(Q)rm -rf bin

$(BUILDDIR)/%.c.o: %.c
	$(Q)$(info $<)
	$(Q)$(CC) $(CFLAGS) -std=gnu99 -o $@ -c $< 2>&1 | $(OUTPUT_FILTER)

$(BUILDDIR)/%.cpp.o: %.cpp
	$(Q)$(info $<)
	$(Q)$(CC) $(CFLAGS) -std=gnu++14 -Wno-class-memaccess -o $@ -c $< 2>&1 | $(OUTPUT_FILTER)

$(BUILDDIR)/%.png.o: %.png
	$(Q)$(info $<)
	$(Q)$(LD) -r -b binary -o $@ $< 2>&1 | $(OUTPUT_FILTER)

ifneq ($(MAKECMDGOALS), clean)
-include $(DEP)
endif
$(BUILDDIR)/%.c.d: %.c
	@mkdir -p $(dir $(BUILDDIR)/$*)
	$(Q)$(info $< >> $@)
	$(Q)$(CC) $(DFLAGS) -MM $< -MT $@ -MT $(BUILDDIR)/$*.c.o -MF $@ 2>&1 | $(OUTPUT_FILTER)

$(BUILDDIR)/%.cpp.d: %.cpp
	@mkdir -p $(dir $(BUILDDIR)/$*)
	$(Q)$(info $< >> $@)
	$(Q)$(CC) $(DFLAGS) -MM $< -MT $@ -MT $(BUILDDIR)/$*.cpp.o -MF $@ 2>&1 | $(OUTPUT_FILTER)

# Ensure correct time stamp
$(BUILDDIR)/main.cpp.o: $(filter-out $(BUILDDIR)/main.cpp.o, $(OBJ))
