/* Network client: connects to the capture server, receives framed JPEG
 * frames (latest-frame-wins), sends touch/key events back. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>

#include "net.h"
#include "discover.h"

#define MAX_PAYLOAD (8u * 1024u * 1024u)

/* Dial-retry backoff. A flat 2s retry meant one idle hour opposite a
 * sleeping Mac cost ~900 dials; doubling the gap keeps a brief outage
 * cheap to ride out without hammering the network for the rest of it. */
#define RETRY_MS_MIN  2000u
#define RETRY_MS_MAX 60000u

/* A host that accepts and then never speaks is usually a sleeping Mac at
 * an address we already know is right (PROTOCOL.md liveness: a live
 * sender owes us a frame or a 'P' every 3s). There is nothing to
 * discover, so wait quietly for it to wake rather than redialling.
 *
 * Ramped, not flat: the first silent accept after a link that was
 * carrying frames is far more often the sender still tearing down the
 * old session — its listen backlog completes our handshake while its
 * accept loop is elsewhere — than a Mac that went to sleep in the last
 * two seconds. A flat 30s charged that race the sleeping-Mac price and
 * turned a blip into a 40s outage. Doubling reaches 30s after four
 * silent accepts, i.e. inside the first minute, so an idle hour opposite
 * a genuinely sleeping Mac still costs what the flat wait cost it. */
#define SILENT_RETRY_MIN_MS  2000u
#define SILENT_RETRY_MAX_MS 30000u

/* "Wait, are you still there?" window. A link that carried frames a
 * moment ago is a different proposition from an hour of nothing: the Mac
 * is probably still up, still at this address, and about to come back.
 * One SYN to one known host is not what an IDS scores — the /24 sweep
 * is — so for the first two minutes of an episode the dial backoff is
 * capped and only the sweep interval stays rationed. */
#define RECHECK_MS     120000u
#define RECHECK_CAP_MS  10000u

/* A stale conf often points somewhere unroutable, where a blocking
 * connect() burns ~130s of SYN retries before giving up — long enough to
 * stall discovery for minutes in exactly the case it exists for. */
#define DIAL_TIMEOUT_MS 4000

/* Start searching after the first failed dial. A dial to a dead address
 * already costs DIAL_TIMEOUT_MS to fail, so this is several seconds of
 * evidence rather than a hair trigger — and waiting for a second failure
 * pushed the first sweep out to ~14s, which cost the fast phase a third
 * of its budget in the minute it matters most. */
#define DISCOVER_AFTER_FAILS 1

/* ...except straight after a link that carried traffic. The address was
 * good seconds ago, and a failed redial then is almost always the sender
 * still tearing down its single-client session, not a Mac that moved.
 * Sweeping inside that window turned a one-second race into a permanent
 * retarget: the Mac answers probes on every interface, so the sweep
 * adopted its WiFi address over the wired one the conf named, saved it,
 * and put the stream on a second wireless hop (2026-09-10). Keep
 * redialling the known address this long before searching. */
#define REDIAL_GRACE_MS 30000u

/* The server sends something at least every 3s ('P' ping when the screen
 * is static). A sleeping Mac leaves the TCP link half-open — no FIN, no
 * RST, recv blocks forever — so silence is the only dead-peer signal. */
#define RECV_TIMEOUT_S 10

/* ...but a sender that has just accepted owes us that first byte within
 * 3s, and the socket that stays silent forever is the one the kernel
 * accepted on its own. Waiting the full steady-state deadline to notice
 * that just adds dead air to every reconnect, so the first read gets a
 * tighter one; it is raised the moment anything arrives. */
#define FIRST_RX_TIMEOUT_S 5

/* How often a blocked recv() surfaces. Those two deadlines used to be the
 * socket's SO_RCVTIMEO, so the net thread only ever woke when data
 * arrived — and the heartbeat rode on that wake. When the sender's
 * traffic went quiet for 7-9s (measured 2026-09-10), our heartbeat went
 * quiet with it and the sender hung up on a healthy link: 25 of that
 * day's 31 drops. Now recv() wakes on this tick regardless, the deadlines
 * count from the last byte, and the heartbeat keeps its own time. */
#define RX_TICK_MS 500

