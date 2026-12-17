#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* Output enumeration through core Wayland protocols, for compositors without hyprctl. */

#include "tr_capture_portal.h"
#include "xdg-output-unstable-v1-client-protocol.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>

#define WL_MAX_OUT 16

typedef struct {
    struct wl_output *output;
    struct zxdg_output_v1 *xdg;
    char name[64];
    char description[128];
    char make[64];
    char model[64];
    int32_t mode_w, mode_h, refresh_mhz;
    int32_t lx, ly, lw, lh;
    bool have_logical;
    int32_t gx, gy;
    int32_t int_scale;
} wl_out_t;

typedef struct {
    struct zxdg_output_manager_v1 *xdg_mgr;
    wl_out_t outs[WL_MAX_OUT];
    int count;
} wl_list_ctx_t;

static void out_geometry(void *data, struct wl_output *o, int32_t x, int32_t y, int32_t pw,
                         int32_t ph, int32_t subpixel, const char *make, const char *model,
                         int32_t transform) {
    (void)o; (void)pw; (void)ph; (void)subpixel; (void)transform;
    wl_out_t *e = (wl_out_t *)data;
    e->gx = x;
    e->gy = y;
    snprintf(e->make, sizeof(e->make), "%s", make ? make : "");
    snprintf(e->model, sizeof(e->model), "%s", model ? model : "");
}

static void out_mode(void *data, struct wl_output *o, uint32_t flags, int32_t w, int32_t h,
                     int32_t refresh) {
    (void)o;
    wl_out_t *e = (wl_out_t *)data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        e->mode_w = w;
        e->mode_h = h;
        e->refresh_mhz = refresh;
    }
}

static void out_done(void *data, struct wl_output *o) { (void)data; (void)o; }

static void out_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)o;
    ((wl_out_t *)data)->int_scale = factor;
}

static void out_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    wl_out_t *e = (wl_out_t *)data;
    snprintf(e->name, sizeof(e->name), "%s", name ? name : "");
}

static void out_description(void *data, struct wl_output *o, const char *desc) {
    (void)o;
    wl_out_t *e = (wl_out_t *)data;
    snprintf(e->description, sizeof(e->description), "%s", desc ? desc : "");
}

static const struct wl_output_listener k_out_listener = {
    .geometry = out_geometry,
    .mode = out_mode,
    .done = out_done,
    .scale = out_scale,
    .name = out_name,
    .description = out_description,
};

static void xdg_logical_position(void *data, struct zxdg_output_v1 *x, int32_t px, int32_t py) {
    (void)x;
    wl_out_t *e = (wl_out_t *)data;
    e->lx = px;
    e->ly = py;
    e->have_logical = true;
}

static void xdg_logical_size(void *data, struct zxdg_output_v1 *x, int32_t w, int32_t h) {
    (void)x;
    wl_out_t *e = (wl_out_t *)data;
    e->lw = w;
    e->lh = h;
}

static void xdg_done(void *data, struct zxdg_output_v1 *x) { (void)data; (void)x; }

static void xdg_name(void *data, struct zxdg_output_v1 *x, const char *name) {
    (void)x;
    wl_out_t *e = (wl_out_t *)data;
    if (!e->name[0]) snprintf(e->name, sizeof(e->name), "%s", name ? name : "");
}

static void xdg_description(void *data, struct zxdg_output_v1 *x, const char *desc) {
    (void)x;
    wl_out_t *e = (wl_out_t *)data;
    if (!e->description[0]) snprintf(e->description, sizeof(e->description), "%s", desc ? desc : "");
}

static const struct zxdg_output_v1_listener k_xdg_listener = {
    .logical_position = xdg_logical_position,
    .logical_size = xdg_logical_size,
    .done = xdg_done,
    .name = xdg_name,
    .description = xdg_description,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface,
                       uint32_t version) {
    wl_list_ctx_t *ctx = (wl_list_ctx_t *)data;
    if (strcmp(iface, wl_output_interface.name) == 0 && ctx->count < WL_MAX_OUT) {
        wl_out_t *e = &ctx->outs[ctx->count++];
        memset(e, 0, sizeof(*e));
        uint32_t v = version < 4 ? version : 4;
        e->output = (struct wl_output *)wl_registry_bind(reg, name, &wl_output_interface, v);
        if (e->output) wl_output_add_listener(e->output, &k_out_listener, e);
    } else if (strcmp(iface, zxdg_output_manager_v1_interface.name) == 0) {
        uint32_t v = version < 3 ? version : 3;
        ctx->xdg_mgr = (struct zxdg_output_manager_v1 *)wl_registry_bind(
            reg, name, &zxdg_output_manager_v1_interface, v);
    }
}

static void reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener k_reg_listener = {
    .global = reg_global,
    .global_remove = reg_remove,
};

int tr_capture_list_displays_wayland(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return -1;
    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) return -1;

    wl_list_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &k_reg_listener, &ctx);
    wl_display_roundtrip(dpy);
    if (ctx.xdg_mgr) {
        for (int i = 0; i < ctx.count; ++i) {
            if (!ctx.outs[i].output) continue;
            ctx.outs[i].xdg = zxdg_output_manager_v1_get_xdg_output(ctx.xdg_mgr, ctx.outs[i].output);
            if (ctx.outs[i].xdg) zxdg_output_v1_add_listener(ctx.outs[i].xdg, &k_xdg_listener, &ctx.outs[i]);
        }
    }
    wl_display_roundtrip(dpy);
    wl_display_roundtrip(dpy);

    int n = 0;
    for (int i = 0; i < ctx.count && n < max_out; ++i) {
        wl_out_t *e = &ctx.outs[i];
        if (e->mode_w <= 0 || e->mode_h <= 0) continue;
        tr_display_t *d = &out[n];
        memset(d, 0, sizeof(*d));
        if (e->name[0]) snprintf(d->id, sizeof(d->id), "%s", e->name);
        else snprintf(d->id, sizeof(d->id), "output-%d", i);
        if (e->description[0]) snprintf(d->name, sizeof(d->name), "%s", e->description);
        else if (e->make[0] || e->model[0]) snprintf(d->name, sizeof(d->name), "%s %s", e->make, e->model);
        else snprintf(d->name, sizeof(d->name), "%s", d->id);
        d->x = e->have_logical ? e->lx : e->gx;
        d->y = e->have_logical ? e->ly : e->gy;
        d->width = e->mode_w;
        d->height = e->mode_h;
        d->refresh_hz = (int32_t)lround((double)e->refresh_mhz / 1000.0);
        if (e->have_logical && e->lw > 0) d->scale = (float)e->mode_w / (float)e->lw;
        else d->scale = e->int_scale > 0 ? (float)e->int_scale : 1.0f;
        d->primary = (n == 0);
        d->headless = false;
        n++;
    }

    for (int i = 0; i < ctx.count; ++i) {
        if (ctx.outs[i].xdg) zxdg_output_v1_destroy(ctx.outs[i].xdg);
        if (ctx.outs[i].output) {
            if (wl_output_get_version(ctx.outs[i].output) >= 3) wl_output_release(ctx.outs[i].output);
            else wl_output_destroy(ctx.outs[i].output);
        }
    }
    if (ctx.xdg_mgr) zxdg_output_manager_v1_destroy(ctx.xdg_mgr);
    wl_registry_destroy(reg);
    wl_display_disconnect(dpy);
    return n;
}
