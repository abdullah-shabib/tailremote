#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/*
 * Screen capture through the xdg-desktop-portal ScreenCast stream (PipeWire).
 * Used on compositors without wlr-screencopy (KDE Plasma, GNOME, ...).
 *
 * Frames stay in PipeWire's buffers: the newest buffer is held while it may still
 * be re-sent as a settle frame, and handed to the encoder as DMA-BUF (LINEAR)
 * or as mapped shared memory when DMA-BUF import is unavailable.
 */

#include "tr_capture_portal.h"
#include "portal/tr_portal.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>

#define TR_FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')
#define TR_DRM_FORMAT_MOD_LINEAR 0ULL

#define TR_SETTLE_STEPS 6
static const int k_settle_intervals_ms[TR_SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};

#define TR_MAX_RELEASE 16

typedef struct {
    struct pw_buffer *pwb;
    tr_frame_t frame;
} held_frame_t;

struct tr_capture_portal {
    char display_id[64];
    int target_fps;
    tr_frame_cb on_frame;
    void *userdata;

    pthread_t thread;
    bool started;
    atomic_bool stop_req;
    atomic_bool show_cursor;
    atomic_bool cursor_dirty;
    atomic_bool dmabuf_disabled;
    atomic_bool dmabuf_renegotiate;
    atomic_bool settle_req;
    atomic_bool stream_failed;
    atomic_bool *active_flag;

    /* PipeWire objects (owned by the capture thread) */
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook stream_listener;
    struct spa_hook core_listener;
    struct spa_source *release_event;
    uint32_t node_id;
    int pw_fd;

    /* negotiated format */
    uint32_t width;
    uint32_t height;
    uint32_t drm_format;
    bool use_dmabuf;
    uint64_t buffer_seq;

    /* frame mailbox (mu) */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    held_frame_t latest;        /* newest frame, held */
    bool latest_new;
    struct pw_buffer *in_use;   /* frame being encoded by the capture thread */
    struct pw_buffer *release[TR_MAX_RELEASE];
    int release_count;
    uint64_t frames_in;
    uint64_t frames_out;
};

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
}

static uint32_t spa_to_drm_format(uint32_t spa_fmt) {
    switch (spa_fmt) {
        case SPA_VIDEO_FORMAT_BGRx: return TR_DRM_FORMAT_XRGB8888;
        case SPA_VIDEO_FORMAT_BGRA: return TR_DRM_FORMAT_ARGB8888;
        case SPA_VIDEO_FORMAT_RGBx: return TR_DRM_FORMAT_XBGR8888;
        case SPA_VIDEO_FORMAT_RGBA: return TR_DRM_FORMAT_ABGR8888;
        default: return 0;
    }
}

/* ---- buffer bookkeeping (pw thread, loop lock held) ---- */

static void queue_release_locked(tr_capture_portal_t *pc, struct pw_buffer *b) {
    /* mu held */
    if (!b) return;
    if (pc->release_count < TR_MAX_RELEASE) {
        pc->release[pc->release_count++] = b;
    }
}

static void flush_releases(tr_capture_portal_t *pc) {
    /* pw thread, loop lock held */
    struct pw_buffer *list[TR_MAX_RELEASE];
    int n;
    pthread_mutex_lock(&pc->mu);
    n = pc->release_count;
    memcpy(list, pc->release, sizeof(list[0]) * (size_t)n);
    pc->release_count = 0;
    pthread_mutex_unlock(&pc->mu);
    for (int i = 0; i < n; ++i) {
        pw_stream_queue_buffer(pc->stream, list[i]);
    }
}

static void on_release_event(void *data, uint64_t count) {
    (void)count;
    flush_releases((tr_capture_portal_t *)data);
}

static void on_add_buffer(void *data, struct pw_buffer *b) {
    tr_capture_portal_t *pc = (tr_capture_portal_t *)data;
    b->user_data = (void *)(uintptr_t)(++pc->buffer_seq);
}

static void on_remove_buffer(void *data, struct pw_buffer *b) {
    tr_capture_portal_t *pc = (tr_capture_portal_t *)data;
    pthread_mutex_lock(&pc->mu);
    while (pc->in_use == b) {
        pthread_cond_wait(&pc->cv, &pc->mu);
    }
    if (pc->latest.pwb == b) {
        memset(&pc->latest, 0, sizeof(pc->latest));
        pc->latest_new = false;
    }
    for (int i = 0; i < pc->release_count; ++i) {
        if (pc->release[i] == b) {
            pc->release[i] = pc->release[--pc->release_count];
            --i;
        }
    }
    pthread_mutex_unlock(&pc->mu);
}

