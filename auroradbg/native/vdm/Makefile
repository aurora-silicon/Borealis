CXX ?= clang++
CXXFLAGS ?= -O2
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic
HPM_LDFLAGS := -framework CoreFoundation -framework IOKit
PREFIX ?= /usr/local
LIBEXEC_DIR := $(PREFIX)/libexec/auroradbg
PLIST_DIR := /Library/LaunchDaemons
LABEL := org.aurorasilicon.auroradbg.vdm
MACVDMTOOL ?= /opt/homebrew/bin/macvdmtool

.PHONY: all clean install uninstall
all: auroradbg-vdm-helper hpm-recover-reboot
auroradbg-vdm-helper: helper.cpp protocol.h
	$(CXX) $(CXXFLAGS) -o $@ helper.cpp
hpm-recover-reboot: hpm_recover_reboot.cpp apple_hpm_lib.h
	$(CXX) $(CXXFLAGS) -o $@ hpm_recover_reboot.cpp $(HPM_LDFLAGS)

install: all
	test "$$(id -u)" -eq 0
	test -x "$(MACVDMTOOL)"
	/usr/bin/install -d -m 755 -o root -g wheel "$(LIBEXEC_DIR)"
	/usr/bin/install -m 755 -o root -g wheel auroradbg-vdm-helper "$(LIBEXEC_DIR)/auroradbg-vdm-helper"
	/usr/bin/install -m 755 -o root -g wheel hpm-recover-reboot "$(LIBEXEC_DIR)/hpm-recover-reboot"
	/usr/bin/install -m 755 -o root -g wheel "$(MACVDMTOOL)" "$(LIBEXEC_DIR)/macvdmtool"
	/usr/bin/install -m 644 -o root -g wheel NOTICE "$(LIBEXEC_DIR)/NOTICE"
	/usr/bin/install -m 644 -o root -g wheel LICENSE.Apache-2.0 "$(LIBEXEC_DIR)/LICENSE.Apache-2.0"
	/usr/bin/install -m 644 -o root -g wheel ../../launchd/$(LABEL).plist "$(PLIST_DIR)/$(LABEL).plist"
	@/bin/launchctl bootout system/$(LABEL) 2>/dev/null || true
	/bin/launchctl bootstrap system "$(PLIST_DIR)/$(LABEL).plist"

uninstall:
	test "$$(id -u)" -eq 0
	@/bin/launchctl bootout system/$(LABEL) 2>/dev/null || true
	/bin/rm -f "$(PLIST_DIR)/$(LABEL).plist"
	/bin/rm -rf "$(LIBEXEC_DIR)"

clean:
	/bin/rm -f auroradbg-vdm-helper hpm-recover-reboot
