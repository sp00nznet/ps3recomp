/* SPDX-License-Identifier: MIT (see LICENSE) */
/*
 * psnr.c - see psnr.h. The socket is nonblocking after connect; psnr_poll
 * reads whatever has arrived, cuts complete frames into a FIFO, and hands
 * them out one at a time.
 */
/* glibc hides the interface flags used by psnr_discover in strict C mode.
 * Request them here, before any header, without changing the public header. */
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#  define _DEFAULT_SOURCE 1
#endif
#include "psnr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#  if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#    undef _WIN32_WINNT
#    define _WIN32_WINNT 0x0600   /* WSAPoll, GetTickCount64 (MinGW defaults older) */
#  endif
#  define WIN32_LEAN_AND_MEAN
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  ifdef _MSC_VER
#    pragma comment(lib, "ws2_32.lib")
#  endif
   typedef SOCKET sock_t;
#  define BAD_SOCK INVALID_SOCKET
#  define sock_close closesocket
#  define WOULD_BLOCK() (WSAGetLastError() == WSAEWOULDBLOCK)
#  define CONNECT_PENDING() (WSAGetLastError() == WSAEWOULDBLOCK)   /* non-blocking connect in progress */
#  define poll WSAPoll
   typedef WSAPOLLFD pollfd_t;
#else
#  include <sys/socket.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <fcntl.h>
#  include <unistd.h>
#  include <errno.h>
#  include <poll.h>
#  include <ifaddrs.h>
#  include <net/if.h>
   typedef int sock_t;
#  define BAD_SOCK (-1)
#  define sock_close close
#  define WOULD_BLOCK() (errno == EAGAIN || errno == EWOULDBLOCK)
#  define CONNECT_PENDING() (errno == EINPROGRESS)
   typedef struct pollfd pollfd_t;
#endif

#include "../host_socket_send.h"   /* ps3recomp: PS3_NET_HOST_SEND_FLAGS (see README.md) */

#define HEARTBEAT_MS   20000   /* psnr_poll sends a HEARTBEAT after this long without a send (monotonic clock) */
#define RTT_SAMPLES    8       /* timed replies the reported round trip is the smallest of */
#define RTT_PENDING    16      /* requests whose send time is kept until their reply arrives */
#define RTT_MAX_MS     60000   /* the server ignores more; so do we */
#define RTT_MAX_AGE_MS 60000   /* an older sample is not reported (psnr_rtt_ms) */

/* Thread-local storage for psnr_connect_error. */
#if defined(_MSC_VER)
#  define PSNR_TLS __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
#  define PSNR_TLS __thread
#else
#  define PSNR_TLS _Thread_local
#endif