static void on_process(void *data) {
    tr_capture_portal_t *pc = (tr_capture_portal_t *)data;
    flush_releases(pc);

    struct pw_buffer *b, *newest = NULL;
    while ((b = pw_stream_dequeue_buffer(pc->stream)) != NULL) {
        if (newest) pw_stream_queue_buffer(pc->stream, newest);
        newest = b;
    }
    if (!newest) return;

    struct spa_buffer *sb = newest->buffer;
    struct spa_data *d = &sb->datas[0];
    struct spa_meta_header *h = spa_buffer_find_meta_data(sb, SPA_META_Header, sizeof(*h));
    bool corrupted = (h && (h->flags & SPA_META_HEADER_FLAG_CORRUPTED)) ||
                     (d->chunk && (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED));
    bool is_dmabuf = (d->type == SPA_DATA_DmaBuf);
    bool usable = !corrupted && pc->width > 0 && pc->height > 0 && pc->drm_format != 0;
    if (usable && !is_dmabuf) {
        usable = d->data != NULL && d->chunk && d->chunk->size > 0;
    }
    if (usable && is_dmabuf) {
        usable = d->fd >= 0;
    }
    if (!usable) {
        pw_stream_queue_buffer(pc->stream, newest);
        return;
    }

    held_frame_t hf;
    memset(&hf, 0, sizeof(hf));
    hf.pwb = newest;
    tr_frame_t *f = &hf.frame;
    f->width = pc->width;
    f->height = pc->height;
    f->drm_format = pc->drm_format;
    int32_t stride = d->chunk ? d->chunk->stride : 0;
    if (stride <= 0) stride = (int32_t)pc->width * 4;
    f->stride = (uint32_t)stride;
    f->pts_us = mono_us();
    if (is_dmabuf) {
        f->is_dmabuf = true;
        f->dmabuf_fd = (int)d->fd;
        f->drm_modifier = TR_DRM_FORMAT_MOD_LINEAR;
        f->dmabuf_id = (uint64_t)(uintptr_t)newest->user_data | ((uint64_t)tr_portal_generation() << 32);
    } else {
        f->is_dmabuf = false;
        f->dmabuf_fd = -1;
        uint32_t off = d->chunk->offset % (d->maxsize ? d->maxsize : 1u);
        f->shm_data = (const uint8_t *)d->data + off;
        size_t need = (size_t)f->stride * f->height;
        f->shm_size = d->chunk->size < need ? d->chunk->size : need;
        if (f->shm_size < need) {
            pw_stream_queue_buffer(pc->stream, newest);
            return;
        }
    }

    pthread_mutex_lock(&pc->mu);
    struct pw_buffer *old = pc->latest.pwb;
    pc->latest = hf;
    pc->latest_new = true;
    pc->frames_in++;
    if (old && old != pc->in_use) {
        pthread_mutex_unlock(&pc->mu);
        pw_stream_queue_buffer(pc->stream, old);
        pthread_mutex_lock(&pc->mu);
    }
    /* if old == in_use the capture thread queues it for release after encoding */
    pthread_cond_signal(&pc->cv);
    pthread_mutex_unlock(&pc->mu);
}

static int build_format_params(tr_capture_portal_t *pc, struct spa_pod_builder *b,
                               const struct spa_pod **params, bool with_dmabuf) {
    int n = 0;
    int fps = pc->target_fps > 0 ? pc->target_fps : 60;
    for (int pass = with_dmabuf ? 0 : 1; pass < 2; ++pass) {
        struct spa_pod_frame f;
        spa_pod_builder_push_object(b, &f, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
        spa_pod_builder_add(b,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5,
                SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA,
                SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(
                &SPA_RECTANGLE(1920, 1080), &SPA_RECTANGLE(1, 1), &SPA_RECTANGLE(16384, 16384)),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&SPA_FRACTION(0, 1)),
            SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(
                &SPA_FRACTION(fps, 1), &SPA_FRACTION(1, 1), &SPA_FRACTION(fps, 1)),
            0);
        if (pass == 0) {
            struct spa_pod_frame mf;
            spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier,
                                 SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
            spa_pod_builder_push_choice(b, &mf, SPA_CHOICE_Enum, 0);
            spa_pod_builder_long(b, (int64_t)TR_DRM_FORMAT_MOD_LINEAR);
            spa_pod_builder_long(b, (int64_t)TR_DRM_FORMAT_MOD_LINEAR);
            spa_pod_builder_pop(b, &mf);
        }
        params[n++] = (const struct spa_pod *)spa_pod_builder_pop(b, &f);
    }
    return n;
}