/* dial target — s_target_mx guarded: the main thread may retarget it
 * (config self-heal) while the net thread is between dial attempts */
static pthread_mutex_t s_target_mx = PTHREAD_MUTEX_INITIALIZER;
static char s_host[128];
static int  s_port;

static volatile int s_discover = 1;

/* Sweep suppression, written by the main thread. s_sweep_epoch is bumped
 * when the screensaver is dismissed: the net thread notices, refills the
 * sweep budget and cuts short whatever backoff it was sitting in, so a
 * touch retries at once instead of waiting out a 60s gap. Single writer,
 * and a stale read only costs one retry cycle. */
static volatile int s_sweep_paused;
static volatile unsigned s_sweep_epoch;

static pthread_mutex_t s_disc_mx = PTHREAD_MUTEX_INITIALIZER;
static char s_disc_host[128];
static int  s_disc_pending;

/* net thread only: the last address a dial failed to reach, so a sender
 * preference naming it can't send us straight back — see take_preference() */
static char s_last_failed[128];

static volatile int s_run;
static volatile int s_connected;
static volatile int s_fd = -1;
static pthread_t s_thread;

static pthread_mutex_t s_frame_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t s_send_mx  = PTHREAD_MUTEX_INITIALIZER;

/* when the last complete message landed — see net_rx_age_ms() */
static pthread_mutex_t s_rx_mx = PTHREAD_MUTEX_INITIALIZER;
static struct timeval s_last_rx;
static int s_have_rx;

static void mark_rx(void)
{
    pthread_mutex_lock(&s_rx_mx);
    gettimeofday(&s_last_rx, NULL);
    s_have_rx = 1;
    pthread_mutex_unlock(&s_rx_mx);
}

/* net thread only: the silence deadline in force, and when the last byte
 * of any kind arrived — see RX_TICK_MS */
static int s_rx_timeout_s = FIRST_RX_TIMEOUT_S;
static uint32_t s_last_byte;

/* Heartbeat on the back-channel, net thread only, re-armed per connection.
 * Zero until a sender asks for one with a 'V' advert, which is what keeps
 * this safe for older senders: they never ask, so we never send, so they
 * never see a message type they'd log as unknown every few seconds. */
static unsigned s_ping_ms;
static uint32_t s_last_ping;

/* newest complete frame, handed off by pointer swap */
static uint8_t *s_frame;
static size_t   s_frame_len, s_frame_cap;
static uint32_t s_seq, s_taken_seq;

/* Cursor overlay (protocol v3): latest pointer position and image from
 * the sender's 'M' / 'I' messages, picked up by the render loop. */
static pthread_mutex_t s_cur_mx = PTHREAD_MUTEX_INITIALIZER;
static int s_cur_x, s_cur_y, s_cur_vis;
static uint32_t s_cur_seq, s_cur_taken;
static uint8_t s_cur_img[NET_CURSOR_MAX * NET_CURSOR_MAX * 4];
static int s_cur_w, s_cur_h, s_cur_hx, s_cur_hy;
static uint32_t s_img_seq, s_img_taken;

static uint32_t now_ms(void);
static void heartbeat_tick(void);

/* Reads exactly n bytes. recv() surfaces every RX_TICK_MS even when
 * nothing arrives, so the heartbeat keeps time mid-frame and through a
 * silent stretch alike; the link is only declared dead once no byte at
 * all has arrived for the current deadline. */
static int read_full(int fd, void *p, size_t n)
{
    uint8_t *b = p;
    while (n > 0) {
        ssize_t r = recv(fd, b, n, 0);
        if (r > 0) {
            s_last_byte = now_ms();
            b += r; n -= (size_t)r;
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!s_run) return -1;
            if (now_ms() - s_last_byte >= (uint32_t)s_rx_timeout_s * 1000u) {
                fprintf(stderr, "net: no traffic for %ds, assuming dead link\n",
                        s_rx_timeout_s);
                return -1;
            }
        } else {
            return -1;
        }
        heartbeat_tick();
    }
    return 0;
}

