/*
 * The game center: runs one game in one of the engines (libretro cores) and hands its pictures and its sound to FOS TV.
 * It runs without rights, see app_screen.h of FOS TV. The files of the game come from FOS as open descriptors.
 *
 * Words from FOS: file NAME (with a descriptor), play ENGINE KEY RESUME, pad PLAYER BUTTONS LX LY RX RY, pause 0|1,
 * save, load, reset, end. Words to FOS: running WIDTH HEIGHT ASPECT, failed WHY, saved 0|1, loaded 0|1, rate FPS SLOWEST.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include "fos_screen.h"
#include "libretro.h"

#define SLOTS 4
#define PLAYERS 8
#define RATE 48000
#define SOUND_WAIT 2400 /* Frames that wait to be heard, beside those in the sound output: 50 ms. */
#define SHOT_W 320
#define SHOT_H 240
#define ZIP_LIMIT (64u << 20)
#define COPY_LIMIT (128u << 20)

/* Engine */

static struct {
    void *library;
    void (*init)(void), (*deinit)(void), (*run)(void), (*reset)(void), (*unload)(void);
    void (*info)(struct retro_system_info *), (*av)(struct retro_system_av_info *), (*port)(unsigned, unsigned);
    void (*set_environment)(retro_environment_t), (*set_video)(retro_video_refresh_t), (*set_audio)(retro_audio_sample_t);
    void (*set_batch)(retro_audio_sample_batch_t), (*set_poll)(retro_input_poll_t), (*set_state)(retro_input_state_t);
    bool (*load)(const struct retro_game_info *), (*serialize)(void *, size_t), (*unserialize)(const void *, size_t);
    size_t (*serialize_size)(void), (*memory_size)(unsigned);
    void *(*memory)(unsigned);
} core;

typedef struct { char *key, *value; } Option;
static Option options[400];
static int option_count;

static const struct { const char *key, *value; } wanted[] = {
    {"mgba_skip_bios", "ON"},
    {"pcsx_rearmed_show_bios_bootlogo", "disabled"},
};

static enum retro_pixel_format pixels = RETRO_PIXEL_FORMAT_0RGB1555;
static struct retro_system_av_info av;
static char key[80];
static bool loaded, paused, careful;
static struct { uint32_t buttons; int16_t axis[4]; } pads[PLAYERS];

static void tell(const char *format, ...) {
    ScreenPacket packet = {.kind = SCREEN_TELL};
    va_list list;
    va_start(list, format);
    int length = vsnprintf(packet.text, sizeof(packet.text), format, list);
    va_end(list);
    if (length > 0) send(SCREEN_SOCKET, &packet, SCREEN_HEAD + (size_t)length, MSG_NOSIGNAL);
}

static void option_set(const char *name, const char *value) {
    if (!name || !value) return;
    for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); ++i) if (strcmp(wanted[i].key, name) == 0) value = wanted[i].value;
    for (int i = 0; i < option_count; ++i) if (strcmp(options[i].key, name) == 0) {
        free(options[i].value);
        options[i].value = strdup(value);
        return;
    }
    if (option_count < (int)(sizeof(options) / sizeof(options[0]))) options[option_count++] = (Option){strdup(name), strdup(value)};
}

static void core_log(enum retro_log_level level, const char *format, ...) {
    if (level < RETRO_LOG_WARN && !getenv("FOS_TEST_GAMES")) return;
    va_list list;
    va_start(list, format);
    vfprintf(stderr, format, list);
    va_end(list);
}

static void geometry_tell(void) {
    float aspect = av.geometry.aspect_ratio > 0.1f ? av.geometry.aspect_ratio : (float)av.geometry.base_width / (float)(av.geometry.base_height ? av.geometry.base_height : 1);
    tell("running %u %u %d", av.geometry.base_width, av.geometry.base_height, (int)(aspect * 1000));
}

