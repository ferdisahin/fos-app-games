/*
 * From the stream to pictures. The decoder of the board leaves them in memory that FOS TV shows without a copy.
 * FOS always shows the newest one, because every picture that waits is a delay for the player. Without such a decoder
 * FFmpeg does it, which is enough for 720p.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <libavcodec/avcodec.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <Limelight.h>
#include "play.h"

#define INPUTS 6
#define PICTURES 16
#define WAITING 7 /* So many pictures may be on their way. FOS always takes the newest one, so this is no delay. */
#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

typedef struct {
    int file; /* Memory of the picture, -1 for none. */
    uint32_t *memory; /* Only without a decoder of the board. */
    size_t size;
    bool given, busy; /* FOS knows it; it is on its way or on the screen. */
    int64_t came, given_at; /* When the first packet of it arrived, and when FOS got it. */
} Picture;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Picture pictures[PICTURES];
static int order[PICTURES], waiting; /* What was handed over and not taken back, the oldest first. */
static int picture_count, wide, high;
static uint32_t stride, plane;

static struct {
    int file, count;
    struct { void *data; size_t size; bool busy; } inputs[INPUTS];
    pthread_t thread;
    atomic_bool stopping;
    bool running, streaming;
} board = {.file = -1};

static struct { AVCodecContext *context; AVPacket *packet; AVFrame *frame; } soft;

static struct { int frames, left_out, shown, gaps, bursts; int64_t last; double decode, slowest, whole, longest, screen, screen_longest; } sums;

static int control(int file, unsigned long request, void *data) {
    int result;
    do result = ioctl(file, request, data); while (result < 0 && errno == EINTR);
    return result;
}

/* Opens the decoder for H.264, if there is one that takes the stream as it is. */
static int board_find(void) {
    for (int i = 0; i < 64; ++i) {
        char path[24];
        struct v4l2_capability about = {0};
        snprintf(path, sizeof(path), "/dev/video%d", i);
        int file = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
        if (file < 0) continue;
        bool found = control(file, VIDIOC_QUERYCAP, &about) == 0 && about.device_caps & V4L2_CAP_VIDEO_M2M_MPLANE && about.device_caps & V4L2_CAP_STREAMING;
        bool takes = false, makes = false;
        struct v4l2_fmtdesc form = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE};
        for (; found && control(file, VIDIOC_ENUM_FMT, &form) == 0; ++form.index) takes = takes || form.pixelformat == V4L2_PIX_FMT_H264;
        form = (struct v4l2_fmtdesc){.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE};
        for (; found && control(file, VIDIOC_ENUM_FMT, &form) == 0; ++form.index) makes = makes || form.pixelformat == V4L2_PIX_FMT_NV12;
        if (takes && makes) return file;
        close(file);
    }
    return -1;
}

bool video_hardware(void) {
    static int known = -1;
    if (known < 0 || board.file < 0) {
        int file = getenv("FOS_TEST_SOFT") ? -1 : board_find();
        known = file >= 0;
        if (file >= 0) close(file);
    }
    return known;
}

static bool picture_queue(int index) {
    struct v4l2_plane part = {0};
    struct v4l2_buffer buffer = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP, .index = (uint32_t)index, .m.planes = &part, .length = 1};
    return control(board.file, VIDIOC_QBUF, &buffer) == 0;
}

/* With the lock. */
static void pictures_free(void) {
    give(SCREEN_LOST, -1, 0, 0, 0, NULL, 0, NULL, 0);
    for (int i = 0; i < PICTURES; ++i) {
        if (pictures[i].memory) munmap(pictures[i].memory, pictures[i].size);
        if (pictures[i].file >= 0 && i < picture_count) close(pictures[i].file);
        pictures[i] = (Picture){.file = -1};
    }
    picture_count = waiting = 0;
}

