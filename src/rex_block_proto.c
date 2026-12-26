#include "rex_block_proto.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int rbp_write_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            if (poll(&pfd, 1, 1000) <= 0) return -1;
        } else {
            return -1;
        }
    }
    return 0;
}

/* --- control channel ---------------------------------------------------- */

int rbp_ctl_open_from_env(rbp_ctl_t *c) {
    memset(c, 0, sizeof(*c));
    c->rfd = c->wfd = -1;
    const char *pipes = getenv("REX_PLUGIN_PIPES");
    if (!pipes || sscanf(pipes, "%d,%d", &c->rfd, &c->wfd) != 2 ||
        c->rfd < 0 || c->wfd < 0) {
        fprintf(stderr, "idrex-block: bad REX_PLUGIN_PIPES=%s\n",
                pipes ? pipes : "(unset)");
        return -1;
    }
    return 0;
}

int rbp_ctl_fill(rbp_ctl_t *c) {
    if (c->cap - c->len < 4096) {
        size_t ncap = c->cap ? c->cap * 2 : 65536;
        char *nb = (char *)realloc(c->buf, ncap);
        if (!nb) return -1;
        c->buf = nb;
        c->cap = ncap;
    }
    for (;;) {
        ssize_t n = read(c->rfd, c->buf + c->len, c->cap - c->len);
        if (n > 0) {
            c->len += (size_t)n;
            return 0;
        }
        if (n < 0 && errno == EINTR) continue;
        return -1;
    }
}

char *rbp_ctl_next_line(rbp_ctl_t *c) {
    char *nl = c->buf ? memchr(c->buf, '\n', c->len) : NULL;
    if (!nl) return NULL;
    size_t n = (size_t)(nl - c->buf);
    char *line = (char *)malloc(n + 1);
    if (!line) return NULL;
    memcpy(line, c->buf, n);
    line[n] = '\0';
    memmove(c->buf, nl + 1, c->len - n - 1);
    c->len -= n + 1;
    return line;
}

int rbp_send(rbp_ctl_t *c, cJSON *msg) {
    char *s = cJSON_PrintUnformatted(msg);
    cJSON_Delete(msg);
    if (!s) return -1;
    size_t n = strlen(s);
    s[n] = '\n'; /* overwrite the NUL; length is tracked explicitly */
    int rc = rbp_write_all(c->wfd, s, n + 1);
    free(s);
    return rc;
}

void rbp_reply(rbp_ctl_t *c, double id, cJSON *result) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "type", "reply");
    cJSON_AddNumberToObject(m, "id", id);
    if (result) cJSON_AddItemToObject(m, "result", result);
    rbp_send(c, m);
}

void rbp_ack(rbp_ctl_t *c, const char *block_id, double seq) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "type", "ack");
    cJSON_AddStringToObject(m, "block_id", block_id ? block_id : "");
    cJSON_AddNumberToObject(m, "seq", seq);
    rbp_send(c, m);
}

void rbp_request_checkpoint(rbp_ctl_t *c, const char *block_id) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "type", "block.action");
    cJSON_AddStringToObject(m, "block_id", block_id);
    cJSON *a = cJSON_AddObjectToObject(m, "action");
    cJSON_AddStringToObject(a, "type", "checkpoint");
    rbp_send(c, m);
}

const char *rbp_str(const cJSON *obj, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

double rbp_num(const cJSON *obj, const char *key, double fallback) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(v) ? v->valuedouble : fallback;
}

/* --- data channel ------------------------------------------------------- */

static int b64url_val(int ch) {
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '-' || ch == '+') return 62;
    if (ch == '_' || ch == '/') return 63;
    return -1;
}

/* Decode unpadded base64url. Returns decoded length or -1. */
static int b64url_decode(const char *in, unsigned char *out, size_t cap) {
    uint32_t acc = 0;
    int bits = 0;
    size_t n = 0;
    for (; *in && *in != '='; in++) {
        int v = b64url_val((unsigned char)*in);
        if (v < 0) return -1;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= cap) return -1;
            out[n++] = (unsigned char)((acc >> bits) & 0xff);
        }
    }
    return (int)n;
}

static int hexval(int ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* "unix:///a%20b/c.sock" -> "/a b/c.sock". Returns 0 or -1. */
static int endpoint_to_path(const char *ep, char *out, size_t cap) {
    if (strncmp(ep, "unix://", 7) == 0) ep += 7;
    size_t n = 0;
    for (; *ep; ep++) {
        int ch = (unsigned char)*ep;
        if (ch == '%' && hexval(ep[1]) >= 0 && hexval(ep[2]) >= 0) {
            ch = hexval(ep[1]) * 16 + hexval(ep[2]);
            ep += 2;
        }
        if (n + 1 >= cap) return -1;
        out[n++] = (char)ch;
    }
    out[n] = '\0';
    return n > 0 ? 0 : -1;
}

int rbp_data_dial(const char *endpoint, const char *token_b64url) {
    unsigned char auth[17];
    if (!endpoint || !token_b64url ||
        b64url_decode(token_b64url, auth + 1, 16) != 16) {
        fprintf(stderr, "idrex-block: bad data endpoint or token\n");
        return -1;
    }
    auth[0] = 0x01;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (endpoint_to_path(endpoint, addr.sun_path, sizeof(addr.sun_path)) != 0) {
        fprintf(stderr, "idrex-block: data endpoint path too long: %s\n", endpoint);
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "idrex-block: connect %s: %s\n", addr.sun_path, strerror(errno));
        close(fd);
        return -1;
    }
    if (rbp_write_all(fd, auth, sizeof(auth)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

void rbp_deframe(rbp_deframer_t *d, const unsigned char *buf, size_t n,
                 rbp_frame_cb cb, void *ctx) {
    while (n > 0) {
        if (d->remaining == 0 && d->hdr_have < 5) {
            size_t take = 5 - d->hdr_have;
            if (take > n) take = n;
            memcpy(d->hdr + d->hdr_have, buf, take);
            d->hdr_have += take;
            buf += take;
            n -= take;
            if (d->hdr_have < 5) return;
            d->type = d->hdr[0];
            d->remaining = ((uint32_t)d->hdr[1] << 24) | ((uint32_t)d->hdr[2] << 16) |
                           ((uint32_t)d->hdr[3] << 8) | (uint32_t)d->hdr[4];
            if (d->remaining == 0) {
                d->hdr_have = 0; /* empty frame */
                cb(ctx, d->type, NULL, 0, 1);
            }
            continue;
        }
        size_t take = d->remaining < n ? d->remaining : n;
        d->remaining -= (uint32_t)take;
        cb(ctx, d->type, buf, take, d->remaining == 0);
        buf += take;
        n -= take;
        if (d->remaining == 0) d->hdr_have = 0;
    }
}
