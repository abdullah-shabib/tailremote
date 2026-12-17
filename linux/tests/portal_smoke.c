/* Manual smoke test for the xdg-desktop-portal backend (needs a live desktop session).
 * Usage: portal_smoke [seconds] [--move]
 * Restores the saved portal session (no dialog if approved before), captures frames
 * for N seconds, prints format and frame rate, and optionally nudges the pointer. */
#include "portal/tr_portal.h"
#include "capture/tr_capture_portal.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static atomic_int g_frames;
static atomic_int g_settle;
static atomic_bool g_dmabuf;
static uint32_t g_w, g_h, g_fmt;

static void on_frame(const tr_frame_t *f, void *ud) {
    (void)ud;
    if (f->is_settle) atomic_fetch_add(&g_settle, 1);
    else atomic_fetch_add(&g_frames, 1);
    atomic_store(&g_dmabuf, f->is_dmabuf);
    g_w = f->width; g_h = f->height; g_fmt = f->drm_format;
}

int main(int argc, char **argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 3;
    bool move = argc > 2 && strcmp(argv[2], "--move") == 0;
    bool scroll = argc > 2 && strcmp(argv[2], "--scroll") == 0;
    printf("backend=%s token=%s\n", tr_portal_backend_name(), tr_portal_has_restore_token() ? "yes" : "no");

    tr_display_t d[8];
    int n = tr_capture_list_displays_wayland(d, 8);
    for (int i = 0; i < n; ++i)
        printf("display %s '%s' %dx%d@%dHz pos=%d,%d scale=%.2f primary=%d\n", d[i].id, d[i].name,
               d[i].width, d[i].height, d[i].refresh_hz, d[i].x, d[i].y, (double)d[i].scale, d[i].primary);

    atomic_bool active;
    atomic_init(&active, false);
    tr_capture_portal_t *pc = tr_capture_portal_create(n > 0 ? d[0].id : "", 60, on_frame, NULL, &active);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (tr_capture_portal_start(pc) != 0) { printf("start failed\n"); return 1; }
    for (int i = 0; i < 100 && tr_portal_generation() == 0; ++i) usleep(50000);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("session after %.0f ms (generation %llu, input=%d)\n",
           (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6,
           (unsigned long long)tr_portal_generation(), tr_portal_input_ready());

    tr_portal_stream_t s;
    if (move && tr_portal_pick_stream(0, 0, &s)) {
        for (int i = 0; i <= 40; ++i) {
            double t = i / 40.0;
            tr_portal_pointer_motion_abs(s.node_id, s.width * (0.3 + 0.4 * t), s.height * 0.5);
            usleep(25000);
        }
    }
    if (scroll) {
        int count = getenv("SMOKE_N") ? atoi(getenv("SMOKE_N")) : 10;
        double dy = getenv("SMOKE_DY") ? atof(getenv("SMOKE_DY")) : 30.0;
        for (int i = 0; i < count; ++i) {
            tr_portal_pointer_axis(0.0, dy);
            usleep(30000);
        }
    }
    sleep((unsigned)secs);
    int fr = atomic_load(&g_frames);
    printf("frames=%d settle=%d (%.1f fps) %ux%u fourcc=%.4s %s active=%d\n", fr, atomic_load(&g_settle),
           fr / (double)secs, g_w, g_h, (const char *)&g_fmt, atomic_load(&g_dmabuf) ? "dmabuf" : "shm",
           atomic_load(&active));
    tr_capture_portal_destroy(pc);
    return fr > 0 ? 0 : 2;
}
