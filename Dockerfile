FROM debian:trixie
RUN apt-get update && apt-get install -y --no-install-recommends build-essential ca-certificates cmake git python3 squashfs-tools zlib1g-dev libssl-dev libexpat1-dev libopus-dev nasm && rm -rf /var/lib/apt/lists/*
# FFmpeg with nothing but the one decoder for boards that have none.
RUN sed 's/^Types: deb$/Types: deb-src/' /etc/apt/sources.list.d/debian.sources > /etc/apt/sources.list.d/source.sources && apt-get update \
 && apt-get install -y --no-install-recommends dpkg-dev && mkdir /ffmpeg && cd /ffmpeg && apt-get source --only-source ffmpeg && cd ffmpeg-*/ \
 && ./configure --prefix=/opt/ffmpeg --enable-shared --disable-static --disable-everything --disable-autodetect --disable-programs --disable-doc --disable-network --enable-pthreads \
    --disable-avformat --disable-avfilter --disable-avdevice --disable-swscale --disable-swresample --enable-decoder=h264 --enable-parser=h264 && make -s -j6 && make -s install && cp COPYING.LGPLv2.1 LICENSE.md debian/copyright /opt/ffmpeg/ && rm -rf /ffmpeg /var/lib/apt/lists/* && ls -l /opt/ffmpeg/lib
