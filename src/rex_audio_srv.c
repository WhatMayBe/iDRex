#include "rex_audio_srv.h"

#include "kitty_gfx.h"
#include "rex_sound.h"
#include "rex_tty.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAX_AUDIO_CLIENTS 8
#define WS_MAGIC_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

/* --------------------------------------------------------------------------
 * Minimal self-contained SHA-1 (RFC 3174) for WebSocket Sec-WebSocket-Accept
 * -------------------------------------------------------------------------- */

static uint32_t sha1_rotl(uint32_t v, unsigned int n) {
    return (v << n) | (v >> (32U - n));
}

static void sha1_digest(const uint8_t *msg, size_t len, uint8_t out[20]) {
    uint32_t h0 = 0x67452301U;
    uint32_t h1 = 0xEFCDAB89U;
    uint32_t h2 = 0x98BADCFEU;
    uint32_t h3 = 0x10325476U;
    uint32_t h4 = 0xC3D2E1F0U;

    size_t padded_len = ((len + 9U + 63U) / 64U) * 64U;
    uint8_t *buf = (uint8_t *)calloc(1, padded_len);
    if (!buf) {
        memset(out, 0, 20);
        return;
    }
    memcpy(buf, msg, len);
    buf[len] = 0x80U;
    uint64_t bit_len = (uint64_t)len * 8ULL;
    for (int i = 0; i < 8; i++) {
        buf[padded_len - 1U - (size_t)i] = (uint8_t)((bit_len >> (i * 8)) & 0xFFU);
    }

    for (size_t off = 0; off < padded_len; off += 64U) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) {
            const uint8_t *p = buf + off + (size_t)i * 4U;
            w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                   ((uint32_t)p[2] << 8) | (uint32_t)p[3];
        }
        for (int i = 16; i < 80; i++) {
            w[i] = sha1_rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d);           k = 0x5A827999U; }
            else if (i < 40) { f = b ^ c ^ d;                      k = 0x6ED9EBA1U; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d);    k = 0x8F1BBCDCU; }
            else             { f = b ^ c ^ d;                      k = 0xCA62C1D6U; }
            uint32_t temp = sha1_rotl(a, 5) + f + e + k + w[i];
            e = d; d = c; c = sha1_rotl(b, 30); b = a; a = temp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }

    free(buf);
    uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; i++) {
        out[i * 4]     = (uint8_t)((hs[i] >> 24) & 0xFFU);
        out[i * 4 + 1] = (uint8_t)((hs[i] >> 16) & 0xFFU);
        out[i * 4 + 2] = (uint8_t)((hs[i] >> 8) & 0xFFU);
        out[i * 4 + 3] = (uint8_t)(hs[i] & 0xFFU);
    }
}

/* --------------------------------------------------------------------------
 * Self-contained HTML5 + AudioWorklet player (Spike A — served at GET /)
 * -------------------------------------------------------------------------- */