/* The buffers for pictures, in the size that the decoder found in the stream. */
static bool board_pictures(void) {
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    struct v4l2_requestbuffers wish = {.type = type, .memory = V4L2_MEMORY_MMAP};
    struct v4l2_format form = {.type = type};
    struct v4l2_control least = {.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE};
    if (board.streaming) control(board.file, VIDIOC_STREAMOFF, &type);
    board.streaming = false;
    pictures_free();
    control(board.file, VIDIOC_REQBUFS, &wish);
    if (control(board.file, VIDIOC_G_FMT, &form) != 0) return false;
    form.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    form.fmt.pix_mp.num_planes = 1;
    if (control(board.file, VIDIOC_S_FMT, &form) != 0 || form.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12) return false;
    if (control(board.file, VIDIOC_G_CTRL, &least) != 0) least.value = 2;
    stride = form.fmt.pix_mp.plane_fmt[0].bytesperline;
    plane = stride * form.fmt.pix_mp.height;
    if (stride < (uint32_t)wide || form.fmt.pix_mp.height < (uint32_t)high || form.fmt.pix_mp.plane_fmt[0].sizeimage < plane + plane / 2) {
        fprintf(stderr, "FOS_PLAY_VIDEO size %ux%u\n", form.fmt.pix_mp.width, form.fmt.pix_mp.height);
        return false;
    }
    wish.count = (uint32_t)(least.value + WAITING + 3 > PICTURES ? PICTURES : least.value + WAITING + 3);
    if (control(board.file, VIDIOC_REQBUFS, &wish) != 0 || wish.count < 3 || wish.count > PICTURES) return false;
    for (picture_count = 0; picture_count < (int)wish.count; ++picture_count) {
        struct v4l2_exportbuffer out = {.type = type, .index = (uint32_t)picture_count, .flags = O_RDONLY | O_CLOEXEC};
        if (control(board.file, VIDIOC_EXPBUF, &out) != 0) return false;
        pictures[picture_count].file = out.fd;
        if (!picture_queue(picture_count)) return false;
    }
    board.streaming = control(board.file, VIDIOC_STREAMON, &type) == 0;
    fprintf(stderr, "FOS_PLAY_VIDEO board %ux%u stride=%u pictures=%d\n", form.fmt.pix_mp.width, form.fmt.pix_mp.height, stride, picture_count);
    return board.streaming;
}

static bool board_open(int width, int height) {
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    board.file = board_find();
    if (board.file < 0) return false;
    struct v4l2_format in = {.type = type, .fmt.pix_mp = {.width = (uint32_t)width, .height = (uint32_t)height, .pixelformat = V4L2_PIX_FMT_H264, .num_planes = 1, .plane_fmt[0].sizeimage = 2 << 20}};
    struct v4l2_format out = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .fmt.pix_mp = {.width = (uint32_t)width, .height = (uint32_t)height, .pixelformat = V4L2_PIX_FMT_NV12, .num_planes = 1}};
    struct v4l2_event_subscription change = {.type = V4L2_EVENT_SOURCE_CHANGE};
    struct v4l2_requestbuffers wish = {.type = type, .memory = V4L2_MEMORY_MMAP, .count = INPUTS};
    if (control(board.file, VIDIOC_S_FMT, &in) != 0 || control(board.file, VIDIOC_S_FMT, &out) != 0 || control(board.file, VIDIOC_REQBUFS, &wish) != 0) return false;
    control(board.file, VIDIOC_SUBSCRIBE_EVENT, &change);
    board.count = wish.count > INPUTS ? INPUTS : (int)wish.count;
    for (int i = 0; i < board.count; ++i) {
        struct v4l2_plane part = {0};
        struct v4l2_buffer buffer = {.type = type, .memory = V4L2_MEMORY_MMAP, .index = (uint32_t)i, .m.planes = &part, .length = 1};
        if (control(board.file, VIDIOC_QUERYBUF, &buffer) != 0) return false;
        void *data = mmap(NULL, part.length, PROT_READ | PROT_WRITE, MAP_SHARED, board.file, part.m.mem_offset);
        if (data == MAP_FAILED) return false;
        board.inputs[i].data = data;
        board.inputs[i].size = part.length;
        board.inputs[i].busy = false;
    }
    return control(board.file, VIDIOC_STREAMON, &type) == 0 && board_pictures();
}

