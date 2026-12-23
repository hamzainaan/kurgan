JOBS ?= $(or $(NUMBER_OF_PROCESSORS),$(shell nproc 2>/dev/null),$(shell sysctl -n hw.ncpu 2>/dev/null),4)
ifeq ($(filter -j% --jobs=%,$(MAKEFLAGS)),)
  MAKEFLAGS += -j$(JOBS)
endif

# Native Windows make falls back to cmd.exe when no sh.exe is on PATH (plain
# PowerShell or cmd), so every shell command below comes in two flavours.
# cmd echoes the quotes back, sh strips them.
ifeq ($(OS),Windows_NT)
  PLATFORM := windows
  ifeq ($(shell echo "sh"),"sh")
    SHELL_KIND := cmd
  else
    SHELL_KIND := sh
  endif
else
  UNAME_S := $(shell uname -s 2>/dev/null)
  ifneq ($(filter MINGW% MSYS% CYGWIN%,$(UNAME_S)),)
    PLATFORM := windows
  else
    PLATFORM := unix
  endif
  SHELL_KIND := sh
endif

ifeq ($(SHELL_KIND),cmd)
  ifneq ($(filter 3.%,$(MAKE_VERSION)),)
    $(error building from cmd or PowerShell needs GNU make 4.0 or newer)
  endif
  winpath    = $(subst /,\,$1)
  read_file  = $(shell if exist "$(call winpath,$1)" type "$(call winpath,$1)")
  write_file = $(file >$1,$2)
  mkdir_p    = if not exist "$(call winpath,$1)" mkdir "$(call winpath,$1)"
  rm_dir     = if exist "$(call winpath,$1)" rmdir /s /q "$(call winpath,$1)"
  rm_file    = if exist "$(call winpath,$1)" del /f /q "$(call winpath,$1)"
  utc_now    = $(shell powershell -NoProfile -NonInteractive -Command "[DateTime]::UtcNow.ToString('yyyy-MM-dd HH:mm') + ' UTC'" 2>NUL)
else
  read_file  = $(shell cat '$1' 2>/dev/null)
  write_file = $(shell printf '%s' '$2' > '$1')
  mkdir_p    = mkdir -p '$1'
  rm_dir     = rm -rf '$1'
  rm_file    = rm -f '$1'
  utc_now    = $(shell date -u '+%Y-%m-%d %H:%M UTC' 2>/dev/null || date '+%Y-%m-%d %H:%M' 2>/dev/null)
endif

ENGINE   := kurgan
CXX      ?= g++
CXXFLAGS ?=

TIER ?= native

EMBED_NET := src/net.knnue
BENCH_NODES := 618883

FEATURE_DEFS := -DKURGAN_NNUE -DKURGAN_EMBEDDED_NET
VARIANT  := $(TIER)

STATS ?= 0
ifeq ($(STATS),1)
  FEATURE_DEFS += -DKURGAN_STATS
  VARIANT := $(TIER)-stats
endif

MODE      ?= release
SRC_DIR   := src
BUILD_DIR := build
PGO_DATA  := $(BUILD_DIR)/pgodata

ifneq ($(filter profile-gen profile-use,$(MODE)),)
  OBJ_DIR   := $(BUILD_DIR)/obj/pgo/$(VARIANT)
  MODE_STAMP := $(OBJ_DIR)/.mode-stamp
  ifneq ($(MODE),$(call read_file,$(MODE_STAMP)))
    $(shell $(call mkdir_p,$(OBJ_DIR)))
    $(call write_file,$(MODE_STAMP),$(MODE))
    ifeq ($(MODE),profile-gen)
      $(shell $(call rm_dir,$(PGO_DATA)))
    endif
  endif
else
  OBJ_DIR   := $(BUILD_DIR)/obj/$(MODE)/$(VARIANT)
  MODE_STAMP :=
endif

