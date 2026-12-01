#ifndef NET_H
#define NET_H

#include <stddef.h>
#include <stdint.h>

#define PROTO_VERSION 3

void net_start(const char *host, int port);
void net_stop(void);
int  net_connected(void);

/* Milliseconds since the last complete message arrived on an established
 * link, or NET_RX_NEVER if nothing ever has.
 *
 * This — not net_connected() — is the honest "the peer is really there"
 * signal, and what the disconnect timers count from. A sleeping Mac still
 * completes TCP handshakes out of its listen backlog while the sender
 * process isn't running, so a bare connect proves nothing; the sender
 * guarantees a frame or a 'P' ping every 3s whenever it is actually awake
 * (PROTOCOL.md liveness rule). */
#define NET_RX_NEVER 0xffffffffu
uint32_t net_rx_age_ms(void);

/* Retarget the client (e.g. the config file changed while disconnected).
 * Takes effect on the reconnect loop's next dial attempt; an established
 * connection is left alone. */
void net_set_target(const char *host, int port);

/* Subnet discovery after repeated dial failures (on by default). An
 * explicit argv target owns the whole run, so main disables it there. */
void net_set_discovery(int enabled);

/* Suspend subnet sweeps while leaving the reconnect dials running — main
 * pauses them for the duration of the screensaver, since nobody is
 * watching and a sweep is a SYN to every host on the /24. Un-pausing
 * refills the per-episode sweep budget and cuts short the current retry
 * backoff, so dismissing the saver retries immediately. */
void net_set_sweep_paused(int paused);

/* Non-zero once after the client has been retargeted, filling host[] with
 * the new address: NET_DISC_SWEEP when discovery found a sender,
 * NET_DISC_PREFERRED when the connected sender named the address it wants
 * us on next time. main persists it to the config file so the self-heal
 * poll doesn't drag the target back to the old address. */
#define NET_DISC_SWEEP     1
#define NET_DISC_PREFERRED 2
int net_take_discovered(char *host, size_t hostlen);

/* Latest-frame-wins hand-off: if a JPEG newer than the last take is
 * pending, swaps it into *buf (caller's old buffer is recycled as the
 * network thread's next slot) and returns its length; else returns 0.
 * buf and cap must start as NULL/0 and belong to the caller between calls. */
size_t net_take_frame(uint8_t **buf, size_t *cap);

/* Cursor overlay (protocol v3). We advertise NET_FEAT_CURSOR in an 'F'
 * message; a sender that understands it stops baking the pointer into
 * frames and sends 'M' (position) and 'I' (image, RGBA straight alpha,
 * <= NET_CURSOR_MAX square) instead, which we draw over the last frame.
 * net_take_cursor fills the latest state and returns non-zero if it
 * changed since the last call (it reads as hidden while disconnected or
 * before the first 'M'). net_take_cursor_image copies a new image into
 * rgba (NET_CURSOR_MAX^2 * 4 bytes) and returns non-zero only if one
 * arrived since the last call. */
#define NET_FEAT_CURSOR 0x01
/* Frames may arrive as 'j' pieces closed by a final 'J', so the sender
 * can slip 'M' positions in between instead of making them wait out a
 * whole 100 KB frame (head-of-line blocking). */
#define NET_FEAT_FRAGMENTS 0x02
#define NET_CURSOR_MAX  64
int net_take_cursor(int *x, int *y, int *visible);
int net_take_cursor_image(uint8_t *rgba, int *w, int *h, int *hot_x, int *hot_y);

void net_send_touch(int finger, int action, int x, int y);
void net_send_key(int sym, int down);

#endif