static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param) {
    tr_capture_portal_t *pc = (tr_capture_portal_t *)data;
    if (!param || id != SPA_PARAM_Format) return;

    struct spa_video_info_raw raw;
    memset(&raw, 0, sizeof(raw));
    if (spa_format_video_raw_parse(param, &raw) < 0) return;

    pc->width = raw.size.width;
    pc->height = raw.size.height;
    pc->drm_format = spa_to_drm_format(raw.format);
    pc->use_dmabuf = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier) != NULL;
    fprintf(stderr, "[capture/portal] format %ux%u fourcc=%.4s %s\n",
            pc->width, pc->height, (const char *)&pc->drm_format,
            pc->use_dmabuf ? "dmabuf(linear)" : "shm");

    uint8_t buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const struct spa_pod *params[2];
    uint32_t types = pc->use_dmabuf ? (1u << SPA_DATA_DmaBuf)
                                    : ((1u << SPA_DATA_MemFd) | (1u << SPA_DATA_MemPtr));
    params[0] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(6, 3, 16),
        SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((int)types));
    params[1] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
        SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    pw_stream_update_params(pc->stream, params, 2);
}

static void on_state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state,
                             const char *error) {
    tr_capture_portal_t *pc = (tr_capture_portal_t *)data;
    (void)old;
    fprintf(stderr, "[capture/portal] stream %s%s%s\n", pw_stream_state_as_string(state),
            error ? ": " : "", error ? error : "");
    if (state == PW_STREAM_STATE_ERROR ||
        (state == PW_STREAM_STATE_UNCONNECTED && old != PW_STREAM_STATE_CONNECTING)) {
        atomic_store(&pc->stream_failed, true);
        pthread_mutex_lock(&pc->mu);
        pthread_cond_signal(&pc->cv);
        pthread_mutex_unlock(&pc->mu);
    }
}

static const struct pw_stream_events k_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_state_changed,
    .param_changed = on_param_changed,
    .add_buffer = on_add_buffer,
    .remove_buffer = on_remove_buffer,
    .process = on_process,
};

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message) {
    tr_capture_portal_t *pc = (tr_capture_portal_t *)data;
    (void)seq;
    fprintf(stderr, "[capture/portal] pipewire error id=%u res=%d: %s\n", id, res,
            message ? message : "");
    if (id == PW_ID_CORE) {
        atomic_store(&pc->stream_failed, true);
        pthread_mutex_lock(&pc->mu);
        pthread_cond_signal(&pc->cv);
        pthread_mutex_unlock(&pc->mu);
    }
}

static const struct pw_core_events k_core_events = {
    PW_VERSION_CORE_EVENTS,
    .error = on_core_error,
};

static void teardown_stream(tr_capture_portal_t *pc) {
    if (pc->loop) {
        pw_thread_loop_lock(pc->loop);
        if (pc->stream) {
            pw_stream_disconnect(pc->stream);
            spa_hook_remove(&pc->stream_listener);
            pw_stream_destroy(pc->stream);
            pc->stream = NULL;
        }
        if (pc->release_event) {
            pw_loop_destroy_source(pw_thread_loop_get_loop(pc->loop), pc->release_event);
            pc->release_event = NULL;
        }
        if (pc->core) {
            spa_hook_remove(&pc->core_listener);
            pw_core_disconnect(pc->core);
            pc->core = NULL;
        }
        pw_thread_loop_unlock(pc->loop);
        pw_thread_loop_stop(pc->loop);
        if (pc->context) {
            pw_context_destroy(pc->context);
            pc->context = NULL;
        }
        pw_thread_loop_destroy(pc->loop);
        pc->loop = NULL;
    } else if (pc->pw_fd >= 0) {
        close(pc->pw_fd);
    }
    pc->pw_fd = -1;
    pthread_mutex_lock(&pc->mu);
    memset(&pc->latest, 0, sizeof(pc->latest));
    pc->latest_new = false;
    pc->in_use = NULL;
    pc->release_count = 0;
    pthread_mutex_unlock(&pc->mu);
    pc->width = pc->height = pc->drm_format = 0;
}

