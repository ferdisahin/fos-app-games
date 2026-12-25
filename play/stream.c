/* A game that runs on a computer: its pictures, its sound, and the controllers. */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <openssl/rand.h>
#include <opus/opus_multistream.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <Limelight.h>
#include "play.h"

#define RATE 48000
#define SOUND_WAIT 480 /* Frames that should wait here, 10 ms. */
#define PLAYERS 8

static atomic_int state; /* 0 nothing, 1 it begins, 2 it runs, 3 it ends */
static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;

/* Sound, a hair faster or slower so that about as much always waits. */

static struct {
    int file;
    OpusMSDecoder *decoder;
    int frames; /* In one packet */
    int16_t ring[RATE / 4][2], before[2];
    int head, count, sent;
    double place;
} sound = {.file = -1};

static void sound_open(void) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    const char *run = getenv("XDG_RUNTIME_DIR");
    char byte, room[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec part = {&byte, 1};
    struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = room, .msg_controllen = sizeof(room)};
    snprintf(address.sun_path, sizeof(address.sun_path), "%s/" SCREEN_SOUND, run ? run : "/run/web");
    sound.file = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    bool ok = sound.file >= 0 && connect(sound.file, (struct sockaddr *)&address, sizeof(address)) == 0;
    if (ok) setsockopt(sound.file, SOL_SOCKET, SO_SNDBUF, &(int){4096}, sizeof(int));
    ok = ok && poll(&(struct pollfd){.fd = sound.file, .events = POLLIN}, 1, 3000) == 1 && recvmsg(sound.file, &message, MSG_CMSG_CLOEXEC) == 1;
    struct cmsghdr *header = ok ? CMSG_FIRSTHDR(&message) : NULL;
    if (header && header->cmsg_type == SCM_RIGHTS) {
        int memory; /* Counts what was heard. Here the ring says enough. */
        memcpy(&memory, CMSG_DATA(header), sizeof(memory));
        close(memory);
    }
    if (ok) return;
    fprintf(stderr, "FOS_PLAY_SOUND %s\n", strerror(errno));
    if (sound.file >= 0) close(sound.file);
    sound.file = -1;
}

static void sound_send(void) {
    const int size = RATE / 4;
    while (sound.file >= 0 && sound.count) {
        int run = size - sound.head < sound.count ? size - sound.head : sound.count;
        ssize_t sent = send(sound.file, (char *)sound.ring[sound.head] + sound.sent, (size_t)run * 4 - (size_t)sound.sent, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) return;
        int bytes = sound.sent + (int)sent, frames = bytes / 4;
        sound.sent = bytes % 4;
        sound.head = (sound.head + frames) % size;
        sound.count -= frames;
    }
}

static int audio_init(int configuration, const POPUS_MULTISTREAM_CONFIGURATION opus, void *context, int flags) {
    int error;
    (void)configuration, (void)context, (void)flags;
    if (opus->channelCount != 2 || opus->sampleRate != RATE) return -1;
    sound.decoder = opus_multistream_decoder_create(opus->sampleRate, opus->channelCount, opus->streams, opus->coupledStreams, opus->mapping, &error);
    sound.frames = opus->samplesPerFrame;
    sound.head = sound.count = sound.sent = 0;
    sound.place = 0;
    memset(sound.before, 0, sizeof(sound.before));
    if (sound.decoder) sound_open();
    return sound.decoder ? 0 : -1;
}

static void audio_cleanup(void) {
    if (sound.decoder) opus_multistream_decoder_destroy(sound.decoder);
    sound.decoder = NULL;
    if (sound.file >= 0) close(sound.file);
    sound.file = -1;
}

/* Without data a packet was lost, and Opus makes one that fits. */
static void audio_take(char *data, int length) {
    int16_t samples[5760 * 2];
    const int size = RATE / 4;
    int frames = opus_multistream_decode(sound.decoder, (unsigned char *)data, length, samples, data ? 5760 : sound.frames, 0);
    double off = (double)(sound.count - SOUND_WAIT) / SOUND_WAIT, step = 1 + 0.005 * (off > 1 ? 1 : off < -1 ? -1 : off);
    /* After a pause in the network everything arrives at once. Old sound is of no use then. */
    if (sound.count > RATE / 20) {
        int gone = sound.count - SOUND_WAIT;
        sound.head = (sound.head + gone) % size;
        sound.count -= gone;
    }
    for (int i = 0; i < frames; ++i) {
        const int16_t *now = samples + i * 2;
        for (; sound.place < 1; sound.place += step) {
            if (sound.count >= size - 1) continue;
            int16_t *to = sound.ring[(sound.head + sound.count++) % size];
            for (int c = 0; c < 2; ++c) to[c] = (int16_t)(sound.before[c] + (now[c] - sound.before[c]) * sound.place);
        }
        sound.place -= 1;
        memcpy(sound.before, now, 4);
    }
    sound_send();
}