static uint64_t now_ms(void)
{
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

typedef struct node { psnr_msg m; struct node* next; } node;

struct psnr_client {
    sock_t   s;
    uint32_t next_req;
    uint8_t* rx;          /* bytes received, not yet framed */
    size_t   rx_len, rx_cap;
    node    *head, *tail; /* framed messages waiting for psnr_poll */
    size_t   q_n, q_bytes; /* how many are queued and the bytes of their data (PSNR_MAX_QUEUED_*) */
    uint64_t last_send;                   /* now_ms() of the last completed send */
    int      dead;
    uint32_t user_id, token;              /* from HELLO_ACK; UDP probes carry them */
    int      relay;                       /* HELLO_ACK: the server relays */
    int      pass_hint;                   /* HELLO_ACK flag bit 3 */
    uint8_t  server_ip[4], local_ip[4];   /* the TCP connection's two ends */
    uint16_t server_port;
    uint16_t rtt[RTT_SAMPLES];            /* round trips of recent replies, in ms */
    uint64_t rtt_at[RTT_SAMPLES];         /* now_ms() when each was taken; older than RTT_MAX_AGE_MS is not reported */
    int      rtt_n, rtt_next;
    struct { uint32_t req; uint64_t t; } pend[RTT_PENDING];   /* send times of requests awaiting a reply, slot req % RTT_PENDING */
    int      report_rtt;                  /* send the smallest in HEARTBEAT; off until psnr_report_rtt(c, 1) */
    int      dead_reason;                 /* enum psnr_dead_reason, set with dead */
    int      dead_os_err;                 /* the OS error at that point, 0 if none */
};

static int os_error(void)
{
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

/* The first failure sticks: a client is dead once, with the reason of the first thing that broke. */
static void mark_dead(psnr_client* c, int reason, int os_err)
{
    if (c->dead) return;
    c->dead = 1;
    c->dead_reason = reason;
    c->dead_os_err = os_err;
}

/* limit_ms: how long this write may wait for writability (PSNR_SEND_TIMEOUT_MS, or less inside a connect budget). */
static int send_all(psnr_client* c, const uint8_t* p, size_t n, uint64_t limit_ms)
{
    uint64_t t0 = 0;   /* when the socket first refused data in this call */
    while (n) {
        int k = send(c->s, (const char*)p, (int)n, PS3_NET_HOST_SEND_FLAGS);
        if (k < 0) {
            pollfd_t pf;
            uint64_t waited, rest;
            if (!WOULD_BLOCK()) { mark_dead(c, PSNR_DEAD_IO_ERROR, os_error()); return -1; }
            if (!t0) t0 = now_ms();
            waited = now_ms() - t0;
            if (waited >= limit_ms) { mark_dead(c, PSNR_DEAD_SEND_TIMEOUT, 0); return -1; }
            rest = limit_ms - waited;
            pf.fd = c->s; pf.events = POLLOUT; pf.revents = 0;
            poll(&pf, 1, (int)(rest < 1000 ? rest : 1000));
            continue;
        }
        p += k;
        n -= (size_t)k;
    }
    c->last_send = now_ms();
    return 0;
}

/* Send a request. limit_ms bounds each write's wait (see send_all). timed: keep the send time, so the reply, whenever
 * psnr_poll or psnr_call reads it, gives a round-trip sample; HEARTBEAT has no reply and is not timed. */
static uint32_t send_req(psnr_client* c, uint8_t type, const void* body, uint32_t len, uint64_t limit_ms, int timed)
{
    uint8_t hdr[7];
    uint64_t t0 = now_ms();   /* before the send, so the round trip includes any wait to write */
    if (c->dead || len > 0xFFFF - 4) return 0;
    if (++c->next_req == 0) c->next_req = 1;   /* 0 means "push" */
    hdr[0] = type;
    psnr_put16(hdr + 1, (uint16_t)(len + 4));
    psnr_put32(hdr + 3, c->next_req);
    if (send_all(c, hdr, 7, limit_ms) || (len && send_all(c, (const uint8_t*)body, len, limit_ms))) return 0;
    if (timed) {
        c->pend[c->next_req % RTT_PENDING].req = c->next_req;
        c->pend[c->next_req % RTT_PENDING].t = t0;
    }
    return c->next_req;
}

uint32_t psnr_send(psnr_client* c, uint8_t type, const void* body, uint32_t len)
{
    if (!c) return 0;
    return send_req(c, type, body, len, PSNR_SEND_TIMEOUT_MS, 1);
}

/* A reply to req was framed: if its request was timed, keep the round trip as a sample. */
static void rtt_reply(psnr_client* c, uint32_t req)
{
    int slot = (int)(req % RTT_PENDING);
    uint64_t now, ms;
    if (!req || c->pend[slot].req != req) return;
    now = now_ms();
    ms = now - c->pend[slot].t;
    c->pend[slot].req = 0;
    if (ms > RTT_MAX_MS) return;
    c->rtt[c->rtt_next] = (uint16_t)ms;
    c->rtt_at[c->rtt_next] = now;
    c->rtt_next = (c->rtt_next + 1) % RTT_SAMPLES;
    if (c->rtt_n < RTT_SAMPLES) c->rtt_n++;
}

/* Pull what the socket has and frame it. -1 once the connection is gone. */
static int pump(psnr_client* c)
{
    size_t got = 0;   /* bytes read from the socket in this call (PSNR_PUMP_MAX_BYTES) */
    for (;;) {
        if (got >= PSNR_PUMP_MAX_BYTES) break;
        if (c->rx_cap - c->rx_len < 4096) {
            size_t cap = c->rx_cap ? c->rx_cap * 2 : 8192;
            uint8_t* grown = (uint8_t*)realloc(c->rx, cap);
            if (!grown) { mark_dead(c, PSNR_DEAD_NOMEM, os_error()); break; }
            c->rx = grown;
            c->rx_cap = cap;
        }
        int k = recv(c->s, (char*)c->rx + c->rx_len, (int)(c->rx_cap - c->rx_len), 0);
        if (k == 0) { mark_dead(c, PSNR_DEAD_PEER_CLOSED, 0); break; }
        if (k < 0) {
            if (!WOULD_BLOCK()) mark_dead(c, PSNR_DEAD_IO_ERROR, os_error());
            break;
        }
        c->rx_len += (size_t)k;
        got += (size_t)k;
    }

    size_t off = 0;
    while (c->rx_len - off >= 3) {
        uint8_t  type = c->rx[off];
        uint16_t n = psnr_get16(c->rx + off + 1);
        if (c->rx_len - off < 3u + n) break;
        const uint8_t* p = c->rx + off + 3;

        /* Replies (0x8x, 0x9x, 0xBx) start with the request id; pushes (0xAx) don't. */
        int has_req = (type & 0xF0) != 0xA0;
        if (has_req && n < 4) {   /* a reply with no request id is damaged: drop it, do not pass it off as a push */
            off += 3u + n;
            continue;
        }
        if (c->q_n >= PSNR_MAX_QUEUED_MSGS || c->q_bytes + (has_req ? n - 4u : n) > PSNR_MAX_QUEUED_BYTES) { mark_dead(c, PSNR_DEAD_QUEUE_FULL, 0); break; }
        node* nd = (node*)calloc(1, sizeof(node));
        if (!nd) { mark_dead(c, PSNR_DEAD_NOMEM, os_error()); break; }
        if (has_req) { nd->m.req = psnr_get32(p); p += 4; n -= 4; rtt_reply(c, nd->m.req); }
        nd->m.type = type;
        nd->m.len = n;
        nd->m.data = (uint8_t*)malloc(n ? n : 1);
        if (!nd->m.data) { mark_dead(c, PSNR_DEAD_NOMEM, os_error()); free(nd); break; }
        memcpy(nd->m.data, p, n);
        if (c->tail) c->tail->next = nd; else c->head = nd;
        c->tail = nd;
        c->q_n++;
        c->q_bytes += n;
        off += 3u + psnr_get16(c->rx + off + 1);
    }
    memmove(c->rx, c->rx + off, c->rx_len - off);
    c->rx_len -= off;
    return c->dead ? -1 : 0;
}

static int take(psnr_client* c, psnr_msg* out, uint32_t want_req)
{
    node *prev = NULL, *nd = c->head;
    for (; nd; prev = nd, nd = nd->next)
        if (!want_req || nd->m.req == want_req) break;
    if (!nd) return 0;
    if (prev) prev->next = nd->next; else c->head = nd->next;
    if (c->tail == nd) c->tail = prev;
    *out = nd->m;
    c->q_n--;
    c->q_bytes -= nd->m.len;
    free(nd);
    return 1;
}

int psnr_rtt_ms(const psnr_client* c)
{
    int i, best = -1;
    uint64_t now;
    if (!c) return -1;
    now = now_ms();
    for (i = 0; i < c->rtt_n; i++)
        if (now - c->rtt_at[i] <= RTT_MAX_AGE_MS && (best < 0 || c->rtt[i] < best)) best = c->rtt[i];
    return best;
}

void psnr_report_rtt(psnr_client* c, int on)
{
    if (!c) return;
    c->report_rtt = on != 0;
}

uint32_t psnr_heartbeat(psnr_client* c)
{
    uint8_t body[2];
    int ms;
    if (!c) return 0;
    ms = c->report_rtt ? psnr_rtt_ms(c) : -1;
    if (ms < 0 && !(c->report_rtt && c->rtt_n > 0))
        return send_req(c, PSNR_HEARTBEAT, NULL, 0, PSNR_SEND_TIMEOUT_MS, 0);   /* as before: no body */
    /* Reporting, but every sample is older than RTT_MAX_AGE_MS: 0xFFFF, "unknown", so the server stops showing the old one. */
    psnr_put16(body, (uint16_t)(ms < 0 ? 0xFFFF : ms));
    return send_req(c, PSNR_HEARTBEAT, body, sizeof(body), PSNR_SEND_TIMEOUT_MS, 0);
}

int psnr_poll(psnr_client* c, psnr_msg* out)
{
    if (!c || !out) return -1;
    if (!c->dead && now_ms() - c->last_send >= HEARTBEAT_MS)
        psnr_heartbeat(c);
    if (!c->dead) pump(c);
    if (take(c, out, 0)) return 1;
    return c->dead ? -1 : 0;
}

/* docs/protocol.md 4.1 and 4.2. Zero leaves raw calls with no documented reply type alone
 * (HEARTBEAT has no reply, and callers can try requests from a newer server). */
static const uint8_t reply_type[256] = {
    [PSNR_HELLO]              = PSNR_HELLO_ACK,
    [PSNR_PEER_AUTH]          = PSNR_OK,
    [PSNR_GET_CAPS]           = PSNR_CAPS,
    [PSNR_AUTH]               = PSNR_OK,
    [PSNR_SET_COMPAT_KEY]     = PSNR_OK,
    [PSNR_CREATE_ROOM]        = PSNR_ROOM_JOINED,
    [PSNR_SEARCH_ROOMS]       = PSNR_ROOM_LIST,
    [PSNR_JOIN_ROOM]          = PSNR_ROOM_JOINED,
    [PSNR_LEAVE_ROOM]         = PSNR_OK,
    [PSNR_SET_ROOM_DATA]      = PSNR_OK,
    [PSNR_ROOM_MESSAGE]       = PSNR_OK,
    [PSNR_KICK_MEMBER]        = PSNR_OK,
    [PSNR_SET_ROOM_ACCESS]    = PSNR_ROOM_ACCESS,
    [PSNR_JOIN_BY_CODE]       = PSNR_ROOM_JOINED,
    [PSNR_GET_ROOM_ACCESS]    = PSNR_ROOM_ACCESS,
    [PSNR_SET_MEMBER_DATA]    = PSNR_OK,
    [PSNR_GET_ROOMS_EXTERNAL] = PSNR_ROOMS_EXTERNAL,
    [PSNR_GET_USERS]          = PSNR_USERS,
    [PSNR_SEND_INVITE]        = PSNR_OK,
    [PSNR_RECORD_SCORE]       = PSNR_SCORE_RECORDED,
    [PSNR_GET_RANKING]        = PSNR_RANKING,
    [PSNR_GET_RANKING_BY_ID]  = PSNR_RANKING,
    [PSNR_STREAM_CONNECT]     = PSNR_STREAM_READY,
    [PSNR_STREAM_ACCEPT]      = PSNR_STREAM_READY,
};

/* psnr_call, and the HELLO of psnr_connect_timeout. deadline 0: each write waits up to PSNR_SEND_TIMEOUT_MS and the
 * reply wait of timeout_ms starts once the request has been sent (see psnr.h). deadline nonzero: one budget, so the
 * writes and the reply wait all end by it (timeout_ms is then ignored). */
static int call_impl(psnr_client* c, uint8_t type, const void* body, uint32_t len,
                     psnr_msg* reply, int timeout_ms, uint64_t deadline)
{
    uint64_t limit = PSNR_SEND_TIMEOUT_MS, end;
    uint32_t req;
    if (deadline) {
        uint64_t now = now_ms();
        if (now >= deadline) return 0;
        if (deadline - now < limit) limit = deadline - now;
    }
    req = send_req(c, type, body, len, limit, 1);   /* the reply, read by pump, is a round-trip sample */
    if (!req) return -1;
    end = deadline ? deadline : now_ms() + (uint64_t)timeout_ms;
    for (;;) {
        pollfd_t pf;
        if (!c->dead) pump(c);
        if (take(c, reply, req)) {
            uint8_t want = reply_type[type];
            if (want && reply->type != PSNR_ERROR && reply->type != want) {
                psnr_msg_free(reply);
                return PSNR_AUTH_E_REPLY;
            }
            return 1;
        }
        if (c->dead) return -1;
        if (now_ms() >= end) return 0;
        pf.fd = c->s; pf.events = POLLIN; pf.revents = 0;
        poll(&pf, 1, 10);
    }
}

int psnr_call(psnr_client* c, uint8_t type, const void* body, uint32_t len,
              psnr_msg* reply, int timeout_ms)
{
    if (!c || !reply) return -1;
    return call_impl(c, type, body, len, reply, timeout_ms, 0);
}

void psnr_msg_free(psnr_msg* m)
{
    if (!m) return;
    free(m->data);
    m->data = NULL;
}

/* Per thread, so two threads that connect at once each read their own (see psnr_connect_error). */
static PSNR_TLS int s_connect_error;
/* Process-wide, not locked: set before the first connect (psnr.h, psnr_set_connect_policy). */
static psnr_connect_policy_fn s_policy;
static void* s_policy_user;

void psnr_set_connect_policy(psnr_connect_policy_fn fn, void* user)
{
    s_policy = fn;
    s_policy_user = user;
}

/* 1 if the host's policy (if any) allows a connection to ip:port. */
static int policy_allows(int purpose, const char* host, const uint8_t ip[4], uint16_t port)
{
    return !s_policy || s_policy(s_policy_user, purpose, host, ip, port) != 0;
}

static void set_nonblock(sock_t s)
{
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
}

/* Milliseconds left until deadline, 0 once it has passed. */
static int remaining_ms(uint64_t deadline)
{
    uint64_t now = now_ms();
    return now < deadline ? (int)(deadline - now) : 0;
}

/* Connect within the caller's monotonic deadline, retrying interrupted waits
 * without restarting its budget. A negative timeout waits indefinitely. The
 * socket is left non-blocking; 0 means connected. */
static int connect_bounded(sock_t s, const struct addrinfo* ai, uint64_t deadline, int timeout_ms)
{
    pollfd_t pf;
    int err = 0;
    socklen_t el = sizeof(err);
    set_nonblock(s);
    if (connect(s, ai->ai_addr, (int)ai->ai_addrlen) == 0) return 0;
    if (!CONNECT_PENDING()) return -1;
    pf.fd = s; pf.events = POLLOUT; pf.revents = 0;
    for (;;) {
        int wait = timeout_ms < 0 ? -1 : remaining_ms(deadline);
        int r;
        if (wait == 0) return -1;
        r = poll(&pf, 1, wait);
        if (r > 0) break;
        if (r == 0) return -1;
#ifdef _WIN32
        if (WSAGetLastError() != WSAEINTR) return -1;
#else
        if (errno != EINTR) return -1;
#endif
    }
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &el) != 0 || err) return -1;
    return 0;
}

