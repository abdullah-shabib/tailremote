#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "portal/tr_portal.h"
#include "tr_settings.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#define PORTAL_DEST  "org.freedesktop.portal.Desktop"
#define PORTAL_PATH  "/org/freedesktop/portal/desktop"
#define IFACE_RD     "org.freedesktop.portal.RemoteDesktop"
#define IFACE_SC     "org.freedesktop.portal.ScreenCast"
#define IFACE_REQ    "org.freedesktop.portal.Request"
#define IFACE_SESS   "org.freedesktop.portal.Session"

enum {
    RD_DEVICE_KEYBOARD = 1,
    RD_DEVICE_POINTER  = 2,
    SC_SOURCE_MONITOR  = 1,
    SC_CURSOR_HIDDEN   = 1,
    SC_CURSOR_EMBEDDED = 2,
    PERSIST_UNTIL_REVOKED = 2,
};

/* ------------------------------------------------------------------------- */
/* Backend selection                                                          */
/* ------------------------------------------------------------------------- */

static pthread_once_t g_backend_once = PTHREAD_ONCE_INIT;
static bool g_backend_portal = false;

static void probe_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                  const char *iface, uint32_t version) {
    (void)reg; (void)name; (void)version;
    bool *has_screencopy = (bool *)data;
    if (strcmp(iface, "zwlr_screencopy_manager_v1") == 0) {
        *has_screencopy = true;
    }
}

static void probe_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener k_probe_listener = {
    .global = probe_registry_global,
    .global_remove = probe_registry_remove,
};

static void decide_backend(void) {
    const char *env = getenv("TAILREMOTE_BACKEND");
    if (env && strcmp(env, "portal") == 0) {
        g_backend_portal = true;
        return;
    }
    if (env && (strcmp(env, "wlr") == 0 || strcmp(env, "wlroots") == 0 ||
                strcmp(env, "hyprland") == 0)) {
        g_backend_portal = false;
        return;
    }
    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) {
        g_backend_portal = false; /* keep upstream behaviour when there is no compositor */
        return;
    }
    bool has_screencopy = false;
    struct wl_registry *reg = wl_display_get_registry(dpy);
    if (reg) {
        wl_registry_add_listener(reg, &k_probe_listener, &has_screencopy);
        wl_display_roundtrip(dpy);
        wl_registry_destroy(reg);
    }
    wl_display_disconnect(dpy);
    g_backend_portal = !has_screencopy;
}

bool tr_portal_backend_active(void) {
    pthread_once(&g_backend_once, decide_backend);
    return g_backend_portal;
}

const char *tr_portal_backend_name(void) {
    return tr_portal_backend_active() ? "portal" : "wlroots";
}

/* ------------------------------------------------------------------------- */
/* Shared session state                                                       */
/* ------------------------------------------------------------------------- */

typedef struct {
    pthread_mutex_t mu;
    sd_bus *bus;
    char sender[128];
    unsigned token_seq;

    char session[256];
    bool session_open;
    atomic_bool ready;
    atomic_bool input_ok;
    bool show_cursor;
    int refs;
    atomic_uint_fast64_t generation;
    sd_bus_slot *closed_slot;

    tr_portal_stream_t streams[TR_PORTAL_MAX_STREAMS];
    int stream_count;

    char last_error[256];
} portal_state_t;

static portal_state_t g = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
};

static void set_error(const char *fmt, const char *detail) {
    snprintf(g.last_error, sizeof(g.last_error), fmt, detail ? detail : "");
    fprintf(stderr, "[portal] %s\n", g.last_error);
}

void tr_portal_last_error(char *out, size_t cap) {
    if (!out || cap == 0) return;
    pthread_mutex_lock(&g.mu);
    snprintf(out, cap, "%s", g.last_error);
    pthread_mutex_unlock(&g.mu);
}

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
}

/* ---- restore token storage ---- */

static bool token_path(char *out, size_t cap) {
    char dir[512];
    if (!tr_settings_config_dir(dir, sizeof(dir))) return false;
    int n = snprintf(out, cap, "%s/portal-restore-token", dir);
    return n > 0 && (size_t)n < cap;
}

static bool load_token(char *out, size_t cap) {
    char path[600];
    out[0] = '\0';
    if (!token_path(path, sizeof(path))) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return n > 0;
}

