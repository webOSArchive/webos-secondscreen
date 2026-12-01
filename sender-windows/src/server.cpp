#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#include <powrprof.h>

#include "server.h"

#include "canvas.h"
#include "capture.h"
#include "encoder.h"
#include "injector.h"
#include "log.h"
#include "netinfo.h"

#include <atomic>
#include <cctype>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

// Diagnostic only: PROTOCOL.md forbids inferring anything from it. 2 until
// milestone 3 brings `F`, `M`, `I` and `j`.
static constexpr uint8_t kProtoVersion = 2;

/// How often we ask a client to send its `P` heartbeat, and how long we let
/// one go quiet before dropping the session. Both only ever apply to a
/// client that has actually sent a heartbeat — see clientQuiet().
static constexpr uint8_t kClientPingS = 3;
static constexpr ULONGLONG kClientSilenceMs = 10000;

// ------------------------------------------------------------- wake event

// Set on resume from sleep so the accept-loop backoff (below) cuts short
// immediately instead of finishing out a stale interval.
static HANDLE g_wakeEvent = nullptr;

static ULONG CALLBACK onPowerEvent(PVOID, ULONG type, PVOID) {
    if (type == PBT_APMRESUMEAUTOMATIC || type == PBT_APMRESUMESUSPEND) SetEvent(g_wakeEvent);
    return 0;
}

static void installWakeObserver() {
    g_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    static DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS params{onPowerEvent, nullptr};
    HPOWERNOTIFY h = nullptr;
    if (PowerRegisterSuspendResumeNotification(DEVICE_NOTIFY_CALLBACK, &params, &h) != ERROR_SUCCESS)
        logMsg("warning: no resume notifications; backoff waits will run their full length");
}

// ---------------------------------------------------------------- sockets
//
// Client sockets are non-blocking and every wait is a select() with a
// timeout. Two reasons: Windows documents a socket whose SO_RCVTIMEO
// expired as being in an indeterminate state (so the Mac's "short receive
// timeout, loop over it" can't be copied), and a send blocked on a dead
// link must be abortable from the reader thread when the client's
// heartbeat stops.

/// >0 ready, 0 timed out, <0 error.
static int waitSocket(SOCKET s, bool forWrite, int ms) {
    fd_set fs;
    FD_ZERO(&fs);
    FD_SET(s, &fs);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    return select(0, forWrite ? nullptr : &fs, forWrite ? &fs : nullptr, nullptr, &tv);
}

static bool sendAll(SOCKET s, const uint8_t* p, size_t n, const std::atomic<bool>& abort) {
    size_t off = 0;
    while (off < n) {
        if (abort) return false;
        int r = send(s, reinterpret_cast<const char*>(p + off), int(std::min<size_t>(n - off, 1 << 20)), 0);
        if (r > 0) {
            off += size_t(r);
            continue;
        }
        if (r == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
            if (waitSocket(s, true, 500) < 0) return false;
            continue;
        }
        return false;
    }
    return true;
}

static bool sendMsg(SOCKET s, uint8_t type, const uint8_t* payload, size_t n, const std::atomic<bool>& abort) {
    std::vector<uint8_t> msg(5 + n);
    msg[0] = type;
    msg[1] = uint8_t(n >> 24);
    msg[2] = uint8_t(n >> 16);
    msg[3] = uint8_t(n >> 8);
    msg[4] = uint8_t(n);
    if (n) memcpy(msg.data() + 5, payload, n);
    return sendAll(s, msg.data(), msg.size(), abort);
}