/* timeout_ms < 0 is psnr_connect: the blocking connect it has always made, then the 5 s HELLO
 * wait. Otherwise the connect, the HELLO write and the HELLO wait share the one budget of timeout_ms. */
static psnr_client* connect_impl(const char* host, uint16_t port,
                                 const char* comm_id, const char* online_id, uint16_t p2p_port,
                                 uint32_t* out_user_id, uint8_t out_public_ip[4], int timeout_ms)
{
    struct addrinfo hints, *res = NULL, *ai;
    char portstr[8];
    sock_t s = BAD_SOCK;
    int denied = 0, tried = 0;
    uint64_t deadline = now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);

    s_connect_error = 0;   /* this thread's, for this attempt only */
    /* The wire fields are 12 and 16 bytes: refuse a longer name instead of cutting it. */
    if (!host || !comm_id || !online_id || strlen(comm_id) > PSNR_COMM_ID_MAX || strlen(online_id) > PSNR_ONLINE_ID_MAX) return NULL;

#ifdef _WIN32
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
#endif
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof(portstr), "%u", port);
    if (getaddrinfo(host, portstr, &hints, &res) != 0) return NULL;
    for (ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_family == AF_INET) {
            const uint8_t* ipb = (const uint8_t*)&((const struct sockaddr_in*)ai->ai_addr)->sin_addr;
            if (!policy_allows(PSNR_PURPOSE_SERVER, host, ipb, port)) { denied = 1; continue; }
        }
        tried = 1;
        s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == BAD_SOCK) continue;
        if (timeout_ms < 0 ? connect(s, ai->ai_addr, (int)ai->ai_addrlen) == 0
                           : connect_bounded(s, ai, deadline, timeout_ms) == 0) break;
        sock_close(s);
        s = BAD_SOCK;
    }
    freeaddrinfo(res);
    if (s == BAD_SOCK) {
        if (denied && !tried) s_connect_error = PSNR_E_POLICY;
        return NULL;
    }

    {   /* small request/reply frames: don't let Nagle sit on them */
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
    }
    set_nonblock(s);

    psnr_client* c = (psnr_client*)calloc(1, sizeof(psnr_client));
    if (!c) { sock_close(s); return NULL; }
    c->s = s;
    {   /* UDP goes to the same server address and port; the local end is
         * this machine's address on the way to the server, for peers on the
         * same network. */
        struct sockaddr_in a;
        socklen_t n = sizeof(a);
        if (getpeername(s, (struct sockaddr*)&a, &n) == 0) {
            memcpy(c->server_ip, &a.sin_addr, 4);
            c->server_port = ntohs(a.sin_port);
        }
        n = sizeof(a);
        if (getsockname(s, (struct sockaddr*)&a, &n) == 0) memcpy(c->local_ip, &a.sin_addr, 4);
    }

    /* HELLO: comm_id [12] | online_id [16] | p2p_port u16 */
    uint8_t hello[30] = {0};
    memcpy(hello, comm_id, strlen(comm_id));
    memcpy(hello + 12, online_id, strlen(online_id));
    psnr_put16(hello + 28, p2p_port);
    psnr_msg ack;
    if (call_impl(c, PSNR_HELLO, hello, sizeof(hello), &ack, 5000, timeout_ms < 0 ? 0 : deadline) != 1) {
        psnr_close(c);
        return NULL;
    }
    int ok = ack.type == PSNR_HELLO_ACK && ack.len >= 8;
    s_connect_error = (ack.type == PSNR_ERROR && ack.len >= 4) ? (int)psnr_get32(ack.data) : 0;
    if (ok) c->user_id = psnr_get32(ack.data);
    if (ok && ack.len >= 12) c->token = psnr_get32(ack.data + 8);
    if (ok && ack.len >= 13) c->relay = ack.data[12] & 1;
    if (ok && ack.len >= 13) c->pass_hint = (ack.data[12] >> 3) & 1;
    if (ok && out_user_id) *out_user_id = psnr_get32(ack.data);
    if (ok && out_public_ip) memcpy(out_public_ip, ack.data + 4, 4);
    psnr_msg_free(&ack);
    if (!ok) { psnr_close(c); return NULL; }
    return c;
}

psnr_client* psnr_connect(const char* host, uint16_t port,
                          const char* comm_id, const char* online_id, uint16_t p2p_port,
                          uint32_t* out_user_id, uint8_t out_public_ip[4])
{
    return connect_impl(host, port, comm_id, online_id, p2p_port, out_user_id, out_public_ip, -1);
}

psnr_client* psnr_connect_timeout(const char* host, uint16_t port,
                                  const char* comm_id, const char* online_id, uint16_t p2p_port,
                                  uint32_t* out_user_id, uint8_t out_public_ip[4], int timeout_ms)
{
    if (timeout_ms <= 0) { s_connect_error = 0; return NULL; }
    return connect_impl(host, port, comm_id, online_id, p2p_port, out_user_id, out_public_ip, timeout_ms);
}

void psnr_server_addr(const psnr_client* c, uint8_t ip[4], uint16_t* port)
{
    if (!c) {   /* 0.0.0.0:0 */
        if (ip) memset(ip, 0, 4);
        if (port) *port = 0;
        return;
    }
    memcpy(ip, c->server_ip, 4);
    *port = c->server_port;
}

void psnr_probe_packet(const psnr_client* c, uint8_t out[PSNR_UDP_PROBE_LEN])
{
    if (!c) return;
    memcpy(out, "PSNR", 4);
    out[4] = 0x01;
    psnr_put32(out + 5, c->user_id);
    psnr_put32(out + 9, c->token);
    memcpy(out + 13, c->local_ip, 4);
}

void psnr_punch_packet(const psnr_client* c, uint8_t out[PSNR_UDP_PUNCH_LEN])
{
    if (!c) return;
    memcpy(out, "PSNR", 4);
    out[4] = 0x02;
    psnr_put32(out + 5, c->user_id);
}

int psnr_is_control(const void* buf, size_t len)
{
    return len >= 5 && memcmp(buf, "PSNR", 4) == 0;
}

int psnr_probe_reply(const void* buf, size_t len, uint8_t ip[4], uint16_t* port)
{
    const uint8_t* p = (const uint8_t*)buf;
    if (len < 11 || !psnr_is_control(p, len) || p[4] != 0x81) return 0;
    memcpy(ip, p + 5, 4);
    *port = psnr_get16(p + 9);
    return 1;
}