static void save_token(const char *token) {
    char dir[512], path[600], tmp[620];
    if (!token || !token[0]) return;
    if (!tr_settings_config_dir(dir, sizeof(dir))) return;
    mkdir(dir, 0700);
    if (!token_path(path, sizeof(path))) return;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    size_t len = strlen(token);
    bool ok = write(fd, token, len) == (ssize_t)len && write(fd, "\n", 1) == 1;
    close(fd);
    if (ok) rename(tmp, path);
    else unlink(tmp);
}

bool tr_portal_has_restore_token(void) {
    char tok[256];
    return load_token(tok, sizeof(tok));
}

/* ---- bus helpers (g.mu held) ---- */

static int ensure_bus_locked(void) {
    if (g.bus) return 0;
    int r = sd_bus_open_user(&g.bus);
    if (r < 0) {
        set_error("cannot connect to the session D-Bus: %s", strerror(-r));
        g.bus = NULL;
        return r;
    }
    const char *unique = NULL;
    r = sd_bus_get_unique_name(g.bus, &unique);
    if (r < 0 || !unique) {
        set_error("cannot read D-Bus unique name%s", "");
        sd_bus_flush_close_unref(g.bus);
        g.bus = NULL;
        return r < 0 ? r : -EIO;
    }
    size_t j = 0;
    for (const char *p = unique[0] == ':' ? unique + 1 : unique; *p && j + 1 < sizeof(g.sender); ++p) {
        g.sender[j++] = (*p == '.') ? '_' : *p;
    }
    g.sender[j] = '\0';
    return 0;
}

static void drain_bus_locked(void) {
    if (!g.bus) return;
    for (int i = 0; i < 64; ++i) {
        int r = sd_bus_process(g.bus, NULL);
        if (r <= 0) break;
    }
}

typedef struct {
    bool done;
    uint32_t response;
    sd_bus_message *results; /* ref held; positioned at the results dict */
} req_wait_t;

static int on_request_response(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)err;
    req_wait_t *w = (req_wait_t *)userdata;
    uint32_t resp = 2;
    if (sd_bus_message_read(m, "u", &resp) < 0) resp = 2;
    w->response = resp;
    w->results = sd_bus_message_ref(m);
    w->done = true;
    return 0;
}

static int on_session_closed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)m; (void)userdata; (void)err;
    fprintf(stderr, "[portal] session closed by the desktop\n");
    atomic_store(&g.ready, false);
    atomic_store(&g.input_ok, false);
    g.session_open = false;
    g.stream_count = 0;
    return 0;
}

static void next_token(char *out, size_t cap) {
    snprintf(out, cap, "tailremote%u_%u", (unsigned)getpid(), ++g.token_seq);
}

typedef int (*append_fn)(sd_bus_message *m, const char *handle_token, void *ctx);

