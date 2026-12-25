/* The computers: found by themselves in the network at home, or by their address. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <Limelight.h>
#include "play.h"

#define APPS 400

/* All devices with Moonlight call themselves this. The certificate tells them apart. */
const char *const host_id = "0123456789ABCDEF";

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Host hosts[HOSTS];
static atomic_bool held, hurry;
static atomic_bool pairing;
static volatile int pairing_socket = -1;
static atomic_bool pairing_over;

/* The text of the first element with this name, without the few signs that XML writes in its own way. */
bool xml_text(const char *data, const char *name, char *value, size_t size) {
    char open[48], close[48];
    snprintf(open, sizeof(open), "<%s>", name);
    snprintf(close, sizeof(close), "</%s>", name);
    value[0] = '\0';
    const char *at = strstr(data, open), *end = at ? strstr(at, close) : NULL;
    if (!end) return false;
    size_t used = 0;
    static const struct { const char *name; char letter; } signs[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}, {"&#39;", '\''}};
    for (at += strlen(open); at < end && used + 1 < size;) {
        char letter = *at;
        size_t length = 1;
        for (size_t i = 0; letter == '&' && i < sizeof(signs) / sizeof(signs[0]); ++i) if (strncmp(at, signs[i].name, strlen(signs[i].name)) == 0) {
            letter = signs[i].letter;
            length = strlen(signs[i].name);
        }
        value[used++] = (unsigned char)letter < 32 ? ' ' : letter;
        at += length;
    }
    /* Not half a letter at the end. */
    while (at < end && used && ((unsigned char)*at & 0xc0) == 0x80 && ((unsigned char)value[used - 1] & 0x80)) {
        bool first = ((unsigned char)value[used - 1] & 0xc0) == 0xc0;
        --used;
        if (first) break;
    }
    value[used] = '\0';
    return true;
}

int xml_status(const char *data, char *message, size_t size) {
    const char *at = strstr(data, "status_code=\""), *text = strstr(data, "status_message=\"");
    if (message) snprintf(message, size, "%.*s", text ? (int)strcspn(text + 16, "\"") : 0, text ? text + 16 : "");
    return at ? (int)strtol(at + 13, NULL, 10) : 0;
}

static void host_tell(const Host *host) {
    tell("host %s %d %d %d %s", host->key, host->online, host->paired, host->current, host->name);
}

static void host_path(const char *key, char *path, size_t size) {
    snprintf(path, size, "%s/computers/%s.txt", data_place(), key);
}

/* NAME, ADDRESS, PORT and MAC in lines, then the certificate. */
static void host_save(const Host *host) {
    char path[300], text[CERTIFICATE + 300];
    host_path(host->key, path, sizeof(path));
    int length = snprintf(text, sizeof(text), "%s\n%s\n%d\n%s\n%s", host->name, host->address, host->port, host->mac, host->certificate);
    file_write(path, text, (size_t)length);
}

static void hosts_read(void) {
    char place[300];
    snprintf(place, sizeof(place), "%s/computers", data_place());
    DIR *directory = opendir(place);
    int count = 0;
    for (struct dirent *entry; directory && count < HOSTS && (entry = readdir(directory));) {
        if (strlen(entry->d_name) != 20 || strspn(entry->d_name, "0123456789abcdef") != 16 || strcmp(entry->d_name + 16, ".txt") != 0) continue;
        char path[600], *lines[4], *data, *rest;
        snprintf(path, sizeof(path), "%s/%s", place, entry->d_name);
        rest = data = file_read(path, CERTIFICATE + 300, NULL);
        for (int i = 0; i < 4; ++i) lines[i] = rest ? strsep(&rest, "\n") : NULL;
        if (rest && lines[3]) {
            Host *host = &hosts[count++];
            *host = (Host){.used = true, .saved = true, .paired = true, .port = atoi(lines[2])};
            memcpy(host->key, entry->d_name, 16);
            snprintf(host->name, sizeof(host->name), "%s", lines[0]);
            snprintf(host->address, sizeof(host->address), "%s", lines[1]);
            snprintf(host->mac, sizeof(host->mac), "%s", lines[3]);
            snprintf(host->certificate, sizeof(host->certificate), "%s", rest);
            host_tell(host);
        }
        free(data);
    }
    if (directory) closedir(directory);
}