int psnr_pass_hint(const psnr_client* c)
{
    return c ? c->pass_hint : 0;
}

/* Translate a failed psnr_call for the helpers that return PSNR_AUTH_E_* codes. */
static int call_error(int r)
{
    if (r == 0) return PSNR_AUTH_E_TIMEOUT;
    if (r == PSNR_AUTH_E_REPLY) return r;
    return PSNR_AUTH_E_IO;
}

int psnr_auth(psnr_client* c, const void* pass, size_t len, int timeout_ms)
{
    psnr_msg m;
    uint8_t* body;
    volatile uint8_t* w;
    size_t i;
    int r, rc;
    if (!c || !pass || len == 0 || len > PSNR_PASS_MAX || timeout_ms <= 0) return PSNR_AUTH_E_ARG;
    if (c->dead) return PSNR_AUTH_E_IO;
    body = (uint8_t*)malloc(3 + len);
    if (!body) return PSNR_AUTH_E_NOMEM;
    body[0] = 1;                                   /* version 1: a bearer pass */
    psnr_put16(body + 1, (uint16_t)len);
    memcpy(body + 3, pass, len);
    r = psnr_call(c, PSNR_AUTH, body, (uint32_t)(3 + len), &m, timeout_ms);
    w = body;                                      /* wipe our copy; volatile so it is not optimised away */
    for (i = 0; i < 3 + len; i++) w[i] = 0;
    free(body);
    if (r != 1) return call_error(r);
    if (m.type == PSNR_OK) {
        if (m.len == 4) c->token = psnr_get32(m.data);   /* connect mode only; else keep the HELLO token */
        rc = PSNR_AUTH_OK;
    } else if (m.type == PSNR_ERROR && m.len >= 4 && psnr_get32(m.data) != 0 && psnr_get32(m.data) <= 0x7FFFFFFFu) {
        rc = (int)psnr_get32(m.data);
    } else {
        rc = PSNR_AUTH_E_REPLY;
    }
    psnr_msg_free(&m);
    return rc;
}

int psnr_set_compat_key(psnr_client* c, const char* key, int timeout_ms)
{
    uint8_t body[2 + PSNR_COMPAT_KEY_MAX];
    psnr_msg m;
    size_t i, len;
    int r, rc;
    if (!c || !key || timeout_ms <= 0) return PSNR_AUTH_E_ARG;
    for (len = 0; key[len] && len <= PSNR_COMPAT_KEY_MAX; len++) {
        if ((unsigned char)key[len] < 0x21 || (unsigned char)key[len] > 0x7E) return PSNR_AUTH_E_ARG;
    }
    if (len == 0 || len > PSNR_COMPAT_KEY_MAX) return PSNR_AUTH_E_ARG;
    if (c->dead) return PSNR_AUTH_E_IO;
    psnr_put16(body, (uint16_t)len);
    for (i = 0; i < len; i++) body[2 + i] = (uint8_t)key[i];
    r = psnr_call(c, PSNR_SET_COMPAT_KEY, body, (uint32_t)(2 + len), &m, timeout_ms);
    if (r != 1) return call_error(r);
    if (m.type == PSNR_OK) {
        rc = 0;
    } else if (m.type == PSNR_ERROR && m.len >= 4 && psnr_get32(m.data) != 0 && psnr_get32(m.data) <= 0x7FFFFFFFu) {
        rc = (int)psnr_get32(m.data);
    } else {
        rc = PSNR_AUTH_E_REPLY;
    }
    psnr_msg_free(&m);
    return rc;
}

int psnr_relay_available(const psnr_client* c)
{
    return c ? c->relay : 0;
}

/* "PSNR" 03 | from u32 | token u32 | to u32 | payload. The len bound comes
 * first, so 17 + len cannot wrap around. */
size_t psnr_relay_wrap(const psnr_client* c, uint32_t to_user, const void* payload, size_t len,
                       uint8_t* out, size_t cap)
{
    if (!c || len > PSNR_RELAY_MAX_PAYLOAD || cap < 17 + len) return 0;
    memcpy(out, "PSNR", 4);
    out[4] = 0x03;
    psnr_put32(out + 5, c->user_id);
    psnr_put32(out + 9, c->token);
    psnr_put32(out + 13, to_user);
    memcpy(out + 17, payload, len);
    return 17 + len;
}

/* from the server: "PSNR" 03 | from u32 | payload */
int psnr_relay_unwrap(const void* buf, size_t len, uint32_t* from_user,
                      const uint8_t** payload, size_t* payload_len)
{
    const uint8_t* p = (const uint8_t*)buf;
    if (len < 9 || !psnr_is_control(p, len) || p[4] != 0x03) return 0;
    *from_user = psnr_get32(p + 5);
    *payload = p + 9;
    *payload_len = len - 9;
    return 1;
}

/* psnr_relay_unwrap for a datagram read from the P2P socket: 0 unless it came
 * from the server's UDP address, so a room member can't send a forged sender. */
int psnr_relay_unwrap_from(const psnr_client* c, const uint8_t src_ip[4], uint16_t src_port,
                           const void* buf, size_t len, uint32_t* from_user,
                           const uint8_t** payload, size_t* payload_len)
{
    if (!c || !src_ip || src_port != c->server_port || memcmp(src_ip, c->server_ip, 4) != 0) return 0;
    return psnr_relay_unwrap(buf, len, from_user, payload, payload_len);
}

/* Transfer a setup frame on a non-blocking relay leg. Every wait and every
 * fragment shares the same deadline; a partial reply cannot restart it. */
static int stream_transfer(sock_t s, uint8_t* p, size_t n, int sending,
                            uint64_t deadline, int timeout_ms)
{
    while (n) {
        pollfd_t pf;
        int k, wait;
        if (timeout_ms >= 0 && !remaining_ms(deadline)) return -1;
        k = sending ? send(s, (const char*)p, (int)n, PS3_NET_HOST_SEND_FLAGS) : recv(s, (char*)p, (int)n, 0);
        if (k == 0) return -1;
        if (k > 0) { p += k; n -= (size_t)k; continue; }
#ifdef _WIN32
        if (WSAGetLastError() == WSAEINTR) continue;
#else
        if (errno == EINTR) continue;
#endif
        if (!WOULD_BLOCK()) return -1;
        wait = timeout_ms < 0 ? -1 : remaining_ms(deadline);
        if (wait == 0) return -1;
        pf.fd = s; pf.events = sending ? POLLOUT : POLLIN; pf.revents = 0;
        k = poll(&pf, 1, wait);
        if (k == 0) return -1;
        if (k < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEINTR) continue;
#else
            if (errno == EINTR) continue;
#endif
            return -1;
        }
    }
    return 0;
}

/* READY ends framing. Read just the echoed request id, leaving any raw bytes for the caller. */
static int stream_ready(sock_t s, uint8_t type, uint32_t req, uint64_t deadline, int timeout_ms)
{
    uint8_t hdr[3], id[4];
    if (stream_transfer(s, hdr, sizeof(hdr), 0, deadline, timeout_ms) != 0) return 0;
    if (hdr[0] != reply_type[type] || psnr_get16(hdr + 1) != sizeof(id)) return 0;
    if (stream_transfer(s, id, sizeof(id), 0, deadline, timeout_ms) != 0) return 0;
    return psnr_get32(id) == req;
}

/* A relay leg: a fresh connection to the server whose first message is
 * STREAM_CONNECT or STREAM_ACCEPT, returned once the server says READY. */
static int64_t stream_leg(const psnr_client* c, uint8_t type, const uint8_t* body, uint16_t len,
                          int timeout_ms)
{
    struct sockaddr_in a;
    struct addrinfo ai;
    uint8_t f[64];
    const uint32_t req = 1;
    uint64_t deadline;
    int one = 1;
    sock_t s;
    if (!policy_allows(PSNR_PURPOSE_STREAM, NULL, c->server_ip, c->server_port)) return -1;
    deadline = now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);
    s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == BAD_SOCK) return -1;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    memcpy(&a.sin_addr, c->server_ip, 4);
    a.sin_port = htons(c->server_port);
    memset(&ai, 0, sizeof(ai));
    ai.ai_addr = (struct sockaddr*)&a;
    ai.ai_addrlen = sizeof(a);
    if (connect_bounded(s, &ai, deadline, timeout_ms) != 0) goto fail;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));

    f[0] = type;
    psnr_put16(f + 1, (uint16_t)(4 + len));
    psnr_put32(f + 3, req);
    memcpy(f + 7, body, len);
    if (stream_transfer(s, f, 7u + len, 1, deadline, timeout_ms) != 0) goto fail;

    if (!stream_ready(s, type, req, deadline, timeout_ms)) goto fail;
    /* The caller owns a blocking raw stream after setup, as before. */