/* Hand a picture to FOS, unless too many are on their way. With the lock. */
static bool picture_show(int index, int64_t came, uint32_t format) {
    Picture *picture = &pictures[index];
    if (waiting >= WAITING) {
        ++sums.left_out;
        return false;
    }
    if (!picture->given) {
        struct { ScreenPlanes planes; ScreenColors colors; } text = {.colors = {709, 0}};
        int files[2] = {picture->file, picture->file};
        if (picture->memory) text.planes.strides[0] = (uint32_t)wide * 4;
        else {
            text.planes.planes = 2;
            text.planes.strides[0] = text.planes.strides[1] = stride;
            text.planes.offsets[1] = plane;
        }
        if (!give(SCREEN_BUFFER, index, wide, high, (int)format, &text, picture->memory ? sizeof(text.planes) : sizeof(text), files, picture->memory ? 1 : 2)) return false;
        picture->given = true;
    }
    picture->busy = true;
    picture->came = came;
    picture->given_at = now_us();
    order[waiting++] = index;
    ++sums.frames;
    return give(SCREEN_FRAME, index, 0, 0, 0, NULL, 0, NULL, 0);
}

/* This one is on the screen now, so those before it are free again. */
void video_shown(int number) {
    pthread_mutex_lock(&lock);
    int at = -1;
    for (int i = 0; i < waiting; ++i) if (order[i] == number) at = i;
    if (at >= 0) {
        double took = (double)(now_us() - pictures[number].came) / 1000;
        ++sums.shown;
        sums.whole += took;
        double screen = (double)(now_us() - pictures[number].given_at) / 1000;
        sums.screen += screen;
        if (screen > sums.screen_longest) sums.screen_longest = screen;
        if (took > sums.longest) sums.longest = took;
        for (int i = 0; i < at; ++i) {
            pictures[order[i]].busy = false;
            if (board.file >= 0) picture_queue(order[i]);
        }
        waiting -= at;
        memmove(order, order + at, (size_t)waiting * sizeof(order[0]));
    }
    pthread_mutex_unlock(&lock);
}

static void *board_thread(void *context) {
    (void)context;
    while (!board.stopping) {
        struct pollfd wait = {.fd = board.file, .events = POLLIN | POLLPRI};
        if (poll(&wait, 1, 100) <= 0) continue;
        if (wait.revents & POLLPRI) {
            struct v4l2_event event = {0};
            bool changed = false;
            while (control(board.file, VIDIOC_DQEVENT, &event) == 0) changed = changed || (event.type == V4L2_EVENT_SOURCE_CHANGE && event.u.src_change.changes & V4L2_EVENT_SRC_CH_RESOLUTION);
            if (changed) {
                pthread_mutex_lock(&lock);
                bool ok = board_pictures();
                pthread_mutex_unlock(&lock);
                if (!ok) {
                    tell("ended decoder");
                    break;
                }
            }
        }
        if (!(wait.revents & (POLLIN | POLLERR))) continue;
        struct v4l2_plane part = {0};
        struct v4l2_buffer buffer = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP, .m.planes = &part, .length = 1};
        pthread_mutex_lock(&lock);
        if (control(board.file, VIDIOC_DQBUF, &buffer) == 0) {
            int64_t came = (int64_t)buffer.timestamp.tv_sec * 1000000 + buffer.timestamp.tv_usec;
            double took = (double)(now_us() - came) / 1000;
            bool good = part.bytesused && !(buffer.flags & V4L2_BUF_FLAG_ERROR);
            if (good) {
                sums.decode += took;
                if (took > sums.slowest) sums.slowest = took;
            }
            if (!good || !picture_show((int)buffer.index, came, FOURCC('N', 'V', '1', '2'))) picture_queue((int)buffer.index);
            pthread_mutex_unlock(&lock);
        } else {
            pthread_mutex_unlock(&lock);
            usleep(2000);
        }
    }
    return NULL;
}

