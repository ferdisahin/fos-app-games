# Builds inside a container of Debian for arm64, see ../Dockerfile. COMMON is moonlight-common-c, see ../engines.sh.
SDK ?= ../../fos-tv/sdk
COMMON ?= ../build/src/moonlight-common-c
FFMPEG ?= /opt/ffmpeg
CFLAGS ?= -O2 -Wall -Wextra -Werror
OUT ?= ../build

$(OUT)/fos-play: main.c net.c hosts.c video.c stream.c play.h $(SDK)/fos_screen.h $(OUT)/common/libmoonlight-common-c.a
	$(CC) $(CFLAGS) -std=gnu11 -I$(SDK) -isystem $(COMMON)/src -I$(FFMPEG)/include -o $@ main.c net.c hosts.c video.c stream.c \
	  $(OUT)/common/libmoonlight-common-c.a $(OUT)/common/enet/libenet.a -L$(FFMPEG)/lib -lavcodec -lavutil -lopus -lssl -lcrypto -lexpat -lpthread -lm

$(OUT)/common/libmoonlight-common-c.a:
	cmake -S $(COMMON) -B $(OUT)/common -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF > /dev/null
	cmake --build $(OUT)/common -j4