/* Calls a portal method that returns a Request handle and waits for its Response. */
static int portal_request_locked(const char *iface, const char *method, append_fn append,
                                 void *ctx, int timeout_ms, req_wait_t *out) {
    char tok[64], path[512];
    next_token(tok, sizeof(tok));
    snprintf(path, sizeof(path), PORTAL_PATH "/request/%s/%s", g.sender, tok);

    memset(out, 0, sizeof(*out));
    sd_bus_slot *slot = NULL;
    int r = sd_bus_match_signal(g.bus, &slot, PORTAL_DEST, path, IFACE_REQ, "Response",
                                on_request_response, out);
    if (r < 0) {
        set_error("cannot subscribe to portal responses: %s", strerror(-r));
        return r;
    }

    sd_bus_message *call = NULL;
    r = sd_bus_message_new_method_call(g.bus, &call, PORTAL_DEST, PORTAL_PATH, iface, method);
    if (r >= 0) r = append(call, tok, ctx);
    if (r < 0) {
        sd_bus_message_unref(call);
        sd_bus_slot_unref(slot);
        set_error("cannot build portal call: %s", strerror(-r));
        return r;
    }

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    r = sd_bus_call(g.bus, call, 10 * 1000000ULL, &err, &reply);
    sd_bus_message_unref(call);
    if (r < 0) {
        char detail[300];
        snprintf(detail, sizeof(detail), "%s.%s: %s", iface + 23, method,
                 err.message ? err.message : strerror(-r));
        set_error("portal call failed: %s", detail);
        sd_bus_error_free(&err);
        sd_bus_slot_unref(slot);
        return r;
    }
    const char *handle = NULL;
    if (sd_bus_message_read(reply, "o", &handle) >= 0 && handle && strcmp(handle, path) != 0) {
        /* Very old portals return a different handle path: follow it. */
        sd_bus_slot_unref(slot);
        slot = NULL;
        r = sd_bus_match_signal(g.bus, &slot, PORTAL_DEST, handle, IFACE_REQ, "Response",
                                on_request_response, out);
        if (r < 0) {
            sd_bus_message_unref(reply);
            set_error("cannot subscribe to portal responses: %s", strerror(-r));
            return r;
        }
    }
    sd_bus_message_unref(reply);

    int64_t deadline = mono_us() + (int64_t)timeout_ms * 1000LL;
    while (!out->done) {
        r = sd_bus_process(g.bus, NULL);
        if (r < 0) break;
        if (r > 0) continue;
        int64_t left = deadline - mono_us();
        if (left <= 0) {
            r = -ETIMEDOUT;
            break;
        }
        r = sd_bus_wait(g.bus, (uint64_t)left);
        if (r < 0) break;
    }
    sd_bus_slot_unref(slot);
    if (!out->done) {
        set_error("timed out waiting for the desktop to answer %s (approve the screen sharing dialog on the host)",
                  method);
        return r < 0 ? r : -ETIMEDOUT;
    }
    if (out->response != 0) {
        set_error(out->response == 1 ? "%s was cancelled or denied on the host"
                                     : "%s failed in the desktop portal",
                  method);
        if (out->results) sd_bus_message_unref(out->results);
        out->results = NULL;
        return -EACCES;
    }
    return 0;
}

/* ---- a{sv} parsing ---- */

static int enter_variant(sd_bus_message *m) {
    char type;
    const char *contents = NULL;
    int r = sd_bus_message_peek_type(m, &type, &contents);
    if (r <= 0 || type != 'v') return -EINVAL;
    return sd_bus_message_enter_container(m, 'v', contents);
}

static int read_variant_string(sd_bus_message *m, char *out, size_t cap) {
    char type;
    const char *contents = NULL;
    int r = sd_bus_message_peek_type(m, &type, &contents);
    if (r <= 0 || type != 'v' || !contents) return -EINVAL;
    if (strcmp(contents, "s") != 0 && strcmp(contents, "o") != 0) {
        return sd_bus_message_skip(m, "v");
    }
    const char *s = NULL;
    r = sd_bus_message_read(m, "v", contents, &s);
    if (r >= 0 && s) snprintf(out, cap, "%s", s);
    return r;
}

static int read_variant_u32(sd_bus_message *m, uint32_t *out) {
    char type;
    const char *contents = NULL;
    int r = sd_bus_message_peek_type(m, &type, &contents);
    if (r <= 0 || type != 'v' || !contents) return -EINVAL;
    if (strcmp(contents, "u") != 0) return sd_bus_message_skip(m, "v");
    return sd_bus_message_read(m, "v", "u", out);
}

static int read_variant_ii(sd_bus_message *m, int32_t *a, int32_t *b, bool *ok) {
    char type;
    const char *contents = NULL;
    int r = sd_bus_message_peek_type(m, &type, &contents);
    if (r <= 0 || type != 'v' || !contents) return -EINVAL;
    if (strcmp(contents, "(ii)") != 0) return sd_bus_message_skip(m, "v");
    r = sd_bus_message_read(m, "v", "(ii)", a, b);
    if (r >= 0 && ok) *ok = true;
    return r;
}

static int parse_stream_props(sd_bus_message *m, tr_portal_stream_t *s) {
    int r = sd_bus_message_enter_container(m, 'a', "{sv}");
    if (r < 0) return r;
    while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
        const char *key = NULL;
        r = sd_bus_message_read(m, "s", &key);
        if (r < 0) return r;
        if (strcmp(key, "position") == 0) {
            r = read_variant_ii(m, &s->x, &s->y, &s->has_position);
        } else if (strcmp(key, "size") == 0) {
            r = read_variant_ii(m, &s->width, &s->height, NULL);
        } else {
            r = sd_bus_message_skip(m, "v");
        }
        if (r < 0) return r;
        r = sd_bus_message_exit_container(m);
        if (r < 0) return r;
    }
    if (r < 0) return r;
    return sd_bus_message_exit_container(m);
}

