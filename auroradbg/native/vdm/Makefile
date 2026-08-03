CXX ?= clang++
CXXFLAGS ?= -O2
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic
PREFIX ?= /usr/local
LIBEXEC_DIR := $(PREFIX)/libexec/auroradbg
PLIST_DIR := /Library/LaunchDaemons
LABEL := org.aurorasilicon.auroradbg.vdm
MACVDMTOOL ?= /opt/homebrew/bin/macvdmtool

.PHONY: all clean install uninstall
all: auroradbg-vdm-helper
auroradbg-vdm-helper: helper.cpp protocol.h
	$(CXX) $(CXXFLAGS) -o $@ helper.cpp

install: all
	test "$$(id -u)" -eq 0
	test -x "$(MACVDMTOOL)"
	/usr/bin/install -d -m 755 -o root -g wheel "$(LIBEXEC_DIR)"
	/usr/bin/install -m 755 -o root -g wheel auroradbg-vdm-helper "$(LIBEXEC_DIR)/auroradbg-vdm-helper"
	/usr/bin/install -m 755 -o root -g wheel "$(MACVDMTOOL)" "$(LIBEXEC_DIR)/macvdmtool"
	/usr/bin/install -m 644 -o root -g wheel ../../launchd/$(LABEL).plist "$(PLIST_DIR)/$(LABEL).plist"
	@/bin/launchctl bootout system/$(LABEL) 2>/dev/null || true
	/bin/launchctl bootstrap system "$(PLIST_DIR)/$(LABEL).plist"

uninstall:
	test "$$(id -u)" -eq 0
	@/bin/launchctl bootout system/$(LABEL) 2>/dev/null || true
	/bin/rm -f "$(PLIST_DIR)/$(LABEL).plist"
	/bin/rm -rf "$(LIBEXEC_DIR)"

clean:
	/bin/rm -f auroradbg-vdm-helper