static void send_msg(uint8_t type, const uint8_t *payload, uint32_t len)
{
    uint8_t hdr[5];
    int fd;
    hdr[0] = type;
    hdr[1] = (uint8_t)(len >> 24);
    hdr[2] = (uint8_t)(len >> 16);
    hdr[3] = (uint8_t)(len >> 8);
    hdr[4] = (uint8_t)(len);
    pthread_mutex_lock(&s_send_mx);
    fd = s_fd;
    if (fd >= 0) {
        /* touch/key messages are tiny; a short/failed send just means the
         * read side will notice the dead socket and reconnect */
        if (send(fd, hdr, 5, MSG_NOSIGNAL) == 5 && len > 0)
            send(fd, payload, len, MSG_NOSIGNAL);
    }
    pthread_mutex_unlock(&s_send_mx);
}

/* Called from read_full() on every wake — a received chunk or an
 * RX_TICK_MS expiry — so the interval holds whatever the sender is doing. */
static void heartbeat_tick(void)
{
    uint32_t t;
    if (!s_ping_ms) return;
    t = now_ms();
    if (t - s_last_ping >= s_ping_ms) {
        send_msg('P', NULL, 0);
        s_last_ping = t;
    }
}

static void send_hello(void)
{
    uint8_t p[5];
    p[0] = 1024 >> 8; p[1] = 1024 & 0xff;
    p[2] = 768 >> 8;  p[3] = 768 & 0xff;
    p[4] = PROTO_VERSION;
    send_msg('H', p, 5);
}

/* Protocol v3 feature bits, right behind the hello. An older sender logs
 * the type as unknown once and drains it by length. */
static void send_features(void)
{
    uint8_t p[4] = { 0, 0, 0, NET_FEAT_CURSOR | NET_FEAT_FRAGMENTS };
    send_msg('F', p, 4);
}

static void cursor_set(int x, int y, int vis)
{
    pthread_mutex_lock(&s_cur_mx);
    if (x != s_cur_x || y != s_cur_y || vis != s_cur_vis) {
        s_cur_x = x; s_cur_y = y; s_cur_vis = vis;
        s_cur_seq++;
    }
    pthread_mutex_unlock(&s_cur_mx);
}

static void tune_socket(int fd)
{
    int one = 1;
    struct timeval tv;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    tv.tv_sec = 0; tv.tv_usec = RX_TICK_MS * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    s_rx_timeout_s = FIRST_RX_TIMEOUT_S;
}

/* connect() with a bounded wait, leaving the socket blocking on success */
static int connect_timeout(int fd, const struct sockaddr *sa, socklen_t salen,
                           int ms)
{
    struct pollfd pf;
    int fl, err = 0, r;
    socklen_t elen = sizeof err;

    fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return -1;

    r = connect(fd, sa, salen);
    if (r < 0) {
        if (errno != EINPROGRESS) return -1;
        pf.fd = fd; pf.events = POLLOUT; pf.revents = 0;
        do { r = poll(&pf, 1, ms); } while (r < 0 && errno == EINTR);
        if (r <= 0) return -1;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 || err != 0)
            return -1;
    }
    return fcntl(fd, F_SETFL, fl) < 0 ? -1 : 0;
}

static int dial(const char *host, int port)
{
    struct addrinfo hints, *res = NULL, *ai;
    char portstr[16];
    int fd = -1;

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof portstr, "%d", port);
    if (getaddrinfo(host, portstr, &hints, &res) != 0)
        return -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        if (connect_timeout(fd, ai->ai_addr, ai->ai_addrlen,
                            DIAL_TIMEOUT_MS) == 0) break;
        close(fd); fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0) tune_socket(fd);
    return fd;
}

/* Wall clock in ms, truncated to 32 bits. Only ever used for
 * differences, which stay correct across the ~49-day wrap. */
static uint32_t now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint32_t)((uint32_t)tv.tv_sec * 1000u + (uint32_t)(tv.tv_usec / 1000));
}

