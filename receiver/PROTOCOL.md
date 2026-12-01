# Second Screen wire protocol (v3)

Single TCP connection. The **device connects to the server** (device-pull:
no firewall rule needed on webOS — RELATED,ESTABLISHED is allowed).
Set `TCP_NODELAY` on both ends.

Every message, both directions, is framed as:

```
offset  size  field
0       1     type (ASCII byte)
1       4     payload length, big-endian u32
5       n     payload
```

## Server → client

| type | payload | meaning |
|------|---------|---------|
| `J`  | complete baseline JPEG, or the last piece of one | one video frame (≤ 1024×768). After `j` pieces, the payload completes the frame they started |
| `j`  | a piece of a JPEG | v3, only to a client that set `F` bit 1: append to the pending frame; a `J` completes it |
| `M`  | u16be x, u16be y, u8 flags (bit 0 = visible) | v3, only to a client that set `F` bit 0: pointer position in 1024×768 frame coordinates |
| `I`  | u16be w, u16be h, u16be hot_x, u16be hot_y, then w·h·4 bytes RGBA | v3, only to a client that set `F` bit 0: the cursor image (straight alpha, top row first, w and h ≤ 64) |
| `A`  | reserved | audio chunk (Phase 2) |
| `P`  | empty | ping / keepalive (client ignores) |
| `Y`  | `"SSND"`, u8 protocol_version, u8 name_len, name bytes (UTF-8, ≤ 63) | answer to a `Q` probe: yes, I'm a sender, and this is my name |
| `V`  | u8 protocol_version, u8 client_ping_secs, optionally 4 bytes preferred IPv4 address | v2: capability advert, sent at the start of a session before the first frame, and again immediately after any `Y`. The address (since 0.3.2) is the one the server wants the client to dial next time — see Discovery |

The server should apply **latest-frame-wins** on send: keep a 1-slot queue
and drop stale frames rather than letting TCP backpressure grow latency.

It should also send a first frame as soon as a session opens rather than
waiting for the screen to change. A capture API that reports only changes
leaves a reconnected client blank for as long as the display is static.

**Liveness:** the server must send *something* at least every 3 s — a
frame, or a `P` ping when the screen is static. The client drops the
link after 10 s of silence (a sleeping server leaves TCP half-open with
no FIN/RST, so silence is the only dead-peer signal) and falls back to
its reconnect loop.

**Liveness, the other way (v2).** The same half-open problem exists in
reverse and is worse, because the server is single-client: a device that
walks out of WiFi range sends no FIN either, and the server's TCP will
happily retransmit into the void for minutes while its accept loop is
blocked — so the device is back on the network, redialling, and getting
nothing but a socket its own kernel completed out of the backlog.

So the server advertises `V` once per session with the heartbeat interval
it wants (`client_ping_secs`, 0 meaning none), and a client that receives
one sends an empty `P` at that interval. **The server may only apply a
receive deadline to a client that has already sent at least one `P`**, and
must wait forever on one that has not.

That last rule is what makes the version mix safe, in both directions:

- **v1 client, v2 server.** The client ignores `V` (every released one
  drains a message by its length header and acts only on the types it
  knows, in the stream loop and in the discovery handshake alike), so it
  never heartbeats, so the server never arms the deadline and behaves
  exactly as it did before.
- **v1 server, v2 client.** No `V` arrives, so the client sends no `P`,
  and the old server never sees a message type it would log as unknown.

Neither side may infer the other's version from the `H`/`Y`
protocol_version byte for this purpose — it is diagnostic only, and has
never been compared to anything. `V` and the first `P` are the signals.

The client must keep that interval on a clock of its own, not answer
whenever the server's traffic happens to wake it: paced off inbound data,
the heartbeat inherits every stall in that data and misses the deadline on
a healthy link. That was most of the 0.3.1 receiver's drop-outs.

The advert is repeated after a `Y` because a discovering client reads the
socket with its own handshake loop until the `Y` lands, and so has already
consumed the one sent on connect — and it then *adopts* that socket as the
live link rather than redialling (see Discovery below). Without the repeat,
every session established by discovery would run without a heartbeat.

That deadline is 5 s until the connection's first byte arrives. A server
that has just accepted owes one inside the 3 s liveness bound, so a
connection still silent at 5 s is one its kernel completed out of the
listen backlog while the accept loop was busy elsewhere — the client
gives up on those quickly and redials rather than spending the full
dead-link timeout on each.

## Client → server

| type | payload | meaning |
|------|---------|---------|
| `H`  | u16be width, u16be height, u8 protocol_version (=2) | hello, sent on connect |
| `P`  | empty | v2: heartbeat, sent only to a server whose `V` asked for one |
| `F`  | u32be feature bits: bit 0 = CURSOR, bit 1 = FRAGMENTS | v3: sent right after `H`. What this client can do; see Features |
| `Q`  | `"SSCR"`, u8 protocol_version | discovery probe: are you a second-screen sender? |
| `T`  | u8 finger (0–4), u8 action (0=down, 1=move, 2=up), u16be x, u16be y | touch event in screen coords |
| `K`  | u16be SDL keysym, u8 down | key event (virtual keyboard, Phase 2) |