static const char k_player_html[] =
    "<!doctype html>\n"
    "<html lang=\"en\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>iDRex Audio</title>"
    "<style>"
    "body{font:15px/1.4 -apple-system,BlinkMacSystemFont,system-ui,sans-serif;"
    "background:#111318;color:#e6eaf0;margin:0;padding:24px;max-width:520px}"
    "h1{font-size:20px;margin:0 0 12px}button{font:inherit;font-weight:600;"
    "padding:10px 18px;border-radius:8px;border:0;background:#e04f3e;color:#fff;"
    "cursor:pointer}button:disabled{background:#3a404d;cursor:default}"
    ".row{margin:14px 0;display:flex;align-items:center;gap:12px}"
    "label{min-width:110px;color:#9aa4b2}input[type=range]{flex:1}"
    ".stats{font:12px/1.5 ui-monospace,SFMono-Regular,Menlo,monospace;"
    "background:#181b22;border:1px solid #282e3a;border-radius:8px;padding:12px;"
    "white-space:pre}</style></head><body>"
    "<h1>iDRex Audio</h1>"
    "<div class=\"row\"><button id=\"start\">Start Audio</button>"
    "<span id=\"status\">Idle</span></div>"
    "<div class=\"row\"><label>Jitter buf <span id=\"bufval\">70</span>ms</label>"
    "<input id=\"buf\" type=\"range\" min=\"40\" max=\"160\" value=\"70\"></div>"
    "<div class=\"row\"><label>Volume <span id=\"volval\">80</span>%</label>"
    "<input id=\"vol\" type=\"range\" min=\"0\" max=\"100\" value=\"80\"></div>"
    "<div id=\"stats\" class=\"stats\">waiting to start...</div>"
    "<script>\n"
    "const SRC_RATE = 22050;\n"
    "const WORKLET_SRC = `\n"
    "class PcmRingProcessor extends AudioWorkletProcessor {\n"
    "  constructor() {\n"
    "    super();\n"
    "    this.cap = 16384;\n"
    "    this.L = new Float32Array(this.cap);\n"
    "    this.R = new Float32Array(this.cap);\n"
    "    this.r = 0; this.w = 0; this.len = 0;\n"
    "    this.frac = 0;\n"
    "    this.playing = false;\n"
    "    this.targetFrames = Math.round(22050 * 0.070);\n"
    "    this.gain = 0.8;\n"
    "    this.underruns = 0; this.overruns = 0;\n"
    "    this.reportCtr = 0;\n"
    "    this.port.onmessage = (e) => {\n"
    "      const m = e.data;\n"
    "      if (m.type === 'cfg') {\n"
    "        this.targetFrames = Math.round(22050 * m.bufMs / 1000);\n"
    "        this.gain = m.gain;\n"
    "      } else if (m.type === 'pcm') {\n"
    "        const s = new Int16Array(m.buf);\n"
    "        const frames = s.length >> 1;\n"
    "        for (let i = 0; i < frames; i++) {\n"
    "          this.L[this.w] = s[i * 2] / 32768;\n"
    "          this.R[this.w] = s[i * 2 + 1] / 32768;\n"
    "          this.w = (this.w + 1) % this.cap;\n"
    "          if (this.len < this.cap) { this.len++; }\n"
    "          else { this.r = (this.r + 1) % this.cap; this.overruns++; }\n"
    "        }\n"
    "        const maxFrames = this.targetFrames + Math.round(22050 * 0.060);\n"
    "        if (this.len > maxFrames) {\n"
    "          const drop = this.len - this.targetFrames;\n"
    "          this.r = (this.r + drop) % this.cap;\n"
    "          this.len -= drop;\n"
    "          this.overruns += drop;\n"
    "        }\n"
    "      }\n"
    "    };\n"
    "  }\n"
    "  process(inputs, outputs) {\n"
    "    const outL = outputs[0][0];\n"
    "    const outR = outputs[0][1] || outL;\n"
    "    const step = 22050 / sampleRate;\n"
    "    if (!this.playing) {\n"
    "      if (this.len >= this.targetFrames) this.playing = true;\n"
    "      else { outL.fill(0); outR.fill(0); return true; }\n"
    "    }\n"
    "    for (let i = 0; i < outL.length; i++) {\n"
    "      if (this.len < 2) {\n"
    "        this.playing = false;\n"
    "        this.underruns++;\n"
    "        outL.fill(0, i); outR.fill(0, i);\n"
    "        break;\n"
    "      }\n"
    "      const r0 = this.r;\n"
    "      const r1 = (r0 + 1) % this.cap;\n"
    "      const f = this.frac;\n"
    "      outL[i] = (this.L[r0] + (this.L[r1] - this.L[r0]) * f) * this.gain;\n"
    "      outR[i] = (this.R[r0] + (this.R[r1] - this.R[r0]) * f) * this.gain;\n"
    "      this.frac += step;\n"
    "      while (this.frac >= 1.0 && this.len > 0) {\n"
    "        this.frac -= 1.0;\n"
    "        this.r = (this.r + 1) % this.cap;\n"
    "        this.len--;\n"
    "      }\n"
    "    }\n"
    "    if (++this.reportCtr >= 40) {\n"
    "      this.reportCtr = 0;\n"
    "      this.port.postMessage({ bufMs: (this.len / 22050) * 1000, underruns: this.underruns, overruns: this.overruns });\n"
    "    }\n"
    "    return true;\n"
    "  }\n"
    "}\n"
    "registerProcessor('pcm-ring', PcmRingProcessor);\n"
    "`;\n"
    "const statusEl = document.getElementById('status');\n"
    "const statsEl = document.getElementById('stats');\n"
    "const bufEl = document.getElementById('buf');\n"
    "const volEl = document.getElementById('vol');\n"
    "const bufVal = document.getElementById('bufval');\n"
    "const volVal = document.getElementById('volval');\n"
    "let workletNode = null, ws = null, lastTs = 0, lastSeq = null, gaps = 0;\n"
    "let bytesWin = 0, pktsWin = 0, winStart = performance.now(), jit = [];\n"
    "let wStats = { bufMs: 0, underruns: 0, overruns: 0 };\n"
    "function sendCfg() {\n"
    "  bufVal.textContent = bufEl.value; volVal.textContent = volEl.value;\n"
    "  if (workletNode) workletNode.port.postMessage({ type: 'cfg', bufMs: +bufEl.value, gain: +volEl.value / 100 });\n"
    "}\n"
    "bufEl.oninput = sendCfg; volEl.oninput = sendCfg;\n"
    "document.getElementById('start').onclick = async (ev) => {\n"
    "  ev.target.disabled = true;\n"
    "  const ctx = new (window.AudioContext || window.webkitAudioContext)();\n"
    "  await ctx.resume();\n"
    "  if (ctx.audioWorklet) {\n"
    "    const url = URL.createObjectURL(new Blob([WORKLET_SRC], { type: 'application/javascript' }));\n"
    "    await ctx.audioWorklet.addModule(url);\n"
    "    workletNode = new AudioWorkletNode(ctx, 'pcm-ring', { outputChannelCount: [2] });\n"
    "    workletNode.port.onmessage = (e) => { wStats = e.data; };\n"
    "    workletNode.connect(ctx.destination);\n"
    "    sendCfg();\n"
    "  } else {\n"
    "    statusEl.textContent = 'AudioWorklet unavailable (HTTPS/localhost required)';\n"
    "    return;\n"
    "  }\n"
    "  const proto = location.protocol === 'https:' ? 'wss' : 'ws';\n"
    "  ws = new WebSocket(`${proto}://${location.host}/ws`);\n"
    "  ws.binaryType = 'arraybuffer';\n"
    "  ws.onopen = () => { statusEl.textContent = `Connected (${ctx.sampleRate} Hz)`; };\n"
    "  ws.onclose = () => { statusEl.textContent = 'Disconnected'; };\n"
    "  ws.onmessage = (e) => {\n"
    "    const now = performance.now();\n"
    "    if (lastTs) jit.push(Math.abs((now - lastTs) - 20.0));\n"
    "    lastTs = now;\n"
    "    const dv = new DataView(e.data);\n"
    "    const seq = dv.getUint32(0, true);\n"
    "    if (lastSeq !== null && seq !== (lastSeq + 1)) gaps += Math.max(0, seq - lastSeq - 1);\n"
    "    lastSeq = seq;\n"
    "    const pcm = e.data.slice(8);\n"
    "    bytesWin += e.data.byteLength; pktsWin++;\n"
    "    workletNode.port.postMessage({ type: 'pcm', buf: pcm }, [pcm]);\n"
    "    if (now - winStart >= 1000) {\n"
    "      const dt = (now - winStart) / 1000;\n"
    "      jit.sort((a, b) => a - b);\n"
    "      const p50 = jit.length ? jit[Math.floor(jit.length * 0.5)] : 0;\n"
    "      const mx = jit.length ? jit[jit.length - 1] : 0;\n"
    "      statsEl.textContent = `buffer: ${wStats.bufMs.toFixed(1)} ms\\nrate: ${(pktsWin/dt).toFixed(1)} pkt/s (${(bytesWin/dt/1024).toFixed(1)} KB/s)\\njitter p50/max: ${p50.toFixed(1)} / ${mx.toFixed(1)} ms\\ngaps: ${gaps}  underruns: ${wStats.underruns}  overruns: ${wStats.overruns}`;\n"
    "      jit = []; bytesWin = 0; pktsWin = 0; winStart = now;\n"
    "    }\n"
    "  };\n"
    "};\n"
    "</script></body></html>\n";