static Host *host_at(const char *key) {
    for (int i = 0; i < HOSTS; ++i) if (hosts[i].used && strcmp(hosts[i].key, key) == 0) return &hosts[i];
    return NULL;
}

bool host_find(const char *key, Host *host) {
    pthread_mutex_lock(&lock);
    const Host *found = host_at(key);
    if (found) *host = *found;
    pthread_mutex_unlock(&lock);
    return found != NULL;
}

Reply host_ask(const Host *host, const char *path, int timeout_ms) {
    Request request = {.port = host->https, .tls = true, .pinned = host->certificate, .timeout_ms = timeout_ms};
    snprintf(request.address, sizeof(request.address), "%s", host->address);
    return net_ask(&request, path);
}

/* What a computer says about itself. Only over TLS does it say whether it knows this TV. */
static bool host_info(Host *host, bool tls) {
    char path[80], value[80], key[17] = "";
    snprintf(path, sizeof(path), "/serverinfo?uniqueid=%s", host_id);
    Request plain = {.port = host->port, .timeout_ms = 3000};
    snprintf(plain.address, sizeof(plain.address), "%s", host->address);
    Reply reply = tls ? host_ask(host, path, 3000) : net_ask(&plain, path);
    bool ok = reply.status == 200 && xml_status(reply.data, NULL, 0) == 200 && xml_text(reply.data, "uniqueid", value, sizeof(value));
    if (ok) {
        size_t used = 0;
        for (const char *at = value; *at && used < 16; ++at) if (isxdigit((unsigned char)*at)) key[used++] = (char)tolower((unsigned char)*at);
        key[used] = '\0';
        /* Another computer may have this address by now. */
        ok = used == 16 && (!host->key[0] || strcmp(host->key, key) == 0);
    }
    if (ok) {
        strcpy(host->key, key);
        xml_text(reply.data, "hostname", host->name, sizeof(host->name));
        xml_text(reply.data, "appversion", host->version, sizeof(host->version));
        xml_text(reply.data, "GfeVersion", host->gfe, sizeof(host->gfe));
        if (xml_text(reply.data, "mac", value, sizeof(value)) && strlen(value) == 17 && strcmp(value, "00:00:00:00:00:00") != 0) strcpy(host->mac, value);
        host->https = xml_text(reply.data, "HttpsPort", value, sizeof(value)) && atoi(value) > 0 && atoi(value) < 65536 ? atoi(value) : 47984;
        host->codecs = xml_text(reply.data, "ServerCodecModeSupport", value, sizeof(value)) ? atoi(value) : SCM_H264;
        xml_text(reply.data, "state", value, sizeof(value));
        host->nvidia = strstr(value, "MJOLNIR") != NULL;
        bool busy = strstr(value, "_SERVER_BUSY") != NULL;
        host->current = busy && xml_text(reply.data, "currentgame", value, sizeof(value)) ? atoi(value) : 0;
        host->paired = tls && xml_text(reply.data, "PairStatus", value, sizeof(value)) && strcmp(value, "1") == 0;
        host->online = true;
    }
    free(reply.data);
    return ok;
}

static bool host_look(Host *host) {
    bool saved = host->saved;
    if (!host_info(host, false)) return false;
    if (saved && !host_info(host, true)) host->paired = false;
    return true;
}

