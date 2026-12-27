# OpenLX06: a Buildroot external tree for the LX06 speaker (Amlogic A113X)
#
#   make                  build everything, output/lx06/images; "make -j6" builds 6 packages at a time
#   make <target>         any Buildroot target: menuconfig, savedefconfig, linux-menuconfig,
#                         uboot-rebuild, lx06-agent-rebuild, legal-info, ...
#   make test             tests of our programs, on the host
#   make check            Buildroot's style check over this tree
#
# This file only saves typing. Without it:
#   make -C buildroot O=$PWD/output/lx06 BR2_EXTERNAL=$PWD lx06_defconfig all

TOP := $(CURDIR)
OUT ?= $(TOP)/output/lx06
BR2_DL_DIR ?= $(TOP)/dl
BR = $(MAKE) -C $(TOP)/buildroot O=$(OUT) BR2_EXTERNAL=$(TOP) BR2_DL_DIR=$(BR2_DL_DIR)

TESTS = update rescue fip blegw bt miot audiod assistant alarm sound led ir agent dlna admin nearest

.PHONY: all check test $(TESTS:%=test-%)

all: $(OUT)/.config
	@for how in dirclean rebuild; do \
		targets=$$(tools/changed.sh $$how $(OUT)); [ -z "$$targets" ] || $(BR) $$targets || exit; \
	done
	$(BR)

buildroot/Makefile:
	git submodule update --init --depth 1 buildroot

$(OUT)/.config: configs/lx06_defconfig | buildroot/Makefile
	$(BR) lx06_defconfig

%: $(OUT)/.config
	$(BR) $@

Makefile configs/lx06_defconfig: ;

# Exceptions are in .checkpackageignore: init scripts are named after the job and run lx06-supervise,
# Signed-off-by comes when a patch goes upstream. Needs shellcheck and the Python modules flake8 and python-magic
CHECK = $(shell git ls-files Config.in external.* configs board package | grep -vE '/(src|tests|web|xml|dts|hooks)/|/Cargo\.|\.toml$$')
check: | buildroot/Makefile
	buildroot/utils/check-package -b --ignore-list=.checkpackageignore $(CHECK)

test-update:
	sh board/lx06/tests/update.sh

test-rescue:
	sh board/lx06/tests/rescue.sh

test-fip:
	python3 -I board/lx06/tests/fip.py

test-blegw:
	package/lx06-blegw/tests/run.sh

test-bt:
	package/lx06-bt/tests/run.sh

test-miot:
	package/lx06-miot/tests/run.sh

test-audiod:
	package/lx06-audiod/tests/run.sh

test-assistant:
	package/lx06-assistant/tests/run.sh

test-sound:
	package/lx06-sound/tests/run.sh

test-alarm:
	package/lx06-alarm/tests/run.sh

test-led:
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror $(CFLAGS) \
		-o $${TMPDIR:-/tmp}/lx06-test-led package/lx06-led/tests/test_led.c -lm
	$${TMPDIR:-/tmp}/lx06-test-led

test-ir:
	package/lx06-ir/tests/run.sh

test-agent:
	package/lx06-agent/tests/run.sh

test-dlna:
	package/lx06-dlna/tests/run.sh

test-admin:
	package/lx06-admin/tests/run.sh

test-nearest:
	package/lx06-nearest/tests/run.sh

test: $(TESTS:%=test-%)