typedef struct {
    char session_handle[256];
    char restore_token[256];
    uint32_t devices;
    tr_portal_stream_t streams[TR_PORTAL_MAX_STREAMS];
    int stream_count;
} results_t;

static int parse_results(sd_bus_message *m, results_t *res) {
    int r = sd_bus_message_enter_container(m, 'a', "{sv}");
    if (r < 0) return r;
    while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
        const char *key = NULL;
        r = sd_bus_message_read(m, "s", &key);
        if (r < 0) return r;
        if (strcmp(key, "session_handle") == 0) {
            r = read_variant_string(m, res->session_handle, sizeof(res->session_handle));
        } else if (strcmp(key, "restore_token") == 0) {
            r = read_variant_string(m, res->restore_token, sizeof(res->restore_token));
        } else if (strcmp(key, "devices") == 0) {
            r = read_variant_u32(m, &res->devices);
        } else if (strcmp(key, "streams") == 0) {
            r = enter_variant(m);
            if (r < 0) return r;
            r = sd_bus_message_enter_container(m, 'a', "(ua{sv})");
            if (r < 0) return r;
            while ((r = sd_bus_message_enter_container(m, 'r', "ua{sv}")) > 0) {
                tr_portal_stream_t s;
                memset(&s, 0, sizeof(s));
                r = sd_bus_message_read(m, "u", &s.node_id);
                if (r < 0) return r;
                r = parse_stream_props(m, &s);
                if (r < 0) return r;
                if (res->stream_count < TR_PORTAL_MAX_STREAMS) {
                    res->streams[res->stream_count++] = s;
                }
                r = sd_bus_message_exit_container(m);
                if (r < 0) return r;
            }
            if (r < 0) return r;
            r = sd_bus_message_exit_container(m); /* array */
            if (r < 0) return r;
            r = sd_bus_message_exit_container(m); /* variant */
        } else {
            r = sd_bus_message_skip(m, "v");
        }
        if (r < 0) return r;
        r = sd_bus_message_exit_container(m);
        if (r < 0) return r;
    }
    if (r < 0) return r;
    return sd_bus_message_exit_container(m);
}

/* ---- request argument builders ---- */

static int append_create_session(sd_bus_message *m, const char *tok, void *ctx) {
    (void)ctx;
    char stok[64];
    snprintf(stok, sizeof(stok), "%s_s", tok);
    return sd_bus_message_append(m, "a{sv}", 2,
                                 "handle_token", "s", tok,
                                 "session_handle_token", "s", stok);
}

typedef struct {
    const char *session;
    const char *restore_token;
    bool show_cursor;
} select_ctx_t;

static int append_select_devices(sd_bus_message *m, const char *tok, void *vctx) {
    select_ctx_t *ctx = (select_ctx_t *)vctx;
    int r = sd_bus_message_append(m, "o", ctx->session);
    if (r < 0) return r;
    r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r < 0) return r;
    r = sd_bus_message_append(m, "{sv}", "handle_token", "s", tok);
    if (r >= 0) r = sd_bus_message_append(m, "{sv}", "types", "u",
                                          (uint32_t)(RD_DEVICE_KEYBOARD | RD_DEVICE_POINTER));
    if (r >= 0) r = sd_bus_message_append(m, "{sv}", "persist_mode", "u",
                                          (uint32_t)PERSIST_UNTIL_REVOKED);
    if (r >= 0 && ctx->restore_token && ctx->restore_token[0]) {
        r = sd_bus_message_append(m, "{sv}", "restore_token", "s", ctx->restore_token);
    }
    if (r < 0) return r;
    return sd_bus_message_close_container(m);
}

static int append_select_sources(sd_bus_message *m, const char *tok, void *vctx) {
    select_ctx_t *ctx = (select_ctx_t *)vctx;
    return sd_bus_message_append(m, "oa{sv}", ctx->session, 4,
                                 "handle_token", "s", tok,
                                 "types", "u", (uint32_t)SC_SOURCE_MONITOR,
                                 "multiple", "b", 1,
                                 "cursor_mode", "u",
                                 (uint32_t)(ctx->show_cursor ? SC_CURSOR_EMBEDDED : SC_CURSOR_HIDDEN));
}