/* Put what is known now in the list, and tell it when it is new. */
static void host_note(const Host *now, bool there) {
    pthread_mutex_lock(&lock);
    Host *host = host_at(now->key);
    if (!host && there) {
        for (int i = 0; i < HOSTS && !host; ++i) if (!hosts[i].used) host = &hosts[i];
        if (host) {
            *host = *now;
            host->used = true;
            host_tell(host);
        }
    } else if (host && !there) {
        if (++host->misses >= (host->online ? 2 : 1)) {
            bool was = host->online;
            host->online = false;
            host->current = 0;
            if (!host->saved) {
                tell("gone %s", host->key);
                host->used = false;
            } else if (was) host_tell(host);
        }
    } else if (host) {
        Host before = *host;
        bool moved = strcmp(before.address, now->address) != 0 || strcmp(before.name, now->name) != 0 || strcmp(before.mac, now->mac) != 0 || before.port != now->port;
        *host = *now;
        host->used = true;
        host->misses = 0;
        host->saved = before.saved;
        memcpy(host->certificate, before.certificate, sizeof(host->certificate));
        if (before.online != host->online || before.paired != host->paired || before.current != host->current || strcmp(before.name, host->name) != 0) host_tell(host);
        if (moved && host->saved) host_save(host);
    }
    pthread_mutex_unlock(&lock);
}

bool host_fresh(const char *key, Host *host) {
    if (!host_find(key, host)) return false;
    bool there = host_look(host);
    host_note(host, there);
    return there;
}

/* A computer at this address. One that is known keeps its certificate. */
static bool host_meet(const char *address, int port) {
    Host host = {.port = port};
    snprintf(host.address, sizeof(host.address), "%s", address);
    if (!host_info(&host, false)) return false;
    Host known;
    if (host_find(host.key, &known) && known.saved) {
        host.saved = true;
        memcpy(host.certificate, known.certificate, sizeof(host.certificate));
        if (!host_info(&host, true)) host.paired = false;
    }
    host_note(&host, true);
    return true;
}

/* Looking around: "who has _nvstream._tcp.local?" */

static size_t dns_skip(const unsigned char *data, size_t length, size_t at) {
    while (at < length) {
        if (!data[at]) return at + 1;
        if ((data[at] & 0xc0) == 0xc0) return at + 2;
        at += data[at] + 1u;
    }
    return length + 1;
}

/* The port that an answer names, or 0 when it is about something else. */
static int dns_port(const unsigned char *data, size_t length) {
    if (length < 12 || !(data[2] & 0x80) || !memmem(data, length, "\x09_nvstream\x04_tcp", 15)) return 0;
    int questions = data[4] << 8 | data[5], records = (data[6] << 8 | data[7]) + (data[8] << 8 | data[9]) + (data[10] << 8 | data[11]);
    size_t at = 12;
    while (questions-- > 0 && at < length) at = dns_skip(data, length, at) + 4;
    while (records-- > 0 && at < length) {
        at = dns_skip(data, length, at);
        if (at + 10 > length) break;
        int type = data[at] << 8 | data[at + 1];
        size_t size = (size_t)(data[at + 8] << 8 | data[at + 9]);
        at += 10;
        if (at + size > length) break;
        if (type == 33 && size > 6) return data[at + 4] << 8 | data[at + 5];
        at += size;
    }
    return 0;
}