/* How long to leave between sweeps, as a function of how long this
 * disconnection has lasted. Front-loaded, because a sweep only pays off
 * when the Mac is coming up right about now; decaying afterwards,
 * because a sweep SYNs all 254 addresses on the /24 and a router running
 * IDS reads a sustained stream of those as a port scan — which is what
 * got this device blocked off the network (198 sweeps in one idle hour,
 * ~50k SYNs, measured 2026-08-08).
 *
 * The fast phase runs a full four minutes rather than one. A sleeping
 * Mac that still accepts out of its listen backlog holds us in the
 * silent-retry path for minutes at a stretch without sweeping at all
 * (measured: two minutes of it, which under a one-minute fast phase left
 * the search already decayed to 30s by the time the address actually
 * went dead). Four minutes means the head of the schedule survives that.
 *
 * 15s and not 10s for that head: a four-minute run at 6 sweeps/min is a
 * higher instantaneous rate than the 198-per-hour (3.3/min) that got the
 * device blocked in the first place. Total volume is not the only thing
 * an IDS scores — sustained rate is — so the fast phase stays below the
 * rate we already know was noticed.
 *
 * The tail is what matters for the IDS: 1/min for as long as anyone is
 * watching, and the screensaver stops sweeping altogether. Dismissing it
 * restarts this clock, so someone who has just walked back to the device
 * gets the fast phase again. */
static unsigned sweep_interval_ms(uint32_t elapsed)
{
    if (elapsed < 240000u) return 15000u;   /* 4/min, minutes 1-4 */
    if (elapsed < 420000u) return 30000u;   /* 2/min, minutes 5-7 */
    return 60000u;                          /* 1/min from 8 on    */
}

static int should_sweep(int fails, uint32_t now, uint32_t ep_start,
                        uint32_t last_sweep, int swept, int known_good)
{
    if (!s_discover || s_sweep_paused) return 0;
    if (known_good && now - ep_start < REDIAL_GRACE_MS) return 0;
    if (fails < DISCOVER_AFTER_FAILS) return 0;
    if (!swept) return 1;                   /* first of the episode */
    return now - last_sweep >= sweep_interval_ms(now - ep_start);
}

/* Wait after a host accepted us and then said nothing. See
 * SILENT_RETRY_MIN_MS: short while it could still be the old session
 * draining, settling to the sleeping-Mac wait once it clearly isn't. */
static unsigned silent_retry_ms(int silents)
{
    unsigned ms = SILENT_RETRY_MIN_MS;
    int i;
    for (i = 1; i < silents && ms < SILENT_RETRY_MAX_MS; i++) ms <<= 1;
    return ms > SILENT_RETRY_MAX_MS ? SILENT_RETRY_MAX_MS : ms;
}

static unsigned backoff_ms(int fails)
{
    unsigned ms = RETRY_MS_MIN;
    int i;
    for (i = 1; i < fails && ms < RETRY_MS_MAX; i++) ms <<= 1;
    return ms > RETRY_MS_MAX ? RETRY_MS_MAX : ms;
}

/* How long to sleep before the next attempt. Sweeps only ever happen
 * after a failed dial, so the dial backoff sets the ceiling on how often
 * one can fire — without this the 60s backoff would starve the "six in
 * the first minute" phase down to one. Redialling a single known address
 * every 10s costs nothing; it is the /24 sweep that has to be rationed. */
static unsigned next_wait_ms(int fails, uint32_t now, uint32_t ep_start,
                             uint32_t last_sweep, int swept, uint32_t dial_ms)
{
    unsigned wait = backoff_ms(fails);

    /* Early in an episode this is a re-check, not a search: keep asking
     * the address we know at RECHECK_CAP_MS regardless of what the
     * doubling has reached. Applies with discovery off or the sweep
     * paused too — capping one SYN costs the IDS budget nothing, and
     * without it a pinned-host receiver sat out a full minute between
     * dials within 90s of a drop. */
    if (now - ep_start < RECHECK_MS && wait > RECHECK_CAP_MS)
        wait = RECHECK_CAP_MS;

    if (s_discover && !s_sweep_paused && swept) {
        unsigned iv = sweep_interval_ms(now - ep_start);
        unsigned since = now - last_sweep;
        unsigned due = since >= iv ? 0 : iv - since;
        /* A sweep can only fire after the next dial has already failed,
         * so wake early enough to absorb that dial — otherwise every
         * period silently grows by DIAL_TIMEOUT_MS and the fast phase
         * delivers four sweeps a minute instead of six. */
        due = due > dial_ms ? due - dial_ms : 0;
        if (due < wait) wait = due;
    }
    /* never spin: the dial itself can return instantly on a RST */
    return wait < 500u ? 500u : wait;
}

