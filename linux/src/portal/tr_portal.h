#pragma once

/*
 * xdg-desktop-portal backend (KDE Plasma, GNOME and other compositors that do not
 * expose the wlroots screencopy / virtual-pointer protocols).
 *
 * One combined RemoteDesktop + ScreenCast portal session is shared by every
 * capture and input object in the process. Capture objects hold references;
 * the session is closed when the last reference is released. The first
 * session ever needs the user to approve the desktop's permission dialog;
 * after that a persistent restore token (saved in the TailRemote config dir)
 * lets later sessions start without a prompt.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TR_PORTAL_MAX_STREAMS 8

typedef struct {
    uint32_t node_id;
    int32_t  x;       /* logical position in compositor space */
    int32_t  y;
    int32_t  width;   /* logical size (input coordinates use this space) */
    int32_t  height;
    bool     has_position;
} tr_portal_stream_t;

/* True when this process should use the portal backend instead of wlroots protocols.
 * Decided once: TAILREMOTE_BACKEND=portal|wlr overrides; otherwise portal is used when
 * the compositor does not advertise zwlr_screencopy_manager_v1. */
bool tr_portal_backend_active(void);

/* Short human-readable backend tag for diagnostics ("portal" or "wlroots"). */
const char *tr_portal_backend_name(void);

/* Acquire a reference to the shared session (opening it if needed).
 * show_cursor selects embedded vs hidden cursor; if the live session uses a different
 * mode and nobody else holds it, it is reopened. Returns 0 on success.
 * interactive_timeout_ms bounds how long to wait for the permission dialog. */
int tr_portal_acquire(bool show_cursor, int interactive_timeout_ms);

/* Release one reference; the session closes when the count drops to zero. */
void tr_portal_release(void);

/* Session generation: bumps each time a new session is opened. 0 = none. */
uint64_t tr_portal_generation(void);

/* Copy the current session's streams. Returns count (0 when no session). */
int tr_portal_streams(tr_portal_stream_t *out, int max_out);

/* Pick the stream that best matches a display (by logical position); falls back to
 * the first stream. Returns false when there is no session. */
bool tr_portal_pick_stream(int32_t disp_x, int32_t disp_y, tr_portal_stream_t *out);

/* Open a fresh PipeWire remote fd for the current session (caller closes). -1 on error. */
int tr_portal_open_pipewire_remote(void);

/* Input injection; silently ignored when no session is open or devices were denied. */
bool tr_portal_input_ready(void);
void tr_portal_pointer_motion_abs(uint32_t node_id, double x, double y);
void tr_portal_pointer_button(int32_t evdev_button, bool down);
/* Smooth scroll in Wayland axis units (positive = down/right, like wl_pointer.axis). */
void tr_portal_pointer_axis(double dx, double dy);
void tr_portal_keyboard_keycode(int32_t evdev_keycode, bool down);

/* Keep the desktop from locking or dimming the screen while viewers are connected. */
void tr_portal_set_screensaver_inhibit(bool active);

/* Whether a restore token is saved (i.e. the user approved access before). */
bool tr_portal_has_restore_token(void);

/* Open a session interactively to obtain and save a restore token, then close it.
 * Returns 0 on success. Used on first start and by `tailremote portal-setup`. */
int tr_portal_authorize(int timeout_ms);

/* Last error text for diagnostics (empty when none). */
void tr_portal_last_error(char *out, size_t cap);

#ifdef __cplusplus
}
#endif