/* --------------------------------------------------------------------------
 * Server state & socket helpers
 * -------------------------------------------------------------------------- */

typedef struct {
    int fd;
    int active;
} pcm_client_t;

typedef struct {
    int fd;
    int active;
    int is_ws;
    char req_buf[1024];
    size_t req_len;
} http_client_t;

static pthread_mutex_t g_srv_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_srv_thread;
static int g_srv_running = 0;
static volatile int g_srv_stop = 0;

static int g_pcm_listen_fd = -1;
static int g_ws_listen_fd = -1;
static int g_bound_pcm_port = 0;
static int g_bound_ws_port = 0;

static pcm_client_t g_pcm_clients[MAX_AUDIO_CLIENTS];
static http_client_t g_http_clients[MAX_AUDIO_CLIENTS];

static uint32_t g_seq = 0;
static uint64_t g_chunks_sent = 0;
static uint64_t g_client_drops = 0;

static void set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void set_nodelay(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

static int bind_loopback_listener(int port, int *out_port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    set_nonblock(fd);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0) {
        close(fd);
        return -1;
    }

    socklen_t alen = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) == 0 && out_port) {
        *out_port = (int)ntohs(addr.sin_port);
    }
    return fd;
}

static int write_nonblock_all(int fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return (sent == 0) ? 0 : -1; /* 0 = clean drop; -1 = partial frame! */
        } else {
            return -2; /* disconnected */
        }
    }
    return 1;
}