/// Reads exactly n bytes. Each second without data is a chance to ask
/// giveUp() whether this client has gone quiet for too long to still be
/// there; until something arms that check it says no and this waits
/// indefinitely.
static bool recvFull(SOCKET s, uint8_t* buf, size_t n, const std::function<bool()>& giveUp,
                     const std::atomic<bool>& abort) {
    size_t got = 0;
    while (got < n) {
        if (abort) return false;
        int w = waitSocket(s, false, 1000);
        if (w == 0) {
            if (giveUp()) return false;
            continue;
        }
        if (w < 0) return false;
        int r = recv(s, reinterpret_cast<char*>(buf + got), int(n - got), 0);
        if (r > 0) {
            got += size_t(r);
            continue;
        }
        if (r == 0) return false;
        if (WSAGetLastError() == WSAEWOULDBLOCK) continue;
        return false;
    }
    return true;
}

/// True when the peer has already closed: a zero-length read at the very
/// head of the stream, or a socket already in error. Nothing yet and any
/// real byte both mean it is still there — a live receiver's `H` hello is
/// sent immediately on connect, so anything readable this early is a
/// client, not leftovers. Expects a non-blocking socket.
static bool peerGone(SOCKET s) {
    char b;
    int n = recv(s, &b, 1, MSG_PEEK);
    if (n == 0) return true;
    if (n > 0) return false;
    return WSAGetLastError() != WSAEWOULDBLOCK;
}

// ---------------------------------------------------------------- session

/// Outcome of a session, for the accept-loop backoff. The distinction that
/// matters there is *which end* ended it: capture going away under us is
/// the sender's problem to back off over, a client hanging up is not.
struct SessionResult {
    int framesSent = 0;
    bool captureEnded = false;
};

class ClientSession {
public:
    ClientSession(SOCKET fd, CaptureEngine& cap, JpegEncoder& enc, Injector& inj)
        : fd_(fd), cap_(cap), enc_(enc), inj_(inj) {}

    SessionResult run();

private:
    // Frames go out from run() while the discovery reply goes out from
    // readLoop(); without the lock the two sends could interleave and shred
    // the framing.
    bool sendFramed(uint8_t type, const uint8_t* p = nullptr, size_t n = 0) {
        std::lock_guard<std::mutex> l(sendLock_);
        return sendMsg(fd_, type, p, n, dead_);
    }
    bool sendAdvert();
    bool clientQuiet();
    void readLoop();

    SOCKET fd_;
    CaptureEngine& cap_;
    JpegEncoder& enc_;
    Injector& inj_;
    std::mutex sendLock_;
    std::atomic<bool> dead_{false};  // either side has given up; aborts sends and reads
    // Reader thread only (readLoop and the giveUp check it passes down).
    ULONGLONG lastRx_ = GetTickCount64();
    bool heartbeatArmed_ = false;
};

/// What we are, and what we want from the client. A pre-v2 receiver drains
/// the payload by length and ignores the type (every released one does), so
/// this costs it nothing; only a receiver that understands `V` starts
/// heartbeating, which is why an old one never sees an unknown-message storm.
bool ClientSession::sendAdvert() {
    std::vector<uint8_t> p{kProtoVersion, kClientPingS};
    // The address we want the receiver to dial next time: a sweep adopts
    // whichever of our interfaces answered first. Read fresh each session
    // so a new DHCP lease is what gets advertised. Older receivers read two
    // bytes and drain the rest.
    if (auto ip = preferredAddress()) p.insert(p.end(), ip->begin(), ip->end());
    return sendFramed('V', p.data(), p.size());
}

/// True once a client that *does* send heartbeats has stopped. Never true
/// for a client that has sent none: a pre-v2 receiver is silent on the
/// back-channel unless the user touches the screen, and dropping those would
/// be a regression, so the check arms itself on the first `P` and stays
/// disarmed forever otherwise.
bool ClientSession::clientQuiet() {
    if (!heartbeatArmed_) return false;
    if (GetTickCount64() - lastRx_ <= kClientSilenceMs) return false;
    logMsg("client silent for %llus, dropping the link", kClientSilenceMs / 1000);
    return true;
}

