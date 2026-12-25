# Builds inside a container of Debian for arm64, see Dockerfile. The headers of FOS TV: https://github.com/ferdisahin/fos-tv
SDK ?= ../fos-tv/sdk
CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Werror
OUT ?= build
COMP ?= zstd -Xcompression-level 19

all: $(OUT)/system.img

$(OUT)/fos-screen: main.c libretro.h $(SDK)/fos_screen.h
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) -std=gnu11 -I$(SDK) -o $@ main.c -ldl -lz -lm

$(OUT)/engines: engines.sh
	sh engines.sh $(OUT)
	touch $@

$(OUT)/fos-play: play/*.c play/play.h $(SDK)/fos_screen.h $(OUT)/engines
	$(MAKE) -C play SDK=$(abspath $(SDK)) OUT=$(abspath $(OUT)) COMMON=$(abspath $(OUT))/src/moonlight-common-c

# Test machines often have a kernel without zstd: COMP=gzip
$(OUT)/system.img: $(OUT)/fos-screen $(OUT)/fos-play $(OUT)/engines bundle.py
	rm -rf /tmp/system
	python3 -I bundle.py /tmp/system $(OUT)/fos-screen $(OUT)/fos-play $(OUT)/engines $(OUT)/licences
	mksquashfs /tmp/system $@ -comp $(COMP) -b 256K -all-root -noappend -quiet -no-progress

clean:
	rm -rf $(OUT)

.PHONY: all clean