/* Wait between dials, in slices: a screensaver touch (which bumps the
 * epoch) must not have to sit out a 60s backoff, and net_stop() should
 * not either. */
static void retry_wait(unsigned ms, unsigned epoch)
{
    while (ms > 0 && s_run && s_sweep_epoch == epoch) {
        unsigned slice = ms > 200u ? 200u : ms;
        usleep(slice * 1000u);
        ms -= slice;
    }
}

/* The connected sender named the address it wants us on: a wired
 * interface if it has one up, else its macOS primary (since 0.3.2,
 * trailing the 'V' advert). A sweep adopts
 * whichever of the Mac's interfaces answered first — on 2026-09-10 that
 * was its WiFi over the wired port the conf named — and this is how the
 * target finds its way back. Next dial only: the live link works, and
 * moving it would cost the sender a capture restart. */
static void take_preference(const uint8_t *a, const char *cur, int port)
{
    char pref[INET_ADDRSTRLEN];

    if (!s_discover) return;   /* a pinned host is the user's call */
    if (!(a[0] | a[1] | a[2] | a[3])) return;
    snprintf(pref, sizeof pref, "%u.%u.%u.%u", (unsigned)a[0], (unsigned)a[1],
             (unsigned)a[2], (unsigned)a[3]);
    if (strcmp(pref, cur) == 0) return;
    if (strcmp(pref, s_last_failed) == 0) {
        /* ...unless it has just failed to answer us: an interface that is
         * unreachable from here would otherwise cost every outage a grace
         * window and a sweep, forever */
        fprintf(stderr, "net: sender prefers %s, which just failed to answer; staying on %s\n",
                pref, cur);
        return;
    }
    net_set_target(pref, port);
    pthread_mutex_lock(&s_disc_mx);
    memcpy(s_disc_host, pref, sizeof pref);
    s_disc_pending = NET_DISC_PREFERRED;
    pthread_mutex_unlock(&s_disc_mx);
}

