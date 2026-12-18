#define _POSIX_C_SOURCE 200809L
#include "frame.h"
#include "transport.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include "os.h"
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <unistd.h>
#endif
#include "monotime.h"

enum { PORT = 39471, COUNT = 20, WAIT_MS = 300 };

static void fail(const char *what)
{
    perror(what);
    exit(1);
}

static int64_t now_us(void)
{
    uint64_t ns = wb_monotonic_ns();
    if (!ns)
        fail("monotonic clock");
    return (int64_t)(ns / 1000u);
}

// Numeric IPv4 or IPv6 (fe80::1%en0 works); the unspecified address is refused.
static socklen_t address(const char *ip, int port, struct sockaddr_storage *out)
{
    char service[8];
    snprintf(service, sizeof service, "%d", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
    bool ok = !getaddrinfo(ip, service, &hints, &res) && res &&
              (size_t)res->ai_addrlen <= sizeof *out; // socklen_t is signed on Cygwin
    socklen_t len = ok ? (socklen_t)res->ai_addrlen : 0;
    if (ok) {
        memset(out, 0, sizeof *out);
        memcpy(out, res->ai_addr, len);
        struct sockaddr_in v4;
        struct sockaddr_in6 v6;
        memcpy(&v4, out, sizeof v4); // copies, not casts: strict aliasing
        memcpy(&v6, out, sizeof v6);
        if (out->ss_family == AF_INET)
            ok = v4.sin_addr.s_addr != 0;
        else
            // Not IN6_IS_ADDR_UNSPECIFIED: glibc < 2.18 needs s6_addr32 for it.
            ok = out->ss_family == AF_INET6 &&
                 memcmp(&v6.sin6_addr, &in6addr_any, sizeof in6addr_any);
    }
    if (res)
        freeaddrinfo(res);
    if (!ok) {
        fprintf(stderr, "expected a specific IPv4 or IPv6 address\n");
        exit(2);
    }
    return len;
}

static int open_peer(bool server, const char *local, const char *peer)
{
    struct sockaddr_storage src, dst;
    socklen_t src_len = address(local, server ? PORT : PORT + 1, &src);
    socklen_t dst_len = address(peer, server ? PORT + 1 : PORT, &dst);
    if (src.ss_family != dst.ss_family) {
        fprintf(stderr, "LOCAL_IP and PEER_IP must be the same family\n");
        exit(2);
    }
    int fd = socket(src.ss_family, SOCK_DGRAM, 0);
    if (fd < 0)
        fail("socket");
    if (bind(fd, (struct sockaddr *)&src, src_len) < 0)
        fail("bind");
    if (connect(fd, (struct sockaddr *)&dst, dst_len) < 0)
        fail("connect");
    return fd;
}

static void transmit(int fd, uint32_t seq, uint32_t ack)
{
    uint8_t buf[WB_HEADER];
    if (!wb_encode(buf, sizeof buf, ack ? WB_PONG : WB_PING, seq, ack))
        abort();
    if (send(fd, buf, sizeof buf, 0) != (ssize_t)sizeof buf)
        fail("send");
}

static bool readable(int fd, int64_t deadline)
{
    struct pollfd p = {fd, POLLIN, 0};
    int64_t left;
    while ((left = deadline - now_us()) > 0) {
        int ready = poll(&p, 1, (int)((left + 999) / 1000));
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            fail("poll");
        return ready > 0;
    }
    return false;
}

static uint32_t receive(int fd, uint32_t ack, int64_t deadline)
{
    // An extra byte exposes truncated, oversized control packets.
    uint8_t buf[WB_HEADER + 1];
    Frame f;
    while (readable(fd, deadline)) {
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n < 0)
            fail("recv");
        if (wb_decode(buf, (size_t)n, &f) && f.ack == ack &&
            f.type == (ack ? WB_PONG : WB_PING) && now_us() <= deadline)
            return f.seq;
    }
    return 0;
}

