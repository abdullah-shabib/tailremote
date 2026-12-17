#pragma once

#include "tr_capture.h"

#include <stdatomic.h>
#include <stdbool.h>

typedef struct tr_capture_portal tr_capture_portal_t;

tr_capture_portal_t *tr_capture_portal_create(const char *display_id, int target_fps,
                                              tr_frame_cb on_frame, void *userdata,
                                              atomic_bool *active_flag);
int tr_capture_portal_start(tr_capture_portal_t *pc);
void tr_capture_portal_stop(tr_capture_portal_t *pc);
void tr_capture_portal_set_show_cursor(tr_capture_portal_t *pc, bool show);
void tr_capture_portal_disable_dmabuf(tr_capture_portal_t *pc);
void tr_capture_portal_request_settle(tr_capture_portal_t *pc);
void tr_capture_portal_destroy(tr_capture_portal_t *pc);

/* Enumerate outputs through core Wayland protocols (wl_output v4 + xdg-output). */
int tr_capture_list_displays_wayland(tr_display_t *out, int max_out);