static void hosts_seek(void) {
    static const unsigned char question[] = "\0\0\0\0\0\1\0\0\0\0\0\0\x09_nvstream\x04_tcp\x05local\0\0\x0c\0\x01";
    struct sockaddr_in all = {.sin_family = AF_INET, .sin_port = htons(5353), .sin_addr.s_addr = inet_addr("224.0.0.251")};
    struct pollfd files[2];
    struct { struct in_addr address; int port; } found[HOSTS];
    int count = 0;
    /* Some answer to the port of the question, and some to everybody. */
    for (int i = 0; i < 2; ++i) {
        int file = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        struct sockaddr_in own = {.sin_family = AF_INET, .sin_port = i ? htons(5353) : 0};
        struct ip_mreq group = {.imr_multiaddr = all.sin_addr};
        setsockopt(file, SOL_SOCKET, SO_REUSEADDR, &(int){1}, sizeof(int));
        setsockopt(file, SOL_SOCKET, SO_REUSEPORT, &(int){1}, sizeof(int));
        if (bind(file, (struct sockaddr *)&own, sizeof(own)) == 0) {
            if (i) setsockopt(file, IPPROTO_IP, IP_ADD_MEMBERSHIP, &group, sizeof(group));
            sendto(file, question, sizeof(question) - 1, 0, (struct sockaddr *)&all, sizeof(all));
        }
        files[i] = (struct pollfd){.fd = file, .events = POLLIN};
    }
    int64_t until = now_us() + 1200000;
    for (int64_t left; (left = until - now_us()) > 0;) {
        if (poll(files, 2, (int)(left / 1000) + 1) <= 0) continue;
        for (int i = 0; i < 2; ++i) {
            unsigned char data[2000];
            struct sockaddr_in from;
            ssize_t size = recvfrom(files[i].fd, data, sizeof(data), 0, (struct sockaddr *)&from, &(socklen_t){sizeof(from)});
            int port = size > 0 ? dns_port(data, (size_t)size) : 0;
            bool known = !port;
            for (int k = 0; k < count; ++k) known = known || (found[k].address.s_addr == from.sin_addr.s_addr && found[k].port == port);
            if (!known && count < HOSTS) {
                found[count].address = from.sin_addr;
                found[count++].port = port;
            }
        }
    }
    for (int i = 0; i < 2; ++i) if (files[i].fd >= 0) close(files[i].fd);
    for (int i = 0; i < count && !held; ++i) {
        char address[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &found[i].address, address, sizeof(address));
        host_meet(address, found[i].port);
    }
}

static void *hosts_thread(void *context) {
    (void)context;
    for (;;) {
        for (int i = 0; i < HOSTS && !held; ++i) {
            pthread_mutex_lock(&lock);
            Host host = hosts[i];
            pthread_mutex_unlock(&lock);
            if (host.used) host_note(&host, host_look(&host));
        }
        if (!held) hosts_seek();
        for (int i = 0; i < 40 && !atomic_exchange(&hurry, false); ++i) usleep(100000);
        while (held) usleep(100000);
    }
    return NULL;
}

static void go(void *(*work)(void *), const char *value) {
    pthread_t thread;
    char *copy = strdup(value);
    if (copy && pthread_create(&thread, NULL, work, copy) == 0) pthread_detach(thread);
    else free(copy);
}

void hosts_start(void) {
    char place[300];
    snprintf(place, sizeof(place), "%s/art", data_place());
    mkdir(place, 0700);
    hosts_read();
    go(hosts_thread, "");
}

void hosts_hold(bool hold) {
    held = hold;
    hurry = true;
}