static int serve(int fd)
{
    int64_t end = now_us() + 15000000;
    puts("ready");
    fflush(stdout);
    for (unsigned i = 1; i <= COUNT; i++) {
        uint32_t seq = receive(fd, 0, end);
        if (!seq)
            return 1;
        transmit(fd, i, seq);
    }
    return 0;
}

static int report(unsigned n, double sum, double max, double delta)
{
    printf("rx=%u/%d loss=%.1f%%", n, COUNT, 100.0 * (COUNT - n) / COUNT);
    if (n)
        printf(" avg=%.3f max=%.3f ms", sum / n, max);
    if (n > 1)
        printf(" jitter=%.3f ms", delta / (n - 1));
    puts("");
    return n == COUNT ? 0 : 1;
}

static int measure(int fd)
{
    unsigned n = 0;
    double sum = 0, prev = 0, delta = 0, max = 0;
    for (unsigned i = 1; i <= COUNT; i++) {
        int64_t start = now_us();
        transmit(fd, i, 0);
        if (receive(fd, i, start + WAIT_MS * 1000)) {
            double ms = (now_us() - start) / 1000.0;
            printf("seq=%u rtt=%.3f ms\n", i, ms);
            if (n)
                delta += ms > prev ? ms - prev : prev - ms;
            n++;
            sum += ms;
            prev = ms;
            if (ms > max)
                max = ms;
        }
        nanosleep(&(struct timespec){0, 100000000}, NULL);
    }
    return report(n, sum, max, delta);
}

enum { PERIOD = 2500, PAYLOAD = 1024, FPS = 1000000 / PERIOD };
enum Loss { CLEAN, RANDOM, BURST };

typedef struct {
    unsigned count, seed, drops;
    enum Loss loss;
} Run;

typedef struct {
    double sum, max, previous, delta;
    unsigned samples, retries, paced;
    int64_t last_send, last_retry;
} Timing;

typedef struct {
    unsigned played, repaired, bad, last;
    int64_t start, finish;
} Playout;

static WbTx tx;
static WbRx rx;

static unsigned number(const char *s, unsigned limit)
{
    unsigned value = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return 0;
        value = value * 10 + (unsigned)(*s - '0');
        if (value > limit)
            return 0;
    }
    return value;
}

// Stateless so the receiver can identify injected losses despite reordering.
static bool dropped(const Run *r, uint32_t seq)
{
    if (seq == 1 || r->loss == CLEAN)
        return false;
    if (r->loss == BURST) {
        unsigned start = 1 + r->seed % 97;
        unsigned pos = (seq - 1) % 100;
        return pos >= start && pos < start + 3;
    }
    uint32_t x = seq + r->seed * UINT32_C(0x9e3779b9);
    x = (x ^ (x >> 16)) * UINT32_C(0x7feb352d);
    x = (x ^ (x >> 15)) * UINT32_C(0x846ca68b);
    return ((x ^ (x >> 16)) % 100) < 3;
}

static bool configure(Run *r, char **args)
{
    unsigned seconds = number(args[1], 120);
    r->seed = number(args[2], 65535);
    if (!seconds || !r->seed)
        return false;
    if (!strcmp(args[0], "clean")) r->loss = CLEAN;
    else if (!strcmp(args[0], "random")) r->loss = RANDOM;
    else if (!strcmp(args[0], "burst")) r->loss = BURST;
    else return false;
    r->count = seconds * FPS;
    for (unsigned i = 1; i <= r->count; i++)
        r->drops += dropped(r, i);
    uint32_t id = (r->seed << 16) | (seconds << 8) | (unsigned)r->loss;
    return wb_init(&tx, &rx, (WbConfig){id, PERIOD, 150000, 4, true, true});
}

static void send_packet(int fd, const WbPacket *p)
{
    ssize_t n = send(fd, p->bytes, p->len, 0);
    if (n != (ssize_t)p->len && !(n < 0 && errno == ECONNREFUSED))
        fail("send"); // ECONNREFUSED: an earlier ICMP, counted as loss
}