/* A free place for the next piece of the stream. */
static int board_input(void) {
    for (int64_t until = now_us() + 60000;;) {
        struct v4l2_plane part = {0};
        struct v4l2_buffer buffer = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP, .m.planes = &part, .length = 1};
        while (control(board.file, VIDIOC_DQBUF, &buffer) == 0) if (buffer.index < INPUTS) board.inputs[buffer.index].busy = false;
        for (int i = 0; i < board.count; ++i) if (!board.inputs[i].busy) return i;
        if (now_us() > until) return -1;
        poll(&(struct pollfd){.fd = board.file, .events = POLLOUT}, 1, 5);
    }
}

static int board_take(DecodeUnit *unit) {
    int index = board_input();
    if (index < 0 || (size_t)unit->fullLength > board.inputs[index].size) return DR_NEED_IDR;
    size_t used = 0;
    for (PLENTRY part = unit->bufferList; part; part = part->next) {
        memcpy((char *)board.inputs[index].data + used, part->data, (size_t)part->length);
        used += (size_t)part->length;
    }
    struct v4l2_plane part = {.bytesused = (uint32_t)used, .length = (uint32_t)board.inputs[index].size};
    int64_t came = now_us() - (int64_t)(LiGetMicroseconds() - unit->receiveTimeUs);
    struct v4l2_buffer buffer = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP, .index = (uint32_t)index, .m.planes = &part, .length = 1,
                                 .timestamp = {.tv_sec = came / 1000000, .tv_usec = came % 1000000}};
    if (control(board.file, VIDIOC_QBUF, &buffer) != 0) return DR_NEED_IDR;
    board.inputs[index].busy = true;
    return DR_OK;
}

/* Without a decoder of the board */

static bool soft_open(void) {
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    soft.context = codec ? avcodec_alloc_context3(codec) : NULL;
    soft.packet = av_packet_alloc();
    soft.frame = av_frame_alloc();
    if (!soft.context || !soft.packet || !soft.frame) return false;
    soft.context->flags |= AV_CODEC_FLAG_LOW_DELAY;
    soft.context->flags2 |= AV_CODEC_FLAG2_FAST;
    soft.context->thread_type = FF_THREAD_SLICE;
    soft.context->thread_count = 4;
    fprintf(stderr, "FOS_PLAY_VIDEO software\n");
    return avcodec_open2(soft.context, codec, NULL) == 0;
}

static int soft_picture(void) {
    for (int i = 0; i < WAITING + 1; ++i) {
        if (pictures[i].busy) continue;
        if (!pictures[i].memory) {
            pictures[i].size = (size_t)wide * (size_t)high * 4;
            pictures[i].file = memfd_create("fos-play", MFD_CLOEXEC);
            void *data = pictures[i].file >= 0 && ftruncate(pictures[i].file, (off_t)pictures[i].size) == 0 ? mmap(NULL, pictures[i].size, PROT_READ | PROT_WRITE, MAP_SHARED, pictures[i].file, 0) : MAP_FAILED;
            if (picture_count <= i) picture_count = i + 1;
            if (data == MAP_FAILED) return -1;
            pictures[i].memory = data;
        }
        return i;
    }
    return -1;
}

static void soft_draw(const AVFrame *frame, uint32_t *to) {
    for (int y = 0; y < high; ++y, to += wide) {
        const uint8_t *light = frame->data[0] + y * frame->linesize[0], *blue = frame->data[1] + y / 2 * frame->linesize[1], *red = frame->data[2] + y / 2 * frame->linesize[2];
        for (int x = 0; x < wide; ++x) {
            int l = 298 * (light[x] - 16) + 128, u = blue[x / 2] - 128, v = red[x / 2] - 128;
            int r = (l + 459 * v) >> 8, g = (l - 55 * u - 136 * v) >> 8, b = (l + 541 * u) >> 8;
            r = r < 0 ? 0 : r > 255 ? 255 : r;
            g = g < 0 ? 0 : g > 255 ? 255 : g;
            b = b < 0 ? 0 : b > 255 ? 255 : b;
            to[x] = 0xff000000u | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
        }
    }
}