static bool environment(unsigned command, void *data) {
    switch (command & ~(unsigned)RETRO_ENVIRONMENT_EXPERIMENTAL) {
        case RETRO_ENVIRONMENT_GET_CAN_DUPE: *(bool *)data = true; return true;
        case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY: *(const char **)data = "/data/system"; return true;
        case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY: *(const char **)data = "/data/saves"; return true;
        case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: pixels = *(const enum retro_pixel_format *)data; return true;
        case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME: return true;
        case RETRO_ENVIRONMENT_GET_LOG_INTERFACE: ((struct retro_log_callback *)data)->log = core_log; return true;
        case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS & ~(unsigned)RETRO_ENVIRONMENT_EXPERIMENTAL: return true;
        case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE: *(bool *)data = false; return true;
        case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION: *(unsigned *)data = 2; return true;
        case RETRO_ENVIRONMENT_GET_VARIABLE: {
            struct retro_variable *variable = data;
            variable->value = NULL;
            for (int i = 0; i < option_count; ++i) if (strcmp(options[i].key, variable->key) == 0) variable->value = options[i].value;
            return variable->value != NULL;
        }
        case RETRO_ENVIRONMENT_SET_VARIABLES:
            /* "Name; first|second": the first one is the usual one. */
            for (const struct retro_variable *variable = data; variable && variable->key; ++variable) {
                const char *start = variable->value ? strchr(variable->value, ';') : NULL;
                char value[128];
                if (!start) continue;
                start += 1 + strspn(start + 1, " ");
                snprintf(value, sizeof(value), "%.*s", (int)strcspn(start, "|"), start);
                option_set(variable->key, value);
            }
            return true;
        case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL:
        case RETRO_ENVIRONMENT_SET_CORE_OPTIONS: {
            const struct retro_core_option_definition *option = command == RETRO_ENVIRONMENT_SET_CORE_OPTIONS ? data : ((struct retro_core_options_intl *)data)->us;
            for (; option && option->key; ++option) option_set(option->key, option->default_value ? option->default_value : option->values[0].value);
            return true;
        }
        case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL:
        case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2: {
            const struct retro_core_options_v2 *all = command == RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2 ? data : ((struct retro_core_options_v2_intl *)data)->us;
            for (const struct retro_core_option_v2_definition *option = all ? all->definitions : NULL; option && option->key; ++option)
                option_set(option->key, option->default_value ? option->default_value : option->values[0].value);
            return true;
        }
        case RETRO_ENVIRONMENT_SET_GEOMETRY:
            av.geometry.base_width = ((struct retro_game_geometry *)data)->base_width;
            av.geometry.base_height = ((struct retro_game_geometry *)data)->base_height;
            av.geometry.aspect_ratio = ((struct retro_game_geometry *)data)->aspect_ratio;
            if (loaded) geometry_tell();
            return true;
        case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
            av = *(struct retro_system_av_info *)data;
            if (loaded) geometry_tell();
            return true;
        default: return false;
    }
}

/* Pictures */

static struct { int file; uint32_t *memory; size_t size; int width, height; } slots[SLOTS];
static int shown = -1, waiting = -1;
static uint32_t *last; /* The newest picture as the engine made it, for the picture of the game in the list. */
static size_t last_size;
static int last_width, last_height;

static void slot_make(int index, int width, int height) {
    size_t size = (size_t)width * (size_t)height * 4;
    if (slots[index].memory) munmap(slots[index].memory, slots[index].size);
    slots[index].memory = NULL;
    slots[index].width = slots[index].height = 0;
    int file = memfd_create("fos-picture", MFD_CLOEXEC);
    void *memory = file >= 0 && ftruncate(file, (off_t)size) == 0 ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0) : MAP_FAILED;
    if (memory != MAP_FAILED) {
        static const char bgrx[4] = {'X', 'R', '2', '4'};
        ScreenPacket packet = {.kind = SCREEN_BUFFER, .a = index, .b = width, .c = height};
        ScreenPlanes planes = {.strides = {(uint32_t)width * 4}};
        char control[CMSG_SPACE(sizeof(int))] = {0};
        memcpy(&packet.d, bgrx, 4);
        memcpy(packet.text, &planes, sizeof(planes));
        struct iovec part = {&packet, SCREEN_HEAD + sizeof(planes)};
        struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(header), &file, sizeof(file));
        slots[index].memory = memory;
        slots[index].size = size;
        if (sendmsg(SCREEN_SOCKET, &message, MSG_NOSIGNAL) > 0) {
            slots[index].width = width;
            slots[index].height = height;
        }
    }
    if (file >= 0) close(file);
}