static int64_t pace_gap(const Timing *t, int64_t now)
{
    int64_t gap = 0;
    if (t->samples > 1) {
        double jitter = t->delta / (t->samples - 1);
        if (jitter > 0.5)
            gap = 150 + (int64_t)((jitter - 0.5) * 150.0);
    }
    if (t->last_retry && now - t->last_retry < 100000)
        gap += 250;
    return gap > 900 ? 900 : gap;
}

static void send_paced(int fd, const WbPacket *p, Timing *t, bool allow_wait)
{
    int64_t now = now_us();
    int64_t gap = pace_gap(t, now);
    if (allow_wait && gap && t->last_send && now < t->last_send + gap) {
        int64_t wait = t->last_send + gap - now;
        struct timespec pause = {(time_t)(wait / 1000000),
                                 (long)((wait % 1000000) * 1000)};
        nanosleep(&pause, NULL);
        t->paced++;
        now = now_us();
    }
    send_packet(fd, p);
    t->last_send = now;
}

static size_t read_packet(int fd, uint8_t *buf, size_t size)
{
    ssize_t n = recv(fd, buf, size, 0);
    // A stray ICMP port-unreachable (peer not up yet) is a lost packet.
    if (n < 0 && errno != ECONNREFUSED)
        fail("recv");
    return n < 0 ? 0 : (size_t)n;
}

static void fill(uint8_t *bytes, uint32_t seq)
{
    memset(bytes, (int)(seq & 255), PAYLOAD);
    wb_put32(bytes, seq);
}

static bool produce(int fd, const Run *r, int64_t now, Timing *t)
{
    WbPacket data, parity;
    uint8_t payload[PAYLOAD];
    fill(payload, tx.last + 1);
    if (!wb_send(&tx, now, payload, sizeof payload, &data, &parity))
        return false;
    if (!dropped(r, tx.last))
        send_paced(fd, &data, t, false);
    if (parity.len)
        send_paced(fd, &parity, t, true);
    return true;
}

static void feedback(int fd, const Run *r, Timing *t)
{
    uint8_t buf[25];
    if (read_packet(fd, buf, sizeof buf) != 24)
        return;
    uint32_t seq = wb_get32(buf + 8);
    const WbPending *p = &tx.pending[seq % WB_WINDOW];
    uint64_t now = now_us(), age = now - p->sent;
    bool fresh = p->data.seq == seq && !p->retried && age < tx.cfg.budget_us;
    if (!wb_ack(&tx, now, buf, 24) || !fresh || dropped(r, seq))
        return;
    double ms = age / 1000.0;
    if (t->samples)
        t->delta += ms > t->previous ? ms - t->previous : t->previous - ms;
    t->samples++;
    t->sum += ms;
    t->previous = ms;
    if (ms > t->max)
        t->max = ms;
}

static int tx_report(const Run *r, const Timing *t, int64_t elapsed)
{
    printf("tx=%u injected=%u retries=%u paced=%u elapsed_s=%.6f offered_mbps=%.4f samples=%u",
           tx.last, r->drops, t->retries, t->paced, elapsed / 1e6,
           (double)tx.last * PAYLOAD * 8 / elapsed, t->samples);
    if (t->samples)
        printf(" ack_avg_ms=%.3f ack_max_ms=%.3f", t->sum / t->samples, t->max);
    if (t->samples > 1)
        printf(" jitter_ms=%.3f", t->delta / (t->samples - 1));
    puts("");
    return t->samples ? 0 : 1;
}

static int stream(int fd, const Run *r)
{
    Timing t;
    memset(&t, 0, sizeof t); // {0} warns on gcc < 5
    int64_t start = now_us(), last = start;
    while (true) {
        int64_t now = now_us(), due = start + (int64_t)tx.last * PERIOD;
        if (tx.last < r->count && now >= due && produce(fd, r, now, &t))
            last = now;
        if (tx.last == r->count && now - last >= tx.cfg.budget_us)
            return tx_report(r, &t, last - start + PERIOD);
        if (now - last > 1000000)
            return 1;
        WbPacket retry;
        if (wb_retry(&tx, now, &retry)) {
            send_paced(fd, &retry, &t, true);
            t.retries++;
            t.last_retry = now_us();
        }
        if (readable(fd, now + 1000))
            feedback(fd, r, &t);
    }
}