static int append_start(sd_bus_message *m, const char *tok, void *vctx) {
    select_ctx_t *ctx = (select_ctx_t *)vctx;
    return sd_bus_message_append(m, "osa{sv}", ctx->session, "", 1, "handle_token", "s", tok);
}

/* ---- open / close ---- */

static void close_session_locked(void) {
    atomic_store(&g.ready, false);
    atomic_store(&g.input_ok, false);
    if (g.closed_slot) {
        sd_bus_slot_unref(g.closed_slot);
        g.closed_slot = NULL;
    }
    if (g.bus && g.session_open && g.session[0]) {
        sd_bus_call_method(g.bus, PORTAL_DEST, g.session, IFACE_SESS, "Close",
                           NULL, NULL, "");
    }
    g.session_open = false;
    g.session[0] = '\0';
    g.stream_count = 0;
}

static int open_session_locked(bool show_cursor, int timeout_ms) {
    int r = ensure_bus_locked();
    if (r < 0) return r;
    drain_bus_locked();
    g.last_error[0] = '\0';

    req_wait_t w;
    results_t res;

    r = portal_request_locked(IFACE_RD, "CreateSession", append_create_session, NULL, 10000, &w);
    if (r < 0) return r;
    memset(&res, 0, sizeof(res));
    r = parse_results(w.results, &res);
    sd_bus_message_unref(w.results);
    if (r < 0 || !res.session_handle[0]) {
        set_error("portal did not return a session handle%s", "");
        return -EIO;
    }
    snprintf(g.session, sizeof(g.session), "%s", res.session_handle);
    g.session_open = true;
    sd_bus_match_signal(g.bus, &g.closed_slot, PORTAL_DEST, g.session, IFACE_SESS, "Closed",
                        on_session_closed, NULL);

    char token[256];
    load_token(token, sizeof(token));
    select_ctx_t ctx = { .session = g.session, .restore_token = token, .show_cursor = show_cursor };

    r = portal_request_locked(IFACE_RD, "SelectDevices", append_select_devices, &ctx, 10000, &w);
    if (r < 0) goto fail;
    sd_bus_message_unref(w.results);

    r = portal_request_locked(IFACE_SC, "SelectSources", append_select_sources, &ctx, 10000, &w);
    if (r < 0) goto fail;
    sd_bus_message_unref(w.results);

    r = portal_request_locked(IFACE_RD, "Start", append_start, &ctx, timeout_ms, &w);
    if (r < 0) goto fail;
    memset(&res, 0, sizeof(res));
    r = parse_results(w.results, &res);
    sd_bus_message_unref(w.results);
    if (r < 0) {
        set_error("could not parse the portal Start reply%s", "");
        goto fail;
    }
    if (res.stream_count == 0) {
        set_error("no screen was shared in the portal dialog%s", "");
        r = -ENODEV;
        goto fail;
    }
    if (res.restore_token[0]) {
        save_token(res.restore_token);
    }
    memcpy(g.streams, res.streams, sizeof(g.streams));
    g.stream_count = res.stream_count;
    g.show_cursor = show_cursor;
    atomic_fetch_add(&g.generation, 1);
    bool input_ok = (res.devices & RD_DEVICE_POINTER) != 0 || (res.devices & RD_DEVICE_KEYBOARD) != 0;
    atomic_store(&g.input_ok, input_ok);
    atomic_store(&g.ready, true);
    fprintf(stderr, "[portal] session ready: %d stream(s), node %u %dx%d @%d,%d, devices=0x%x, token=%s\n",
            g.stream_count, g.streams[0].node_id, g.streams[0].width, g.streams[0].height,
            g.streams[0].x, g.streams[0].y, res.devices, res.restore_token[0] ? "saved" : "none");
    return 0;

fail:
    close_session_locked();
    return r;
}