static void handle_http_request(http_client_t *c) {
    if (!strstr(c->req_buf, "\r\n\r\n")) return;

    /* Check for WebSocket upgrade on GET /ws */
    if (strncasecmp(c->req_buf, "GET /ws", 7) == 0) {
        const char *key_hdr = NULL;
        const char *p = c->req_buf;
        while (*p) {
            if (strncasecmp(p, "Sec-WebSocket-Key:", 18) == 0) {
                key_hdr = p + 18;
                break;
            }
            const char *nl = strstr(p, "\r\n");
            if (!nl) break;
            p = nl + 2;
        }

        if (key_hdr) {
            while (*key_hdr == ' ' || *key_hdr == '\t') key_hdr++;
            char key_val[128];
            size_t klen = 0;
            while (key_hdr[klen] && key_hdr[klen] != '\r' && key_hdr[klen] != '\n' &&
                   key_hdr[klen] != ' ' && klen + 1 < sizeof(key_val)) {
                key_val[klen] = key_hdr[klen];
                klen++;
            }
            key_val[klen] = '\0';

            char combined[256];
            int clen = snprintf(combined, sizeof(combined), "%s%s", key_val, WS_MAGIC_GUID);
            uint8_t digest[20];
            sha1_digest((const uint8_t *)combined, (size_t)clen, digest);
            char accept_b64[64];
            kitty_base64_encode(digest, sizeof(digest), accept_b64);

            char resp[256];
            int rlen = snprintf(
                resp,
                sizeof(resp),
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                "Sec-WebSocket-Accept: %s\r\n\r\n",
                accept_b64
            );
            (void)send(c->fd, resp, (size_t)rlen, 0);
            c->is_ws = 1;
            c->req_len = 0;
            return;
        }
    }

    /* Serve the self-contained AudioWorklet HTML player for any HTTP GET. */
    char hdr[256];
    size_t body_len = sizeof(k_player_html) - 1;
    int hlen = snprintf(
        hdr,
        sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        body_len
    );
    (void)send(c->fd, hdr, (size_t)hlen, 0);
    size_t sent = 0;
    while (sent < body_len) {
        ssize_t n = send(c->fd, k_player_html + sent, body_len - sent, 0);
        if (n > 0) sent += (size_t)n;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            fd_set wf;
            FD_ZERO(&wf);
            FD_SET(c->fd, &wf);
            struct timeval tv = {0, 50000};
            if (select(c->fd + 1, NULL, &wf, NULL, &tv) <= 0) break;
        } else {
            break;
        }
    }
    close(c->fd);
    c->fd = -1;
    c->active = 0;
}