static int display_origin(const char *display_id, int32_t *x, int32_t *y) {
    tr_display_t displays[16];
    int n = tr_capture_list_displays(displays, 16);
    if (n <= 0) return -1;
    int pick = 0;
    for (int i = 0; i < n; ++i) {
        if (display_id && display_id[0] && strcmp(displays[i].id, display_id) == 0) {
            pick = i;
            break;
        }
        if ((!display_id || !display_id[0]) && displays[i].primary) pick = i;
    }
    *x = displays[pick].x;
    *y = displays[pick].y;
    return 0;
}

static int setup_stream(tr_capture_portal_t *pc) {
    int32_t dx = 0, dy = 0;
    display_origin(pc->display_id, &dx, &dy);
    tr_portal_stream_t ps;
    if (!tr_portal_pick_stream(dx, dy, &ps)) {
        fprintf(stderr, "[capture/portal] no portal stream available\n");
        return -1;
    }
    pc->node_id = ps.node_id;

    pc->pw_fd = tr_portal_open_pipewire_remote();
    if (pc->pw_fd < 0) {
        fprintf(stderr, "[capture/portal] OpenPipeWireRemote failed\n");
        return -1;
    }

    pc->loop = pw_thread_loop_new("tr-portal-capture", NULL);
    if (!pc->loop) return -1;
    pc->context = pw_context_new(pw_thread_loop_get_loop(pc->loop), NULL, 0);
    if (!pc->context) return -1;
    if (pw_thread_loop_start(pc->loop) < 0) return -1;

    pw_thread_loop_lock(pc->loop);
    pc->core = pw_context_connect_fd(pc->context, pc->pw_fd, NULL, 0);
    pc->pw_fd = -1; /* owned by the core now (even on failure) */
    if (!pc->core) {
        pw_thread_loop_unlock(pc->loop);
        fprintf(stderr, "[capture/portal] pw_context_connect_fd failed: %s\n", strerror(errno));
        return -1;
    }
    pw_core_add_listener(pc->core, &pc->core_listener, &k_core_events, pc);
    pc->release_event = pw_loop_add_event(pw_thread_loop_get_loop(pc->loop), on_release_event, pc);

    pc->stream = pw_stream_new(pc->core, "TailRemote screen",
        pw_properties_new(PW_KEY_MEDIA_TYPE, "Video",
                          PW_KEY_MEDIA_CATEGORY, "Capture",
                          PW_KEY_MEDIA_ROLE, "Screen",
                          NULL));
    if (!pc->stream) {
        pw_thread_loop_unlock(pc->loop);
        return -1;
    }
    pw_stream_add_listener(pc->stream, &pc->stream_listener, &k_stream_events, pc);

    uint8_t buf[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const struct spa_pod *params[2];
    int n = build_format_params(pc, &b, params, !atomic_load(&pc->dmabuf_disabled));
    int r = pw_stream_connect(pc->stream, PW_DIRECTION_INPUT, pc->node_id,
                              PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
                              params, (uint32_t)n);
    pw_thread_loop_unlock(pc->loop);
    if (r < 0) {
        fprintf(stderr, "[capture/portal] pw_stream_connect failed: %s\n", strerror(-r));
        return -1;
    }
    fprintf(stderr, "[capture/portal] connected to node %u (%dx%d logical)\n",
            pc->node_id, ps.width, ps.height);
    return 0;
}

static void renegotiate_shm(tr_capture_portal_t *pc) {
    if (!pc->loop || !pc->stream) return;
    pw_thread_loop_lock(pc->loop);
    uint8_t buf[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const struct spa_pod *params[2];
    int n = build_format_params(pc, &b, params, false);
    pw_stream_update_params(pc->stream, params, (uint32_t)n);
    pw_thread_loop_unlock(pc->loop);
    fprintf(stderr, "[capture/portal] DMA-BUF disabled, renegotiating shared memory\n");
}

static void finish_emit(tr_capture_portal_t *pc, struct pw_buffer *cur) {
    /* mu held */
    pc->in_use = NULL;
    if (cur && cur != pc->latest.pwb) {
        queue_release_locked(pc, cur);
        if (pc->release_event && pc->loop) {
            pw_loop_signal_event(pw_thread_loop_get_loop(pc->loop), pc->release_event);
        }
    }
    pthread_cond_broadcast(&pc->cv);
}

typedef enum { RUN_STOP, RUN_CURSOR, RUN_FAILED } run_result_t;

static run_result_t run_emit_loop(tr_capture_portal_t *pc) {
    int settle_remaining = 0;
    int64_t last_emit_us = 0;
    int64_t min_interval_us = 1000000LL / (pc->target_fps > 0 ? pc->target_fps : 60);
    int64_t last_new_us = 0;

    pthread_mutex_lock(&pc->mu);
    for (;;) {
        if (atomic_load(&pc->stop_req)) {
            pthread_mutex_unlock(&pc->mu);
            return RUN_STOP;
        }
        if (atomic_load(&pc->stream_failed)) {
            pthread_mutex_unlock(&pc->mu);
            return RUN_FAILED;
        }
        if (atomic_exchange(&pc->cursor_dirty, false)) {
            pthread_mutex_unlock(&pc->mu);
            return RUN_CURSOR;
        }
        if (atomic_exchange(&pc->dmabuf_renegotiate, false)) {
            pthread_mutex_unlock(&pc->mu);
            renegotiate_shm(pc);
            pthread_mutex_lock(&pc->mu);
            continue;
        }
        if (atomic_exchange(&pc->settle_req, false)) {
            settle_remaining = TR_SETTLE_STEPS;
            last_emit_us = mono_us() - (int64_t)k_settle_intervals_ms[0] * 1000LL;
        }

        int64_t now = mono_us();
        bool emit_new = pc->latest_new && pc->latest.pwb &&
                        (now - last_new_us >= min_interval_us - 2000LL);
        bool emit_settle = false;
        int64_t settle_due = INT64_MAX;
        if (!emit_new && settle_remaining > 0 && pc->latest.pwb) {
            int idx = TR_SETTLE_STEPS - settle_remaining;
            settle_due = last_emit_us + (int64_t)k_settle_intervals_ms[idx] * 1000LL;
            emit_settle = now >= settle_due;
        }

        if (emit_new || emit_settle) {
            held_frame_t hf = pc->latest;
            pc->latest_new = false;
            pc->in_use = hf.pwb;
            pthread_mutex_unlock(&pc->mu);

            hf.frame.is_settle = emit_settle;
            hf.frame.pts_us = now;
            if (atomic_load(&pc->dmabuf_disabled) && hf.frame.is_dmabuf) {
                /* waiting for renegotiation; drop */
            } else {
                pc->on_frame(&hf.frame, pc->userdata);
            }

            pthread_mutex_lock(&pc->mu);
            finish_emit(pc, hf.pwb);
            pc->frames_out++;
            last_emit_us = now;
            if (emit_new) {
                last_new_us = now;
                settle_remaining = TR_SETTLE_STEPS;
            } else {
                settle_remaining--;
            }
            continue;
        }

        int64_t wake_us = now + 250000LL;
        if (settle_remaining > 0 && pc->latest.pwb && settle_due < wake_us) wake_us = settle_due;
        if (pc->latest_new) {
            int64_t pace_due = last_new_us + min_interval_us - 2000LL;
            if (pace_due < wake_us) wake_us = pace_due;
        }
        if (wake_us <= now) continue;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        int64_t delta = wake_us - now;
        ts.tv_sec += (time_t)(delta / 1000000LL);
        ts.tv_nsec += (long)((delta % 1000000LL) * 1000LL);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&pc->cv, &pc->mu, &ts);
    }
}

static void *portal_capture_main(void *arg) {
    tr_capture_portal_t *pc = (tr_capture_portal_t *)arg;
    bool held = false;
    int failures = 0;

    while (!atomic_load(&pc->stop_req)) {
        if (!held) {
            if (tr_portal_acquire(atomic_load(&pc->show_cursor), 90000) != 0) {
                char err[256];
                tr_portal_last_error(err, sizeof(err));
                fprintf(stderr, "[capture/portal] cannot start screen sharing: %s\n", err);
                break;
            }
            held = true;
        }
        atomic_store(&pc->stream_failed, false);
        if (setup_stream(pc) != 0) {
            teardown_stream(pc);
            if (++failures >= 3) break;
            tr_portal_release();
            held = false;
            usleep(300000);
            continue;
        }
        run_result_t rr = run_emit_loop(pc);
        teardown_stream(pc);
        if (rr == RUN_STOP) break;
        if (rr == RUN_CURSOR) {
            tr_portal_release();
            held = false;
            continue;
        }
        /* stream failed: the session may have been closed on the host; retry a few times */
        tr_portal_release();
        held = false;
        if (++failures >= 3) break;
        usleep(500000);
    }
    if (held) tr_portal_release();
    if (pc->active_flag) atomic_store(pc->active_flag, false);
    fprintf(stderr, "[capture/portal] stopped (frames in=%llu out=%llu)\n",
            (unsigned long long)pc->frames_in, (unsigned long long)pc->frames_out);
    return NULL;
}

/* ---- public ---- */

static void pw_init_once(void) {
    pw_init(NULL, NULL);
}

tr_capture_portal_t *tr_capture_portal_create(const char *display_id, int target_fps,
                                              tr_frame_cb on_frame, void *userdata,
                                              atomic_bool *active_flag) {
    static pthread_once_t pw_once = PTHREAD_ONCE_INIT;
    pthread_once(&pw_once, pw_init_once);

    tr_capture_portal_t *pc = (tr_capture_portal_t *)calloc(1, sizeof(*pc));
    if (!pc) return NULL;
    if (display_id) snprintf(pc->display_id, sizeof(pc->display_id), "%s", display_id);
    pc->target_fps = target_fps > 0 ? target_fps : 60;
    pc->on_frame = on_frame;
    pc->userdata = userdata;
    pc->active_flag = active_flag;
    pc->pw_fd = -1;
    pthread_mutex_init(&pc->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&pc->cv, &ca);
    pthread_condattr_destroy(&ca);
    atomic_init(&pc->stop_req, false);
    atomic_init(&pc->show_cursor, false);
    atomic_init(&pc->cursor_dirty, false);
    atomic_init(&pc->dmabuf_disabled, false);
    atomic_init(&pc->dmabuf_renegotiate, false);
    atomic_init(&pc->settle_req, false);
    atomic_init(&pc->stream_failed, false);
    return pc;
}

int tr_capture_portal_start(tr_capture_portal_t *pc) {
    if (!pc || pc->started) return -1;
    atomic_store(&pc->stop_req, false);
    if (pc->active_flag) atomic_store(pc->active_flag, true);
    if (pthread_create(&pc->thread, NULL, portal_capture_main, pc) != 0) {
        if (pc->active_flag) atomic_store(pc->active_flag, false);
        return -1;
    }
    pc->started = true;
    return 0;
}

void tr_capture_portal_stop(tr_capture_portal_t *pc) {
    if (!pc || !pc->started) return;
    atomic_store(&pc->stop_req, true);
    pthread_mutex_lock(&pc->mu);
    pthread_cond_broadcast(&pc->cv);
    pthread_mutex_unlock(&pc->mu);
    pthread_join(pc->thread, NULL);
    pc->started = false;
}

void tr_capture_portal_set_show_cursor(tr_capture_portal_t *pc, bool show) {
    if (!pc) return;
    if (atomic_exchange(&pc->show_cursor, show) != show && pc->started) {
        atomic_store(&pc->cursor_dirty, true);
        pthread_mutex_lock(&pc->mu);
        pthread_cond_broadcast(&pc->cv);
        pthread_mutex_unlock(&pc->mu);
    }
}

void tr_capture_portal_disable_dmabuf(tr_capture_portal_t *pc) {
    if (!pc) return;
    if (!atomic_exchange(&pc->dmabuf_disabled, true)) {
        atomic_store(&pc->dmabuf_renegotiate, true);
        pthread_mutex_lock(&pc->mu);
        pthread_cond_broadcast(&pc->cv);
        pthread_mutex_unlock(&pc->mu);
    }
}

void tr_capture_portal_request_settle(tr_capture_portal_t *pc) {
    if (!pc) return;
    atomic_store(&pc->settle_req, true);
    pthread_mutex_lock(&pc->mu);
    pthread_cond_broadcast(&pc->cv);
    pthread_mutex_unlock(&pc->mu);
}

void tr_capture_portal_destroy(tr_capture_portal_t *pc) {
    if (!pc) return;
    tr_capture_portal_stop(pc);
    pthread_cond_destroy(&pc->cv);
    pthread_mutex_destroy(&pc->mu);
    free(pc);
}