/* Pairing: the TV shows four digits, and the viewer types them at the computer. */
static void *pair_thread(void *value) {
    char *key = value, path[16000];
    Host host;
    const char *why = "";
    int status = LI_PS_FAILED;
    char *pin = LiGeneratePairingPin();
    if (!host_fresh(key, &host)) why = "off";
    /* A pairing that was cut off is still open at the computer. The first try ends it, and the second one works. */
    for (int attempt = 0; pin && !why[0] && attempt < 2; ++attempt) {
        char *certificate = NULL;
        int64_t began = now_us();
        PAIRING_CONFIG config = {.pin = pin, .clientCertPem = net_certificate(), .clientKeyPem = net_key(), .uniqueId = host.nvidia ? NULL : host_id, .clientDeviceName = "FOS TV", .appVersion = host.version};
        PPAIRING_CONTEXT context = LiAllocatePairingContext(&config);
        Reply reply = {0};
        if (!attempt) tell("pin %s %s", key, pin);
        while (context) {
            PHTTP_REQUEST_DATA wanted = NULL;
            status = LiNextPairingStep(context, &wanted, (const uint8_t *)reply.data, reply.length);
            free(reply.data);
            reply = (Reply){0};
            if (status != LI_PS_SEND_REQ || !wanted) break;
            if (wanted->unverifiedCertPem) {
                free(certificate);
                certificate = strdup(wanted->unverifiedCertPem);
            }
            Request request = {.port = wanted->useHttps ? host.https : host.port, .tls = wanted->useHttps, .pinned = wanted->useHttps ? certificate : NULL, .timeout_ms = (int)wanted->timeoutMs,
                               .type = wanted->contentType, .body = wanted->postBody, .body_length = wanted->postBodyLength, .socket = &pairing_socket};
            snprintf(request.address, sizeof(request.address), "%s", host.address);
            bool query = wanted->query && wanted->query[0];
            bool fits = snprintf(path, sizeof(path), "%s%s%s", wanted->path, query ? "?" : "", query ? wanted->query : "") < (int)sizeof(path);
            /* After the viewer gave up only the farewell is still sent. */
            if (pairing_over && !strstr(wanted->path, "unpair")) fits = false;
            if (fits) reply = net_ask(&request, path);
            if (reply.status != 200) {
                free(reply.data);
                reply = (Reply){0};
            }
            LiFreeHttpRequestData(wanted);
        }
        LiFreePairingContext(context);
        if (status == LI_PS_OK && certificate && strlen(certificate) < CERTIFICATE) {
            pthread_mutex_lock(&lock);
            Host *known = host_at(key);
            if (known) {
                strcpy(known->certificate, certificate);
                known->saved = known->paired = true;
                host_save(known);
                host_tell(known);
            }
            pthread_mutex_unlock(&lock);
            free(certificate);
            break;
        }
        bool again = !attempt && status == LI_PS_SERVER_ERROR && !pairing_over && now_us() - began < 1500000;
        if (!again) why = pairing_over ? "over" : status == LI_PS_INCORRECT_PIN ? "pin" : status == LI_PS_ALREADY_IN_PROGRESS ? "busy" : "failed";
        free(certificate);
    }
    LiFreePairingPin(pin);
    fprintf(stderr, "FOS_PLAY_PAIR status=%d %s\n", status, why);
    tell("paired %s %d %s", key, !why[0], why);
    pairing = false;
    free(key);
    return NULL;
}