#ifdef _WIN32
    { u_long nb = 0; if (ioctlsocket(s, FIONBIO, &nb) != 0) goto fail; }
#else
    { int flags = fcntl(s, F_GETFL, 0); if (flags < 0 || fcntl(s, F_SETFL, flags & ~O_NONBLOCK) != 0) goto fail; }
#endif
    return (int64_t)s;
fail:
    sock_close(s);
    return -1;
}

int64_t psnr_stream_connect(const psnr_client* c, uint32_t to_user, uint16_t vport, int timeout_ms)
{
    uint8_t b[14];
    if (!c) return -1;
    psnr_put32(b, c->user_id);
    psnr_put32(b + 4, c->token);
    psnr_put32(b + 8, to_user);
    psnr_put16(b + 12, vport);
    return stream_leg(c, PSNR_STREAM_CONNECT, b, sizeof(b), timeout_ms);
}

int64_t psnr_stream_accept(const psnr_client* c, uint32_t stream_id, int timeout_ms)
{
    uint8_t b[12];
    if (!c) return -1;
    psnr_put32(b, c->user_id);
    psnr_put32(b + 4, c->token);
    psnr_put32(b + 8, stream_id);
    return stream_leg(c, PSNR_STREAM_ACCEPT, b, sizeof(b), timeout_ms);
}

/* Per thread: the last connect this thread made (see s_connect_error). */
int psnr_connect_error(void)
{
    return s_connect_error;
}

void psnr_close(psnr_client* c)
{
    psnr_msg m;
    if (!c) return;
    sock_close(c->s);
    c->dead = 1;
    while (take(c, &m, 0)) psnr_msg_free(&m);
    free(c->rx);
    free(c);
}

int psnr_dead_reason(const psnr_client* c)
{
    return c && c->dead ? c->dead_reason : PSNR_DEAD_NONE;
}

int psnr_last_os_error(const psnr_client* c)
{
    return c ? c->dead_os_err : 0;
}

/* LAN discovery (docs/api.md, "LAN discovery"). */
#define DISC_REQ_LEN   64
#define DISC_REPLY_LEN 52
#define DISC_MAX_DEST  32

static uint32_t disc_nonce(void)
{
    static volatile long counter;   /* atomic: two threads may discover at once */
    uint32_t v = 0, n;
#ifdef _WIN32
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    v = (uint32_t)q.QuadPart ^ (uint32_t)GetCurrentProcessId() << 16;
#else
    FILE* f = fopen("/dev/urandom", "rb");
    if (f) {
        if (fread(&v, sizeof(v), 1, f) != 1) v = 0;
        fclose(f);
    }
    if (!v) v = (uint32_t)getpid() << 16;
#endif
    v ^= (uint32_t)now_ms() * 2654435761u;
#ifdef _WIN32
    n = (uint32_t)InterlockedIncrement(&counter);
#else
    n = (uint32_t)__atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED);
#endif
    return v ^ (n * 40503u);
}

/* Fill the given printable-ASCII, NUL-terminated string from a NUL-padded field. */
static void disc_text(char* dst, const uint8_t* src, size_t n)
{
    size_t i;
    for (i = 0; i < n && src[i]; i++)
        dst[i] = (src[i] >= 0x20 && src[i] < 0x7f) ? (char)src[i] : '?';
    dst[i] = 0;
}

/* Probes every address in dests (IPv4, host order) at port, then collects replies.
 * Not in psnr.h: the public psnr_discover builds the broadcast list and calls
 * this; test_psnr.c calls it directly with a loopback address. */
int psnr_discover_to(uint16_t port, int timeout_ms, psnr_found* out, int max,
                     const uint32_t* dests, int ndests);
int psnr_discover_to(uint16_t port, int timeout_ms, psnr_found* out, int max,
                     const uint32_t* dests, int ndests)
{
    uint8_t req[DISC_REQ_LEN] = {0}, buf[128];
    uint32_t nonce = disc_nonce();
    uint64_t deadline;
    sock_t s;
    int one = 1, sent = 0, found = 0, i;

    if (!out || max <= 0) return -1;
    if (timeout_ms < 0) timeout_ms = 0;
#ifdef _WIN32
    { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); }
#endif
    s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == BAD_SOCK) return -1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&one, sizeof(one));

    memcpy(req, "PSNR", 4);
    req[4] = 0x04;
    psnr_put32(req + 5, nonce);
    for (i = 0; i < ndests; i++) {
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(dests[i]);
        if (sendto(s, (const char*)req, DISC_REQ_LEN, 0, (struct sockaddr*)&a, sizeof(a)) == DISC_REQ_LEN) sent++;
    }
    if (!sent) { sock_close(s); return -1; }

    deadline = now_ms() + (uint64_t)timeout_ms;
    while (found < max) {
        uint64_t now = now_ms();
        pollfd_t pf;
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int r, k;
        if (now >= deadline) break;
        pf.fd = s;
        pf.events = POLLIN;
        pf.revents = 0;
        r = poll(&pf, 1, (int)(deadline - now));
        if (r < 0) {
#ifndef _WIN32
            if (errno == EINTR) continue;
#endif
            found = -1;
            break;
        }
        if (r == 0) break;
        r = (int)recvfrom(s, (char*)buf, sizeof(buf), 0, (struct sockaddr*)&from, &fl);
        if (r != DISC_REPLY_LEN || memcmp(buf, "PSNR", 4) != 0 || buf[4] != 0x84 ||
            psnr_get32(buf + 5) != nonce)
            continue;
        {
            psnr_found f;
            memset(&f, 0, sizeof(f));
            memcpy(f.ip, &from.sin_addr, 4);
            f.tcp_port = psnr_get16(buf + 9);
            f.udp_port = psnr_get16(buf + 11);
            f.relay = buf[13] & 1;
            f.players = psnr_get16(buf + 14);
            disc_text(f.name, buf + 16, 24);
            disc_text(f.version, buf + 40, 12);
            for (k = 0; k < found; k++)
                if (memcmp(out[k].ip, f.ip, 4) == 0 && out[k].tcp_port == f.tcp_port) break;
            if (k == found) out[found++] = f;
        }
    }
    sock_close(s);
    return found;
}

int psnr_discover(uint16_t port, int timeout_ms, psnr_found* out, int max)
{
    uint32_t dests[DISC_MAX_DEST];
    int n = 0;
    dests[n++] = 0xffffffffu;
#ifndef _WIN32
    {   /* each IPv4 interface's directed broadcast; Windows uses 255.255.255.255 only */
        struct ifaddrs *ifa, *p;
        if (getifaddrs(&ifa) == 0) {
            for (p = ifa; p; p = p->ifa_next) {
                uint32_t d;
                int k;
                if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET || !p->ifa_broadaddr) continue;
                if ((p->ifa_flags & (IFF_BROADCAST | IFF_UP)) != (IFF_BROADCAST | IFF_UP)) continue;
                d = ntohl(((struct sockaddr_in*)p->ifa_broadaddr)->sin_addr.s_addr);
                if (!d) continue;
                for (k = 0; k < n && dests[k] != d; k++) {}
                if (k == n && n < DISC_MAX_DEST) dests[n++] = d;
            }
            freeifaddrs(ifa);
        }
    }
#endif
    return psnr_discover_to(port ? port : 36100, timeout_ms, out, max, dests, n);
}

/* ---- payload decoders --------------------------------------------------- */

/* Length of the well-formed UTF-8 sequence of a non-ASCII character at p[0] within n bytes, or 0 (RFC 3629: no overlong
 * forms, no surrogates, nothing above U+10FFFF, no sequence cut by the end of the field). */
static size_t utf8_len(const uint8_t* p, size_t n)
{
    size_t len, i;
    uint8_t lo = 0x80, hi = 0xBF;
    if (p[0] >= 0xC2 && p[0] <= 0xDF) len = 2;
    else if (p[0] >= 0xE0 && p[0] <= 0xEF) { len = 3; if (p[0] == 0xE0) lo = 0xA0; if (p[0] == 0xED) hi = 0x9F; }
    else if (p[0] >= 0xF0 && p[0] <= 0xF4) { len = 4; if (p[0] == 0xF0) lo = 0x90; if (p[0] == 0xF4) hi = 0x8F; }
    else return 0;
    if (len > n) return 0;
    if (p[1] < lo || p[1] > hi) return 0;
    for (i = 2; i < len; i++) if (p[i] < 0x80 || p[i] > 0xBF) return 0;
    return len;
}

