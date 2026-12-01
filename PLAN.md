# webOS Second Screen — Plan

Use an HP TouchPad (webOS 3.0.5) as a wireless second screen for the Mac,
Duet/Sidecar-style: a virtual display on the Mac, streamed over LAN to a
TouchPad client, with touch (and keyboard) sent back.

## Architecture

- **Mac side** (`sender/`, SwiftPM, macOS 13+): creates a 1024×768 virtual
  display (`CGVirtualDisplay`, private-but-stable API), captures with
  ScreenCaptureKit, JPEG-encodes, serves over TCP (`Server.swift`).
- **TouchPad side** (`receiver/`, PDK/C): SDL 1.2 + OpenGL ES 1.1 app
  (SDL-owned GL context, `SDL_GL_SwapBuffers()`, link `-lGLES_CM` — never
  raw EGL, which causes a 3-layer compositor touch flicker). Decodes MJPEG
  frames, draws a fullscreen textured quad, sends touch/key events back
  over the same socket.
- **Protocol**: framed TCP messages, documented in `receiver/PROTOCOL.md`.

## Key constraints (why the design is what it is)

- PDK apps cannot reach the hardware H.264 decoder — decode has to be
  CPU-bound (dual-core Cortex-A8 + NEON).
- **MJPEG is the codec**: libjpeg-turbo NEON gets ~20–27 fps at 1024×768
  on-device. Decoding straight to RGB565 (not RGB888) for texture upload
  was the fix that got there — RGB888's driver-side conversion was the
  real bottleneck (10 fps → 27 fps).
- Touch: webOS SDL delivers up to 5 fingers via nonstandard
  `event.button.which`; `PDL_GesturesEnable(PDL_FALSE)` lets edge touches
  reach the app. Keyboard: `PDL_SetKeyboardState()` summons the system
  virtual keyboard.
- Toolchain: Linaro GCC 4.9.4 (`arm-linux-gnueabi-`), PalmPDK/PalmSDK,
  novacom deploy — all on the **Linux VM**, which is where the receiver is
  built, packaged and installed from (`receiver/build.sh`, `package.sh`,
  `palm-install`). The Mac builds only the Swift sender. Device glibc is
  2.5-era; builds must avoid glibc ≥2.7 symbols.
- Liveness detection (both directions) must be **bytes received**, never
  socket/connect state — a sleeping peer's kernel keeps completing TCP
  handshakes on its own, and half-open sockets never trigger an error
  path. This exact bug bit the project three separate times (see history)
  before every liveness check was traffic-gated. The mirror rule holds
  for *sending*: a heartbeat keeps its own clock and is never paced by
  inbound traffic — 0.3.1's was, and stalled whenever that traffic did
  (round four, 0.3.2).

## Current status (2026-12-01)

**0.5.0** is released: the sender on GitHub Releases (notarized), and the
receiver IPK attached to the same release, waiting for the App Catalog
submission. It adds protocol v3, with the cursor drawn on the receiver
(history below), and it carries 0.3.2's connectivity fixes, which ran
cleanly for two hours before release. 0.3.2's recovery paths are still
only partly exercised on hardware (backlog). Core product is
feature-complete and stable for daily use:

- Extended virtual desktop (not mirroring), ~20–27 fps MJPEG depending on
  content, touch → mouse.
- Auto-discovery both ways: USB novacom auto-config + WiFi subnet sweep,
  rate-limited to avoid tripping router-side scan protection. USB only
  configures and launches the receiver; the stream always rides WiFi.
- Robustness: dead-peer detection on both sender and receiver, accept-loop
  backoff on capture failure (interruptible immediately on Mac wake),
  idle-exit + screensaver on the receiver, startup update checks on both
  sides (GitHub Releases for sender, App Museum II for receiver — versions
  kept in sync by hand).
- Machine/IP details and control recipes live in memory
  (`secondscreen-network-map.md`), not duplicated here since they change
  often (DHCP).