static void *add_thread(void *value) {
    char *text = value, address[80];
    snprintf(address, sizeof(address), "%s", text);
    char *colon = strrchr(address, ':');
    int port = 47989;
    if (colon && strchr(address, ':') == colon && atoi(colon + 1) > 0 && atoi(colon + 1) < 65536) {
        port = atoi(colon + 1);
        *colon = '\0';
    }
    bool plain = address[0] && strspn(address, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-:") == strlen(address);
    if (!plain || !host_meet(address, port)) tell("none %s", address);
    free(text);
    return NULL;
}

/* The games of a computer, and then their pictures. */
static void *apps_thread(void *value) {
    char *key = value, path[200], name[120], number[24];
    static int ids[APPS];
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    Host host;
    int count = 0;
    pthread_mutex_lock(&one);
    if (host_find(key, &host) && host.saved && (host.https || host_fresh(key, &host))) {
        snprintf(path, sizeof(path), "/applist?uniqueid=%s", host_id);
        Reply reply = host_ask(&host, path, 8000);
        if (reply.status == 200 && xml_status(reply.data, NULL, 0) == 200) {
            for (char *at = reply.data; count < APPS && (at = strstr(at, "<App>"));) {
                char *end = strstr(at, "</App>");
                if (!end) break;
                *end = '\0';
                if (xml_text(at, "ID", number, sizeof(number)) && atoi(number) > 0 && xml_text(at, "AppTitle", name, sizeof(name))) {
                    ids[count++] = atoi(number);
                    tell("app %s %d %s", key, atoi(number), name);
                }
                at = end + 1;
            }
            tell("listed %s %d", key, count);
        } else tell("listed %s -1", key);
        free(reply.data);
    } else tell("listed %s -1", key);
    for (int i = 0; i < count && !held; ++i) {
        struct stat status;
        snprintf(path, sizeof(path), "%s/art/%s-%d", data_place(), key, ids[i]);
        if (stat(path, &status) != 0) {
            char question[160];
            snprintf(question, sizeof(question), "/appasset?uniqueid=%s&appid=%d&AssetType=2&AssetIdx=0", host_id, ids[i]);
            Reply reply = host_ask(&host, question, 8000);
            bool picture = reply.status == 200 && reply.length > 100 && (memcmp(reply.data, "\x89PNG", 4) == 0 || memcmp(reply.data, "\xff\xd8\xff", 3) == 0);
            if (picture) file_write(path, reply.data, reply.length);
            free(reply.data);
            if (!picture) continue;
        }
        tell("art %s %d", key, ids[i]);
    }
    pthread_mutex_unlock(&one);
    free(key);
    return NULL;
}

/* Ends the game on the computer. Without this it goes on there. */
static void *quit_thread(void *value) {
    char *key = value, path[80];
    Host host;
    bool ok = false;
    if (host_fresh(key, &host) && host.paired) {
        snprintf(path, sizeof(path), "/cancel?uniqueid=%s", host_id);
        Reply reply = host_ask(&host, path, 20000);
        ok = reply.status == 200 && xml_status(reply.data, NULL, 0) == 200;
        free(reply.data);
        host_fresh(key, &host);
        ok = ok && !host.current;
    }
    tell("closed %s %d", key, ok);
    free(key);
    return NULL;
}

/* A computer that sleeps wakes up when its network card hears its own address 16 times. */
static void host_wake(const char *key) {
    Host host;
    unsigned part[6];
    unsigned char packet[102];
    if (!host_find(key, &host) || sscanf(host.mac, "%2x:%2x:%2x:%2x:%2x:%2x", part, part + 1, part + 2, part + 3, part + 4, part + 5) != 6) return;
    for (int i = 0; i < 102; ++i) packet[i] = i < 6 ? 0xff : (unsigned char)part[i % 6];
    int file = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    setsockopt(file, SOL_SOCKET, SO_BROADCAST, &(int){1}, sizeof(int));
    static const int ports[] = {9, 47998, 47999, 48000};
    for (int i = 0; i < 4; ++i) {
        struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons((uint16_t)ports[i]), .sin_addr.s_addr = INADDR_BROADCAST};
        sendto(file, packet, sizeof(packet), 0, (struct sockaddr *)&to, sizeof(to));
        if (inet_pton(AF_INET, host.address, &to.sin_addr) == 1) sendto(file, packet, sizeof(packet), 0, (struct sockaddr *)&to, sizeof(to));
    }
    close(file);
    hurry = true;
}

static void host_forget(const char *key) {
    char path[300];
    pthread_mutex_lock(&lock);
    Host *host = host_at(key);
    if (host) {
        host_path(key, path, sizeof(path));
        unlink(path);
        memset(host, 0, sizeof(*host));
        tell("gone %s", key);
    }
    pthread_mutex_unlock(&lock);
    char place[300];
    snprintf(place, sizeof(place), "%s/art", data_place());
    DIR *directory = opendir(place);
    for (struct dirent *entry; directory && (entry = readdir(directory));) if (strncmp(entry->d_name, key, 16) == 0) unlinkat(dirfd(directory), entry->d_name, 0);
    if (directory) closedir(directory);
}

void host_word(const char *word, const char *value) {
    bool key = strlen(value) == 16 && strspn(value, "0123456789abcdef") == 16;
    if (strcmp(word, "add") == 0) go(add_thread, value);
    else if (strcmp(word, "cancel") == 0) {
        pairing_over = true;
        int file = pairing_socket;
        if (file >= 0) shutdown(file, SHUT_RDWR);
    } else if (!key) return;
    else if (strcmp(word, "pair") == 0) {
        if (atomic_exchange(&pairing, true)) return;
        pairing_over = false;
        go(pair_thread, value);
    } else if (strcmp(word, "apps") == 0) go(apps_thread, value);
    else if (strcmp(word, "quit") == 0) go(quit_thread, value);
    else if (strcmp(word, "wake") == 0) host_wake(value);
    else if (strcmp(word, "forget") == 0) host_forget(value);
}