/* A fixed 16-byte name: cut at the first NUL, keep well-formed UTF-8, and replace ASCII control bytes (0x00-0x1F, 0x7F)
 * and every byte of a malformed sequence with '?', as the Python and Go clients do. The result never grows. */
static void copy_name(char out[PSNR_ONLINE_ID_MAX + 1], const uint8_t* p)
{
    size_t n = 0, i = 0, k;
    while (n < PSNR_ONLINE_ID_MAX && p[n]) n++;
    while (i < n) {
        if (p[i] < 0x80) {
            out[i] = (p[i] < 0x20 || p[i] == 0x7F) ? '?' : (char)p[i];
            i++;
        } else if ((k = utf8_len(p + i, n - i)) != 0) {
            memcpy(out + i, p + i, k);
            i += k;
        } else {
            out[i++] = '?';
        }
    }
    out[n] = 0;
}

/* A u16-length blob at p within len bytes: 1 and the pointers on success. */
static int take_blob(const uint8_t* p, size_t len, const uint8_t** data, uint16_t* n, size_t* used)
{
    if (len < 2) return 0;
    *n = psnr_get16(p);
    if (len - 2 < *n) return 0;
    *data = p + 2;
    *used = 2u + *n;
    return 1;
}

int psnr_caps_parse(const psnr_msg* m, psnr_caps* out)
{
    size_t used;
    if (!m || !out || m->type != PSNR_CAPS || m->len < 4) return 0;
    if (!take_blob(m->data + 4, m->len - 4, &out->version, &out->version_len, &used)) return 0;
    if (used != m->len - 4) return 0;
    out->bits = psnr_get32(m->data);
    return 1;
}

int psnr_notice_parse(const psnr_msg* m, psnr_notice* out)
{
    size_t used;
    if (!m || !out || m->type != PSNR_NOTICE || m->len < 4) return 0;
    if (!take_blob(m->data + 4, m->len - 4, &out->text, &out->text_len, &used)) return 0;
    if (used != m->len - 4 || out->text_len == 0 || out->text_len > PSNR_NOTICE_MAX) return 0;
    out->seconds = psnr_get32(m->data);
    return 1;
}

int psnr_member_parse(const uint8_t* p, size_t len, psnr_member* out, size_t* used)
{
    size_t b;
    if (len < 29) return 0;
    out->member_id = psnr_get16(p);
    out->user_id = psnr_get32(p + 2);
    copy_name(out->online_id, p + 6);
    memcpy(out->ip, p + 22, 4);
    out->p2p_port = psnr_get16(p + 26);
    out->owner = p[28];
    if (!take_blob(p + 29, len - 29, &out->data, &out->data_len, &b)) return 0;
    if (used) *used = 29 + b;
    return 1;
}

int psnr_member_next(psnr_cursor* c, psnr_member* out)
{
    size_t used;
    if (c->count == 0 || !psnr_member_parse(c->p, c->left, out, &used)) return 0;
    c->p += used; c->left -= used; c->count--;
    return 1;
}

int psnr_room_joined_parse(const psnr_msg* m, psnr_room_joined* out)
{
    const uint8_t* p;
    size_t len, b;
    psnr_cursor probe;
    psnr_member mb;
    if (!m || !out || m->type != PSNR_ROOM_JOINED || m->len < 17) return 0;
    p = m->data;
    len = m->len;
    out->room_id = psnr_get64(p);
    out->my_member = psnr_get16(p + 8);
    out->owner = psnr_get16(p + 10);
    out->max = p[12];
    out->flags = psnr_get32(p + 13);
    p += 17; len -= 17;
    if (!take_blob(p, len, &out->external, &out->external_len, &b)) return 0;
    p += b; len -= b;
    if (!take_blob(p, len, &out->internal, &out->internal_len, &b)) return 0;
    p += b; len -= b;
    if (len < 1) return 0;
    out->members.count = p[0];
    out->members.p = p + 1;
    out->members.left = len - 1;
    probe = out->members;               /* every member must parse, and nothing may trail */
    while (probe.count) if (!psnr_member_next(&probe, &mb)) return 0;
    return probe.left == 0;
}

int psnr_room_list_parse(const psnr_msg* m, psnr_cursor* c, uint16_t* total)
{
    psnr_cursor probe;
    psnr_room r;
    if (!m || !c || m->type != PSNR_ROOM_LIST || m->len < 4) return 0;
    if (total) *total = psnr_get16(m->data);
    c->count = psnr_get16(m->data + 2);
    c->p = m->data + 4;
    c->left = m->len - 4;
    probe = *c;
    while (probe.count) if (!psnr_room_next(&probe, &r)) return 0;
    return probe.left == 0;
}

int psnr_room_next(psnr_cursor* c, psnr_room* out)
{
    size_t b;
    if (c->count == 0 || c->left < 30) return 0;
    if (!take_blob(c->p + 30, c->left - 30, &out->external, &out->external_len, &b)) return 0;
    out->room_id = psnr_get64(c->p);
    copy_name(out->owner, c->p + 8);
    out->cur = c->p[24];
    out->max = c->p[25];
    out->flags = psnr_get32(c->p + 26);
    c->p += 30 + b; c->left -= 30 + b; c->count--;
    return 1;
}

int psnr_set_member_data(psnr_client* c, uint64_t room_id, const void* data, uint16_t len, int timeout_ms)
{
    uint8_t* body;
    psnr_msg m;
    int r, rc;
    if (!c || (!data && len) || len > PSNR_MEMBER_DATA_MAX || timeout_ms <= 0) return PSNR_AUTH_E_ARG;
    if (c->dead) return PSNR_AUTH_E_IO;
    body = (uint8_t*)malloc(10u + len);
    if (!body) return PSNR_AUTH_E_NOMEM;
    psnr_put64(body, room_id);
    psnr_put16(body + 8, len);
    if (len) memcpy(body + 10, data, len);
    r = psnr_call(c, PSNR_SET_MEMBER_DATA, body, 10u + len, &m, timeout_ms);
    free(body);
    if (r != 1) return call_error(r);
    if (m.type == PSNR_OK) {
        rc = 0;
    } else if (m.type == PSNR_ERROR && m.len >= 4 && psnr_get32(m.data) != 0 && psnr_get32(m.data) <= 0x7FFFFFFFu) {
        rc = (int)psnr_get32(m.data);
    } else {
        rc = PSNR_AUTH_E_REPLY;
    }
    psnr_msg_free(&m);
    return rc;
}

int psnr_member_data_parse(const psnr_msg* m, psnr_member_data* out)
{
    size_t used;
    if (!m || !out || m->type != PSNR_MEMBER_DATA || m->len < 10) return 0;
    if (!take_blob(m->data + 10, m->len - 10, &out->data, &out->data_len, &used)) return 0;
    if (used != m->len - 10) return 0;
    out->room_id = psnr_get64(m->data);
    out->member_id = psnr_get16(m->data + 8);
    return 1;
}

int psnr_room_access_parse(const psnr_msg* m, psnr_room_access* out)
{
    size_t i;
    if (!m || !out || m->type != PSNR_ROOM_ACCESS || m->len != 1u + PSNR_ROOM_CODE_LEN) return 0;
    if (m->data[0] > 1) return 0;
    for (i = 0; i < PSNR_ROOM_CODE_LEN; i++) {
        uint8_t b = m->data[1 + i];
        if (m->data[0] == 0 ? b != 0 : b == 0) return 0;   /* a public room has no code; an invite-only room has all 8 symbols */
    }
    out->mode = m->data[0];
    for (i = 0; i < PSNR_ROOM_CODE_LEN; i++) {
        uint8_t b = m->data[1 + i];
        out->code[i] = (b >= 0x21 && b <= 0x7E) ? (char)b : (b ? '?' : 0);
    }
    out->code[PSNR_ROOM_CODE_LEN] = 0;
    return 1;
}

int psnr_score_recorded_parse(const psnr_msg* m, uint32_t* rank)
{
    if (!m || !rank || m->type != PSNR_SCORE_RECORDED || m->len != 4 || psnr_get32(m->data) == 0) return 0;
    *rank = psnr_get32(m->data);
    return 1;
}

int psnr_stream_ready_parse(const psnr_msg* m)
{
    return m && m->type == PSNR_STREAM_READY && m->len == 0;
}