int tr_portal_acquire(bool show_cursor, int interactive_timeout_ms) {
    pthread_mutex_lock(&g.mu);
    drain_bus_locked();
    if (g.session_open && atomic_load(&g.ready)) {
        if (g.refs == 0 && g.show_cursor != show_cursor) {
            close_session_locked();
        } else {
            g.refs++;
            pthread_mutex_unlock(&g.mu);
            return 0;
        }
    } else if (g.session_open) {
        close_session_locked();
    }
    int r = open_session_locked(show_cursor, interactive_timeout_ms > 0 ? interactive_timeout_ms : 60000);
    if (r == 0) g.refs++;
    pthread_mutex_unlock(&g.mu);
    return r;
}

void tr_portal_release(void) {
    pthread_mutex_lock(&g.mu);
    if (g.refs > 0) g.refs--;
    if (g.refs == 0 && g.session_open) {
        close_session_locked();
    }
    pthread_mutex_unlock(&g.mu);
}

uint64_t tr_portal_generation(void) {
    return atomic_load(&g.ready) ? (uint64_t)atomic_load(&g.generation) : 0u;
}

int tr_portal_streams(tr_portal_stream_t *out, int max_out) {
    pthread_mutex_lock(&g.mu);
    int n = 0;
    if (atomic_load(&g.ready)) {
        for (; n < g.stream_count && n < max_out; ++n) out[n] = g.streams[n];
    }
    pthread_mutex_unlock(&g.mu);
    return n;
}

bool tr_portal_pick_stream(int32_t disp_x, int32_t disp_y, tr_portal_stream_t *out) {
    tr_portal_stream_t s[TR_PORTAL_MAX_STREAMS];
    int n = tr_portal_streams(s, TR_PORTAL_MAX_STREAMS);
    if (n <= 0) return false;
    for (int i = 0; i < n; ++i) {
        if (s[i].has_position && s[i].x == disp_x && s[i].y == disp_y) {
            *out = s[i];
            return true;
        }
    }
    *out = s[0];
    return true;
}

int tr_portal_open_pipewire_remote(void) {
    pthread_mutex_lock(&g.mu);
    int fd = -1;
    if (g.bus && atomic_load(&g.ready)) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        int r = sd_bus_call_method(g.bus, PORTAL_DEST, PORTAL_PATH, IFACE_SC, "OpenPipeWireRemote",
                                   &err, &reply, "oa{sv}", g.session, 0);
        if (r >= 0) {
            int rfd = -1;
            if (sd_bus_message_read(reply, "h", &rfd) >= 0 && rfd >= 0) {
                fd = fcntl(rfd, F_DUPFD_CLOEXEC, 3);
            }
        } else {
            set_error("OpenPipeWireRemote failed: %s", err.message ? err.message : strerror(-r));
        }
        sd_bus_error_free(&err);
        sd_bus_message_unref(reply);
    }
    pthread_mutex_unlock(&g.mu);
    return fd;
}

/* ---- input (fire-and-forget calls; TAILREMOTE_PORTAL_DEBUG=1 makes them synchronous) ---- */

static bool portal_debug(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("TAILREMOTE_PORTAL_DEBUG");
        v = (e && e[0] && strcmp(e, "0") != 0) ? 1 : 0;
    }
    return v == 1;
}

static void report_reply(const char *method, int r, sd_bus_error *err) {
    if (r < 0) {
        fprintf(stderr, "[portal] %s failed: %s\n", method, err->message ? err->message : strerror(-r));
    } else {
        fprintf(stderr, "[portal] %s ok\n", method);
    }
    sd_bus_error_free(err);
}

bool tr_portal_input_ready(void) {
    return atomic_load(&g.ready) && atomic_load(&g.input_ok);
}

#define INPUT_CALL(method, sig, ...)                                                          \
    do {                                                                                      \
        if (!tr_portal_input_ready()) return;                                                 \
        pthread_mutex_lock(&g.mu);                                                            \
        if (g.bus && atomic_load(&g.ready)) {                                                 \
            drain_bus_locked();                                                               \
            if (portal_debug()) {                                                             \
                sd_bus_error e_ = SD_BUS_ERROR_NULL;                                          \
                int r_ = sd_bus_call_method(g.bus, PORTAL_DEST, PORTAL_PATH, IFACE_RD, method,\
                                            &e_, NULL, sig, g.session, 0, __VA_ARGS__);      \
                report_reply(method, r_, &e_);                                                \
            } else {                                                                          \
                sd_bus_call_method_async(g.bus, NULL, PORTAL_DEST, PORTAL_PATH, IFACE_RD,     \
                                         method, NULL, NULL, sig, g.session, 0, __VA_ARGS__); \
                sd_bus_flush(g.bus);                                                          \
            }                                                                                 \
        }                                                                                     \
        pthread_mutex_unlock(&g.mu);                                                          \
    } while (0)