static void *net_thread(void *arg)
{
    uint8_t *scratch = NULL;
    size_t scratch_cap = 0;
    /* a frame being reassembled from 'j' pieces (NET_FEAT_FRAGMENTS) */
    uint8_t *pend = NULL;
    size_t pend_len = 0, pend_cap = 0;
    int fails = 0, swept = 0, silents = 0;
    int known_good = 0;   /* this episode began when a working link dropped */
    uint32_t ep_start = now_ms(), last_sweep = 0;
    unsigned epoch = s_sweep_epoch;
    (void)arg;

    while (s_run) {
        char host[128];
        int port, fd, carried = 0;
        uint32_t now, dial_start, dial_ms;

        if (s_sweep_epoch != epoch) {
            /* dismissed the screensaver: somebody is back at the device,
             * so restart the episode and run the fast phase again */
            epoch = s_sweep_epoch;
            fails = 0;
            swept = 0;
            silents = 0;
            known_good = 0;   /* long past any teardown race */
            ep_start = now_ms();
        }

        pthread_mutex_lock(&s_target_mx);
        memcpy(host, s_host, sizeof host);
        port = s_port;
        pthread_mutex_unlock(&s_target_mx);

        dial_start = now_ms();
        fd = dial(host, port);
        now = now_ms();
        dial_ms = now - dial_start;
        if (fd < 0) {
            fails++;
            fprintf(stderr, "net: connect %s:%d failed, retrying\n", host, port);
            memcpy(s_last_failed, host, sizeof s_last_failed);
            if (should_sweep(fails, now, ep_start, last_sweep, swept,
                             known_good)) {
                char found[128];
                last_sweep = now;
                swept = 1;
                fd = discover_sweep(port, found, sizeof found);
                if (fd >= 0) {
                    /* Adopt the socket the sweep validated: the sender began
                     * capturing when it accepted, so redialling would cost it
                     * a stop/start for nothing. */
                    tune_socket(fd);
                    net_set_target(found, port);
                    memcpy(host, found, sizeof host);
                    pthread_mutex_lock(&s_disc_mx);
                    memcpy(s_disc_host, found, sizeof s_disc_host);
                    s_disc_pending = NET_DISC_SWEEP;
                    pthread_mutex_unlock(&s_disc_mx);
                }
            }
        }
        if (fd < 0) {
            retry_wait(next_wait_ms(fails, now_ms(), ep_start, last_sweep,
                                    swept, dial_ms), epoch);
            continue;
        }
        /* Note: no fails/sweeps reset here. A sleeping Mac still completes
         * the handshake out of its listen backlog, and treating that as
         * success re-armed the sweep schedule every few seconds — which is
         * how one idle hour turned into 198 subnet scans. Only traffic
         * ends the episode; see the carried check below. */
        fprintf(stderr, "net: connected to %s:%d\n", host, port);
        s_last_byte = now_ms();
        if (strcmp(s_last_failed, host) == 0) s_last_failed[0] = 0;
        pthread_mutex_lock(&s_send_mx);
        s_fd = fd;
        pthread_mutex_unlock(&s_send_mx);
        s_connected = 1;
        s_ping_ms = 0;          /* until this sender asks for a heartbeat */
        send_hello();
        send_features();
        cursor_set(0, 0, 0);    /* hidden until this sender sends an 'M' */
        pend_len = 0;           /* never splice pieces across sessions */

        while (s_run) {
            uint8_t hdr[5];
            uint32_t len;
            if (read_full(fd, hdr, 5) < 0) break;
            if (!carried) {
                /* it spoke, so this is a real session and not a socket
                 * the listen backlog completed on its own: swap the
                 * tight first-read deadline for the steady-state one
                 * before a slow frame can trip over it */
                carried = 1;
                silents = 0;
                s_rx_timeout_s = RECV_TIMEOUT_S;
            }
            len = ((uint32_t)hdr[1] << 24) | ((uint32_t)hdr[2] << 16) |
                  ((uint32_t)hdr[3] << 8) | hdr[4];
            if (len > MAX_PAYLOAD) {
                fprintf(stderr, "net: bogus payload length %u, dropping link\n", len);
                break;
            }
            if (len > scratch_cap) {
                uint8_t *nb = realloc(scratch, len);
                if (!nb) break;
                scratch = nb; scratch_cap = len;
            }
            if (len > 0 && read_full(fd, scratch, len) < 0) break;

            /* whatever it was, something arrived: the sender is awake */
            mark_rx();

            if (hdr[0] == 'j' || (hdr[0] == 'J' && pend_len > 0)) {
                /* append this piece; a 'J' completes the frame */
                if (pend_len + len > MAX_PAYLOAD) {
                    fprintf(stderr, "net: fragmented frame too large, dropping link\n");
                    break;
                }
                if (pend_len + len > pend_cap) {
                    size_t nc = pend_cap ? pend_cap : 128 * 1024;
                    uint8_t *nb;
                    while (nc < pend_len + len) nc *= 2;
                    nb = realloc(pend, nc);
                    if (!nb) break;
                    pend = nb; pend_cap = nc;
                }
                memcpy(pend + pend_len, scratch, len);
                pend_len += len;
                if (hdr[0] == 'J') {
                    uint8_t *tb; size_t tc;
                    pthread_mutex_lock(&s_frame_mx);
                    tb = s_frame; tc = s_frame_cap;
                    s_frame = pend; s_frame_cap = pend_cap; s_frame_len = pend_len;
                    pend = tb; pend_cap = tc; pend_len = 0;
                    s_seq++;
                    pthread_mutex_unlock(&s_frame_mx);
                }
            } else if (hdr[0] == 'J') {
                uint8_t *tb; size_t tc;
                pthread_mutex_lock(&s_frame_mx);
                tb = s_frame; tc = s_frame_cap;
                s_frame = scratch; s_frame_cap = scratch_cap; s_frame_len = len;
                scratch = tb; scratch_cap = tc;
                s_seq++;
                pthread_mutex_unlock(&s_frame_mx);
            } else if (hdr[0] == 'V' && len >= 2) {
                /* Sender capability advert (protocol v2+): its version and
                 * how often it wants a heartbeat, 0 meaning never. */
                s_ping_ms = scratch[1] ? (unsigned)scratch[1] * 1000u : 0;
                fprintf(stderr, "net: sender protocol v%u, heartbeat %us\n",
                        scratch[0], s_ping_ms / 1000u);
                if (s_ping_ms) {
                    /* straight away, not in three seconds: the sender can
                     * only start timing us out once it has heard one */
                    send_msg('P', NULL, 0);
                    s_last_ping = now_ms();
                }
                if (len >= 6)
                    take_preference(scratch + 2, host, port);
            }
            else if (hdr[0] == 'M' && len >= 5) {
                /* Arrival stats while the pointer moves: gaps under 1 s
                 * are motion (the sender sends only on change), longer
                 * ones are the mouse resting. Logged every 10 s of it. */
                static uint32_t last_m, win_start, worst, n, slow;
                uint32_t t = now_ms(), gap = t - last_m;
                if (last_m && gap < 1000) {
                    if (!win_start) win_start = t;
                    n++;
                    if (gap > worst) worst = gap;
                    if (gap > 50) slow++;
                    if (t - win_start >= 10000) {
                        fprintf(stderr, "cursor: %u M in motion, worst gap %u ms, %u over 50 ms\n",
                                n, worst, slow);
                        win_start = 0; n = worst = slow = 0;
                    }
                }
                last_m = t;
                cursor_set((scratch[0] << 8) | scratch[1],
                           (scratch[2] << 8) | scratch[3], scratch[4] & 1);
            } else if (hdr[0] == 'I' && len >= 8) {
                int w = (scratch[0] << 8) | scratch[1];
                int h = (scratch[2] << 8) | scratch[3];
                if (w < 1 || h < 1 || w > NET_CURSOR_MAX || h > NET_CURSOR_MAX ||
                    len < 8u + (uint32_t)(w * h * 4)) {
                    fprintf(stderr, "net: bad cursor image %dx%d len %u\n", w, h, len);
                } else {
                    pthread_mutex_lock(&s_cur_mx);
                    memcpy(s_cur_img, scratch + 8, (size_t)(w * h * 4));
                    s_cur_w = w; s_cur_h = h;
                    s_cur_hx = (scratch[4] << 8) | scratch[5];
                    s_cur_hy = (scratch[6] << 8) | scratch[7];
                    s_img_seq++;
                    pthread_mutex_unlock(&s_cur_mx);
                }
            }
            /* 'P' ping and unknown types: ignored. Our own heartbeat goes
             * out from read_full(), on its own clock. */
        }

        s_connected = 0;
        cursor_set(0, 0, 0);
        pthread_mutex_lock(&s_send_mx);
        s_fd = -1;
        pthread_mutex_unlock(&s_send_mx);
        close(fd);

        if (carried) {
            /* a link that really carried frames: the address is good and
             * the sender was genuinely there, so the next outage starts
             * from a clean slate — quick retry, then the fast sweep phase
             * once REDIAL_GRACE_MS has passed */
            fails = 0;
            swept = 0;
            known_good = 1;
            ep_start = now_ms();
            fprintf(stderr, "net: disconnected\n");
            if (s_run) retry_wait(RETRY_MS_MIN, epoch);
        } else {
            /* Accepted us and said nothing at all: the address is right,
             * so sweeping the subnet would only find the same silent
             * host. Either the sender is still finishing with the
             * previous session — likely if we were streaming moments
             * ago, and worth coming straight back for — or the Mac is
             * asleep, which the ramp reaches within the first minute.
             * Not a dial failure either way, so `fails` is left alone:
             * counting these against the dial backoff meant a handful of
             * silent accepts had already pushed the next real retry out
             * to half a minute before anything had actually failed. */
            unsigned wait;
            silents++;
            wait = silent_retry_ms(silents);
            fprintf(stderr, "net: %s:%d accepted but never spoke (%d), waiting %us\n",
                    host, port, silents, wait / 1000u);
            if (s_run) retry_wait(wait, epoch);
        }
    }
    free(scratch);
    free(pend);
    return NULL;
}