Note: webOS SDL emits a `move` for a finger immediately *before* its
`down` (cursor positioning). Injectors should treat `move` as pointer
positioning only and press/release strictly on `down`/`up`.

## Features (v3)

The client sends `F` right after `H`, listing what it can do. A server
that predates `F` logs it once as unknown and carries on, and a server
never uses a feature the client didn't ask for, so every mix of versions
keeps working. As with `V`/`P`, the version byte decides nothing: `F` is
the signal.

**CURSOR (bit 0): the client draws the pointer.** The server stops
baking the pointer into frames (and sends one fresh frame without it, so
a static screen loses the baked copy), then sends `M` whenever the
pointer moves, at up to 60 Hz, and `I` whenever its shape changes while
it is on the streamed display. Off that display it sends one `M` with
visible clear. The client draws the image over the last frame with the
hotspot at the position, and moves it to a touch point straight away.
Until the first `I` it uses a built-in arrow, and it draws nothing
before the first `M`.

Why: pointer motion used to cost a whole video frame (~100 KB), so the
pointer moved at the video's 3–7 fps over WiFi. An `M` is 10 bytes, and
moving the pointer over a static screen now sends no video at all.

**FRAGMENTS (bit 1): the client reassembles frames.** Frames larger than
16 KB go out as `j` pieces followed by a final `J`, and other messages
(`M`, `P`, `I`) may come between the pieces. The client appends each
`j` to a pending buffer. On `J` it appends the payload if anything is
pending, takes the whole buffer as the frame and clears it. Otherwise
the payload alone is the frame. Pending data is discarded on
disconnect, and latest-frame-wins applies only to completed frames.

Why: one TCP stream is first-in, first-out, so an `M` behind a whole
frame waited for all of it (up to 330 ms measured). In pieces, with a
32 KB server send buffer and positions parked latest-wins until the
next gap, the worst wait measured 50–120 ms.

## Discovery

When the configured address keeps failing, the device sweeps its own /24
with non-blocking connects to the server port and interrogates whatever
accepts. The socket that passes is kept as the live link — the server
starts capturing the moment it accepts, so redialling would cost it a
capture stop/start for nothing.

Discovery is device-driven for the same reason the stream is: webOS only
admits inbound packets conntrack sees as RELATED,ESTABLISHED. A server-side
broadcast beacon never arrives, and neither does an mDNS response —
conntrack keys the reply tuple on the multicast destination, so the
server's unicast answer doesn't match the entry. Outbound unicast TCP is
the only direction that reliably works.

A host that accepts is confirmed in one of two ways:

1. It answers `Q` with a well-formed `Y` (magic `"SSND"`).
2. It ignores `Q` but sends a valid `J` or `P` within 4 s — a server from
   before `Q` existed. A server sends *something* within 3 s of accepting
   (a frame, or a `P` on a static screen), so this identifies pre-0.2.4
   servers without them having to change.

Anything else is closed and the sweep moves on. Servers must therefore
keep ignoring unknown message types rather than dropping the link, and
must serialise `Y` against frame sends — they go out from different
threads and interleaved writes would shred the framing.

A server that is already streaming to another device leaves the probe
sitting in its listen backlog, never answers, and is correctly skipped.

Sweep rate decays with the age of the disconnection — every 15 s for the
first four minutes, every 30 s through the seventh, then 1/min — and
stops entirely while the screensaver is up. The clock restarts when a
link carries traffic or the user dismisses the screensaver.

No sweep runs within 30 s of a link that carried traffic dropping. The
address was good seconds ago, so a failed redial then is the server's
single-client teardown, not a move — and a server answers probes on every
interface it has, so a sweep there can adopt a different address of the
same machine and persist it.

A server with several interfaces answers probes on all of them, so a sweep
adopts whichever answered first. Since 0.3.2 the `V` advert may end with
the server's preferred address — a wired interface if one is up, else its
primary interface — and a client that isn't pinned to a host saves it for
its next dial. It never moves the live link: the link works, and moving it
would cost the server a capture restart. It ignores a preference for an
address it has just failed to reach, so an unreachable interface can't trap
it in a fail-then-sweep loop; a legitimate address change still heals,
because the server then names its new address.

A completed TCP handshake does not count as progress. A sleeping Mac
accepts out of its listen backlog and then says nothing, so the receiver
treats "accepted but never spoke" as a known-good address with a
sleeping sender: it waits 30 s and redials rather than sweeping, because
a sweep would only rediscover the same silent host.