static void deliver(Playout *s, const Run *r, const WbData *d)
{
    uint8_t expected[PAYLOAD];
    fill(expected, d->seq);
    if (d->len != PAYLOAD || memcmp(expected, d->bytes, PAYLOAD)) {
        s->bad++;
        return;
    }
    s->played++;
    s->repaired += dropped(r, d->seq);
}

static bool drain(Playout *s, const Run *r, int64_t now)
{
    while (s->last < r->count) {
        WbData d;
        enum WbResult result = wb_play(&rx, now, &d);
        if (result == WB_WAIT)
            return true;
        if (result == WB_CLOSED || d.seq <= s->last || d.seq > r->count)
            return false;
        s->last = d.seq;
        if (result == WB_PLAY)
            deliver(s, r, &d);
        if (s->last == r->count)
            s->finish = now;
    }
    return true;
}

static int rx_report(const Run *r, Playout *s)
{
    double elapsed = (s->finish - s->start) / 1e6;
    printf("played=%u/%u loss_pct=%.3f injected=%u recovered=%u",
           s->played, r->count, 100.0 * (r->count - s->played) / r->count,
           r->drops, s->repaired);
    if (r->drops)
        printf(" recovery_pct=%.3f", 100.0 * s->repaired / r->drops);
    printf(" elapsed_s=%.6f goodput_mbps=%.4f fec=%u late=%u gaps=%u dup=%u "
           "resyncs=%u outside=%u invalid=%u bad=%u\n",
           elapsed, s->played * (8.0 * PAYLOAD) / (elapsed * 1e6),
           rx.recovered, rx.late, rx.gaps, rx.duplicates, rx.resyncs,
           rx.outside, rx.invalid, s->bad);
    return s->bad || !s->played;
}

static int sink(int fd, const Run *r)
{
    Playout s;
    memset(&s, 0, sizeof s);
    int64_t end = now_us() + 15000000;
    puts("ready");
    fflush(stdout);
    while (now_us() < end) {
        uint8_t buf[WB_MTU + 1];
        if (readable(fd, now_us() + 1000)) {
            size_t n = read_packet(fd, buf, sizeof buf);
            if (n && wb_receive(&rx, now_us(), buf, n) && rx.next && !s.start) {
                s.start = now_us();
                end = s.start + (int64_t)r->count * PERIOD + 500000;
            }
        }
        WbPacket ack;
        if (wb_sack(&rx, now_us(), &ack))
            send_packet(fd, &ack);
        if (!drain(&s, r, now_us()))
            break;
        if (s.finish && now_us() >= s.start + (int64_t)r->count * PERIOD + 200000)
            return rx_report(r, &s);
    }
    fprintf(stderr, "incomplete stream: last=%u expected=%u\n", s.last, r->count);
    return 1;
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    os_main_init(&argc, &argv);
#endif
    bool v2 = argc == 8 && !strcmp(argv[1], "v2");
    char **args = argv + (v2 ? 2 : 1);
    Run run;
    memset(&run, 0, sizeof run);
    if ((!v2 && argc != 4) || (strcmp(args[0], "serve") && strcmp(args[0], "ping")) ||
        (v2 && !configure(&run, args + 3))) {
        fprintf(stderr, "usage: %s serve|ping LOCAL_IP PEER_IP\n"
                "       %s v2 serve|ping LOCAL_IP PEER_IP clean|random|burst SECONDS SEED\n",
                argv[0], argv[0]);
        return 2;
    }
    bool server = !strcmp(args[0], "serve");
    int fd = open_peer(server, args[1], args[2]);
    int status;
    if (v2)
        status = server ? sink(fd, &run) : stream(fd, &run);
    else
        status = server ? serve(fd) : measure(fd);
    close(fd);
    return status;
}