Not yet done: backlog below. Project is otherwise "at rest" — pick up from
new bug reports or backlog demand.

## Brief history

- **2026-07-25 — Phase 0 (proof of concept, since superseded):** validated
  the idea using off-the-shelf VLC + ffmpeg on the TouchPad — 20 fps H.264
  over WiFi, ~1s latency. Established that a real app shell (not raw
  `/dev/fb0`) is required to hold the screen against Exhibition. The
  hard-won ffmpeg/avfoundation/webOS-firewall lessons from this phase are
  preserved in git history (`git log -p -- PLAN.md`, late July) in case
  audio-streaming work ever revisits that pipeline.
- **2026-07-26 — Phase 1, the real product:** built the custom PDK
  receiver and Mac Swift sender from scratch — MJPEG over TCP,
  latest-frame-wins, touch back-channel. Working end-to-end the same day,
  then extended same day to a true `CGVirtualDisplay` second screen
  instead of mirroring.
- **2026-07-26/27 — Distribution:** signed + notarized Mac app bundle,
  GitHub Releases update-check (sender) / App Museum II (receiver), USB
  auto-config. Shipped as community release **0.2.2**, then **0.2.3**
  (conf-preserving auto-config; receiver idle-exit + screensaver fix for
  the "silent half-open socket" liveness bug, round one).
- **2026-08-03 — 0.2.4:** receiver-initiated WiFi subnet discovery; sender
  answers a discovery probe with its hostname.
