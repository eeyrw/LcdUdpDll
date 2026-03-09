# ============================================================
# LCD Smartie UDP DLL Makefile
#
# Cross-platform (Linux / Windows MinGW)
#
# Usage:
#   make                build 32 + 64 (release, no debug output)
#   make all32          build 32-bit only
#   make all64          build 64-bit only
#   make DEBUG=1        build with DEBUG_LEVEL_1_EN (important events)
#   make DEBUG=2        build with DEBUG_LEVEL_1_EN + DEBUG_LEVEL_2_EN (verbose)
#   make install        build + copy DLLs to INSTALL_DIR32 / INSTALL_DIR64
#   make install32      build 32-bit + copy to INSTALL_DIR32
#   make install64      build 64-bit + copy to INSTALL_DIR64
#   make clean          remove build directory
#
# Install directories (override on command line or edit here):
#   make install INSTALL_DIR32="C:/LCDSmartie/plugins" INSTALL_DIR64="C:/LCDSmartie64/plugins"
#
# Output:
#   build/x86/LCD_UDP_MINGW_DLL.dll
#   build/x64/LCD_UDP_MINGW_DLL.dll
# ============================================================

TARGET = LCD_UDP_MINGW_DLL.dll

SRCS = \
    lcd_udp_dll.c \
    udp.c

DIR32 = build/x86
DIR64 = build/x64

OBJS32 = $(SRCS:%.c=$(DIR32)/%.o)
OBJS64 = $(SRCS:%.c=$(DIR64)/%.o)

# ------------------------------------------------------------
# Install directories — set these to your actual paths
# ------------------------------------------------------------

INSTALL_DIR32 ?= D:/LCDSmartie_5.6_64-bit/displays
INSTALL_DIR64 ?= D:/LCDSmartie_5.6_64-bit/displays

# ------------------------------------------------------------
# Toolchain
# ------------------------------------------------------------

CC32 = i686-w64-mingw32-gcc
CC64 = x86_64-w64-mingw32-gcc

# ------------------------------------------------------------
# Flags
# ------------------------------------------------------------

CFLAGS = -Wall -Wextra -std=c99 -DWIN32_LEAN_AND_MEAN
LDFLAGS = -shared -lws2_32 -luser32

ifeq ($(DEBUG),2)
    CFLAGS += -g -O0 -DDEBUG_LEVEL_1_EN -DDEBUG_LEVEL_2_EN
else ifeq ($(DEBUG),1)
    CFLAGS += -g -O0 -DDEBUG_LEVEL_1_EN
else ifdef DEBUG
    # DEBUG=anything-truthy -> level 1
    CFLAGS += -g -O0 -DDEBUG_LEVEL_1_EN
else
    CFLAGS += -O2 -DNDEBUG -s
endif

# ------------------------------------------------------------
# OS detection — portable commands
#
# On Windows (cmd.exe):
#   mkdir uses backslashes; "if not exist" guards re-creation.
#   copy uses backslashes.
#   rd /s /q removes directory trees.
#
# On Linux / macOS:
#   mkdir -p, cp -f, rm -rf.
# ------------------------------------------------------------

ifeq ($(OS),Windows_NT)
    # $(1) comes in with forward slashes; convert to backslashes for cmd.exe
    MKDIR = if not exist "$(subst /,\,$(1))" mkdir "$(subst /,\,$(1))"
    COPY  = copy /Y "$(subst /,\,$(1))" "$(subst /,\,$(2))"
    RMDIR = if exist "$(subst /,\,$(1))" rd /s /q "$(subst /,\,$(1))"
else
    MKDIR = mkdir -p "$(1)"
    COPY  = cp -f "$(1)" "$(2)"
    RMDIR = rm -rf "$(1)"
endif

# ------------------------------------------------------------
# Targets
# ------------------------------------------------------------

.PHONY: all all32 all64 clean install install32 install64

all: all32 all64

all32: $(DIR32)/$(TARGET)

all64: $(DIR64)/$(TARGET)

# ------------------------------------------------------------
# 32 bit
# ------------------------------------------------------------

$(DIR32)/$(TARGET): $(OBJS32)
	$(CC32) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(DIR32)/%.o: %.c
	$(call MKDIR,$(DIR32))
	$(CC32) $(CFLAGS) -c $< -o $@

# ------------------------------------------------------------
# 64 bit
# ------------------------------------------------------------

$(DIR64)/$(TARGET): $(OBJS64)
	$(CC64) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(DIR64)/%.o: %.c
	$(call MKDIR,$(DIR64))
	$(CC64) $(CFLAGS) -c $< -o $@

# ------------------------------------------------------------
# Install — build then copy to target directories
# ------------------------------------------------------------

install: install32 install64

install32: all32
	$(call MKDIR,$(INSTALL_DIR32))
	$(call COPY,$(DIR32)/$(TARGET),$(INSTALL_DIR32)/$(TARGET))
	@echo Installed 32-bit DLL to $(INSTALL_DIR32)/$(TARGET)

install64: all64
	$(call MKDIR,$(INSTALL_DIR64))
	$(call COPY,$(DIR64)/$(TARGET),$(INSTALL_DIR64)/$(TARGET))
	@echo Installed 64-bit DLL to $(INSTALL_DIR64)/$(TARGET)

# ------------------------------------------------------------
# clean
# ------------------------------------------------------------

clean:
	$(call RMDIR,build)