static void video(const void *data, unsigned width, unsigned height, size_t pitch) {
    if (!data || !width || !height || width > 1024 || height > 1024) return;
    if (last_size < (size_t)width * height * 4) {
        free(last);
        last = malloc(last_size = (size_t)width * height * 4);
        if (!last) last_size = 0;
    }
    if (!last) return;
    last_width = (int)width;
    last_height = (int)height;
    for (unsigned y = 0; y < height; ++y) {
        const unsigned char *line = (const unsigned char *)data + y * pitch;
        uint32_t *to = last + y * width;
        if (pixels == RETRO_PIXEL_FORMAT_XRGB8888) memcpy(to, line, width * 4);
        else for (unsigned x = 0; x < width; ++x) {
            uint32_t p = ((const uint16_t *)line)[x], r, g, b;
            if (pixels == RETRO_PIXEL_FORMAT_RGB565) r = p >> 11, g = p >> 5 & 63, g = g << 2 | g >> 4;
            else r = p >> 10 & 31, g = p >> 5 & 31, g = g << 3 | g >> 2;
            b = p & 31;
            to[x] = (r << 3 | r >> 2) << 16 | g << 8 | (b << 3 | b >> 2);
        }
    }
    /* Larger by a whole number, so that FOS can fill the screen without blurring the edges much. */
    int grow = width <= 340 && height <= 260 ? 3 : width <= 512 && height <= 300 ? 2 : 1, index = -1;
    for (int i = 0; i < SLOTS && index < 0; ++i) if (i != shown && i != waiting) index = i;
    int w = (int)width * grow, h = (int)height * grow;
    if (slots[index].width != w || slots[index].height != h) slot_make(index, w, h);
    if (!slots[index].width) return;
    for (unsigned y = 0; y < height; ++y) {
        uint32_t *to = slots[index].memory + (size_t)y * (size_t)grow * (size_t)w, *at = to;
        const uint32_t *from = last + y * width;
        if (grow == 3) for (unsigned x = 0; x < width; ++x, at += 3) at[0] = at[1] = at[2] = from[x];
        else if (grow == 2) for (unsigned x = 0; x < width; ++x, at += 2) at[0] = at[1] = from[x];
        else memcpy(to, from, width * 4);
        for (int i = 1; i < grow; ++i) memcpy(to + i * w, to, (size_t)w * 4);
    }
    ScreenPacket packet = {.kind = SCREEN_FRAME, .a = index};
    if (send(SCREEN_SOCKET, &packet, SCREEN_HEAD, MSG_NOSIGNAL | MSG_DONTWAIT) > 0) waiting = index;
}

/* Sound: at the pace of the game, a hair faster or slower so that about as much always waits. */

static struct {
    int file;
    _Atomic uint32_t *heard;
    uint32_t written;
    int16_t ring[RATE][2], before[2];
    int head, count, sent; /* `sent`: bytes of the first frame that went already. */
    double place, step;
} sound = {.file = -1};

static void sound_open(void) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    const char *run = getenv("XDG_RUNTIME_DIR");
    char byte, control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec part = {&byte, 1};
    struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    snprintf(address.sun_path, sizeof(address.sun_path), "%s/" SCREEN_SOUND, run ? run : "/run/web");
    sound.file = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sound.file < 0 || connect(sound.file, (struct sockaddr *)&address, sizeof(address)) != 0) goto failed;
    setsockopt(sound.file, SOL_SOCKET, SO_SNDBUF, &(int){4096}, sizeof(int));
    struct pollfd wait = {.fd = sound.file, .events = POLLIN};
    if (poll(&wait, 1, 3000) != 1 || recvmsg(sound.file, &message, MSG_CMSG_CLOEXEC) != 1) goto failed;
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    if (!header || header->cmsg_type != SCM_RIGHTS) goto failed;
    int memory;
    memcpy(&memory, CMSG_DATA(header), sizeof(memory));
    void *shared = mmap(NULL, 4096, PROT_READ, MAP_SHARED, memory, 0);
    close(memory);
    if (shared == MAP_FAILED) goto failed;
    sound.heard = shared;
    return;