SRCS := $(wildcard $(SRC_DIR)/*.cpp)
OBJS := $(patsubst $(SRC_DIR)/%.cpp,$(OBJ_DIR)/%.o,$(SRCS))

VERSION  ?= -dev
BUILD_AT ?= $(utc_now)
BUILD_AT := $(if $(strip $(BUILD_AT)),$(BUILD_AT),unknown)

VERSION_H     := $(BUILD_DIR)/version.h
VERSION_STAMP := $(BUILD_DIR)/.version-stamp
STAMP_TEXT    := $(VERSION) | $(BUILD_AT)

define VERSION_H_TEXT
#pragma once

#define KURGAN_VERSION "$(VERSION)"
#define KURGAN_BUILD "$(BUILD_AT)"
endef

ifneq ($(STAMP_TEXT),$(call read_file,$(VERSION_STAMP)))
  $(shell $(call mkdir_p,$(BUILD_DIR)))
  ifeq ($(SHELL_KIND),cmd)
    $(file >$(VERSION_H),$(VERSION_H_TEXT))
  else
    $(shell printf '#pragma once\n\n#define KURGAN_VERSION "%s"\n#define KURGAN_BUILD "%s"\n' '$(VERSION)' '$(BUILD_AT)' > $(VERSION_H))
  endif
  $(call write_file,$(VERSION_STAMP),$(STAMP_TEXT))
endif

# A variant change must relink because every variant writes the same binary name.
VARIANT_STAMP := $(BUILD_DIR)/.variant-stamp
LINK_VARIANT  := $(VARIANT) $(MODE)

ifneq ($(LINK_VARIANT),$(call read_file,$(VARIANT_STAMP)))
  $(shell $(call mkdir_p,$(BUILD_DIR)))
  $(call write_file,$(VARIANT_STAMP),$(LINK_VARIANT))
endif

ifeq ($(CXX),cl)
  COMPILER := msvc
else ifeq ($(CXX),clang-cl)
  COMPILER := msvc
else
  COMPILER := gcc
endif

ifeq ($(COMPILER),msvc)
  $(error the embedded net needs g++ or clang++, MSVC cannot .incbin a net)
endif

ifeq ($(PLATFORM),windows)
  EXE := $(ENGINE).exe
else
  EXE := $(ENGINE)
  LDFLAGS += -pthread
endif

CPPFLAGS := -I$(SRC_DIR) -I$(BUILD_DIR) $(FEATURE_DEFS)
CXXSTD   := -std=c++23
WARNINGS := -Wall -Wextra -Wshadow -Wconversion
LTO      ?= -flto
DEPS     := $(OBJS:.o=.d)

ifeq ($(TIER),native)
  ARCHFLAGS := -march=native
else ifeq ($(TIER),baseline)
  ARCHFLAGS :=
else ifeq ($(TIER),sse42)
  ARCHFLAGS := -march=x86-64-v2
else ifeq ($(TIER),avx2)
  ARCHFLAGS := -march=x86-64-v3
else ifeq ($(TIER),avx512)
  ARCHFLAGS := -march=x86-64-v4
else ifeq ($(TIER),neoverse)
  ARCHFLAGS := -mcpu=neoverse-n1
else ifeq ($(TIER),apple)
  ARCHFLAGS := -mcpu=apple-m1
else
  $(error Unknown TIER: $(TIER))
endif

ifeq ($(MODE),release)
  OPT := -O3 -DNDEBUG $(ARCHFLAGS) $(LTO)
else ifeq ($(MODE),debug)
  OPT := -O0 -g3 -DDEBUG
else ifeq ($(MODE),profile-gen)
  OPT := -O3 -DNDEBUG $(ARCHFLAGS) -fprofile-generate=$(PGO_DATA)
else ifeq ($(MODE),profile-use)
  OPT := -O3 -DNDEBUG $(ARCHFLAGS) -flto -fprofile-use=$(PGO_DATA) -fprofile-correction -fno-unroll-loops -fno-peel-loops -fno-tracer
else
  $(error Unknown MODE: $(MODE))
endif

ALLFLAGS := $(CXXSTD) $(WARNINGS) $(OPT) $(CPPFLAGS) $(CXXFLAGS)
NET_OBJ  := $(BUILD_DIR)/net.o
LINK_OBJS := $(OBJS) $(NET_OBJ)
COMPILE  = $(CXX) $(ALLFLAGS) -MMD -MP -c $< -o $@
LINK     = $(CXX) $(ALLFLAGS) $(LINK_OBJS) -o $@ $(LDFLAGS)

# Mach-O needs its own section directive and an underscore prefix on symbols.
TAB := $(empty)	$(empty)
define NET_S_TEXT
#ifdef __APPLE__
$(TAB).const_data
$(TAB).globl _kEmbeddedNet
_kEmbeddedNet:
$(TAB).incbin "$(EMBED_NET)"
$(TAB).globl _kEmbeddedNetEnd
_kEmbeddedNetEnd:
#else
$(TAB).section .rodata
$(TAB).globl kEmbeddedNet
kEmbeddedNet:
$(TAB).incbin "$(EMBED_NET)"
$(TAB).globl kEmbeddedNetEnd
kEmbeddedNetEnd:
#endif
#ifdef __ELF__
$(TAB).section .note.GNU-stack,"",%progbits
#endif
endef

all: $(EXE)

$(EXE): $(LINK_OBJS) $(VARIANT_STAMP)
	$(LINK)

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.cpp $(MODE_STAMP) | $(OBJ_DIR)
	$(COMPILE)

$(OBJ_DIR):
	$(call mkdir_p,$(OBJ_DIR))

$(BUILD_DIR)/net.S: $(EMBED_NET) | $(OBJ_DIR)
ifeq ($(SHELL_KIND),cmd)
	$(file >$@,$(NET_S_TEXT))
else
	printf '#ifdef __APPLE__\n\t.const_data\n\t.globl _kEmbeddedNet\n_kEmbeddedNet:\n\t.incbin "%s"\n\t.globl _kEmbeddedNetEnd\n_kEmbeddedNetEnd:\n#else\n\t.section .rodata\n\t.globl kEmbeddedNet\nkEmbeddedNet:\n\t.incbin "%s"\n\t.globl kEmbeddedNetEnd\nkEmbeddedNetEnd:\n#endif\n#ifdef __ELF__\n\t.section .note.GNU-stack,"",%%progbits\n#endif\n' '$(EMBED_NET)' '$(EMBED_NET)' > $@
endif

$(BUILD_DIR)/net.o: $(BUILD_DIR)/net.S
	$(CXX) $(ARCHFLAGS) $(CXXFLAGS) -c $< -o $@

TEST_LOG := $(BUILD_DIR)/test.log

ifeq ($(SHELL_KIND),cmd)
bench: $(EXE)
	(echo bench& echo quit) | .\$(EXE)

test: $(EXE)
	(echo perft suite& echo bench& echo quit) | .\$(EXE) > $(call winpath,$(TEST_LOG))
	type $(call winpath,$(TEST_LOG))
	findstr /b /c:"perft suite passed" $(call winpath,$(TEST_LOG)) > NUL
	findstr /b /c:"progressive suite passed" $(call winpath,$(TEST_LOG)) > NUL
	findstr /b /c:"progressive mate suite passed" $(call winpath,$(TEST_LOG)) > NUL
	findstr /r /c:"^Nodes searched: $(BENCH_NODES)[ $(TAB)]*$$" $(call winpath,$(TEST_LOG)) > NUL
else
bench: $(EXE)
	printf 'bench\nquit\n' | ./$(EXE)

test: $(EXE)
	printf 'perft suite\nbench\nquit\n' | ./$(EXE) | tee $(TEST_LOG)
	grep -q '^perft suite passed' $(TEST_LOG)
	grep -q '^progressive suite passed' $(TEST_LOG)
	grep -q '^progressive mate suite passed' $(TEST_LOG)
	grep -qE '^Nodes searched: $(BENCH_NODES)[[:space:]]*$$' $(TEST_LOG)
endif

clean:
	$(call rm_dir,$(BUILD_DIR))
	$(call rm_file,$(ENGINE))
	$(call rm_file,$(ENGINE).exe)

.PHONY: all bench test clean
-include $(DEPS)