void net_set_target(const char *host, int port)
{
    pthread_mutex_lock(&s_target_mx);
    strncpy(s_host, host, sizeof s_host - 1);
    s_host[sizeof s_host - 1] = 0;
    s_port = port;
    pthread_mutex_unlock(&s_target_mx);
}

void net_set_discovery(int enabled)
{
    s_discover = enabled;
}

void net_set_sweep_paused(int paused)
{
    if (s_sweep_paused && !paused) s_sweep_epoch++;
    s_sweep_paused = paused;
}

int net_take_discovered(char *host, size_t hostlen)
{
    int got;
    pthread_mutex_lock(&s_disc_mx);
    got = s_disc_pending;
    if (got) {
        strncpy(host, s_disc_host, hostlen - 1);
        host[hostlen - 1] = 0;
        s_disc_pending = 0;
    }
    pthread_mutex_unlock(&s_disc_mx);
    return got;
}

void net_start(const char *host, int port)
{
    net_set_target(host, port);
    s_run = 1;
    pthread_create(&s_thread, NULL, net_thread, NULL);
}

void net_stop(void)
{
    int fd = s_fd;
    s_run = 0;
    if (fd >= 0) shutdown(fd, SHUT_RDWR);
    pthread_join(s_thread, NULL);
}

int net_connected(void) { return s_connected; }