failed:
    fprintf(stderr, "FOS_GAMES_SOUND %s\n", strerror(errno));
    if (sound.file >= 0) close(sound.file);
    sound.file = -1;
}

static void sound_send(void) {
    while (sound.file >= 0 && sound.count) {
        int run = RATE - sound.head < sound.count ? RATE - sound.head : sound.count;
        ssize_t sent = send(sound.file, (char *)sound.ring[sound.head] + sound.sent, (size_t)run * 4 - (size_t)sound.sent, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) {
            if (sent < 0 && errno != EAGAIN) {
                close(sound.file);
                sound.file = -1;
            }
            return;
        }
        int bytes = sound.sent + (int)sent, frames = bytes / 4;
        sound.sent = bytes % 4;
        sound.head = (sound.head + frames) % RATE;
        sound.count -= frames;
    }
}

static size_t audio_batch(const int16_t *data, size_t frames) {
    for (size_t i = 0; i < frames; ++i) {
        const int16_t *now = data + i * 2;
        for (; sound.place < 1; sound.place += sound.step) {
            if (sound.count >= RATE / 4) continue;
            int16_t *to = sound.ring[(sound.head + sound.count++) % RATE];
            for (int c = 0; c < 2; ++c) to[c] = (int16_t)(sound.before[c] + (now[c] - sound.before[c]) * sound.place);
        }
        sound.place -= 1;
        memcpy(sound.before, now, 4);
    }
    return frames;
}

static void audio_one(int16_t left, int16_t right) {
    audio_batch((int16_t[]){left, right}, 1);
}

/* `pace`: how much faster than the engine wants the game runs, close to 1. */
static void sound_pace(double pace) {
    double off = (double)(sound.count - SOUND_WAIT) / SOUND_WAIT;
    if (off > 1) off = 1;
    if (off < -1) off = -1;
    sound.step = av.timing.sample_rate * pace / RATE * (1 + 0.005 * off);
}

/* Controllers */

static void input_poll(void) {}

static int16_t input_state(unsigned port, unsigned device, unsigned index, unsigned id) {
    if (port >= PLAYERS || paused) return 0;
    if ((device & RETRO_DEVICE_MASK) == RETRO_DEVICE_JOYPAD) return (int16_t)(id == RETRO_DEVICE_ID_JOYPAD_MASK ? pads[port].buttons : id < 16 ? pads[port].buttons >> id & 1 : 0);
    if ((device & RETRO_DEVICE_MASK) == RETRO_DEVICE_ANALOG && index < 2 && id < 2) return pads[port].axis[index * 2 + id];
    return 0;
}

/* Files */