void ClientSession::readLoop() {
    const std::function<bool()> quiet = [this] { return clientQuiet(); };
    std::vector<uint8_t> payload;
    for (;;) {
        uint8_t hdr[5];
        if (!recvFull(fd_, hdr, 5, quiet, dead_)) break;
        const uint32_t len = uint32_t(hdr[1]) << 24 | uint32_t(hdr[2]) << 16 | uint32_t(hdr[3]) << 8 | hdr[4];
        if (len > (1u << 20)) {
            logMsg("client: bogus payload length %u, dropping", len);
            break;
        }
        payload.resize(len);
        if (len && !recvFull(fd_, payload.data(), len, quiet, dead_)) break;
        lastRx_ = GetTickCount64();
        switch (hdr[0]) {
        case 'P':
            // Heartbeat from a v2 receiver. The first one is what tells us
            // this client will keep speaking, so its silence becomes
            // meaningful — that is the whole point of the message.
            if (!heartbeatArmed_) {
                heartbeatArmed_ = true;
                logMsg("client sends heartbeats; dead-client detection armed");
            }
            break;
        case 'Q': {
            // Discovery probe: a receiver that found us by sweeping the
            // subnet, asking us to prove we're a second-screen sender.
            if (len < 4 || memcmp(payload.data(), "SSCR", 4) != 0) {
                logMsg("client: discovery probe with bad magic, ignoring");
                break;
            }
            std::string name = senderName();
            std::vector<uint8_t> reply{'S', 'S', 'N', 'D', kProtoVersion, uint8_t(name.size())};
            reply.insert(reply.end(), name.begin(), name.end());
            sendFramed('Y', reply.data(), reply.size());
            // Re-advertise behind the reply. A sweeping receiver reads this
            // socket with its own handshake loop until the `Y` arrives, so
            // it has already eaten the advert sent on connect — and it
            // adopts this socket rather than redialling, so without a second
            // one that whole session would run without a heartbeat.
            sendAdvert();
            logMsg("discovery probe answered (%s)", name.c_str());
            break;
        }
        case 'H':
            if (len >= 5)
                logMsg("client hello: %ux%u protocol v%u", payload[0] << 8 | payload[1], payload[2] << 8 | payload[3],
                       payload[4]);
            break;
        case 'T':
            if (len >= 6)
                inj_.touch(payload[0], payload[1], payload[2] << 8 | payload[3], payload[4] << 8 | payload[5]);
            break;
        case 'K':
            if (len >= 3) inj_.key(payload[0] << 8 | payload[1], payload[2] != 0);
            break;
        default:
            // Unknown types are drained by length and ignored, never fatal:
            // that is what lets every mix of versions keep working.
            if (isprint(hdr[0]))
                logMsg("client: unknown message '%c' len=%u", hdr[0], len);
            else
                logMsg("client: unknown message 0x%02X len=%u", hdr[0], len);
            break;
        }
    }
    dead_ = true;
    shutdown(fd_, SD_BOTH);
    // Wake the frame loop now. On a static screen it would otherwise sit
    // out the rest of its 3 s wait before noticing, while a receiver
    // redialling to replace this link waits in the accept backlog.
    cap_.mailbox.wake();
}

