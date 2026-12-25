/*
 * Requests to a computer. Its certificate is the one from the pairing and no other, so nobody at home can stand in
 * for it. This TV shows a certificate as well, and the computer knows it since the pairing.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <Limelight.h>
#include "play.h"

#define ANSWER_LIMIT (12 << 20)

static char *certificate, *key;
static SSL_CTX *context;

char *file_read(const char *path, size_t limit, size_t *length) {
    int file = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    struct stat status;
    char *data = NULL;
    size_t used = 0;
    if (file >= 0 && fstat(file, &status) == 0 && S_ISREG(status.st_mode) && (size_t)status.st_size <= limit && (data = malloc((size_t)status.st_size + 1))) {
        ssize_t count;
        while (used < (size_t)status.st_size && (count = read(file, data + used, (size_t)status.st_size - used)) > 0) used += (size_t)count;
        data[used] = '\0';
    }
    if (file >= 0) close(file);
    if (length) *length = used;
    return data;
}

bool file_write(const char *path, const void *data, size_t length) {
    char fresh[300];
    snprintf(fresh, sizeof(fresh), "%s.new", path);
    int file = open(fresh, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    size_t used = 0;
    while (file >= 0 && used < length) {
        ssize_t count = write(file, (const char *)data + used, length - used);
        if (count <= 0) break;
        used += (size_t)count;
    }
    bool ok = file >= 0 && used == length && fsync(file) == 0;
    if (file >= 0) close(file);
    ok = ok && rename(fresh, path) == 0;
    if (!ok) unlink(fresh);
    return ok;
}

const char *net_certificate(void) { return certificate; }
const char *net_key(void) { return key; }

bool net_start(void) {
    char paths[2][300], place[280];
    snprintf(place, sizeof(place), "%s/computers", data_place());
    mkdir(place, 0700);
    snprintf(paths[0], sizeof(paths[0]), "%s/tv.crt", place);
    snprintf(paths[1], sizeof(paths[1]), "%s/tv.key", place);
    certificate = file_read(paths[0], 20000, NULL);
    key = file_read(paths[1], 20000, NULL);
    if (!certificate || !key || !strstr(certificate, "END CERT") || !strstr(key, "END")) {
        /* 2048 bits are what all hosts take, and are made in a moment here. */
        const CLIENT_KEYPAIR_CONFIG kind = {.algorithm = "RSA", .parameter = "2048"};
        PCLIENT_KEYPAIR pair = LiGenerateClientKeyPair(&kind);
        free(certificate);
        free(key);
        certificate = pair ? strdup(pair->clientCertPem) : NULL;
        key = pair ? strdup(pair->clientKeyPem) : NULL;
        LiFreeClientKeyPair(pair);
        if (!certificate || !key || !file_write(paths[1], key, strlen(key)) || !file_write(paths[0], certificate, strlen(certificate))) return false;
    }
    context = SSL_CTX_new(TLS_client_method());
    BIO *texts[2] = {BIO_new_mem_buf(certificate, -1), BIO_new_mem_buf(key, -1)};
    X509 *own = PEM_read_bio_X509(texts[0], NULL, NULL, NULL);
    EVP_PKEY *secret = PEM_read_bio_PrivateKey(texts[1], NULL, NULL, NULL);
    bool ok = context && own && secret && SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION) && SSL_CTX_use_certificate(context, own) == 1 && SSL_CTX_use_PrivateKey(context, secret) == 1;
    if (context) SSL_CTX_set_verify(context, SSL_VERIFY_NONE, NULL); /* They sign their own, so it is compared below. */
    X509_free(own);
    EVP_PKEY_free(secret);
    BIO_free(texts[0]);
    BIO_free(texts[1]);
    return ok;
}

static bool pinned_right(SSL *tls, const char *pinned) {
    BIO *text = BIO_new_mem_buf(pinned, -1);
    X509 *wanted = PEM_read_bio_X509(text, NULL, NULL, NULL), *there = SSL_get1_peer_certificate(tls);
    bool right = wanted && there && X509_cmp(wanted, there) == 0;
    X509_free(wanted);
    X509_free(there);
    BIO_free(text);
    return right;
}

static int left_ms(int64_t until) {
    int64_t left = until ? (until - now_us()) / 1000 : 3600000;
    return left < 0 ? 0 : left > 3600000 ? 3600000 : (int)left;
}