void tr_portal_pointer_motion_abs(uint32_t node_id, double x, double y) {
    INPUT_CALL("NotifyPointerMotionAbsolute", "oa{sv}udd", node_id, x, y);
}

void tr_portal_pointer_button(int32_t evdev_button, bool down) {
    INPUT_CALL("NotifyPointerButton", "oa{sv}iu", evdev_button, (uint32_t)(down ? 1u : 0u));
}

void tr_portal_pointer_axis(double dx, double dy) {
    if (!tr_portal_input_ready()) return;
    /* xdg-desktop-portal-kde applies NotifyPointerAxis deltas with the opposite sign to
     * wl_pointer.axis (measured on Plasma 6.8: +dy scrolls up). Flip so callers keep
     * Wayland semantics. TAILREMOTE_PORTAL_SCROLL_SIGN=1 disables the flip. */
    static int sign = 0;
    if (sign == 0) {
        const char *e = getenv("TAILREMOTE_PORTAL_SCROLL_SIGN");
        sign = (e && strcmp(e, "1") == 0) ? 1 : -1;
    }
    dx *= sign;
    dy *= sign;
    pthread_mutex_lock(&g.mu);
    if (g.bus && atomic_load(&g.ready)) {
        drain_bus_locked();
        if (portal_debug()) {
            sd_bus_error e = SD_BUS_ERROR_NULL;
            int r = sd_bus_call_method(g.bus, PORTAL_DEST, PORTAL_PATH, IFACE_RD, "NotifyPointerAxis",
                                       &e, NULL, "oa{sv}dd", g.session, 1, "finish", "b", 1, dx, dy);
            report_reply("NotifyPointerAxis", r, &e);
        } else {
            sd_bus_call_method_async(g.bus, NULL, PORTAL_DEST, PORTAL_PATH, IFACE_RD,
                                     "NotifyPointerAxis", NULL, NULL, "oa{sv}dd", g.session,
                                     1, "finish", "b", 1, dx, dy);
            sd_bus_flush(g.bus);
        }
    }
    pthread_mutex_unlock(&g.mu);
}

void tr_portal_keyboard_keycode(int32_t evdev_keycode, bool down) {
    INPUT_CALL("NotifyKeyboardKeycode", "oa{sv}iu", evdev_keycode, (uint32_t)(down ? 1u : 0u));
}

/* ---- screen lock / dimming inhibit (org.freedesktop.ScreenSaver) ---- */

static uint32_t g_ss_cookie = 0;
static bool g_ss_active = false;

void tr_portal_set_screensaver_inhibit(bool active) {
    pthread_mutex_lock(&g.mu);
    if (active == g_ss_active || ensure_bus_locked() < 0) {
        pthread_mutex_unlock(&g.mu);
        return;
    }
    drain_bus_locked();
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    if (active) {
        int r = sd_bus_call_method(g.bus, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                                   "org.freedesktop.ScreenSaver", "Inhibit", &err, &reply, "ss",
                                   "TailRemote", "Remote desktop session in progress");
        if (r >= 0 && sd_bus_message_read(reply, "u", &g_ss_cookie) >= 0) {
            g_ss_active = true;
        } else {
            fprintf(stderr, "[portal] screen saver inhibit failed: %s\n",
                    err.message ? err.message : strerror(r < 0 ? -r : EIO));
        }
    } else {
        sd_bus_call_method(g.bus, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                           "org.freedesktop.ScreenSaver", "UnInhibit", &err, NULL, "u", g_ss_cookie);
        g_ss_active = false;
        g_ss_cookie = 0;
    }
    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
    pthread_mutex_unlock(&g.mu);
}

/* ---- authorize ---- */

int tr_portal_authorize(int timeout_ms) {
    int r = tr_portal_acquire(false, timeout_ms);
    if (r != 0) return r;
    tr_portal_release();
    return tr_portal_has_restore_token() ? 0 : -ENOENT;
}