SessionResult ClientSession::run() {
    sendAdvert();  // before any frame
    std::thread reader(&ClientSession::readLoop, this);

    // No separate opening screenshot is needed (the Mac needs one because
    // ScreenCaptureKit reports only changes): capture is opened per
    // session, and a new duplication presents the whole desktop within
    // ~50 ms even when nothing on it changes (see CaptureEngine::loop), so
    // a static screen is painted straight away.
    SessionResult res;
    double encodeMs = 0;
    size_t bytes = 0;
    ULONGLONG t0 = GetTickCount64();
    LARGE_INTEGER qf;
    QueryPerformanceFrequency(&qf);
    std::vector<uint8_t> jpeg;
    for (;;) {
        Frame f;
        Take t = cap_.mailbox.take(3000, f);
        if (t == Take::Closed) {
            logMsg("capture ended");
            res.captureEnded = true;
            break;
        }
        if (dead_) break;
        if (t == Take::Timeout) {
            // Static screen: the keepalive doubles as dead-client detection.
            if (!sendFramed('P')) break;
            continue;
        }
        LARGE_INTEGER a, b;
        QueryPerformanceCounter(&a);
        if (!enc_.encode(f, true, jpeg)) continue;
        QueryPerformanceCounter(&b);
        encodeMs += double(b.QuadPart - a.QuadPart) * 1000.0 / double(qf.QuadPart);
        if (!sendFramed('J', jpeg.data(), jpeg.size())) break;
        res.framesSent++;
        bytes += jpeg.size();
        if (res.framesSent % 100 == 0) {
            double dt = std::max(0.001, double(GetTickCount64() - t0) / 1000.0);
            logMsg("%d frames: %.1f fps, encode %.1f ms/frame, %.1f Mbps (last %zu KB)", res.framesSent, 100 / dt,
                   encodeMs / 100, double(bytes) * 8 / dt / 1e6, jpeg.size() / 1024);
            encodeMs = 0;
            bytes = 0;
            t0 = GetTickCount64();
        }
    }
    dead_ = true;
    shutdown(fd_, SD_BOTH);  // unblock the reader if it's still waiting
    reader.join();
    logMsg("client dropped (%d frames sent)", res.framesSent);
    return res;
}

// ------------------------------------------------------------- accept loop

static void setOpt(SOCKET s, int level, int name, int value) { setsockopt(s, level, name, reinterpret_cast<const char*>(&value), sizeof value); }

static void tuneClientSocket(SOCKET c) {
    setOpt(c, IPPROTO_TCP, TCP_NODELAY, 1);
    // A peer that vanishes without FIN/RST (WiFi drop, dead air) leaves an
    // idle link open forever without this. Keepalive probes force the
    // question within ~14 s, as on the Mac.
    setOpt(c, SOL_SOCKET, SO_KEEPALIVE, 1);
    const int keepIdleS = 5;
    if (setsockopt(c, IPPROTO_TCP, TCP_KEEPIDLE, reinterpret_cast<const char*>(&keepIdleS), sizeof keepIdleS) != 0) {
        tcp_keepalive ka{1, 5000, 3000};  // pre-1709 Windows: fixed probe count
        DWORD n = 0;
        WSAIoctl(c, SIO_KEEPALIVE_VALS, &ka, sizeof ka, nullptr, 0, &n, nullptr, nullptr);
    } else {
        setOpt(c, IPPROTO_TCP, TCP_KEEPINTVL, 3);
        setOpt(c, IPPROTO_TCP, TCP_KEEPCNT, 3);
    }
    // Keepalive only probes an idle link. With a frame in flight the
    // retransmission timer decides when a dead peer is noticed, and left
    // alone that takes far longer than the receiver's own 10 s silence
    // limit, by which time it has already given up and is redialling into
    // our busy accept loop.
    setOpt(c, IPPROTO_TCP, TCP_MAXRT, 10);
    // Keep the kernel send queue short (~1 frame) so backpressure reaches
    // the latest-frame-wins mailbox instead of growing latency.
    setOpt(c, SOL_SOCKET, SO_SNDBUF, 128 * 1024);
}