static int soft_take(DecodeUnit *unit) {
    int64_t came = now_us() - (int64_t)(LiGetMicroseconds() - unit->receiveTimeUs);
    if (av_new_packet(soft.packet, unit->fullLength) != 0) return DR_NEED_IDR;
    size_t used = 0;
    for (PLENTRY part = unit->bufferList; part; part = part->next) {
        memcpy(soft.packet->data + used, part->data, (size_t)part->length);
        used += (size_t)part->length;
    }
    int result = avcodec_send_packet(soft.context, soft.packet);
    av_packet_unref(soft.packet);
    if (result < 0) return DR_NEED_IDR;
    while (avcodec_receive_frame(soft.context, soft.frame) == 0) {
        if (soft.frame->width < wide || soft.frame->height < high || (soft.frame->format != AV_PIX_FMT_YUV420P && soft.frame->format != AV_PIX_FMT_YUVJ420P)) continue;
        pthread_mutex_lock(&lock);
        int index = waiting < WAITING ? soft_picture() : -1;
        pthread_mutex_unlock(&lock);
        if (index < 0) {
            ++sums.left_out;
            continue;
        }
        soft_draw(soft.frame, pictures[index].memory);
        double took = (double)(now_us() - came) / 1000;
        pthread_mutex_lock(&lock);
        sums.decode += took;
        if (took > sums.slowest) sums.slowest = took;
        picture_show(index, came, FOURCC('X', 'R', '2', '4'));
        pthread_mutex_unlock(&lock);
    }
    return DR_OK;
}

bool video_open(int width, int height) {
    video_close();
    wide = width;
    high = height;
    memset(&sums, 0, sizeof(sums));
    for (int i = 0; i < PICTURES; ++i) pictures[i] = (Picture){.file = -1};
    if (!video_hardware()) return soft_open();
    pthread_mutex_lock(&lock);
    bool ok = board_open(width, height);
    pthread_mutex_unlock(&lock);
    board.stopping = false;
    board.running = ok && pthread_create(&board.thread, NULL, board_thread, NULL) == 0;
    if (!board.running) {
        fprintf(stderr, "FOS_PLAY_VIDEO %s\n", strerror(errno));
        video_close();
    }
    return board.running;
}

int video_take(DecodeUnit *unit) {
    int64_t now = now_us();
    if (sums.last && now - sums.last > 25000) ++sums.gaps;
    if (sums.last && now - sums.last < 8000) ++sums.bursts;
    sums.last = now;
    return board.file >= 0 ? board_take(unit) : soft.context ? soft_take(unit) : DR_OK;
}

void video_close(void) {
    if (board.running) {
        board.stopping = true;
        pthread_join(board.thread, NULL);
        board.running = false;
    }
    pthread_mutex_lock(&lock);
    if (board.file >= 0) {
        for (int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE; type <= V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE; ++type) control(board.file, VIDIOC_STREAMOFF, &type);
        for (int i = 0; i < INPUTS; ++i) if (board.inputs[i].data) munmap(board.inputs[i].data, board.inputs[i].size);
        memset(board.inputs, 0, sizeof(board.inputs));
        board.streaming = false;
    }
    if (picture_count) pictures_free();
    if (board.file >= 0) close(board.file);
    board.file = -1;
    pthread_mutex_unlock(&lock);
    if (soft.context) avcodec_free_context(&soft.context);
    if (soft.packet) av_packet_free(&soft.packet);
    if (soft.frame) av_frame_free(&soft.frame);
}

/* Times from the first packet of a picture. */
void video_report(double seconds) {
    pthread_mutex_lock(&lock);
    int frames = sums.frames + sums.left_out;
    fprintf(stderr, "FOS_PLAY_RATE %.2f decoded_ms=%.1f slowest_ms=%.1f shown_ms=%.1f longest_ms=%.1f screen_ms=%.1f screen_longest=%.1f left_out=%d gaps=%d bursts=%d\n", frames / seconds, frames ? sums.decode / frames : 0, sums.slowest,
            sums.shown ? sums.whole / sums.shown : 0, sums.longest, sums.shown ? sums.screen / sums.shown : 0, sums.screen_longest, sums.left_out, sums.gaps, sums.bursts);
    memset(&sums, 0, sizeof(sums));
    pthread_mutex_unlock(&lock);
}