/* Pictures */

static int picture_setup(int format, int width, int height, int rate, void *context, int flags) {
    (void)rate, (void)context, (void)flags;
    if (!(format & VIDEO_FORMAT_MASK_H264) || !video_open(width, height)) return -1;
    tell("running %d %d", width, height);
    return 0;
}

static int picture_take(PDECODE_UNIT unit) {
    static int64_t at;
    static unsigned host, count;
    int result = video_take(unit);
    host += unit->frameHostProcessingLatency;
    ++count;
    if (test_reports() && now_us() - at > 5000000) {
        uint32_t round = 0, spread = 0;
        RTP_VIDEO_STATS net = {0};
        LiGetEstimatedRttInfo(&round, &spread);
        LiGetRTPVideoStats(&net);
        if (at) {
            video_report((double)(now_us() - at) / 1e6);
            fprintf(stderr, "FOS_PLAY_NET round_ms=%u spread_ms=%u host_ms=%.1f packets=%u repaired=%u lost=%u sound=%d\n", round, spread, host / 10.0 / count, net.packetCountVideo, net.packetCountFecRecovered, net.packetCountFecFailed, sound.count);
        }
        at = now_us();
        host = count = 0;
    }
    return result;
}

/* The connection */

static int failed_stage, failed_code;

static void stage_starting(int stage) {
    tell("stage %d", stage);
}

static void stage_failed(int stage, int code) {
    failed_stage = stage;
    failed_code = code;
    fprintf(stderr, "FOS_PLAY_STAGE %s failed %d\n", LiGetStageName(stage), code);
}

static void *stop_thread(void *why) {
    pthread_mutex_lock(&one);
    if (state == 2) {
        state = 3;
        LiStopConnection();
        video_close();
        state = 0;
        hosts_hold(false);
        tell("ended %s", (char *)why);
    }
    pthread_mutex_unlock(&one);
    return NULL;
}

/* It may not be stopped from the thread that says this. */
static void terminated(int code) {
    pthread_t thread;
    fprintf(stderr, "FOS_PLAY_ENDED %d\n", code);
    const char *why = code == ML_ERROR_GRACEFUL_TERMINATION ? "done" : code == ML_ERROR_NO_VIDEO_TRAFFIC ? "ports" : code == ML_ERROR_NO_VIDEO_FRAME ? "slow" : code == ML_ERROR_PROTECTED_CONTENT ? "protected" : "lost";
    if (pthread_create(&thread, NULL, stop_thread, (void *)why) == 0) pthread_detach(thread);
}

static void quality(int status) {
    tell("poor %d", status == CONN_STATUS_POOR);
}

static void library_log(const char *form, ...) {
    va_list list;
    if (!test_reports()) return;
    va_start(list, form);
    vfprintf(stderr, form, list);
    va_end(list);
}

/* Controllers */

static pthread_mutex_t hands = PTHREAD_MUTEX_INITIALIZER;
static struct { uint32_t buttons; int trigger[2], stick[4]; } pads[PLAYERS];
static uint32_t remote, clicked;
static unsigned players = 1;
static enum { HANDS_PAD, HANDS_MOUSE, HANDS_KEYS } way; /* What the computer sees: a controller, a mouse, or keyboard and mouse. */
static bool resting;
static double rest[3];

static int pad_flags(uint32_t buttons) {
    /* By place, in the order that FOS sends them. */
    static const int flags[16] = {A_FLAG, X_FLAG, BACK_FLAG, PLAY_FLAG, UP_FLAG, DOWN_FLAG, LEFT_FLAG, RIGHT_FLAG, B_FLAG, Y_FLAG, LB_FLAG, RB_FLAG, 0, 0, LS_CLK_FLAG, RS_CLK_FLAG};
    int all = 0;
    for (int i = 0; i < 16; ++i) if (buttons >> i & 1) all |= flags[i];
    return all;
}

