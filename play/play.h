#ifndef FOS_PLAY_H
#define FOS_PLAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "fos_screen.h"

/* What belongs to all parts of the program: see main.c, net.c, hosts.c, video.c and stream.c. */

/* main.c */
void tell(const char *form, ...) __attribute__((format(printf, 1, 2)));
bool give(ScreenKind kind, int a, int b, int c, int d, const void *data, size_t length, const int *files, int count);
const char *data_place(void);
int64_t now_us(void);
bool test_reports(void);

/* net.c: one request, one answer */
typedef struct {
    char address[80];
    int port;
    bool tls;
    const char *pinned; /* The certificate that the computer has to have, as PEM. */
    int timeout_ms; /* 0: as long as it takes. */
    const char *type; /* With a body it is a POST. */
    const void *body;
    size_t body_length;
    volatile int *socket; /* Where to put the socket, so that others can end the request. */
} Request;

typedef struct {
    int status; /* 0 without an answer */
    char *data; /* Ends with a zero that does not count. */
    size_t length;
} Reply;

bool net_start(void); /* Reads or makes the key of this TV. */
const char *net_certificate(void);
const char *net_key(void);
Reply net_ask(const Request *request, const char *path);
char *file_read(const char *path, size_t limit, size_t *length);
bool file_write(const char *path, const void *data, size_t length);

/* hosts.c: the computers at home */
#define HOSTS 16
#define CERTIFICATE 6000

typedef struct {
    bool used, saved, online, paired, nvidia;
    int misses, port, https, current, codecs;
    char key[17], name[64], address[80], mac[18], version[40], gfe[40];
    char certificate[CERTIFICATE];
} Host;

void hosts_start(void);
void hosts_hold(bool hold); /* While a game runs nothing else goes over the network. */
bool host_find(const char *key, Host *host);
bool host_fresh(const char *key, Host *host); /* Asks the computer how it is now. */
void host_word(const char *word, const char *value);
Reply host_ask(const Host *host, const char *path, int timeout_ms); /* Over TLS, only for a paired computer. */
bool xml_text(const char *data, const char *name, char *value, size_t size);
int xml_status(const char *data, char *message, size_t size);
extern const char *const host_id;

/* video.c */
typedef struct _DECODE_UNIT DecodeUnit;
bool video_hardware(void);
bool video_open(int width, int height);
int video_take(DecodeUnit *unit);
void video_shown(int number);
void video_close(void);
void video_report(double seconds);

/* stream.c */
void stream_word(const char *word, const char *value);
void stream_end(void);

#endif