int psnr_member_joined_parse(const psnr_msg* m, psnr_member_joined* out)
{
    size_t used;
    if (!m || !out || m->type != PSNR_MEMBER_JOINED || m->len < 8) return 0;
    if (!psnr_member_parse(m->data + 8, m->len - 8, &out->member, &used) || used != m->len - 8) return 0;
    out->room_id = psnr_get64(m->data);
    return 1;
}

int psnr_member_left_parse(const psnr_msg* m, psnr_member_left* out)
{
    if (!m || !out || m->type != PSNR_MEMBER_LEFT || m->len != 12) return 0;
    out->room_id = psnr_get64(m->data);
    out->member_id = psnr_get16(m->data + 8);
    out->owner = psnr_get16(m->data + 10);
    return 1;
}

int psnr_room_data_parse(const psnr_msg* m, psnr_room_data* out)
{
    size_t used;
    if (!m || !out || m->type != PSNR_ROOM_DATA || m->len < 11 || m->data[8] > PSNR_ROOM_DATA_FLAGS) return 0;
    if (!take_blob(m->data + 9, m->len - 9, &out->data, &out->data_len, &used) || used != m->len - 9) return 0;
    if (m->data[8] == PSNR_ROOM_DATA_FLAGS && out->data_len != 4) return 0;
    out->room_id = psnr_get64(m->data);
    out->which = m->data[8];
    return 1;
}

int psnr_room_msg_parse(const psnr_msg* m, psnr_room_msg* out)
{
    size_t used;
    if (!m || !out || m->type != PSNR_ROOM_MSG || m->len < 14) return 0;
    if (!take_blob(m->data + 12, m->len - 12, &out->data, &out->data_len, &used) || used != m->len - 12) return 0;
    out->room_id = psnr_get64(m->data);
    out->from = psnr_get16(m->data + 8);
    out->to = psnr_get16(m->data + 10);
    return 1;
}

int psnr_kicked_parse(const psnr_msg* m, uint64_t* room_id)
{
    if (!m || !room_id || m->type != PSNR_KICKED || m->len != 8) return 0;
    *room_id = psnr_get64(m->data);
    return 1;
}

int psnr_route_parse(const psnr_msg* m, psnr_route* out)
{
    if (!m || !out || m->type != PSNR_ROUTE || m->len != 13) return 0;
    out->room_id = psnr_get64(m->data);
    out->user = psnr_get32(m->data + 8);
    out->flags = m->data[12];
    return 1;
}

int psnr_peer_key_parse(const psnr_msg* m, psnr_peer_key* out)
{
    if (!m || !out || m->type != PSNR_PEER_KEY || m->len != 12u + PSNR_PEER_PUSH_KEY_LEN) return 0;
    out->room_id = psnr_get64(m->data);
    out->user = psnr_get32(m->data + 8);
    memcpy(out->key, m->data + 12, PSNR_PEER_PUSH_KEY_LEN);
    return 1;
}

int psnr_stream_offer_parse(const psnr_msg* m, psnr_stream_offer* out)
{
    if (!m || !out || m->type != PSNR_STREAM_OFFER || m->len != 10) return 0;
    out->stream_id = psnr_get32(m->data);
    out->from_user = psnr_get32(m->data + 4);
    out->vport = psnr_get16(m->data + 8);
    return 1;
}

int psnr_send_invite(psnr_client* c, const char* to, uint64_t room_id,
                     const void* subject, uint16_t subject_len,
                     const void* body, uint16_t body_len,
                     const void* data, uint16_t data_len, int timeout_ms)
{
    uint8_t* msg;
    size_t n, at, to_len;
    psnr_msg m;
    int r, rc;
    if (!c || !to || timeout_ms <= 0) return PSNR_AUTH_E_ARG;
    to_len = strlen(to);
    if (to_len == 0 || to_len > PSNR_ONLINE_ID_MAX) return PSNR_AUTH_E_ARG;
    if ((!subject && subject_len) || (!body && body_len) || (!data && data_len)) return PSNR_AUTH_E_ARG;
    if (subject_len > PSNR_INVITE_SUBJECT_MAX || body_len > PSNR_INVITE_BODY_MAX || data_len > PSNR_INVITE_DATA_MAX) return PSNR_AUTH_E_ARG;
    if (c->dead) return PSNR_AUTH_E_IO;
    n = 16u + 8u + 3u * 2u + subject_len + body_len + data_len;
    msg = (uint8_t*)calloc(1, n);
    if (!msg) return PSNR_AUTH_E_NOMEM;
    memcpy(msg, to, to_len);                    /* the rest of the 16 bytes stays NUL */
    psnr_put64(msg + 16, room_id);
    at = 24;
    psnr_put16(msg + at, subject_len);
    if (subject_len) memcpy(msg + at + 2, subject, subject_len);
    at += 2u + subject_len;
    psnr_put16(msg + at, body_len);
    if (body_len) memcpy(msg + at + 2, body, body_len);
    at += 2u + body_len;
    psnr_put16(msg + at, data_len);
    if (data_len) memcpy(msg + at + 2, data, data_len);
    r = psnr_call(c, PSNR_SEND_INVITE, msg, (uint32_t)n, &m, timeout_ms);
    free(msg);
    if (r != 1) return call_error(r);
    if (m.type == PSNR_OK) {
        rc = 0;
    } else if (m.type == PSNR_ERROR && m.len >= 4 && psnr_get32(m.data) != 0 && psnr_get32(m.data) <= 0x7FFFFFFFu) {
        rc = (int)psnr_get32(m.data);
    } else {
        rc = PSNR_AUTH_E_REPLY;
    }
    psnr_msg_free(&m);
    return rc;
}

int psnr_invite_parse(const psnr_msg* m, psnr_invite* out)
{
    size_t at, used;
    if (!m || !out || m->type != PSNR_INVITE || m->len < 24) return 0;
    copy_name(out->from, m->data);
    out->room_id = psnr_get64(m->data + 16);
    at = 24;
    if (!take_blob(m->data + at, m->len - at, &out->subject, &out->subject_len, &used)) return 0;
    at += used;
    if (!take_blob(m->data + at, m->len - at, &out->body, &out->body_len, &used)) return 0;
    at += used;
    if (!take_blob(m->data + at, m->len - at, &out->data, &out->data_len, &used)) return 0;
    at += used;
    if (at != m->len) return 0;
    if (out->subject_len > PSNR_INVITE_SUBJECT_MAX || out->body_len > PSNR_INVITE_BODY_MAX || out->data_len > PSNR_INVITE_DATA_MAX) return 0;
    return 1;
}

int psnr_rooms_external_parse(const psnr_msg* m, psnr_cursor* c)
{
    psnr_cursor probe;
    psnr_room_external r;
    if (!m || !c || m->type != PSNR_ROOMS_EXTERNAL || m->len < 1) return 0;
    c->count = m->data[0];
    c->p = m->data + 1;
    c->left = m->len - 1;
    probe = *c;
    while (probe.count) if (!psnr_room_external_next(&probe, &r)) return 0;
    return probe.left == 0;
}

int psnr_room_external_next(psnr_cursor* c, psnr_room_external* out)
{
    size_t b;
    if (c->count == 0 || c->left < 9 || c->p[8] > 1) return 0;
    memset(out, 0, sizeof *out);
    out->room_id = psnr_get64(c->p);
    out->found = c->p[8];
    if (!out->found) {
        c->p += 9; c->left -= 9; c->count--;
        return 1;
    }
    if (c->left < 9 + 24) return 0;
    if (!take_blob(c->p + 9 + 22, c->left - 9 - 22, &out->room.external, &out->room.external_len, &b)) return 0;
    out->room.room_id = out->room_id;
    copy_name(out->room.owner, c->p + 9);
    out->room.cur = c->p[9 + 16];
    out->room.max = c->p[9 + 17];
    out->room.flags = psnr_get32(c->p + 9 + 18);
    c->p += 9 + 22 + b; c->left -= 9 + 22 + b; c->count--;
    return 1;
}

int psnr_users_parse(const psnr_msg* m, psnr_cursor* c)
{
    if (!m || !c || m->type != PSNR_USERS || m->len == 0 || m->len % 18 != 0) return 0;
    c->count = (uint32_t)(m->len / 18);
    c->p = m->data;
    c->left = m->len;
    return 1;
}

int psnr_users_room_parse(const psnr_msg* m, psnr_cursor* c)
{
    if (!m || !c || m->type != PSNR_USERS || m->len == 0 || m->len % 26 != 0) return 0;
    c->count = (uint32_t)(m->len / 26);
    c->p = m->data;
    c->left = m->len;
    return 1;
}