/* With the lock of the hands. */
static void pad_send(int player) {
    if (state != 2) return;
    bool quiet = resting || way != HANDS_PAD;
    uint32_t buttons = quiet ? 0 : pads[player].buttons | (player ? 0 : remote);
    int trigger[2] = {0}, stick[4] = {0};
    for (int i = 0; i < 2 && !quiet; ++i) trigger[i] = pads[player].trigger[i] ? pads[player].trigger[i] : buttons >> (12 + i) & 1 ? 255 : 0;
    /* Up is more here, and less for Linux. */
    for (int i = 0; i < 4 && !quiet; ++i) stick[i] = i % 2 ? -pads[player].stick[i] : pads[player].stick[i];
    LiSendMultiControllerEvent((uint8_t)player, (uint16_t)players, pad_flags(buttons), (unsigned char)trigger[0], (unsigned char)trigger[1], (short)stick[0], (short)stick[1], (short)stick[2], (short)stick[3]);
}

static void pads_arrive(unsigned before) {
    const uint32_t all = A_FLAG | B_FLAG | X_FLAG | Y_FLAG | UP_FLAG | DOWN_FLAG | LEFT_FLAG | RIGHT_FLAG | LB_FLAG | RB_FLAG | PLAY_FLAG | BACK_FLAG | LS_CLK_FLAG | RS_CLK_FLAG;
    for (int i = 0; i < PLAYERS && state == 2; ++i) {
        if (players >> i & 1 && !(before >> i & 1)) LiSendControllerArrivalEvent((uint8_t)i, (uint16_t)players, LI_CTYPE_XBOX, all, LI_CCAP_ANALOG_TRIGGERS);
        if ((players ^ before) >> i & 1) pad_send(i);
    }
}

/* The usual keys of games, for computers that know no controllers such as a Mac, in the order of the buttons. */
static const short key_codes[20] = {0x20, 'E', 0x09, 0x1b, 0x26, 0x28, 0x25, 0x27, 0xa0, 'R', 'Q', 'F', 0, 0, 0xa2, 'C', 'W', 'S', 'A', 'D'};

static void keys_send(uint32_t keys) {
    static uint32_t held;
    char with = keys >> 8 & 1 ? MODIFIER_SHIFT : 0;
    if (keys >> 14 & 1) with |= MODIFIER_CTRL;
    for (int i = 0; i < 20; ++i) if (key_codes[i] && (keys ^ held) >> i & 1)
        LiSendKeyboardEvent((short)(0x8000 | key_codes[i]), keys >> i & 1 ? KEY_ACTION_DOWN : KEY_ACTION_UP, with);
    held = keys;
}

/*
 * As a mouse the left stick or the arrows move the pointer, the lower button clicks and the right stick scrolls.
 * With keys the left stick walks, the right one looks around, and the triggers are the buttons of the mouse.
 */
static void *hands_thread(void *context) {
    (void)context;
    for (double held = 0; state == 2;) {
        usleep(8000);
        pthread_mutex_lock(&hands);
        bool mouse = way == HANDS_MOUSE && !resting, keyboard = way == HANDS_KEYS && !resting;
        uint32_t buttons = mouse || keyboard ? pads[0].buttons | remote : 0, clicks = 0, keys = 0;
        const int *stick = pads[0].stick;
        double by[3] = {0};
        if (mouse) {
            int cross_x = (int)(buttons >> 7 & 1) - (int)(buttons >> 6 & 1), cross_y = (int)(buttons >> 5 & 1) - (int)(buttons >> 4 & 1);
            held = cross_x || cross_y ? held + 0.008 : 0;
            double speed = 0.2 + (held > 0.8 ? 0.8 : held); /* A short press is a small step. */
            for (int i = 0; i < 2; ++i) by[i] = pow(stick[i] / 32767.0, 3) * 14 + (i ? cross_y : cross_x) * speed * 14;
            by[2] = stick[3] / 32767.0 * -12;
            clicks = (buttons & 1) | (buttons >> 8 & 1) << 1;
        } else if (keyboard) {
            for (int i = 0; i < 2; ++i) by[i] = pow(stick[2 + i] / 32767.0, 3) * 20;
            for (int i = 0; i < 2; ++i) if (pads[0].trigger[i] > 90 || buttons >> (12 + i) & 1) clicks |= i ? 1u : 2u;
            keys = buttons & ~0x3000u;
            if (stick[1] < -14000) keys |= 1u << 16;
            if (stick[1] > 14000) keys |= 1u << 17;
            if (stick[0] < -14000) keys |= 1u << 18;
            if (stick[0] > 14000) keys |= 1u << 19;
        }
        int whole[3];
        for (int i = 0; i < 3; ++i) {
            rest[i] += by[i];
            whole[i] = (int)rest[i];
            rest[i] -= whole[i];
        }
        if (state == 2) {
            if (whole[0] || whole[1]) LiSendMouseMoveEvent((short)whole[0], (short)whole[1]);
            if (whole[2]) LiSendHighResScrollEvent((short)whole[2]);
            for (int i = 0; i < 2; ++i) if ((clicks ^ clicked) >> i & 1) LiSendMouseButtonEvent(clicks >> i & 1 ? BUTTON_ACTION_PRESS : BUTTON_ACTION_RELEASE, i ? BUTTON_RIGHT : BUTTON_LEFT);
            clicked = clicks;
            keys_send(keys);
        } else keys_send(0);
        pthread_mutex_unlock(&hands);
    }
    return NULL;
}

