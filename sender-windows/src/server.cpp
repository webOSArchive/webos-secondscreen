#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#include <powrprof.h>

#include "server.h"

#include "canvas.h"
#include "capture.h"
#include "cursor.h"
#include "driver.h"
#include "encoder.h"
#include "injector.h"
#include "log.h"
#include "netinfo.h"
#include "tray.h"
#include "vdd.h"
#include "watch.h"

#include <atomic>
#include <cctype>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <mutex>
#include <thread>
#include <vector>

// Diagnostic only: PROTOCOL.md forbids inferring anything from it.
static constexpr uint8_t kProtoVersion = 3;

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

// --------------------------------------------------------- display layout
//
// Which screen a session streams: the VDD second screen when it is part of
// the desktop (and not --mirror), else a mirrored display. Win+P and the
// Display settings can take the second screen out of the desktop at any
// moment (Duplicate, "PC screen only") while the driver stays installed;
// that state is announced rather than left to look like a silent mirror.

enum class Target { SecondScreen, Mirror };

static const ServerOptions* g_opts = nullptr;
static std::atomic<unsigned> g_layoutEpoch{0};   // bumped on every settled layout change
static std::atomic<bool> g_secondScreenOff{false};
static std::mutex g_sessionLock;                  // guards the three below
static FrameMailbox* g_activeMailbox = nullptr;   // the running session's, to wake it
static std::string g_streamingTo;                 // client address, "" when waiting
static Target g_streamingTarget = Target::Mirror;

static Target wantedTarget() { return !g_opts->mirror && findVirtualDisplay() ? Target::SecondScreen : Target::Mirror; }

static const char* targetName(Target t) { return t == Target::SecondScreen ? "second screen" : "mirroring"; }

static void refreshStatus() {
    std::string to;
    Target target;
    {
        std::lock_guard<std::mutex> l(g_sessionLock);
        to = g_streamingTo;
        target = g_streamingTarget;
    }
    const bool off = g_secondScreenOff;
    // Worded for what the user sees on the TouchPad (a copy of this screen),
    // not for Windows' state (the virtual monitor left out of the desktop).
    if (to.empty())
        setStatus(off ? "Waiting for TouchPad (it will mirror this screen: Win+P → Extend for a second screen)"
                      : "Waiting for TouchPad…");
    else if (target == Target::Mirror)
        setStatus("Mirroring to " + to + (off ? " (Win+P → Extend for a second screen)" : ""));
    else
        setStatus("Second screen on " + to);
}

/// The driver is installed but its monitor isn't part of the desktop.
/// Announced once each time it goes off; mirroring carries on meanwhile,
/// which beats a blank TouchPad.
static void checkSecondScreen() {
    const bool off = !g_opts->mirror && !findVirtualDisplay() && vddDevicePresent();
    const bool was = g_secondScreenOff.exchange(off);
    if (off && !was) {
        logMsg("virtual display not extended (Win+P set to Duplicate or one screen?); mirroring until it is");
        showNotice("TouchPad is mirroring this screen",
                   "To use it as a second screen instead, press Win+P and choose Extend. "
                   "Click for display settings.",
                   "ms-settings:display");
    } else if (!off && was) {
        logMsg("virtual display extended again; second screen available");
    }
    refreshStatus();
}

/// From the display watcher, once a layout change has settled.
static void onLayoutChanged() {
    g_layoutEpoch++;
    logMsg("display layout changed");
    checkSecondScreen();
    std::lock_guard<std::mutex> l(g_sessionLock);
    if (g_activeMailbox) g_activeMailbox->wake();  // let the session re-check its target now
}

// ---------------------------------------------------------------- sockets
//
// Client sockets are non-blocking and every wait is a select() with a
// timeout. Two reasons: Windows documents a socket whose SO_RCVTIMEO
// expired as being in an indeterminate state (so the Mac's "short receive
// timeout, loop over it" can't be copied), and a send blocked on a dead
// link must be abortable from the reader thread when the client's
// heartbeat stops.