int psnr_users_parse_count(const psnr_msg* m, uint8_t requested, int with_room, psnr_cursor* c)
{
    psnr_cursor rows;
    if (!c || requested == 0 || requested > 20) return 0;
    if (!(with_room ? psnr_users_room_parse(m, &rows) : psnr_users_parse(m, &rows))) return 0;
    if (rows.count != requested) return 0;
    *c = rows;
    return 1;
}

int psnr_user_room_next(psnr_cursor* c, psnr_user_room* out)
{
    if (c->count == 0 || c->left < 26 || c->p[16] > 1) return 0;
    copy_name(out->user.online_id, c->p);
    out->user.online = c->p[16];
    out->user.in_room_count = c->p[17];
    out->room_id = psnr_get64(c->p + 18);
    c->p += 26; c->left -= 26; c->count--;
    return 1;
}

int psnr_user_next(psnr_cursor* c, psnr_user* out)
{
    if (c->count == 0 || c->left < 18 || c->p[16] > 1) return 0;
    copy_name(out->online_id, c->p);
    out->online = c->p[16];
    out->in_room_count = c->p[17];
    c->p += 18; c->left -= 18; c->count--;
    return 1;
}

int psnr_ranking_parse(const psnr_msg* m, psnr_cursor* c, uint32_t* total)
{
    psnr_cursor probe;
    psnr_rank r;
    if (!m || !c || m->type != PSNR_RANKING || m->len < 6) return 0;
    if (total) *total = psnr_get32(m->data);
    c->count = psnr_get16(m->data + 4);
    c->p = m->data + 6;
    c->left = m->len - 6;
    probe = *c;
    while (probe.count) if (!psnr_rank_next(&probe, &r)) return 0;
    return probe.left == 0;
}

int psnr_rank_next(psnr_cursor* c, psnr_rank* out)
{
    size_t b;
    if (c->count == 0 || c->left < 28) return 0;
    if (!take_blob(c->p + 28, c->left - 28, &out->comment, &out->comment_len, &b)) return 0;
    if (c->left - 28 - b < 8) return 0;
    out->rank = psnr_get32(c->p);
    copy_name(out->online_id, c->p + 4);
    out->score = (int64_t)psnr_get64(c->p + 20);
    out->recorded_unix = psnr_get64(c->p + 28 + b);
    c->p += 36 + b; c->left -= 36 + b; c->count--;
    return 1;
}

/* ---- what the desktop app gives a game on Play: PSNR_SERVER, PSNR_TITLE, PSNR_ROOM ---- */

static int env_digit(char c) { return c >= '0' && c <= '9'; }

/* n decimal digits without a sign or leading zero, from 1 to limit. 1 and *out set, or 0. */
static int env_number(const char* s, size_t n, uint64_t limit, uint64_t* out)
{
    uint64_t v = 0;
    size_t i;
    if (n == 0 || s[0] == '0') return 0;
    for (i = 0; i < n; i++) {
        uint64_t d = (uint64_t)(s[i] - '0');
        if (!env_digit(s[i]) || v > (limit - d) / 10) return 0;
        v = v * 10 + d;
    }
    *out = v;
    return 1;
}

/* Plain dotted decimal: four numbers from 0 to 255, no leading zeros. */
static int env_ipv4(const char* s, size_t n)
{
    size_t i = 0;
    int part;
    for (part = 0; part < 4; part++) {
        size_t start = i;
        uint64_t v;
        if (part > 0) {
            if (i >= n || s[i] != '.') return 0;
            start = ++i;
        }
        while (i < n && env_digit(s[i])) i++;
        if (i == start) return 0;
        if (!(i - start == 1 && s[start] == '0') && !env_number(s + start, i - start, 255, &v)) return 0;
    }
    return i == n;
}

/* ASCII lower case; anything else unchanged (no locale). */
static char env_lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

static int env_all(const char* s, size_t n, const char* set)
{
    size_t i;
    if (n == 0) return 0;
    for (i = 0; i < n; i++) if (!strchr(set, env_lower(s[i]))) return 0;
    return 1;
}

/* A label some resolvers read as a number, in either case: 0x.., 0o.., 0b.. or a leading 0 then octal digits (the
 * app's numberInOtherForm, which it applies after folding the name to lower case, on labels of a-z, 0-9 and -). */
static int env_number_label(const char* s, size_t n)
{
    char b;
    if (n < 2 || s[0] != '0') return 0;
    b = env_lower(s[1]);
    if (b == 'x') return env_all(s + 2, n - 2, "0123456789abcdef");
    if (b == 'o') return env_all(s + 2, n - 2, "01234567");
    if (b == 'b') return env_all(s + 2, n - 2, "01");
    return env_all(s + 1, n - 1, "01234567");
}

/* A host name as the app checks it, in either case: no trailing dot, at most PSNR_HOST_MAX bytes. */
static int env_name(const char* s, size_t n)
{
    size_t i = 0;
    if (n == 0 || n > PSNR_HOST_MAX) return 0;
    while (i <= n) {
        size_t start = i, len;
        while (i < n && s[i] != '.') {
            char c = env_lower(s[i]);
            if (!((c >= 'a' && c <= 'z') || env_digit(c) || c == '-')) return 0;
            i++;
        }
        len = i - start;
        if (len == 0 || len > 63 || s[start] == '-' || s[i - 1] == '-' || env_number_label(s + start, len)) return 0;
        if (i == n) {   /* the last label starts with a letter */
            char c = env_lower(s[start]);
            return c >= 'a' && c <= 'z';
        }
        i++;
    }
    return 0;
}

int psnr_server_parse(const char* s, char* host, size_t host_size, uint16_t* port)
{
    const char* colon;
    size_t n, i;
    uint64_t p = PSNR_DEFAULT_PORT;
    if (!s || !*s) return 0;
    colon = strchr(s, ':');
    n = colon ? (size_t)(colon - s) : strlen(s);
    if (colon && !env_number(colon + 1, strlen(colon + 1), 65535, &p)) return -1;   /* also a second ':' */
    if (!env_ipv4(s, n) && !env_name(s, n)) return -1;
    if (!host || !port || n >= host_size) return -1;
    for (i = 0; i < n; i++) host[i] = env_lower(s[i]);   /* the app's form: a host name in lower case */
    host[n] = '\0';
    *port = (uint16_t)p;
    return 1;
}

int psnr_title_parse(const char* s, char title[PSNR_TITLE_ID_LEN + 1])
{
    int i;
    if (!s || !*s) return 0;
    for (i = 0; i < PSNR_TITLE_ID_LEN; i++) {
        char c = s[i];
        int ok = i < 4 ? (c >= 'A' && c <= 'Z') : i == 9 ? c == '_' : env_digit(c);
        if (!ok) return -1;   /* also the NUL of a value that is too short */
    }
    if (s[PSNR_TITLE_ID_LEN] != '\0' || !title) return -1;
    memcpy(title, s, PSNR_TITLE_ID_LEN + 1);
    return 1;
}

int psnr_room_parse(const char* s, uint32_t* room)
{
    uint64_t v;
    if (!s || !*s) return 0;
    if (!env_number(s, strlen(s), 0xFFFFFFFFu, &v) || !room) return -1;
    *room = (uint32_t)v;
    return 1;
}

int psnr_room_parse64(const char* s, uint64_t* room)
{
    uint64_t v;
    if (!s || !*s) return 0;
    if (!env_number(s, strlen(s), PSNR_ROOM_MAX, &v) || !room) return -1;
    *room = v;
    return 1;
}

/* getenv is deprecated in MSVC's CRT in favour of _dupenv_s; the value is copied out at once. */
static const char* env_get(const char* name)
{
#ifdef _MSC_VER
#  pragma warning(suppress: 4996)
#endif
    return getenv(name);
}

int psnr_env_server(char* host, size_t host_size, uint16_t* port)
{
    return psnr_server_parse(env_get("PSNR_SERVER"), host, host_size, port);
}

int psnr_env_title(char title[PSNR_TITLE_ID_LEN + 1])
{
    return psnr_title_parse(env_get("PSNR_TITLE"), title);
}

int psnr_env_room(uint32_t* room)
{
    return psnr_room_parse(env_get("PSNR_ROOM"), room);
}

int psnr_env_room64(uint64_t* room)
{
    return psnr_room_parse64(env_get("PSNR_ROOM"), room);
}