static void *srv_thread_main(void *arg) {
    (void)arg;
    while (!g_srv_stop) {
        fd_set rfds;
        FD_ZERO(&rfds);
        int max_fd = -1;

        pthread_mutex_lock(&g_srv_lock);
        if (g_pcm_listen_fd >= 0) {
            FD_SET(g_pcm_listen_fd, &rfds);
            if (g_pcm_listen_fd > max_fd) max_fd = g_pcm_listen_fd;
        }
        if (g_ws_listen_fd >= 0) {
            FD_SET(g_ws_listen_fd, &rfds);
            if (g_ws_listen_fd > max_fd) max_fd = g_ws_listen_fd;
        }
        for (int i = 0; i < MAX_AUDIO_CLIENTS; i++) {
            if (g_http_clients[i].active && g_http_clients[i].fd >= 0) {
                FD_SET(g_http_clients[i].fd, &rfds);
                if (g_http_clients[i].fd > max_fd) max_fd = g_http_clients[i].fd;
            }
        }
        pthread_mutex_unlock(&g_srv_lock);

        struct timeval tv = {0, 50000}; /* 50 ms tick for clean shutdown */
        int rc = (max_fd >= 0) ? select(max_fd + 1, &rfds, NULL, NULL, &tv) : 0;
        if (rc <= 0) continue;

        pthread_mutex_lock(&g_srv_lock);
        if (g_pcm_listen_fd >= 0 && FD_ISSET(g_pcm_listen_fd, &rfds)) {
            int cfd = accept(g_pcm_listen_fd, NULL, NULL);
            if (cfd >= 0) {
                set_nonblock(cfd);
                set_nodelay(cfd);
                int placed = 0;
                for (int i = 0; i < MAX_AUDIO_CLIENTS; i++) {
                    if (!g_pcm_clients[i].active) {
                        g_pcm_clients[i].fd = cfd;
                        g_pcm_clients[i].active = 1;
                        placed = 1;
                        break;
                    }
                }
                if (!placed) close(cfd);
            }
        }

        if (g_ws_listen_fd >= 0 && FD_ISSET(g_ws_listen_fd, &rfds)) {
            int cfd = accept(g_ws_listen_fd, NULL, NULL);
            if (cfd >= 0) {
                set_nonblock(cfd);
                set_nodelay(cfd);
                int placed = 0;
                for (int i = 0; i < MAX_AUDIO_CLIENTS; i++) {
                    if (!g_http_clients[i].active) {
                        memset(&g_http_clients[i], 0, sizeof(g_http_clients[i]));
                        g_http_clients[i].fd = cfd;
                        g_http_clients[i].active = 1;
                        placed = 1;
                        break;
                    }
                }
                if (!placed) close(cfd);
            }
        }

        for (int i = 0; i < MAX_AUDIO_CLIENTS; i++) {
            http_client_t *c = &g_http_clients[i];
            if (!c->active || c->fd < 0 || !FD_ISSET(c->fd, &rfds)) continue;

            if (!c->is_ws) {
                ssize_t n = recv(
                    c->fd,
                    c->req_buf + c->req_len,
                    sizeof(c->req_buf) - 1 - c->req_len,
                    0
                );
                if (n > 0) {
                    c->req_len += (size_t)n;
                    c->req_buf[c->req_len] = '\0';
                    handle_http_request(c);
                } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    close(c->fd);
                    c->fd = -1;
                    c->active = 0;
                }
            } else {
                /* Drain client frames (pings/close); close on EOF or close opcode 0x8. */
                uint8_t tmp[128];
                ssize_t n = recv(c->fd, tmp, sizeof(tmp), 0);
                if (n == 0 || (n > 0 && (tmp[0] & 0x0F) == 0x08) ||
                    (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    close(c->fd);
                    c->fd = -1;
                    c->active = 0;
                }
            }
        }
        pthread_mutex_unlock(&g_srv_lock);
    }
    return NULL;
}

int rex_audio_srv_start(const rex_audio_srv_config_t *cfg) {
    if (!cfg) return -1;
    signal(SIGPIPE, SIG_IGN);

    pthread_mutex_lock(&g_srv_lock);
    memset(g_pcm_clients, 0, sizeof(g_pcm_clients));
    memset(g_http_clients, 0, sizeof(g_http_clients));
    g_bound_pcm_port = 0;
    g_bound_ws_port = 0;
    g_seq = 0;
    g_chunks_sent = 0;
    g_client_drops = 0;

    if (cfg->pcm_port > 0) {
        g_pcm_listen_fd = bind_loopback_listener(cfg->pcm_port, &g_bound_pcm_port);
        if (g_pcm_listen_fd < 0) {
            pthread_mutex_unlock(&g_srv_lock);
            return -1;
        }
    }
    if (cfg->ws_port > 0) {
        g_ws_listen_fd = bind_loopback_listener(cfg->ws_port, &g_bound_ws_port);
        if (g_ws_listen_fd < 0) {
            if (g_pcm_listen_fd >= 0) { close(g_pcm_listen_fd); g_pcm_listen_fd = -1; }
            g_bound_pcm_port = 0;
            pthread_mutex_unlock(&g_srv_lock);
            return -1;
        }
    }
    pthread_mutex_unlock(&g_srv_lock);

    if (g_pcm_listen_fd >= 0 || g_ws_listen_fd >= 0) {
        g_srv_stop = 0;
        if (pthread_create(&g_srv_thread, NULL, srv_thread_main, NULL) == 0) {
            g_srv_running = 1;
        }
    }
    return 0;
}