/// Why the last sendAll/recvFull on this thread failed: a Winsock error
/// (10060 WSAETIMEDOUT = retransmission or keepalive gave up, 10054 reset,
/// 10053 aborted), or 0 for an orderly close or our own abort. Logged when a
/// session ends, so a drop says which mechanism caught it.
static thread_local int t_sockErr = 0;

/// >0 ready, 0 timed out, <0 error.
static int waitSocket(SOCKET s, bool forWrite, int ms) {
    fd_set fs;
    FD_ZERO(&fs);
    FD_SET(s, &fs);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    return select(0, forWrite ? nullptr : &fs, forWrite ? &fs : nullptr, nullptr, &tv);
}

static bool sendAll(SOCKET s, const uint8_t* p, size_t n, const std::atomic<bool>& abort) {
    t_sockErr = 0;
    size_t off = 0;
    while (off < n) {
        if (abort) return false;
        int r = send(s, reinterpret_cast<const char*>(p + off), int(std::min<size_t>(n - off, 1 << 20)), 0);
        if (r > 0) {
            off += size_t(r);
            continue;
        }
        int e = WSAGetLastError();
        if (r == SOCKET_ERROR && e == WSAEWOULDBLOCK) {
            if (waitSocket(s, true, 500) < 0) {
                t_sockErr = WSAGetLastError();
                return false;
            }
            continue;
        }
        t_sockErr = e;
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
    t_sockErr = 0;
    size_t got = 0;
    while (got < n) {
        if (abort) return false;
        int w = waitSocket(s, false, 1000);
        if (w == 0) {
            if (giveUp()) return false;
            continue;
        }
        if (w < 0) {
            t_sockErr = WSAGetLastError();
            return false;
        }
        int r = recv(s, reinterpret_cast<char*>(buf + got), int(n - got), 0);
        if (r > 0) {
            got += size_t(r);
            continue;
        }
        if (r == 0) return false;
        int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK) continue;
        t_sockErr = e;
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
    bool retarget = false;  // ended so the receiver redials onto a different screen
};

class ClientSession {
public:
    ClientSession(SOCKET fd, CaptureEngine& cap, JpegEncoder& enc, Injector& inj, Target target)
        : fd_(fd), cap_(cap), enc_(enc), inj_(inj), target_(target) {}

    SessionResult run();

private:
    // Frames go out from run(), the discovery reply from readLoop() and the
    // pointer from the cursor relay; without the lock their sends could
    // interleave and shred the framing.
    bool sendFramed(uint8_t type, const uint8_t* p = nullptr, size_t n = 0) {
        std::lock_guard<std::mutex> l(sendLock_);
        return sendMsg(fd_, type, p, n, dead_);
    }
    bool sendAdvert();
    bool clientQuiet();
    void readLoop();
    void startCursorOverlay();

    bool sendFrame(const std::vector<uint8_t>& jpeg);
    bool sendCursor(uint8_t type, const std::vector<uint8_t>& payload);
    bool retryCursor();
    bool flushCursorLocked();
    std::pair<double, int> cursorWaitStats();

    SOCKET fd_;
    CaptureEngine& cap_;
    JpegEncoder& enc_;
    Injector& inj_;
    const Target target_;
    std::mutex sendLock_;
    std::atomic<bool> dead_{false};  // either side has given up; aborts sends and reads
    // Reader thread only (readLoop and the giveUp check it passes down).
    ULONGLONG lastRx_ = GetTickCount64();
    bool heartbeatArmed_ = false;

    // Frame fragmentation (v3 `F` bit 1). Set by the reader, read by the
    // frame loop.
    std::atomic<bool> fragmentFrames_{false};
    static constexpr size_t kFragmentBytes = 16 * 1024;

    // Latest-wins slots for `I` and `M`: an image or position that can't go
    // out right now because a frame holds the socket waits here, and the
    // frame sender flushes it between pieces (image first). Only the newest
    // of each matters: the receiver keeps one image and one position. The
    // image has a slot too, not just a queue for the lock: waiting there
    // behind a frame stalled the 60 Hz relay, so positions stopped being
    // taken at all (measured on a real PC whose pointer changed shape
    // often, 2026-12-01).
    std::mutex cursorSlotLock_;
    std::optional<std::vector<uint8_t>> pendingI_;
    std::optional<std::vector<uint8_t>> pendingM_;
    std::optional<ULONGLONG> parkedAtUs_;  // when the oldest unsent position was parked
    double mWaitWorstMs_ = 0;              // since the last cursorWaitStats()
    int mWaitSlow_ = 0;                    // positions that waited > 50 ms

    // The v3 cursor overlay: started by the reader on `F`, stopped by run().
    std::mutex cursorLock_;
    std::unique_ptr<CursorRelay> cursorRelay_;
    bool sessionOver_ = false;
};

static ULONGLONG nowUs() {
    static const double usPerTick = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1e6 / double(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return ULONGLONG(double(c.QuadPart) * usPerTick);
}

/// Delivery delay of `M` since the last call: (worst ms, count over 50 ms).
std::pair<double, int> ClientSession::cursorWaitStats() {
    std::lock_guard<std::mutex> l(cursorSlotLock_);
    auto r = std::make_pair(mWaitWorstMs_, mWaitSlow_);
    mWaitWorstMs_ = 0;
    mWaitSlow_ = 0;
    return r;
}

/// Call with sendLock_ held. Sends the parked image and position, if any,
/// in that order (a shape change lands before the move that carries the
/// pointer onto whatever changed it).
bool ClientSession::flushCursorLocked() {
    std::optional<std::vector<uint8_t>> img, m;
    {
        std::lock_guard<std::mutex> l(cursorSlotLock_);
        img.swap(pendingI_);
        m.swap(pendingM_);
        if (m && parkedAtUs_) {
            double ms = double(nowUs() - *parkedAtUs_) / 1000.0;
            mWaitWorstMs_ = std::max(mWaitWorstMs_, ms);
            if (ms > 50) mWaitSlow_++;
        }
        parkedAtUs_.reset();
    }
    if (img && !sendMsg(fd_, 'I', img->data(), img->size(), dead_)) return false;
    if (!m) return true;
    return sendMsg(fd_, 'M', m->data(), m->size(), dead_);
}

/// Relay tick: retry an image or position parked after the last frame piece
/// had already flushed the slots, rather than waiting for the next move.
bool ClientSession::retryCursor() {
    {
        std::lock_guard<std::mutex> l(cursorSlotLock_);
        if (!pendingM_ && !pendingI_) return true;
    }
    std::unique_lock<std::mutex> s(sendLock_, std::try_to_lock);
    if (!s.owns_lock()) return true;
    return flushCursorLocked();
}

/// The cursor relay's way out. `I` and `M` never block behind a frame:
/// they're parked, then sent by whoever holds the socket next.
bool ClientSession::sendCursor(uint8_t type, const std::vector<uint8_t>& payload) {
    if (type != 'M' && type != 'I') return sendFramed(type, payload.data(), payload.size());
    {
        std::lock_guard<std::mutex> l(cursorSlotLock_);
        if (type == 'I') {
            pendingI_ = payload;
        } else {
            pendingM_ = payload;
            if (!parkedAtUs_) parkedAtUs_ = nowUs();
        }
    }
    std::unique_lock<std::mutex> s(sendLock_, std::try_to_lock);
    if (!s.owns_lock()) return true;  // a frame will flush it
    return flushCursorLocked();
}

/// One video frame. To a receiver that reassembles them, it goes out in
/// pieces (`j` … `j`, then a final `J`) with the socket released between
/// pieces and any parked position sent in the gap, so the pointer waits for
/// at most one piece rather than a whole frame.
bool ClientSession::sendFrame(const std::vector<uint8_t>& jpeg) {
    if (!fragmentFrames_ || jpeg.size() <= kFragmentBytes) {
        std::lock_guard<std::mutex> l(sendLock_);
        return sendMsg(fd_, 'J', jpeg.data(), jpeg.size(), dead_) && flushCursorLocked();
    }
    for (size_t off = 0; off < jpeg.size();) {
        size_t end = std::min(off + kFragmentBytes, jpeg.size());
        bool last = end == jpeg.size();
        std::lock_guard<std::mutex> l(sendLock_);
        if (!sendMsg(fd_, last ? 'J' : 'j', jpeg.data() + off, end - off, dead_) || !flushCursorLocked())
            return false;
        off = end;
    }
    return true;
}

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

void ClientSession::startCursorOverlay() {
    std::lock_guard<std::mutex> l(cursorLock_);
    if (cursorRelay_ || sessionOver_) return;
    cursorRelay_ = std::make_unique<CursorRelay>(
        [this] { return cap_.desktopRect(); },
        [this](uint8_t type, const std::vector<uint8_t>& p) { return sendCursor(type, p); },
        [this] { return retryCursor(); }, [this] { return cursorWaitStats(); });
    cap_.setCursorInFrames(false);
    cursorRelay_->start();
    logMsg("client draws its own cursor; streaming pointer position instead");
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
        case 'F':
            // v3 feature bits. FRAGMENTS: the receiver reassembles `j`
            // pieces, so frames can be cut up and the pointer slotted
            // between them. A small send buffer goes with it — whatever sits
            // in the kernel queue is ahead of the next `M` no matter how we
            // cut the frames. CURSOR: the receiver draws the pointer over the
            // last frame, so stop baking it into the video and stream its
            // position and image instead.
            if (len < 4) break;
            if ((payload[3] & 0x02) && !fragmentFrames_) {
                int sndbuf = 32 * 1024;
                setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof sndbuf);
                fragmentFrames_ = true;
                logMsg("client reassembles frames; sending them in %zu KB pieces", kFragmentBytes / 1024);
            }
            if (payload[3] & 0x01) startCursorOverlay();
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
    if (!dead_) {
        if (t_sockErr)
            logMsg("client: receive failed (Winsock error %d)", t_sockErr);
        else if (!heartbeatArmed_ || GetTickCount64() - lastRx_ <= kClientSilenceMs)
            logMsg("client closed the connection");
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
    int unchanged = 0;
    ULONGLONG t0 = GetTickCount64(), lastTx = t0;
    std::vector<uint8_t> jpeg, lastSent;
    auto sendFailed = [&](const char* what) {
        if (!dead_ && t_sockErr) logMsg("client: %s failed (Winsock error %d)", what, t_sockErr);
    };
    unsigned layoutSeen = g_layoutEpoch;
    for (;;) {
        Frame f;
        Take t = cap_.mailbox.take(3000, f);
        if (t == Take::Closed) {
            logMsg("capture ended");
            res.captureEnded = true;
            break;
        }
        if (dead_) break;
        // The layout changed (Win+P, Display settings): if this session is
        // now streaming the wrong screen, end it. The receiver redials in a
        // few seconds and the next session picks the right one. A session
        // whose screen is still the right one carries on untouched.
        if (unsigned e = g_layoutEpoch; e != layoutSeen) {
            layoutSeen = e;
            Target want = wantedTarget();
            if (want != target_) {
                logMsg("display layout changed: switching from %s to %s; the TouchPad will reconnect",
                       targetName(target_), targetName(want));
                res.retarget = true;
                break;
            }
        }
        if (t == Take::Timeout) {
            // Static screen: the keepalive doubles as dead-client detection.
            if (!sendFramed('P')) {
                sendFailed("ping");
                break;
            }
            lastTx = GetTickCount64();
            continue;
        }
        ULONGLONG a = nowUs();
        if (!enc_.encode(f, cap_.cursorInFrames(), jpeg)) continue;
        encodeMs += double(nowUs() - a) / 1000.0;
        // Windows presents an idle display about once a second (a virtual
        // display at least, on the VM and on a real PC), and the pointer
        // moving can present too; each came out as the same picture, a
        // full JPEG at a time on a link the pointer shares. Same pixels give
        // the same bytes, so an unchanged frame is skipped, which leaves
        // only real changes on the wire, as on the Mac (ScreenCaptureKit
        // reports changes only).
        if (jpeg == lastSent) {
            unchanged++;
            // The idle keepalive below still has to go out every 3 s, as it
            // would if these presents had never arrived.
            if (GetTickCount64() - lastTx >= 3000) {
                if (!sendFramed('P')) {
                    sendFailed("ping");
                    break;
                }
                lastTx = GetTickCount64();
            }
            continue;
        }
        if (!sendFrame(jpeg)) {
            sendFailed("frame send");
            break;
        }
        lastSent = jpeg;
        lastTx = GetTickCount64();
        res.framesSent++;
        bytes += jpeg.size();
        if (res.framesSent % 100 == 0) {
            double dt = std::max(0.001, double(GetTickCount64() - t0) / 1000.0);
            logMsg("%d frames: %.1f fps, encode %.1f ms/frame, %.1f Mbps (last %zu KB); %d unchanged skipped",
                   res.framesSent, 100 / dt, encodeMs / 100, double(bytes) * 8 / dt / 1e6, jpeg.size() / 1024,
                   unchanged);
            encodeMs = 0;
            bytes = 0;
            unchanged = 0;
            t0 = GetTickCount64();
        }
    }
    dead_ = true;
    shutdown(fd_, SD_BOTH);  // unblock the reader if it's still waiting
    reader.join();
    {
        std::lock_guard<std::mutex> l(cursorLock_);
        sessionOver_ = true;
        if (cursorRelay_) cursorRelay_->stop();  // its sends abort on dead_
    }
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
    g_opts = &opts;
    checkSecondScreen();
    startDisplayWatcher(onLayoutChanged);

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
        // The second screen when there is one (unless told to mirror),
        // decided per session so a VDD monitor added or removed since the
        // last one is noticed. Its \\.\DISPLAYn changes on every driver
        // reload, so it is looked up by monitor name each time capture asks.
        checkSecondScreen();  // the watcher may have missed a change made while we were busy
        std::function<std::wstring()> resolve;
        const Target target = wantedTarget();
        const char* what = targetName(target);
        if (target == Target::SecondScreen) {
            resolve = [] {
                ensureVirtualDisplayMode(kCanvasW, kCanvasH);
                auto d = findVirtualDisplay();
                return d ? d->gdiName : std::wstring();
            };
        } else {
            // Mirroring sticks to the display it started on, by name: during
            // a rearrange the list's order shifts, and looking it up by index
            // again made one session hop DISPLAY1 → DISPLAY14 → DISPLAY1
            // (2026-12-01).
            auto ds = listDisplays();
            const int idx = opts.displayIndex;
            std::wstring name;
            if (idx >= 0 && size_t(idx) < ds.size())
                name = ds[size_t(idx)].gdiName;
            else
                logMsg("display index %d out of range (%zu available)", idx, ds.size());
            resolve = [name] { return name; };
        }
        {
            CaptureEngine capture(opts.fps, resolve, /*cursorInFrames=*/true);
            std::string err;
            if (!capture.start(err)) {
                logMsg("capture start failed: %s", err.c_str());
            } else {
                RECT r = capture.desktopRect();
                RECT fit = fitRect(r.right - r.left, r.bottom - r.top);
                logMsg("%s: capturing %ldx%ld at (%ld,%ld) -> %ldx%ld", what, r.right - r.left, r.bottom - r.top,
                       r.left, r.top, fit.right - fit.left, fit.bottom - fit.top);
                {
                    std::lock_guard<std::mutex> l(g_sessionLock);
                    g_activeMailbox = &capture.mailbox;
                    g_streamingTo = ip;
                    g_streamingTarget = target;
                }
                refreshStatus();
                Injector injector([&capture] { return capture.desktopRect(); }, opts.dryRun);
                SessionResult res = ClientSession(cfd, capture, encoder, injector, target).run();
                {
                    std::lock_guard<std::mutex> l(g_sessionLock);
                    g_activeMailbox = nullptr;
                    g_streamingTo.clear();
                }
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
            setStatus("Capture unavailable — retrying in " + std::to_string(wait) + " s");
            ResetEvent(g_wakeEvent);  // drop a stale wake from before this wait
            if (WaitForSingleObject(g_wakeEvent, DWORD(wait) * 1000) == WAIT_OBJECT_0)
                logMsg("woke from sleep; resuming accept loop immediately");
        }
        refreshStatus();
    }
}