typedef struct { char key[17]; int id; } Wish;

static const char *stream_begin(const Wish *wish) {
    static STREAM_CONFIGURATION config;
    static SERVER_INFORMATION server;
    static Host host;
    static char session[300];
    char path[1200], code[33], answer[200], value[24];
    if (!host_fresh(wish->key, &host)) return "off";
    if (!host.paired) return "unknown";
    if (host.current && host.current != wish->id) {
        tell("busy %s %d", host.key, host.current);
        return "busy";
    }
    bool board = video_hardware();
    LiInitializeStreamConfiguration(&config);
    config.width = board ? 1920 : 1280;
    config.height = board ? 1080 : 720;
    config.fps = 60;
    config.bitrate = board ? 20000 : 10000;
    config.packetSize = 1392;
    config.streamingRemotely = STREAM_CFG_AUTO;
    config.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
    config.supportedVideoFormats = VIDEO_FORMAT_H264;
    config.clientRefreshRateX100 = 6000;
    config.colorSpace = COLORSPACE_REC_709;
    config.colorRange = COLOR_RANGE_LIMITED;
    config.encryptionFlags = ENCFLG_ALL;
    uint32_t number;
    if (RAND_bytes((unsigned char *)config.remoteInputAesKey, 16) != 1 || RAND_bytes((unsigned char *)&number, 4) != 1) return "key";
    memset(config.remoteInputAesIv, 0, 16);
    for (int i = 0; i < 4; ++i) config.remoteInputAesIv[i] = (char)(number >> (24 - 8 * i));
    for (int i = 0; i < 16; ++i) snprintf(code + i * 2, 3, "%02x", (unsigned char)config.remoteInputAesKey[i]);
    snprintf(path, sizeof(path), "/%s?uniqueid=%s&appid=%d&mode=%dx%dx%d&additionalStates=1&sops=1&rikey=%s&rikeyid=%d&localAudioPlayMode=0&surroundAudioInfo=%d&remoteControllersBitmap=%u&gcmap=%u%s",
             host.current ? "resume" : "launch", host_id, wish->id, config.width, config.height, config.fps, code, (int)number, SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION(config.audioConfiguration), players, players, LiGetLaunchUrlQueryParameters());
    tell("stage 0");
    Reply reply = host_ask(&host, path, 90000); /* Some games take long to begin. */
    int result = reply.status ? xml_status(reply.data, answer, sizeof(answer)) : 0;
    bool ok = reply.status == 200 && result == 200 && ((xml_text(reply.data, "gamesession", value, sizeof(value)) && strcmp(value, "0") != 0) || (xml_text(reply.data, "resume", value, sizeof(value)) && strcmp(value, "0") != 0));
    if (!ok) fprintf(stderr, "FOS_PLAY_LAUNCH http=%d status=%d %s\n", reply.status, result, reply.status ? answer : "");
    LiInitializeServerInformation(&server);
    server.address = host.address;
    server.serverInfoAppVersion = host.version;
    server.serverInfoGfeVersion = host.gfe[0] ? host.gfe : NULL;
    server.serverCodecModeSupport = host.codecs;
    if (ok && xml_text(reply.data, "sessionUrl0", session, sizeof(session)) && session[0]) server.rtspSessionUrl = session;
    free(reply.data);
    if (!ok) return "launch";
    if (state != 1) return "over";
    CONNECTION_LISTENER_CALLBACKS listener;
    DECODER_RENDERER_CALLBACKS video;
    AUDIO_RENDERER_CALLBACKS audio;
    LiInitializeConnectionCallbacks(&listener);
    LiInitializeVideoCallbacks(&video);
    LiInitializeAudioCallbacks(&audio);
    listener.stageStarting = stage_starting;
    listener.stageFailed = stage_failed;
    listener.connectionTerminated = terminated;
    listener.connectionStatusUpdate = quality;
    video.setup = picture_setup;
    video.submitDecodeUnit = picture_take;
    if (!board) video.capabilities = CAPABILITY_SLICES_PER_FRAME(4);
    audio.init = audio_init;
    audio.cleanup = audio_cleanup;
    audio.decodeAndPlaySample = audio_take;
    audio.capabilities = CAPABILITY_DIRECT_SUBMIT | CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION;
    LiSetLoggingCallback(library_log);
    failed_stage = 0;
    result = LiStartConnection(&server, &config, &listener, &video, &audio, NULL, 0, NULL, 0);
    if (result == 0) return NULL;
    video_close();
    return state != 1 ? "over" : failed_stage == STAGE_VIDEO_STREAM_INIT || failed_stage == STAGE_VIDEO_STREAM_START ? "decoder" : "connect";
}

