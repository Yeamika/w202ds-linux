# SPDX-License-Identifier: GPL-2.0-only
.DEFAULT_GOAL := help
.PHONY: help install
help:
	@printf '%s\n' 'Camera and torch: install DESTDIR=/target/staging'
install: all
	test -n "$(DESTDIR)" && test "$(DESTDIR)" != /
	install -D -m 0755 "$(OUT)/w202-torch-control" "$(DESTDIR)/usr/libexec/w202-torch-control"
	install -D -m 0644 rootfs/usr/lib/udev/rules.d/70-w202-torch.rules "$(DESTDIR)/usr/lib/udev/rules.d/70-w202-torch.rules"
	install -D -m 0644 rootfs/usr/lib/modules-load.d/w202-camera.conf "$(DESTDIR)/usr/lib/modules-load.d/w202-camera.conf"
	install -D -m 0644 rootfs/etc/modprobe.d/w202-camera.conf "$(DESTDIR)/etc/modprobe.d/w202-camera.conf"

CC ?= cc
OUT ?= $(abspath ../../../output/userspace/camera)
NATIVE := ../../userspace-common/source
CFLAGS ?= -std=gnu11 -Os -Wall -Wextra -Werror -Wno-unused-function -Wno-misleading-indentation
all: $(OUT)/w202-torch-control
$(OUT)/w202-torch-control: source/w202-torch-control.c $(NATIVE)/native.h
	mkdir -p "$(OUT)"
	$(CC) $(CPPFLAGS) $(CFLAGS) -I$(NATIVE) $< $(LDFLAGS) -o "$@"
.PHONY: stage
stage: DESTDIR = $(OUT)/rootfs
stage: install