uint32_t net_rx_age_ms(void)
{
    struct timeval last, now;
    long sec, ms;
    int have;

    pthread_mutex_lock(&s_rx_mx);
    have = s_have_rx;
    last = s_last_rx;
    pthread_mutex_unlock(&s_rx_mx);
    if (!have) return NET_RX_NEVER;

    gettimeofday(&now, NULL);
    sec = now.tv_sec - last.tv_sec;
    if (sec < 0) return 0;                  /* clock stepped backwards */
    if (sec > 1000000L) return NET_RX_NEVER - 1;   /* ~11 days: don't overflow */
    ms = sec * 1000L + (now.tv_usec - last.tv_usec) / 1000L;
    return ms > 0 ? (uint32_t)ms : 0;
}

size_t net_take_frame(uint8_t **buf, size_t *cap)
{
    size_t len = 0;
    pthread_mutex_lock(&s_frame_mx);
    if (s_seq != s_taken_seq && s_frame) {
        uint8_t *tb = *buf; size_t tc = *cap;
        *buf = s_frame; *cap = s_frame_cap; len = s_frame_len;
        s_frame = tb; s_frame_cap = tc; s_frame_len = 0;
        s_taken_seq = s_seq;
    }
    pthread_mutex_unlock(&s_frame_mx);
    return len;
}

void net_send_touch(int finger, int action, int x, int y)
{
    uint8_t p[6];
    p[0] = (uint8_t)finger;
    p[1] = (uint8_t)action;
    p[2] = (uint8_t)(x >> 8); p[3] = (uint8_t)x;
    p[4] = (uint8_t)(y >> 8); p[5] = (uint8_t)y;
    send_msg('T', p, 6);
}

void net_send_key(int sym, int down)
{
    uint8_t p[3];
    p[0] = (uint8_t)(sym >> 8); p[1] = (uint8_t)sym;
    p[2] = (uint8_t)(down ? 1 : 0);
    send_msg('K', p, 3);
}

int net_take_cursor(int *x, int *y, int *visible)
{
    int changed;
    pthread_mutex_lock(&s_cur_mx);
    changed = s_cur_seq != s_cur_taken;
    s_cur_taken = s_cur_seq;
    *x = s_cur_x; *y = s_cur_y; *visible = s_cur_vis;
    pthread_mutex_unlock(&s_cur_mx);
    return changed;
}

int net_take_cursor_image(uint8_t *rgba, int *w, int *h, int *hot_x, int *hot_y)
{
    int changed;
    pthread_mutex_lock(&s_cur_mx);
    changed = s_img_seq != s_img_taken;
    if (changed) {
        s_img_taken = s_img_seq;
        memcpy(rgba, s_cur_img, (size_t)(s_cur_w * s_cur_h * 4));
        *w = s_cur_w; *h = s_cur_h; *hot_x = s_cur_hx; *hot_y = s_cur_hy;
    }
    pthread_mutex_unlock(&s_cur_mx);
    return changed;
}