static int net_connect(const Request *request) {
    char port[8];
    struct addrinfo wish = {.ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICSERV}, *list = NULL;
    int file = -1;
    snprintf(port, sizeof(port), "%d", request->port);
    if (getaddrinfo(request->address, port, &wish, &list) != 0) return -1;
    for (struct addrinfo *at = list; at && file < 0; at = at->ai_next) {
        file = socket(at->ai_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (file < 0) continue;
        int error = 0;
        struct pollfd wait = {.fd = file, .events = POLLOUT};
        /* A computer at home answers at once, or it is off. */
        bool ok = connect(file, at->ai_addr, at->ai_addrlen) == 0 ||
                  (errno == EINPROGRESS && poll(&wait, 1, 2000) == 1 && getsockopt(file, SOL_SOCKET, SO_ERROR, &error, &(socklen_t){sizeof(error)}) == 0 && !error);
        if (!ok) {
            close(file);
            file = -1;
        }
    }
    freeaddrinfo(list);
    if (file >= 0) setsockopt(file, IPPROTO_TCP, TCP_NODELAY, &(int){1}, sizeof(int));
    return file;
}

/* Send or receive some bytes before the time is over. 0 at the end, -1 for a failure. */
static ssize_t net_move(int file, SSL *tls, bool out, void *data, size_t length, int64_t until) {
    for (;;) {
        short wanted = out ? POLLOUT : POLLIN;
        ssize_t count;
        if (tls) {
            ERR_clear_error();
            int result = out ? SSL_write(tls, data, (int)length) : SSL_read(tls, data, (int)length);
            if (result > 0) return result;
            int error = SSL_get_error(tls, result);
            if (error == SSL_ERROR_WANT_READ) wanted = POLLIN;
            else if (error == SSL_ERROR_WANT_WRITE) wanted = POLLOUT;
            else return error == SSL_ERROR_ZERO_RETURN || !out ? 0 : -1;
        } else {
            count = out ? send(file, data, length, MSG_NOSIGNAL) : recv(file, data, length, 0);
            if (count >= 0) return count;
            if (errno != EAGAIN && errno != EINTR) return -1;
        }
        if (poll(&(struct pollfd){.fd = file, .events = wanted}, 1, left_ms(until)) <= 0) return -1;
    }
}

/* Take the chunks together. */
static bool net_unchunk(char *data, size_t *length) {
    size_t from = 0, to = 0;
    while (from < *length) {
        char *end;
        unsigned long size = strtoul(data + from, &end, 16);
        char *line = memchr(end, '\n', *length - (size_t)(end - data));
        if (!line) return false;
        from = (size_t)(line - data) + 1;
        if (!size) break;
        if (size > *length - from) return false;
        memmove(data + to, data + from, size);
        to += size;
        from += size + 2;
    }
    data[to] = '\0';
    *length = to;
    return true;
}

Reply net_ask(const Request *request, const char *path) {
    Reply reply = {0};
    char head[16400];
    int64_t until = request->timeout_ms ? now_us() + request->timeout_ms * 1000LL : 0;
    bool wide = strchr(request->address, ':') != NULL;
    if (request->tls && !request->pinned) return reply;
    int length = snprintf(head, sizeof(head), "%s %s HTTP/1.1\r\nHost: %s%s%s:%d\r\nConnection: close\r\n", request->body ? "POST" : "GET", path, wide ? "[" : "", request->address, wide ? "]" : "", request->port);
    if (length > 0 && length < (int)sizeof(head) && request->body)
        length += snprintf(head + length, sizeof(head) - (size_t)length, "Content-Type: %s\r\nContent-Length: %zu\r\n", request->type ? request->type : "application/octet-stream", request->body_length);
    if (length <= 0 || length + 3 > (int)sizeof(head)) return reply;
    memcpy(head + length, "\r\n", 3);
    length += 2;
    int file = net_connect(request);
    if (file < 0) return reply;
    if (request->socket) *request->socket = file;
    SSL *tls = NULL;
    char *data = NULL;
    size_t used = 0, room = 0;
    bool ok = true;
    if (request->tls) {
        tls = SSL_new(context);
        ok = tls && SSL_set_fd(tls, file) == 1;
        while (ok) {
            ERR_clear_error();
            int result = SSL_connect(tls);
            if (result == 1) break;
            int error = SSL_get_error(tls, result);
            ok = (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) &&
                 poll(&(struct pollfd){.fd = file, .events = error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT}, 1, left_ms(until)) > 0;
        }
        ok = ok && pinned_right(tls, request->pinned); /* Before anything is said. */
    }
    for (int part = 0; ok && part < 2; ++part) {
        const char *from = part ? request->body : head;
        size_t rest = part ? (request->body ? request->body_length : 0) : (size_t)length;
        while (ok && rest) {
            ssize_t count = net_move(file, tls, true, (void *)from, rest, until);
            ok = count > 0;
            if (ok) from += count, rest -= (size_t)count;
        }
    }
    while (ok) {
        if (used + 8192 > room) {
            char *more = room < ANSWER_LIMIT ? realloc(data, room = room ? room * 2 : 32768) : NULL;
            if (!more) {
                ok = false;
                break;
            }
            data = more;
        }
        ssize_t count = net_move(file, tls, false, data + used, room - used - 1, until);
        if (count < 0) ok = false;
        if (count <= 0) break;
        used += (size_t)count;
        data[used] = '\0';
        /* Not all of them close the connection at the end. */
        char *body = strstr(data, "\r\n\r\n"), *said = body ? strcasestr(data, "\r\ncontent-length:") : NULL;
        if (said && said < body && used - (size_t)(body + 4 - data) >= strtoul(said + 17, NULL, 10)) break;
    }
    if (request->socket) *request->socket = -1;
    if (tls) SSL_free(tls);
    close(file);
    char *body = ok && used ? strstr(data, "\r\n\r\n") : NULL;
    if (body && sscanf(data, "HTTP/%*s %d", &reply.status) == 1) {
        char *chunks = strcasestr(data, "\r\ntransfer-encoding: chunked");
        bool cut = chunks && chunks < body;
        body += 4;
        reply.length = used - (size_t)(body - data);
        memmove(data, body, reply.length + 1);
        if (cut && !net_unchunk(data, &reply.length)) reply.status = 0;
    }
    if (!reply.status) {
        free(data);
        data = NULL;
        reply.length = 0;
    }
    reply.data = data;
    return reply;
}