static bool file_write(const char *path, const void *data, size_t size) {
    char fresh[200];
    snprintf(fresh, sizeof(fresh), "%s.new", path);
    int file = open(fresh, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    bool ok = file >= 0;
    for (size_t done = 0; ok && done < size;) {
        ssize_t count = write(file, (const char *)data + done, size - done);
        if (count <= 0) ok = false;
        else done += (size_t)count;
    }
    if (file >= 0) {
        ok = fsync(file) == 0 && ok;
        close(file);
    }
    if (ok && rename(fresh, path) == 0) return true;
    unlink(fresh);
    return false;
}

static void *file_read(const char *path, size_t limit, size_t *size) {
    int file = open(path, O_RDONLY | O_CLOEXEC);
    struct stat status;
    char *data = NULL;
    size_t done = 0;
    if (file >= 0 && fstat(file, &status) == 0 && S_ISREG(status.st_mode) && status.st_size > 0 && (size_t)status.st_size <= limit && (data = malloc((size_t)status.st_size)))
        while (done < (size_t)status.st_size) {
            ssize_t count = read(file, data + done, (size_t)status.st_size - done);
            if (count <= 0) break;
            done += (size_t)count;
        }
    if (data && done != (size_t)status.st_size) {
        free(data);
        data = NULL;
    }
    if (file >= 0) close(file);
    *size = done;
    return data;
}

static void place(char *path, size_t size, const char *kind) {
    snprintf(path, size, "/data/saves/%s.%s", key, kind);
}

/* What the game itself has saved, like the battery in a cartridge. */
static void memory_keep(bool force) {
    static uint32_t before;
    static bool known;
    char path[160];
    size_t size = loaded ? core.memory_size(RETRO_MEMORY_SAVE_RAM) : 0;
    const void *data = size ? core.memory(RETRO_MEMORY_SAVE_RAM) : NULL;
    if (!data) return;
    uint32_t now = (uint32_t)crc32(0, data, (uInt)size);
    if (known && now != before) {
        place(path, sizeof(path), "srm");
        if (!file_write(path, data, size) && !force) return;
    }
    before = now;
    known = true;
}

static void memory_load(void) {
    char path[160];
    size_t size = 0, room = core.memory_size(RETRO_MEMORY_SAVE_RAM);
    void *to = room ? core.memory(RETRO_MEMORY_SAVE_RAM) : NULL;
    place(path, sizeof(path), "srm");
    void *data = to ? file_read(path, 16u << 20, &size) : NULL;
    if (data) memcpy(to, data, size < room ? size : room);
    free(data);
}

static bool state_write(const char *kind) {
    char path[160];
    size_t size = core.serialize_size();
    void *data = size && size < (64u << 20) ? calloc(1, size) : NULL;
    place(path, sizeof(path), kind);
    bool ok = data && core.serialize(data, size) && file_write(path, data, size);
    free(data);
    return ok;
}

/*
 * Mr.Boom ends the whole program when it finds something odd while it saves. So a copy of the process saves, and
 * when that ends the game goes on. Engines with threads of their own cannot be copied like that.
 */
static bool state_save(const char *kind) {
    if (!careful) return state_write(kind);
    pid_t child = fork();
    if (child < 0) return false;
    if (!child) _exit(state_write(kind) ? 0 : 1);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool state_load(const char *kind) {
    char path[160];
    size_t size = 0;
    place(path, sizeof(path), kind);
    void *data = file_read(path, 64u << 20, &size);
    bool ok = data && core.unserialize(data, size);
    free(data);
    return ok;
}

static void shot_save(void) {
    static uint32_t small[SHOT_W * SHOT_H];
    char path[160];
    if (!last_width) return;
    for (int y = 0; y < SHOT_H; ++y) for (int x = 0; x < SHOT_W; ++x) small[y * SHOT_W + x] = last[y * last_height / SHOT_H * last_width + x * last_width / SHOT_W] | 0xff000000u;
    place(path, sizeof(path), "shot");
    file_write(path, small, sizeof(small));
}

/* A name from FOS or from an archive becomes a file in /tmp/game. */
static bool name_plain(const char *name) {
    return name[0] && name[0] != '.' && !strchr(name, '/') && strlen(name) < 240;
}

static bool descriptor_copy(int from, const char *path) {
    static char piece[1 << 16];
    struct stat status;
    if (fstat(from, &status) != 0 || status.st_size > (off_t)COPY_LIMIT) return false;
    int to = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    off_t at = 0;
    for (ssize_t count; to >= 0 && (count = pread(from, piece, sizeof(piece), at)) > 0; at += count) if (write(to, piece, (size_t)count) != count) break;
    if (to >= 0) close(to);
    return to >= 0 && at == status.st_size;
}

static void file_take(const char *name, int file) {
    char path[300], source[40];
    mkdir("/tmp/game", 0700);
    if (!name_plain(name)) {
        close(file);
        return;
    }
    snprintf(path, sizeof(path), "/tmp/game/%s", name);
    snprintf(source, sizeof(source), "/proc/self/fd/%d", file);
    unlink(path);
    int again = open(source, O_RDONLY | O_CLOEXEC);
    if (again >= 0) {
        close(again);
        if (symlink(source, path) == 0) return; /* The descriptor stays open for it. */
    }
    /* Not to be opened by this user, but readable through the descriptor. */
    if (!descriptor_copy(file, path)) unlink(path);
    close(file);
}

static uint32_t little(const unsigned char *at, int bytes) {
    uint32_t value = 0;
    while (bytes--) value = value << 8 | at[bytes];
    return value;
}

/* Take the first game out of an archive. `path` becomes that of the game. */
static bool unzip(char *path, size_t room) {
    static const char *const endings[] = {".nes", ".sfc", ".smc", ".gb", ".gbc", ".gba", ".md", ".gen", ".smd", ".sms", ".gg"};
    size_t size = 0;
    unsigned char *zip = file_read(path, ZIP_LIMIT, &size), *data = NULL;
    size_t end = size >= 22 ? size - 22 : 0, at = 0;
    bool ok = false;
    if (!zip || size < 22) goto done;
    while (end && little(zip + end, 4) != 0x06054b50 && size - end < 65600) --end;
    if (little(zip + end, 4) != 0x06054b50) goto done;
    at = little(zip + end + 16, 4);
    for (int i = little(zip + end + 10, 2); i > 0 && at + 46 <= size && little(zip + at, 4) == 0x02014b50; --i) {
        uint32_t method = little(zip + at + 10, 2), packed = little(zip + at + 20, 4), full = little(zip + at + 24, 4), length = little(zip + at + 28, 2), start = little(zip + at + 42, 4);
        char name[256];
        if (at + 46 + length > size) break;
        snprintf(name, sizeof(name), "%.*s", (int)(length < 255 ? length : 255), (char *)zip + at + 46);
        at += 46 + length + little(zip + at + 30, 2) + little(zip + at + 32, 2);
        const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name, *dot = strrchr(base, '.');
        bool game = false;
        for (size_t e = 0; dot && e < sizeof(endings) / sizeof(endings[0]); ++e) game = game || strcasecmp(dot, endings[e]) == 0;
        if (!game || !name_plain(base) || !full || full > ZIP_LIMIT || (size_t)start + 30 > size) continue;
        size_t from = (size_t)start + 30 + little(zip + start + 26, 2) + little(zip + start + 28, 2);
        if (from > size || packed > size - from || !(data = malloc(full))) break;
        if (method == 0 && packed == full) {
            memcpy(data, zip + from, full);
            ok = true;
        } else if (method == 8) {
            z_stream stream = {.next_in = zip + from, .avail_in = packed, .next_out = data, .avail_out = full};
            if (inflateInit2(&stream, -15) == Z_OK) {
                ok = inflate(&stream, Z_FINISH) == Z_STREAM_END && stream.total_out == full;
                inflateEnd(&stream);
            }
        }
        if (ok) {
            snprintf(path, room, "/tmp/game/%s", base);
            unlink(path);
            ok = file_write(path, data, full);
        }
        break;
    }
done:
    free(data);
    free(zip);
    return ok;
}

/* The game */

static bool core_open(const char *name) {
    char path[120];
    if (strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789_") != strlen(name)) return false;
    snprintf(path, sizeof(path), "/usr/lib/games/%s_libretro.so", name);
    core.library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!core.library) {
        fprintf(stderr, "FOS_GAMES_ENGINE %s\n", dlerror());
        return false;
    }
    const struct { const char *name; void *to; } names[] = {
        {"retro_init", &core.init}, {"retro_deinit", &core.deinit}, {"retro_run", &core.run}, {"retro_reset", &core.reset}, {"retro_unload_game", &core.unload},
        {"retro_get_system_info", &core.info}, {"retro_get_system_av_info", &core.av}, {"retro_set_controller_port_device", &core.port},
        {"retro_set_environment", &core.set_environment}, {"retro_set_video_refresh", &core.set_video}, {"retro_set_audio_sample", &core.set_audio},
        {"retro_set_audio_sample_batch", &core.set_batch}, {"retro_set_input_poll", &core.set_poll}, {"retro_set_input_state", &core.set_state},
        {"retro_load_game", &core.load}, {"retro_serialize", &core.serialize}, {"retro_unserialize", &core.unserialize}, {"retro_serialize_size", &core.serialize_size},
        {"retro_get_memory_size", &core.memory_size}, {"retro_get_memory_data", &core.memory}};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        void *found = dlsym(core.library, names[i].name);
        if (!found) return false;
        memcpy(names[i].to, &found, sizeof(found));
    }
    return true;
}

static const char *game_open(const char *engine, bool resume, const char *file) {
    char path[300] = "";
    struct retro_system_info info = {0};
    struct retro_game_info game = {0};
    size_t size = 0;
    if (loaded) return "twice";
    if (!core_open(engine)) return "engine";
    careful = strcmp(engine, "mrboom") == 0;
    mkdir("/data/saves", 0700);
    mkdir("/data/system", 0700);
    if (file[0]) {
        const char *dot = strrchr(file, '.');
        if (!name_plain(file)) return "file";
        snprintf(path, sizeof(path), "/tmp/game/%s", file);
        if (access(path, R_OK) != 0) return "file";
        if (dot && strcasecmp(dot, ".zip") == 0 && !unzip(path, sizeof(path))) return "zip";
    }
    core.set_environment(environment);
    core.set_video(video);
    core.set_audio(audio_one);
    core.set_batch(audio_batch);
    core.set_poll(input_poll);
    core.set_state(input_state);
    core.init();
    core.info(&info);
    void *data = NULL;
    if (path[0]) {
        game.path = path;
        if (!info.need_fullpath) {
            if (!(data = file_read(path, ZIP_LIMIT, &size))) return "file";
            game.data = data;
            game.size = size;
        }
    }
    if (!core.load(path[0] ? &game : NULL)) return "game";
    /* The data stays, because some engines go on using it. */
    core.av(&av);
    if (av.timing.fps < 20 || av.timing.fps > 130) return "game";
    if (av.timing.sample_rate < 4000) av.timing.sample_rate = RATE; /* 2048 makes no sound. */
    loaded = true;
    for (unsigned i = 0; i < 2; ++i) core.port(i, RETRO_DEVICE_JOYPAD);
    memory_load();
    if (resume) state_load("auto");
    geometry_tell();
    fprintf(stderr, "FOS_GAMES_RUN %s %s %ux%u fps=%.3f rate=%.0f\n", info.library_name, info.library_version, av.geometry.base_width, av.geometry.base_height, av.timing.fps, av.timing.sample_rate);
    return NULL;
}

static void game_end(void) {
    if (loaded) {
        memory_keep(true);
        shot_save();
        tell("kept %d", state_save("auto"));
    }
    _exit(0);
}

static void word(char *text, int file) {
    char *value = strchr(text, ' ');
    if (value) *value++ = '\0';
    else value = text + strlen(text);
#define IS(name) (strcmp(text, name) == 0)
    if (IS("file") && file >= 0) {
        file_take(value, file);
        return;
    }
    if (file >= 0) close(file);
    if (IS("devices")) {
        /* The computers at home are the work of another program. It takes over the box and the socket. */
        if (value && value[0] == '1') setenv("FOS_TEST_SOFT", "1", 1);
        fcntl(SCREEN_SOCKET, F_SETFD, 0);
        execl("/usr/bin/fos-play", "fos-play", (char *)NULL);
        fcntl(SCREEN_SOCKET, F_SETFD, FD_CLOEXEC);
        return;
    }
    if (IS("play")) {
        char engine[40] = "";
        int resume = 0, used = 0;
        if (sscanf(value, "%39s %79s %d %n", engine, key, &resume, &used) < 3 || strspn(key, "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(key)) return;
        const char *why = game_open(engine, resume != 0, value + used);
        if (why) tell("failed %s", why);
    } else if (IS("pad")) {
        unsigned player, buttons;
        int axis[4] = {0};
        if (sscanf(value, "%u %x %d %d %d %d", &player, &buttons, axis, axis + 1, axis + 2, axis + 3) < 2 || player >= PLAYERS) return;
        pads[player].buttons = buttons;
        for (int i = 0; i < 4; ++i) pads[player].axis[i] = (int16_t)(axis[i] < -32767 ? -32767 : axis[i] > 32767 ? 32767 : axis[i]);
    } else if (IS("pause")) {
        paused = value[0] == '1';
        if (paused) memory_keep(false);
    } else if (IS("save") && loaded) tell("saved %d", state_save("state"));
    else if (IS("load") && loaded) tell("loaded %d", state_load("state"));
    else if (IS("reset") && loaded) core.reset();
    else if (IS("end")) game_end();
#undef IS
}

static bool packets(void) {
    static ScreenPacket packet;
    for (;;) {
        char control[CMSG_SPACE(sizeof(int) * 4)];
        struct iovec part = {&packet, sizeof(packet) - 1};
        struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
        ssize_t size = recvmsg(SCREEN_SOCKET, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        int file = -1;
        if (size < 0) return errno == EAGAIN || errno == EINTR;
        if (size < (ssize_t)SCREEN_HEAD) return false;
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        if (header && header->cmsg_type == SCM_RIGHTS) memcpy(&file, CMSG_DATA(header), sizeof(file));
        ((char *)&packet)[size] = '\0';
        if (packet.kind == SCREEN_SHOWN) {
            shown = packet.a;
            if (waiting == shown) waiting = -1;
        } else if (packet.kind == SCREEN_DO) {
            word(packet.text, file);
            file = -1;
        }
        if (file >= 0) close(file);
    }
}

static int64_t now_ns(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (int64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

int main(void) {
    int64_t next = 0, keep = 0, report = 0, slowest = 0, busy = 0;
    int runs = 0, late = 0;
    signal(SIGPIPE, SIG_IGN);
    fcntl(SCREEN_SOCKET, F_SETFD, FD_CLOEXEC);
    ScreenPacket ready = {.kind = SCREEN_READY};
    send(SCREEN_SOCKET, &ready, SCREEN_HEAD, MSG_NOSIGNAL);
    sound_open();
    for (;;) {
        int64_t now = now_ns();
        int wait = !loaded || paused ? 1000 : 0;
        if (loaded && !paused && next > now) {
            struct timespec rest = {0, next - now > 2000000 ? 2000000 : next - now};
            nanosleep(&rest, NULL);
        } else if (wait) poll(&(struct pollfd){.fd = SCREEN_SOCKET, .events = POLLIN}, 1, wait);
        if (!packets()) game_end();
        sound_send();
        now = now_ns();
        if (!loaded || paused || now < next) {
            if (paused) next = 0;
            continue;
        }
        /* A television shows 60 pictures in a second, and a game with 59.7 or 60.1 is made to fit. */
        double fps = av.timing.fps, pace = fps > 59 && fps < 61 ? 60 / fps : 1;
        int64_t period = (int64_t)(1e9 / (fps * pace));
        if (!next || now - next > 5 * period) next = now;
        next += period;
        sound_pace(pace);
        core.run();
        sound_send();
        int64_t took = now_ns() - now;
        busy += took;
        if (took > slowest) slowest = took;
        if (took > period) ++late;
        ++runs;
        if (now - keep > 10000000000) {
            memory_keep(false);
            keep = now;
        }
        if (now - report > 5000000000) {
            if (report && getenv("FOS_TEST_GAMES")) fprintf(stderr, "FOS_GAMES_RATE %.2f busy_ms=%.2f slowest_ms=%.2f late=%d sound=%d\n", runs * 1e9 / (double)(now - report), (double)busy / runs / 1e6, (double)slowest / 1e6, late, sound.count);
            report = now;
            slowest = busy = 0;
            runs = late = 0;
        }
    }
}