- **2026-08-07 — 0.2.5:** receiver's idle/screensaver timers switched from
  connection-based to traffic-based (liveness bug, round two — this time
  on the receiver's read side); sender accept-loop backoff on repeated
  capture failure; sender TCP keepalive to detect a silently-vanished
  client.
- **2026-08-08 — 0.3.0:** receiver-side discovery-sweep rate limiting (was
  aggressive enough to trip router-side protection); sender's backoff wait
  now interrupts immediately on Mac wake instead of finishing out a stale
  interval (`NSWorkspace.didWakeNotification` → `DispatchSemaphore`),
  verified on real hardware.
- **2026-09-02 — 0.3.1:** reconnect latency, after 0.3.0's
  rate limiting turned out to have rationed *reconnects* at the same rate
  as sweeps. A dial is one SYN to an address we already believe in; only
  the /24 sweep is what an IDS scores, so the first two minutes after a
  drop are now treated as a re-check rather than a search (capped dial
  backoff, a ramped rather than flat silent-accept wait, a 5 s deadline on
  a connection's first byte). The sender was compounding it: any session
  that sent 0 frames counted as "capture unavailable", so a receiver's own
  reconnect pushed it into a backoff that stopped `accept()` exactly when
  somebody was trying to come back. Sweep cadence is deliberately
  untouched. Measured on a simulated 25 s stall: 52 s of black screen
  before, 28 s after.
  Also **protocol v2** — a receiver→sender heartbeat, because the sender's
  half-open detection could not work: its keepalive only fires on an idle
  connection and it pings every 3 s, so a receiver that walks out of WiFi
  range leaves the single-client accept loop blocked for minutes. Sender
  advertises `V` on connect, a v2 receiver answers `P` every 3 s, and the
  deadline arms only for a client that has actually heartbeated — which is
  what keeps every older receiver working untouched (they all drain unknown
  message types by length, verified back to the first release). This is the
  liveness bug, round three; see `PROTOCOL.md` for the compatibility
  argument.
- **2026-09-10 — 0.3.2:** classroom drop-outs. Most were the sender
  hanging up on a healthy link, because the receiver sent its heartbeat
  only when inbound data woke its read loop — so it stalled whenever the
  sender's traffic did. It now keeps its own clock (500 ms `recv()` tick,
  deadlines counted from the last byte). Reconnects to a static slide
  stayed blank because ScreenCaptureKit emits nothing for an unchanged
  screen: the sender now opens each session with a screenshot, and the
  receiver holds its last frame 15 s. Drops also retargeted the receiver
  — one failed redial (the sender's single-client teardown race) set off a
  sweep that adopted the Mac's WiFi address over its wired one — so
  discovery now waits 30 s after a working link drops, and the sender
  names its preferred address in `V`. Not established: WiFi power-save as
  a cause, or App Nap stretching the sender's keepalive (sessions hold an
  App Nap opt-out as insurance). The keepalive can't be starved by a slow
  `send()`: `P` and `J` share one ordered stream.

- **2026-12-01 — protocol v3, the receiver draws the cursor:** the video
  ran at 3–7 fps over WiFi (~100 KB frames at ~9 Mbps; the TouchPad itself
  could draw ~16 fps), and a pointer baked into it jumped around under a
  human hand. The receiver now draws the pointer from 10-byte `M`
  positions (60 Hz) and an `I` image, and the sender stops baking it in
  (`F` bit 0). That left a stutter every few seconds: positions queued
  behind whole frames on the one TCP stream, up to 330 ms. Frames now go
  in 16 KB `j` pieces with positions slotted between them (`F` bit 1,
  32 KB send buffer), and the receiver decodes on a worker thread so a
  50 ms decode no longer freezes the cursor. Worst position wait is now
  50–120 ms, with a rare ~1 s spike that looks like the WiFi link itself.
  User: "very smooth". Built by two agents in turns (Mac: sender, Linux
  VM: receiver). The USB mouse-relay idea was parked: the position is
  tiny, so WiFi carries it fine once it isn't stuck behind frames.

- **2026-12-01 — Windows sender (`sender-windows/`):** a C++/Win32 port
  of the Mac sender speaking the same protocol v3, so the TouchPad app is
  unchanged. Desktop Duplication capture, WIC JPEG, `SendInput`, the
  cursor relay from `GetCursorInfo` on its own 60 Hz clock, and frame
  pieces. The second screen is a [Virtual Display
  Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver)
  monitor (MIT, signed by SignPath Foundation), found by its EDID name
  "VDD by MTT" (its `\\.\DISPLAYn` name changes on every driver
  reload), kept at 1024×768 unelevated, and re-found inside a session
  after a reload. One unsigned Inno Setup installer with one admin
  prompt installs the driver through our own SetupAPI code (no devcon,
  no TrustedPublisher change) and the firewall rule. It removes the
  driver on uninstall only if it installed it. Built by a Mac agent and
  a Windows-VM agent in turns. On the real TouchPad: up to 14 fps at the
  WiFi ceiling; worst pointer waits about twice the Mac's under heavy
  video (100–220 ms sender-side, 140–330 ms arriving, rare ~700 ms
  spikes).
  On a physical PC (Intel HD 4600), first test: the pointer froze for up
  to 2 s. There were two causes. The VDD presents about once a second
  even when idle, and each present was re-sent as an identical JPEG.
  Cursor images also queued behind frames and stalled the 60 Hz relay.
  Fixed by skipping byte-identical frames and giving `I` a latest-wins
  slot like `M`. Idle sweep: 0 waits over 50 ms (user: "buttery smooth").
  Under a repainting window: 12–15 fps, worst wait about 680 ms
  ("acceptable and usable"). Shipped in the 0.5.0 release as a Windows
  preview.

## Future ideas / backlog

- **Windows: hold the frame rate down while the pointer moves**, if the
  user finds the Windows pointer less smooth than the Mac's. The link sits
  at its ~7.5 Mbps ceiling under heavy video, and that is what delays `M`.
  A cheaper first try: shrink frame pieces and `SO_SNDBUF` (16/32 KB →
  8/16 KB), which halves what can queue ahead of `M` at some cost in
  throughput. Measure on the physical PC (worst waits about 680 ms under
  a repainting window).

- **Mac sender: wake the frame loop when the client goes.** On a static
  screen `ClientSession.run()` sits out the rest of its 3 s mailbox wait
  after the reader sees the client close, so a redialling receiver waits
  in the backlog. The Windows sender fixed this by having the reader wake
  the mailbox (measured: the session ends 0.3 s after the client closes,
  not ~3 s). Port it.

- **Dirty-rect JPEG tiles** (deferred by the user at 0.5.0: revisit only
  if the pointer doesn't hold up in real use). Sending only changed
  regions would cut frame bytes, and with them the remaining 50–120 ms
  pointer wait, and would speed up hover feedback.

- **Verify 0.3.2's recovery paths on hardware.** The 15 s frame hold,
  the 30 s discovery grace and the address preference only act on an
  unplanned reconnect or a mismatched conf. For the preference: point the
  receiver's conf at the Mac's WiFi address, relaunch, expect
  `sender prefers <wired>` while the link stays put, and the next
  reconnect to land on wired.
- **Open: App Nap or the air?** Idle-screen pings reached the TouchPad
  7–9 s apart although the sender sends one every 3 s. Only a capture on
  the Mac side can say which; 0.3.2's App Nap opt-out is untested
  insurance.
- **Logs that survive a diagnosis.** The receiver truncates its log on
  every launch (`fopen(LOG_PATH, "w")` in `main.c`), losing whatever the
  previous run logged. The sender's log has no dates,
  so two days' timestamps merge silently, and it is written from two
  threads without serialisation, so lines arrive out of order.
- **Virtual display comes up 1×1 on every launch** and needs 3–4
  re-applies before it takes — the retry is load-bearing, which points at
  a real race in the `CGVirtualDisplay` setup.
- A wired port on a network the TouchPad can't reach would still be
  advertised as preferred. The receiver's just-failed guard limits that
  to one outage (grace window plus a sweep) before it stops listening.
- **v2 scope** (deferred from initial release): keyboard support (`K`
  messages — protocol exists, no receiver-side UI yet), audio streaming
  (ScreenCaptureKit system audio → TouchPad ALSA, `A` messages),
  scroll/right-click gestures, in-app server-address UI instead of
  conf-file editing, on-screen connection-state toast.
- **Stretch:** software H.264 (ffmpeg NEON asm) for higher fps / lower
  bandwidth than MJPEG, if the CPU budget allows.
- **VLC-Qt patch** (low priority; Linux VM on the other Intel Mac,
  `~/Projects/vlc-qt`): the VLC port's `MainWindow` still can't open
  network URLs (hardcodes `localFile=true`) — only matters if the project
  ever goes back to a VLC-based player instead of the custom receiver.

## Useful device facts

- App installs: `/media/cryptofs/apps/usr/palm/applications/<app-id>/`
  (read-only). User storage: `/media/internal/` (writable; receiver logs
  to `org.webosarchive.secondscreen.log` here).
- Kill PDK apps via novacom `killall` (`palm-launch -c` doesn't work).
- Deploy loop without reinstalling the IPK: `killall secondscreen`, then
  `novacom put file:///media/cryptofs/apps/.../secondscreen` + chmod +x,
  relaunch (kill first — `novacom put` fails "file open failed" against a
  running binary).
- novacom `run` arg-passing after `--` is unreliable — pipe commands to
  `/bin/sh` stdin instead.
- After committing sender changes: rebuild AND reinstall to
  /Applications before testing — a stale running `.app` looks exactly
  like a regression.
- `tcpdump` is on the device (`/usr/sbin/tcpdump`). novacom mangles
  quoted filter arguments, so write the BPF to a file on-device and pass
  `-F`; `-p` keeps it non-promiscuous, and it costs no measurable CPU.
- While the TouchPad's USB is attached to the Linux VM, the Mac sender's
  autolaunch can't reach it (logs `autolaunch: no TouchPad on USB`).