void runServer(const ServerOptions& opts) {
    JpegEncoder encoder;
    if (!encoder.init(opts.quality)) {
        logMsg("fatal: cannot create JPEG encoder");
        exit(1);
    }

    SOCKET sfd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sfd == INVALID_SOCKET) {
        logMsg("fatal: socket: %d", WSAGetLastError());
        exit(1);
    }
    // No SO_REUSEADDR: on Windows it means "let another socket bind this
    // port too", not "rebind past TIME_WAIT" as on BSD.
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(opts.port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    // Backlog 4, not 1: still one client at a time (the accept loop is what
    // enforces that), but a receiver redialling while we are still busy
    // with the link it replaces gets queued instead of having its SYN
    // dropped — which costs it a full dial timeout and a pointless sweep.
    // Anything stale in the queue is dropped in a microsecond by peerGone().
    if (bind(sfd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(sfd, 4) != 0) {
        int e = WSAGetLastError();
        logMsg("fatal: bind/listen on :%u: error %d%s", opts.port, e,
               e == WSAEADDRINUSE ? " (port in use: is another sender running?)" : "");
        exit(1);
    }
    logMsg("listening on :%u (%d fps cap, quality %.2f%s)", opts.port, opts.fps, opts.quality,
           opts.dryRun ? ", DRY-RUN injection" : "");
    installWakeObserver();

    // Backoff for accept-and-drop churn: when capture can't start (the
    // display vanished, say), clients would otherwise be accepted and
    // dropped as fast as they can redial.
    const int backoffS[] = {2, 4, 8, 16, 30};
    int consecutiveUnproductive = 0;

    for (;;) {
        sockaddr_in peer{};
        int peerLen = sizeof peer;
        SOCKET cfd = accept(sfd, reinterpret_cast<sockaddr*>(&peer), &peerLen);
        if (cfd == INVALID_SOCKET) continue;
        char ip[INET_ADDRSTRLEN] = "?";
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);
        u_long nonBlocking = 1;
        ioctlsocket(cfd, FIONBIO, &nonBlocking);

        // While the previous session ran, the kernel completed this
        // handshake out of the backlog on its own. The receiver drops a
        // socket that says nothing within a few seconds, so it has usually
        // given up and redialled by now — and standing up a whole capture
        // just to fail the first send puts that fresh connection behind a
        // capture start/stop for nothing.
        if (peerGone(cfd)) {
            logMsg("stale queued client from %s; dropping", ip);
            closesocket(cfd);
            continue;
        }
        logMsg("client connected from %s", ip);
        tuneClientSocket(cfd);

        bool unproductive = true;
        auto displays = listDisplays();
        if (opts.displayIndex < 0 || size_t(opts.displayIndex) >= displays.size()) {
            logMsg("capture start failed: display index %d out of range (%zu available)", opts.displayIndex,
                   displays.size());
        } else {
            const DisplayInfo& d = displays[size_t(opts.displayIndex)];
            CaptureEngine capture(opts.fps, d.gdiName, /*cursorInFrames=*/true);
            std::string err;
            if (!capture.start(err)) {
                logMsg("capture start failed: %s", err.c_str());
            } else {
                RECT r = capture.desktopRect();
                RECT fit = fitRect(r.right - r.left, r.bottom - r.top);
                logMsg("capturing %s %ldx%ld -> %ldx%ld", toUtf8(d.gdiName).c_str(), r.right - r.left,
                       r.bottom - r.top, fit.right - fit.left, fit.bottom - fit.top);
                Injector injector([&capture] { return capture.desktopRect(); }, opts.dryRun);
                SessionResult res = ClientSession(cfd, capture, encoder, injector).run();
                capture.stop();
                // Back off only for a capture that will not produce anything.
                // A session that ends because the *client* went away must not
                // count — a discovery probe and, far more often, the
                // receiver's own reconnect arriving while we were still busy
                // both end with zero frames, and counting them stopped
                // accept() exactly when somebody was trying to come back.
                unproductive = res.captureEnded && res.framesSent == 0;
            }
        }
        closesocket(cfd);

        consecutiveUnproductive = unproductive ? consecutiveUnproductive + 1 : 0;
        logMsg("waiting for next client");
        if (unproductive) {
            int i = std::min(consecutiveUnproductive, int(ARRAYSIZE(backoffS))) - 1;
            int wait = backoffS[i];
            logMsg("capture unavailable (%d in a row); waiting %ds before accepting", consecutiveUnproductive, wait);
            ResetEvent(g_wakeEvent);  // drop a stale wake from before this wait
            if (WaitForSingleObject(g_wakeEvent, DWORD(wait) * 1000) == WAIT_OBJECT_0)
                logMsg("woke from sleep; resuming accept loop immediately");
        }
    }
}
