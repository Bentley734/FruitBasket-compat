# The phone host (phoned): the resident payload that hooks the game and hosts the apps. Build: make; send once per boot
# (before or while the game runs): make send PS5=<console ip>. Then start apps (apps/*: make send) at any time.
# Needs: python3, nasm and the PS5 payload SDK. No game files: make check (maintainers) tests against them.
SDK_DIR := .
RT      := runtime
FB_LEONIDA_PROFILE ?= 0
PROFILE_SUFFIX := $(if $(filter 1,$(FB_LEONIDA_PROFILE)),-leonida)
B       := build$(if $(PROFILE_SUFFIX),/leonida)

PS5_PAYLOAD_SDK ?= $(firstword $(wildcard $(HOME)/.local/opt/ps5-payload-sdk /opt/ps5-payload-sdk))
ifeq ($(PS5_PAYLOAD_SDK),)
$(error PS5 payload SDK not found: set PS5_PAYLOAD_SDK (https://github.com/ps5-payload-dev/sdk))
endif
LLVM_CONFIG ?= $(shell command -v llvm-config 2>/dev/null)
export LLVM_CONFIG

CC      := $(PS5_PAYLOAD_SDK)/bin/prospero-clang
CFLAGS  := -target x86_64-sie-ps5 -Wl,--build-id=sha1 -O2 -Wall -Wno-unused-function -I$(RT) -I$(B)
LAYOUT_DEPS := $(wildcard layout/phonekit/*.py)

all: $(B)/phoned.elf

# its version: FB_VERSION (proto.h) - build/phoned.version, the repo's "phoned" package; a newer installed one takes over
# from an older running one. A test build keeps the version: one of the same version takes over by its build stamp
# (FB_STAMP, the newest input's time), so the version shown is never a timestamp
FB_VER := $(shell sed -n 's/^\#define FB_VERSION *"\([^"]*\)".*/\1/p' $(RT)/proto.h)
FB_COMPAT_REV := 20
$(B)/phoned.elf: $(RT)/host.c $(RT)/edit.c $(RT)/proto.h $(RT)/fbutil.h $(RT)/sha256.h $(RT)/copy_bounds.h $(RT)/foreground_pad.h $(RT)/legacy_video.h $(RT)/digamma_controls.h $(B)/files.h $(B)/caves.h $(B)/store.h
	$(eval PV := $(FB_VER)-compat$(FB_COMPAT_REV)$(PROFILE_SUFFIX))
	$(CC) $(CFLAGS) -DFB_LEONIDA_PROFILE=$(FB_LEONIDA_PROFILE) -DPHONED_VERSION='"$(PV)"' -DFB_STAMP='"PHSTAMP:$(shell cat $^ | sha1sum | cut -c1-16):$(shell stat -c %Y $^ | sort -n | tail -1)"' -o $@ $(RT)/host.c -lkernel_sys
	echo $(PV) > $(B)/phoned.version

$(B)/files.h: $(LAYOUT_DEPS)
	python3 -c 'import sys; sys.path.insert(0, "layout"); from phonekit import framework; framework.build(sys.argv[1])' $(B)

# the FruitBasket app, built into phoned (phoned installs / repairs it)
STORE := ../apps/fruitbasket
$(B)/store.h: store-app
	@mkdir -p $(B)
	python3 tools/embed.py $@.new STORE_ELF=$(STORE)/build/fruitbasket.elf STORE_JSON=$(STORE)/build/app.json
	@cmp -s $@.new $@ && rm $@.new || mv $@.new $@
store-app:
	$(MAKE) -C $(STORE)

# maintainers: run the edit programs on the game's own files and check the needles (needs GTA6_UI_DIR)
check:
	@test -n "$(GTA6_UI_DIR)" || { echo "set GTA6_UI_DIR to the extracted UI files"; exit 1; }
	python3 -c 'import sys; sys.path.insert(0, "layout"); from phonekit import framework; framework.check(sys.argv[1])' $(B)

$(B)/caves.h: $(wildcard $(RT)/*.asm) $(RT)/spring.inc $(RT)/host.c $(RT)/mkcaves.py
	python3 $(RT)/mkcaves.py $(B)

PS5 ?=
send: $(B)/phoned.elf
	@test -n "$(PS5)" || { echo "set PS5=<console ip>"; exit 1; }
	python3 tools/send.py $(PS5) $<

clean:
	rm -rf $(B)

.PHONY: all send clean check store-app