static void *begin_thread(void *value) {
    Wish *wish = value;
    pthread_t thread;
    pthread_mutex_lock(&one);
    hosts_hold(true);
    const char *why = stream_begin(wish);
    int expected = 1;
    if (!why && !atomic_compare_exchange_strong(&state, &expected, 2)) {
        LiStopConnection();
        video_close();
        why = "over";
    }
    if (why) {
        state = 0;
        hosts_hold(false);
        tell("ended %s", why);
    } else {
        pthread_mutex_lock(&hands);
        clicked = 0;
        pads_arrive(0);
        pthread_mutex_unlock(&hands);
        if (pthread_create(&thread, NULL, hands_thread, NULL) == 0) pthread_detach(thread);
        tell("playing");
    }
    pthread_mutex_unlock(&one);
    free(wish);
    return NULL;
}

void stream_end(void) {
    int before = 1;
    /* While it still begins, the thread that begins it clears up. */
    if (atomic_compare_exchange_strong(&state, &before, 3)) LiInterruptConnection();
    else stop_thread("over");
}

void stream_word(const char *word, const char *value) {
    if (strcmp(word, "play") == 0) {
        Wish *wish = calloc(1, sizeof(*wish));
        int none = 0;
        pthread_t thread;
        if (!wish || sscanf(value, "%16s %d", wish->key, &wish->id) != 2 || !atomic_compare_exchange_strong(&state, &none, 1)) {
            free(wish);
            return;
        }
        if (pthread_create(&thread, NULL, begin_thread, wish) == 0) pthread_detach(thread);
        else state = 0;
        return;
    }
    if (strcmp(word, "end") == 0) {
        stream_end();
        return;
    }
    if (strcmp(word, "text") == 0) {
        if (state == 2 && value[0]) LiSendUtf8TextEvent(value, (unsigned)strlen(value));
        return;
    }
    pthread_mutex_lock(&hands);
    if (strcmp(word, "pad") == 0) {
        int player, trigger[2], stick[4];
        unsigned buttons;
        if (sscanf(value, "%d %x %d %d %d %d %d %d", &player, &buttons, trigger, trigger + 1, stick, stick + 1, stick + 2, stick + 3) == 8 && player >= 0 && player < PLAYERS) {
            pads[player].buttons = buttons & 0xffff;
            for (int i = 0; i < 2; ++i) pads[player].trigger[i] = trigger[i] < 0 ? 0 : trigger[i] > 255 ? 255 : trigger[i];
            for (int i = 0; i < 4; ++i) pads[player].stick[i] = stick[i] < -32767 ? -32767 : stick[i] > 32767 ? 32767 : stick[i];
            pad_send(player);
        }
    } else if (strcmp(word, "remote") == 0) {
        remote = (uint32_t)strtoul(value, NULL, 16) & 0xffff;
        pad_send(0);
    } else if (strcmp(word, "players") == 0) {
        unsigned before = players;
        players = ((unsigned)strtoul(value, NULL, 16) & 0xff) | 1; /* The remote control is always there. */
        for (int i = 0; i < PLAYERS; ++i) if (!(players >> i & 1)) memset(&pads[i], 0, sizeof(pads[i]));
        pads_arrive(before);
    } else if (strcmp(word, "pause") == 0 || strcmp(word, "hands") == 0) {
        if (word[0] == 'p') resting = value[0] == '1';
        else way = value[0] == '1' ? HANDS_MOUSE : value[0] == '2' ? HANDS_KEYS : HANDS_PAD;
        for (int i = 0; i < PLAYERS; ++i) if (players >> i & 1) pad_send(i);
    }
    pthread_mutex_unlock(&hands);
}
