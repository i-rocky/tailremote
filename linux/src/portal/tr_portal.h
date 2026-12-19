#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int      pw_fd;           /* Owned by caller (close when done); -1 on error */
    uint32_t node_id;         /* PipeWire video stream node ID */
    uint32_t stream_w;        /* Logical stream width from portal (0 if unspecified) */
    uint32_t stream_h;        /* Logical stream height from portal (0 if unspecified) */
    uint32_t devices;         /* Granted RemoteDesktop device bitmask */
    bool     embedded_cursor; /* True when cursor is embedded in the stream */
} tr_portal_info_t;

/* Returns true if org.freedesktop.portal.Desktop RemoteDesktop+ScreenCast is reachable. */
bool tr_portal_available(void);

/* Ensure the shared RemoteDesktop + ScreenCast portal session is active and
 * return a dup'd PipeWire remote fd plus stream metadata. Returns 0 on success. */
int tr_portal_ensure_session(tr_portal_info_t *out);

/* Update fallback logical dimensions if portal Start did not report a stream size. */
void tr_portal_update_stream_size(uint32_t width, uint32_t height);

/* Returns true if a portal session is currently active. */
bool tr_portal_is_active(void);

/* Returns true if the active portal stream embeds the compositor cursor. */
bool tr_portal_is_cursor_embedded(void);

/* Mark the current portal session invalid so the next call re-establishes it. */
void tr_portal_invalidate_session(void);

/* Close the shared portal session and D-Bus connection cleanly (e.g., on host stop). */
void tr_portal_shutdown(void);

/* RemoteDesktop input notifications (thread-safe, fire-and-forget over sd-bus). */
void tr_portal_notify_pointer_motion_abs(double norm_x, double norm_y);
void tr_portal_notify_pointer_button(int32_t evdev_btn, uint32_t state);
void tr_portal_notify_pointer_axis(double dx, double dy);
void tr_portal_notify_keyboard_keycode(int32_t evdev_keycode, uint32_t state);

#ifdef __cplusplus
}
#endif