void rex_audio_srv_stop(void) {
    if (g_srv_running) {
        g_srv_stop = 1;
        pthread_join(g_srv_thread, NULL);
        g_srv_running = 0;
    }

    pthread_mutex_lock(&g_srv_lock);
    if (g_pcm_listen_fd >= 0) { close(g_pcm_listen_fd); g_pcm_listen_fd = -1; }
    if (g_ws_listen_fd >= 0)  { close(g_ws_listen_fd);  g_ws_listen_fd = -1; }
    for (int i = 0; i < MAX_AUDIO_CLIENTS; i++) {
        if (g_pcm_clients[i].active && g_pcm_clients[i].fd >= 0) {
            close(g_pcm_clients[i].fd);
            g_pcm_clients[i].active = 0;
        }
        if (g_http_clients[i].active && g_http_clients[i].fd >= 0) {
            close(g_http_clients[i].fd);
            g_http_clients[i].active = 0;
        }
    }
    g_bound_pcm_port = 0;
    g_bound_ws_port = 0;
    pthread_mutex_unlock(&g_srv_lock);
}

void rex_audio_srv_push_pcm(const int16_t *pcm_frames, size_t num_frames, void *userdata) {
    (void)userdata;
    if (!pcm_frames || num_frames == 0) return;

    size_t pcm_bytes = num_frames * REX_AUDIO_CHANNELS * 2;
    size_t payload_bytes = 8 + pcm_bytes; /* 4B seq + 4B server_ms + PCM */

    /* Build one RFC 6455 unmasked binary frame (16-bit extended length). */
    uint8_t ws_frame[4 + 8 + REX_AUDIO_CHUNK_BYTES];
    if (payload_bytes > 65535 || payload_bytes > sizeof(ws_frame) - 4) return;

    uint32_t now_ms = (uint32_t)rex_tty_now_ms();
    uint32_t seq;

    pthread_mutex_lock(&g_srv_lock);
    seq = g_seq++;
    ws_frame[0] = 0x82; /* FIN=1, opcode=binary */
    ws_frame[1] = 0x7E; /* unmasked, 16-bit payload length */
    ws_frame[2] = (uint8_t)((payload_bytes >> 8) & 0xFFU);
    ws_frame[3] = (uint8_t)(payload_bytes & 0xFFU);
    memcpy(ws_frame + 4, &seq, 4);
    memcpy(ws_frame + 8, &now_ms, 4);
    memcpy(ws_frame + 12, pcm_frames, pcm_bytes);
    size_t ws_len = 4 + payload_bytes;

    for (int i = 0; i < MAX_AUDIO_CLIENTS; i++) {
        if (!g_pcm_clients[i].active || g_pcm_clients[i].fd < 0) continue;
        int rc = write_nonblock_all(g_pcm_clients[i].fd, (const uint8_t *)pcm_frames, pcm_bytes);
        if (rc == 0) g_client_drops++;
        else if (rc < 0) {
            close(g_pcm_clients[i].fd);
            g_pcm_clients[i].fd = -1;
            g_pcm_clients[i].active = 0;
        }
    }

    for (int i = 0; i < MAX_AUDIO_CLIENTS; i++) {
        if (!g_http_clients[i].active || !g_http_clients[i].is_ws || g_http_clients[i].fd < 0) {
            continue;
        }
        int rc = write_nonblock_all(g_http_clients[i].fd, ws_frame, ws_len);
        if (rc == 0) g_client_drops++;
        else if (rc < 0) {
            /* Partial WS frame or disconnect — close cleanly so framing stays valid. */
            close(g_http_clients[i].fd);
            g_http_clients[i].fd = -1;
            g_http_clients[i].active = 0;
        }
    }

    g_chunks_sent++;
    pthread_mutex_unlock(&g_srv_lock);
}

rex_audio_srv_stats_t rex_audio_srv_get_stats(void) {
    rex_audio_srv_stats_t st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_lock(&g_srv_lock);
    st.pcm_port = g_bound_pcm_port;
    st.ws_port = g_bound_ws_port;
    for (int i = 0; i < MAX_AUDIO_CLIENTS; i++) {
        if (g_pcm_clients[i].active) st.pcm_clients++;
        if (g_http_clients[i].active && g_http_clients[i].is_ws) st.ws_clients++;
    }
    st.chunks_sent = g_chunks_sent;
    st.client_drops = g_client_drops;
    pthread_mutex_unlock(&g_srv_lock);
    return st;
}
