// Lightweight Wayland layer-shell + Cairo/Pango renderer for bloodbar.
// Owns the bar surface, one popup surface, pointer input, and a display-list API
// driven from Blood. No GTK/Qt/wgpu.
#define _GNU_SOURCE
#include <wayland-client.h>
#include <cairo/cairo.h>
#include <pango/pangocairo.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <pulse/pulseaudio.h>
#include <libudev.h>
#include <sys/stat.h>
#include <sys/inotify.h>
#include <limits.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <malloc.h>
#include <time.h>
#include <dbus/dbus.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "ext-background-effect-v1-client-protocol.h"

#define MAX_EVENTS 256
#define MAX_HITS 128
#define MAX_OUTPUTS 8

struct bb_event {
    int32_t kind;    // 1 click, 2 right-click, 3 drag, 4 scroll, 5 bar resize, 6 popup resize
    int32_t surface; // 0 bar, 1 popup
    int32_t id;      // hit id (0 none)
    int32_t x;
    int32_t y;
    int32_t value;
};

struct bb_dims {
    int32_t w;
    int32_t h;
};

struct hit {
    int x, y, w, h;
    int id;
};

struct output {
    struct wl_output *obj;
    int32_t width, height; // physical mode
    int32_t scale;
    int32_t transform;
    int32_t refresh; // mHz
    int done;
};

struct shm_buf {
    struct wl_buffer *buf;
    void *data;
    size_t size;
    int width, height;
    int busy;
};

#define MAX_SHM_BUFS 12
static struct shm_buf *g_shm_bufs[MAX_SHM_BUFS];

struct bb_state {
    struct wl_display *dpy;
    struct wl_registry *reg;
    struct wl_compositor *comp;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct ext_background_effect_manager_v1 *bg_effect_mgr;
    struct output outputs[MAX_OUTPUTS];
    int noutputs;
    int out_w, out_h, out_scale, out_refresh;

    int cfg_pos; // 0 left, 1 right, 2 top, 3 bottom
    int cfg_size;
    int mt, ml, mr, mb;
    int exclusive;
    int layer_kind;

    struct wl_surface *bar_surf;
    struct zwlr_layer_surface_v1 *bar_layer;
    struct wl_callback *bar_frame;
    int bar_w, bar_h;
    int bar_configured;

    struct wl_surface *popup_surf;
    struct zwlr_layer_surface_v1 *popup_layer;
    struct ext_background_effect_surface_v1 *popup_bg_effect;
    int popup_w, popup_h;
    int popup_visible;
    int popup_configured;
    uint32_t popup_anchor;
    int popup_base_mt, popup_base_mr, popup_base_mb, popup_base_ml;
    int popup_click_x, popup_click_y, popup_gap;
    int popup_dx, popup_dy;

    struct wl_surface *pointer_surface;
    double ptr_x, ptr_y;
    uint32_t ptr_buttons;
    int last_hover_id;
    int last_popup_hover_id;
    int popup_leave_pending;

    struct bb_event events[MAX_EVENTS];
    int ev_head, ev_tail;

    int drawing; // 0 none, 1 bar, 2 popup
    int draw_w, draw_h;
    cairo_surface_t *csurf;
    cairo_t *cr;
    void *shm_data;
    size_t shm_size;
    struct hit frame_hits[MAX_HITS];
    int frame_nhits;
    struct hit bar_hits[MAX_HITS];
    int bar_nhits;
    struct hit popup_hits[MAX_HITS];
    int popup_nhits;

    long long last_scroll_ms;
    int niri_fd;
    int cfg_watch_fd;
    int cfg_wd;
    char cfg_name[256];
    char niri_buf[4096];
    size_t niri_len;
    int audio_fd;
    int audio_wr;
    struct udev *udev;
    struct udev_monitor *udev_mon;
    int udev_fd;
    void *audio_ml;
    void *audio_ctx;
    char font[160];
    char popup_font[160];
    double font_px;
    PangoLayout *playout;
    PangoFontDescription *pfd;
};

static struct bb_state S;

static long long mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int bb_notif_init(void);
int bb_notif_icon(int i, int x, int y, int size, void *cr);
int bb_notif_fd(void);
int bb_notif_icon_fd(void);
void bb_notif_icon_dispatch(void);
void bb_notif_dispatch(void);
int bb_notif_take_changed(void);

static DBusConnection *g_media_conn;
static int g_media_fd = -1;
static int g_media_changed;
static DBusConnection *g_nm_conn;
static int g_nm_fd = -1;
static int g_nm_changed;

static DBusHandlerResult media_filter(DBusConnection *conn, DBusMessage *msg, void *user) {
    (void)conn;
    (void)user;
    if (dbus_message_get_type(msg) == DBUS_MESSAGE_TYPE_SIGNAL) g_media_changed = 1;
    return DBUS_HANDLER_RESULT_HANDLED;
}

static void media_init(void) {
    if (g_media_conn) return;
    DBusError err;
    dbus_error_init(&err);
    g_media_conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    if (!g_media_conn) {
        dbus_error_free(&err);
        return;
    }
    dbus_connection_set_exit_on_disconnect(g_media_conn, FALSE);
    dbus_bus_add_match(g_media_conn,
        "type='signal',interface='org.freedesktop.DBus.Properties',"
        "member='PropertiesChanged',arg0='org.mpris.MediaPlayer2.Player'", &err);
    if (dbus_error_is_set(&err)) dbus_error_free(&err);
    dbus_bus_add_match(g_media_conn,
        "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',"
        "member='NameOwnerChanged',arg0namespace='org.mpris.MediaPlayer2'", &err);
    if (dbus_error_is_set(&err)) dbus_error_free(&err);
    dbus_connection_add_filter(g_media_conn, media_filter, NULL, NULL);
    dbus_connection_flush(g_media_conn);
    dbus_connection_get_unix_fd(g_media_conn, &g_media_fd);
    if (g_media_fd >= 0) {
        int flags = fcntl(g_media_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(g_media_fd, F_SETFL, flags | O_NONBLOCK);
    }
}

static void media_dispatch(void) {
    if (!g_media_conn) return;
    dbus_connection_read_write(g_media_conn, 0);
    while (dbus_connection_dispatch(g_media_conn) == DBUS_DISPATCH_DATA_REMAINS) {}
    dbus_connection_flush(g_media_conn);
}

static DBusHandlerResult nm_filter(DBusConnection *conn, DBusMessage *msg, void *user) {
    (void)conn;
    (void)user;
    if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_SIGNAL) return DBUS_HANDLER_RESULT_HANDLED;
    const char *path = dbus_message_get_path(msg);
    if (path && strstr(path, "/AccessPoint/")) return DBUS_HANDLER_RESULT_HANDLED;
    if (dbus_message_is_signal(msg, "org.freedesktop.DBus.Properties", "PropertiesChanged")) {
        const char *iface = NULL;
        if (dbus_message_get_args(msg, NULL, DBUS_TYPE_STRING, &iface, DBUS_TYPE_INVALID) && iface) {
            if (strcmp(iface, "org.freedesktop.NetworkManager.Device.Wireless") == 0 ||
                strcmp(iface, "org.freedesktop.NetworkManager.AccessPoint") == 0) {
                return DBUS_HANDLER_RESULT_HANDLED;
            }
        }
    }
    g_nm_changed = 1;
    return DBUS_HANDLER_RESULT_HANDLED;
}

static void nm_init(void) {
    if (g_nm_conn) return;
    DBusError err;
    dbus_error_init(&err);
    g_nm_conn = dbus_bus_get_private(DBUS_BUS_SYSTEM, &err);
    if (!g_nm_conn) {
        dbus_error_free(&err);
        return;
    }
    dbus_connection_set_exit_on_disconnect(g_nm_conn, FALSE);
    dbus_bus_add_match(g_nm_conn,
        "type='signal',sender='org.freedesktop.NetworkManager',"
        "path='/org/freedesktop/NetworkManager'", &err);
    if (dbus_error_is_set(&err)) dbus_error_free(&err);
    dbus_bus_add_match(g_nm_conn,
        "type='signal',sender='org.freedesktop.NetworkManager',"
        "interface='org.freedesktop.NetworkManager.Device'", &err);
    if (dbus_error_is_set(&err)) dbus_error_free(&err);
    dbus_bus_add_match(g_nm_conn,
        "type='signal',sender='org.freedesktop.NetworkManager',"
        "interface='org.freedesktop.DBus.Properties',member='PropertiesChanged',"
        "path_namespace='/org/freedesktop/NetworkManager/Devices',"
        "arg0='org.freedesktop.NetworkManager.Device'", &err);
    if (dbus_error_is_set(&err)) dbus_error_free(&err);
    dbus_connection_add_filter(g_nm_conn, nm_filter, NULL, NULL);
    dbus_connection_flush(g_nm_conn);
    dbus_connection_get_unix_fd(g_nm_conn, &g_nm_fd);
    if (g_nm_fd >= 0) {
        int flags = fcntl(g_nm_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(g_nm_fd, F_SETFL, flags | O_NONBLOCK);
    }
}

static void nm_dispatch(void) {
    if (!g_nm_conn) return;
    dbus_connection_read_write(g_nm_conn, 0);
    while (dbus_connection_dispatch(g_nm_conn) == DBUS_DISPATCH_DATA_REMAINS) {}
    dbus_connection_flush(g_nm_conn);
}

int bb_tray_init(void);
int bb_tray_fd(void);
void bb_tray_dispatch(void);
int bb_tray_refresh_pending(void);
void bb_tray_pump_pending(void);
int bb_tray_take_changed(void);
int bb_tray_count(void);
int bb_tray_icon(int idx, int x, int y, int size, void *cr);
int bb_tray_click(int idx, int right);

int bb_tray_draw(int idx, int x, int y, int size) {
    if (!S.cr) return 0;
    return bb_tray_icon(idx, x, y, size, S.cr);
}

int bb_notif_draw_icon(int i, int x, int y, int size) {
    if (!S.cr) return 0;
    return bb_notif_icon(i, x, y, size, S.cr);
}

int bb_tray_activate(int idx, int right) {
    return bb_tray_click(idx, right);
}

static void emit(int kind, int surface, int id, int x, int y, int value) {
    int next = (S.ev_tail + 1) % MAX_EVENTS;
    if (next == S.ev_head) return;
    S.events[S.ev_tail] = (struct bb_event){ kind, surface, id, x, y, value };
    S.ev_tail = next;
}

static void shm_release(void *data, struct wl_buffer *buf) {
    struct shm_buf *b = data;
    (void)buf;
    if (b) b->busy = 0;
}
static const struct wl_buffer_listener shm_listener = { .release = shm_release };

static void shm_destroy(struct shm_buf *b) {
    if (!b) return;
    if (b->buf) wl_buffer_destroy(b->buf);
    if (b->data && b->data != MAP_FAILED) munmap(b->data, b->size);
    free(b);
}

static struct shm_buf *shm_acquire(int w, int h) {
    for (int i = 0; i < MAX_SHM_BUFS; i++) {
        struct shm_buf *b = g_shm_bufs[i];
        if (b && !b->busy && b->width == w && b->height == h) {
            b->busy = 1;
            return b;
        }
    }
    int slot = -1;
    for (int i = 0; i < MAX_SHM_BUFS; i++) {
        if (!g_shm_bufs[i]) { slot = i; break; }
    }
    if (slot < 0) {
        for (int i = 0; i < MAX_SHM_BUFS; i++) {
            if (!g_shm_bufs[i]->busy) {
                shm_destroy(g_shm_bufs[i]);
                g_shm_bufs[i] = NULL;
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) return NULL;
    size_t stride = (size_t)w * 4;
    size_t size = stride * (size_t)h;
    int fd = memfd_create("bloodbar-shm", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) < 0) { close(fd); return NULL; }
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) { close(fd); return NULL; }
    struct wl_shm_pool *pool = wl_shm_create_pool(S.shm, fd, (int32_t)size);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, w, h, (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    struct shm_buf *b = calloc(1, sizeof(*b));
    if (!b) { munmap(data, size); wl_buffer_destroy(buffer); return NULL; }
    b->buf = buffer;
    b->data = data;
    b->size = size;
    b->width = w;
    b->height = h;
    b->busy = 1;
    wl_buffer_add_listener(buffer, &shm_listener, b);
    g_shm_bufs[slot] = b;
    return b;
}

static void output_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t subpixel,
                            const char *make, const char *model, int32_t transform) {
    (void)x; (void)y; (void)pw; (void)ph; (void)subpixel; (void)make; (void)model; (void)o;
    struct output *out = data;
    out->transform = transform;
}
static void output_mode(void *data, struct wl_output *o, uint32_t flags,
                        int32_t width, int32_t height, int32_t refresh) {
    (void)o;
    struct output *out = data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        out->width = width;
        out->height = height;
        out->refresh = refresh;
    }
}
static void output_done(void *data, struct wl_output *o) {
    (void)o;
    struct output *out = data;
    out->done = 1;
    int scale = out->scale > 0 ? out->scale : 1;
    int w = out->width / scale;
    int h = out->height / scale;
    if (out->transform == WL_OUTPUT_TRANSFORM_90 || out->transform == WL_OUTPUT_TRANSFORM_270 ||
        out->transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 || out->transform == WL_OUTPUT_TRANSFORM_FLIPPED_270) {
        int t = w; w = h; h = t;
    }
    if (w > 0 && h > 0) {
        S.out_w = w; S.out_h = h; S.out_scale = scale;
        if (out->refresh > 0) S.out_refresh = out->refresh;
    }
}
static void output_scale(void *data, struct wl_output *o, int32_t factor) {
    (void)o;
    struct output *out = data;
    out->scale = factor;
}
static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
};

static void bar_configure(void *data, struct zwlr_layer_surface_v1 *layer,
                          uint32_t serial, uint32_t width, uint32_t height) {
    (void)data;
    zwlr_layer_surface_v1_ack_configure(layer, serial);
    int w, h;
    int vertical = (S.cfg_pos == 0 || S.cfg_pos == 1);
    if (vertical) {
        w = width > 0 ? (int)width : S.cfg_size;
        h = height > 0 ? (int)height : (S.out_h > 0 ? S.out_h : 1080);
    } else {
        w = width > 0 ? (int)width : (S.out_w > 0 ? S.out_w : 1920);
        h = height > 0 ? (int)height : S.cfg_size;
    }
    if (!S.bar_configured || w != S.bar_w || h != S.bar_h) {
        S.bar_w = w; S.bar_h = h;
        S.bar_configured = 1;
        emit(5, 0, 0, w, h, 0);
    }
}
static void bar_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
    (void)data;
    if (S.bar_frame) { wl_callback_destroy(S.bar_frame); S.bar_frame = NULL; }
    zwlr_layer_surface_v1_destroy(layer);
    S.bar_layer = NULL;
    if (S.bar_surf) { wl_surface_destroy(S.bar_surf); S.bar_surf = NULL; }
    S.bar_configured = 0;
}
static const struct zwlr_layer_surface_v1_listener bar_listener = {
    .configure = bar_configure,
    .closed = bar_closed,
};

static void popup_configure(void *data, struct zwlr_layer_surface_v1 *layer,
                            uint32_t serial, uint32_t width, uint32_t height) {
    (void)data; (void)width; (void)height;
    zwlr_layer_surface_v1_ack_configure(layer, serial);
    if (!S.popup_visible) return;
    if (!S.popup_configured) {
        S.popup_configured = 1;
        emit(6, 1, 0, S.popup_w, S.popup_h, 0);
    }
}
static void popup_closed(void *data, struct zwlr_layer_surface_v1 *layer) {
    (void)data;
    if (layer) zwlr_layer_surface_v1_destroy(layer);
    if (S.popup_layer == layer) S.popup_layer = NULL;
    if (S.popup_bg_effect) { ext_background_effect_surface_v1_destroy(S.popup_bg_effect); S.popup_bg_effect = NULL; }
    if (S.popup_surf) { wl_surface_destroy(S.popup_surf); S.popup_surf = NULL; }
    S.popup_visible = 0;
    S.popup_configured = 0;
}
static const struct zwlr_layer_surface_v1_listener popup_listener = {
    .configure = popup_configure,
    .closed = popup_closed,
};

static void surface_enter(void *data, struct wl_surface *surf, struct wl_output *out) {
    (void)data; (void)surf; (void)out;
}
static void surface_leave(void *data, struct wl_surface *surf, struct wl_output *out) {
    (void)data; (void)surf; (void)out;
}
static const struct wl_surface_listener surface_listener = {
    .enter = surface_enter,
    .leave = surface_leave,
};

static struct hit *find_hit(const struct hit *hits, int n, double x, double y) {
    for (int i = n - 1; i >= 0; i--) {
        if (x >= hits[i].x && x < hits[i].x + hits[i].w &&
            y >= hits[i].y && y < hits[i].y + hits[i].h) {
            return (struct hit *)&hits[i];
        }
    }
    return NULL;
}

static void emit_bar_hover(void) {
    struct hit *h = find_hit(S.bar_hits, S.bar_nhits, S.ptr_x, S.ptr_y);
    int id = h ? h->id : 0;
    if (id != S.last_hover_id) {
        S.last_hover_id = id;
        emit(7, 0, id, (int)S.ptr_x, (int)S.ptr_y, 0);
    }
}

static void emit_popup_hover(void) {
    if (!S.popup_visible) return;
    struct hit *h = find_hit(S.popup_hits, S.popup_nhits, S.ptr_x, S.ptr_y);
    int id = h ? h->id : 0;
    if (id != S.last_popup_hover_id) {
        S.last_popup_hover_id = id;
        emit(14, 1, id, (int)S.ptr_x, (int)S.ptr_y, 0);
    }
}

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surf, wl_fixed_t sx, wl_fixed_t sy) {
    (void)data; (void)p; (void)serial;
    S.pointer_surface = surf;
    S.ptr_x = wl_fixed_to_double(sx);
    S.ptr_y = wl_fixed_to_double(sy);
    S.last_hover_id = -1;
    if (surf == S.popup_surf) {
        S.popup_leave_pending = 0;
        S.last_popup_hover_id = -1;
        emit(11, 1, 0, 0, 0, 0);
        emit_popup_hover();
    }
    if (surf == S.bar_surf) { emit_bar_hover(); }
}
static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surf) {
    (void)data; (void)p; (void)serial;
    if (S.pointer_surface == surf) S.pointer_surface = NULL;
    if (surf == S.bar_surf) {
        S.last_hover_id = -1;
        emit(8, 0, 0, 0, 0, 0);
    }
    if (surf == S.popup_surf) {
        S.popup_leave_pending = 1;
        S.last_popup_hover_id = -1;
    }
}

static void flush_pointer_leave(void) {
    if (S.popup_leave_pending && S.ptr_buttons == 0) {
        S.popup_leave_pending = 0;
        if (S.pointer_surface != S.bar_surf) emit(9, 1, 0, 0, 0, 0);
    }
}
static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time,
                           wl_fixed_t sx, wl_fixed_t sy) {
    (void)data; (void)p; (void)time;
    S.ptr_x = wl_fixed_to_double(sx);
    S.ptr_y = wl_fixed_to_double(sy);
    if (S.pointer_surface == S.popup_surf && (S.ptr_buttons & 0x110)) {
        emit(3, 1, 0, (int)S.ptr_x, (int)S.ptr_y, 0);
    }
    if (S.pointer_surface == S.popup_surf) emit_popup_hover();
    if (S.pointer_surface == S.bar_surf) emit_bar_hover();
}
static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial,
                           uint32_t time, uint32_t button, uint32_t state) {
    (void)data; (void)p; (void)serial; (void)time;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        S.ptr_buttons |= button;
        int surf_id = -1;
        if (S.pointer_surface == S.popup_surf && S.popup_surf) surf_id = 1;
        else if (S.pointer_surface == S.bar_surf && S.bar_surf) surf_id = 0;
        if (surf_id >= 0) {
            const struct hit *hits = surf_id == 0 ? S.bar_hits : S.popup_hits;
            int n = surf_id == 0 ? S.bar_nhits : S.popup_nhits;
            struct hit *h = find_hit(hits, n, S.ptr_x, S.ptr_y);
            int kind = (button == 0x111) ? 2 : 1;
            emit(kind, surf_id, h ? h->id : 0, (int)S.ptr_x, (int)S.ptr_y, 0);
        }
    } else {
        S.ptr_buttons &= ~button;
    }
}
static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time,
                         uint32_t axis, wl_fixed_t value) {
    (void)data; (void)p; (void)time;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    double dv = wl_fixed_to_double(value);
    int v = (int)(dv * 10.0);
    if (v == 0 && dv != 0.0) v = dv > 0.0 ? 1 : -1;
    if (v > 3000) v = 3000;
    if (v < -3000) v = -3000;
    int surf_id = -1;
    if (S.pointer_surface == S.bar_surf && S.bar_surf) surf_id = 0;
    else if (S.pointer_surface == S.popup_surf && S.popup_surf) surf_id = 1;
    if (surf_id >= 0) {
        const struct hit *hits = surf_id == 0 ? S.bar_hits : S.popup_hits;
        int n = surf_id == 0 ? S.bar_nhits : S.popup_nhits;
        struct hit *h = find_hit(hits, n, S.ptr_x, S.ptr_y);
        emit(4, surf_id, h ? h->id : 0, (int)S.ptr_x, (int)S.ptr_y, v);
        S.last_scroll_ms = mono_ms();
    }
}
static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    (void)data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !S.pointer) {
        S.pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(S.pointer, &pointer_listener, NULL);
    }
}
static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_caps,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version) {
    (void)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        S.comp = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        S.shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        S.layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, ext_background_effect_manager_v1_interface.name) == 0) {
        S.bg_effect_mgr = wl_registry_bind(reg, name, &ext_background_effect_manager_v1_interface, 1);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        S.seat = wl_registry_bind(reg, name, &wl_seat_interface, 1);
        wl_seat_add_listener(S.seat, &seat_listener, NULL);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        if (S.noutputs < MAX_OUTPUTS) {
            struct output *o = &S.outputs[S.noutputs++];
            o->scale = 1;
            o->obj = wl_registry_bind(reg, name, &wl_output_interface, version < 3 ? version : 3);
            wl_output_add_listener(o->obj, &output_listener, o);
        }
    }
}
static void reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const struct wl_registry_listener reg_listener = {
    .global = reg_global,
    .global_remove = reg_remove,
};

static void destroy_bar(void) {
    if (S.bar_frame) { wl_callback_destroy(S.bar_frame); S.bar_frame = NULL; }
    if (S.bar_layer) { zwlr_layer_surface_v1_destroy(S.bar_layer); S.bar_layer = NULL; }
    if (S.bar_surf) { wl_surface_destroy(S.bar_surf); S.bar_surf = NULL; }
    S.bar_configured = 0;
    S.bar_nhits = 0;
}

static int create_bar(void) {
    destroy_bar();
    S.bar_surf = wl_compositor_create_surface(S.comp);
    if (!S.bar_surf) return 0;
    wl_surface_add_listener(S.bar_surf, &surface_listener, NULL);
    S.bar_layer = zwlr_layer_shell_v1_get_layer_surface(S.layer_shell, S.bar_surf, NULL,
                                                        (uint32_t)S.layer_kind, "bloodbar");
    if (!S.bar_layer) return 0;
    uint32_t anchor = 0;
    int top = 0, bottom = 0, left = 0, right = 0;
    int set_w = 0, set_h = 0;
    if (S.cfg_pos == 0) { // left
        anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
        top = S.mt; bottom = S.mb; left = S.ml;
        set_w = S.cfg_size; set_h = 0;
    } else if (S.cfg_pos == 1) { // right
        anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
        top = S.mt; bottom = S.mb; right = S.mr;
        set_w = S.cfg_size; set_h = 0;
    } else if (S.cfg_pos == 2) { // top
        anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
        top = S.mt; left = S.ml; right = S.mr;
        set_w = 0; set_h = S.cfg_size;
    } else { // bottom
        anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
        bottom = S.mb; left = S.ml; right = S.mr;
        set_w = 0; set_h = S.cfg_size;
    }
    zwlr_layer_surface_v1_set_anchor(S.bar_layer, anchor);
    zwlr_layer_surface_v1_set_margin(S.bar_layer, top, right, bottom, left);
    zwlr_layer_surface_v1_set_size(S.bar_layer, (uint32_t)set_w, (uint32_t)set_h);
    zwlr_layer_surface_v1_set_exclusive_zone(S.bar_layer, S.exclusive ? S.cfg_size : -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(S.bar_layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    zwlr_layer_surface_v1_add_listener(S.bar_layer, &bar_listener, NULL);
    S.bar_w = S.cfg_size;
    S.bar_h = S.cfg_size;
    wl_surface_commit(S.bar_surf);
    wl_display_flush(S.dpy);
    return 1;
}

static void audio_sub_cb(pa_context *c, pa_subscription_event_type_t t, uint32_t idx, void *userdata) {
    (void)c; (void)idx; (void)userdata;
    unsigned fac = (unsigned)t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
    if (fac == PA_SUBSCRIPTION_EVENT_SERVER || fac == PA_SUBSCRIPTION_EVENT_SINK ||
        fac == PA_SUBSCRIPTION_EVENT_SOURCE) {
        if (S.audio_wr >= 0) {
            char b = 1;
            ssize_t r = write(S.audio_wr, &b, 1);
            (void)r;
        }
    }
}

static void audio_state_cb(pa_context *c, void *userdata) {
    (void)userdata;
    pa_context_state_t state = pa_context_get_state(c);
    if (state == PA_CONTEXT_READY) {
        pa_context_set_subscribe_callback(c, audio_sub_cb, NULL);
        pa_operation *op = pa_context_subscribe(c,
            PA_SUBSCRIPTION_MASK_SERVER | PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SOURCE,
            NULL, NULL);
        if (op) pa_operation_unref(op);
    }
}

static void udev_watch_init(void) {
    S.udev = udev_new();
    if (!S.udev) return;
    S.udev_mon = udev_monitor_new_from_netlink(S.udev, "udev");
    if (!S.udev_mon) return;
    udev_monitor_filter_add_match_subsystem_devtype(S.udev_mon, "backlight", NULL);
    if (udev_monitor_enable_receiving(S.udev_mon) < 0) {
        S.udev_mon = NULL;
        return;
    }
    S.udev_fd = udev_monitor_get_fd(S.udev_mon);
    if (S.udev_fd >= 0) {
        int fl = fcntl(S.udev_fd, F_GETFL, 0);
        if (fl >= 0) fcntl(S.udev_fd, F_SETFL, fl | O_NONBLOCK);
    }
}

static void audio_watch_init(void) {
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC | O_NONBLOCK) != 0) return;
    pa_threaded_mainloop *ml = pa_threaded_mainloop_new();
    if (!ml) { close(pfd[0]); close(pfd[1]); return; }
    if (pa_threaded_mainloop_start(ml) != 0) {
        pa_threaded_mainloop_free(ml);
        close(pfd[0]); close(pfd[1]);
        return;
    }
    pa_threaded_mainloop_lock(ml);
    pa_context *ctx = pa_context_new(pa_threaded_mainloop_get_api(ml), "bloodbar");
    if (!ctx) {
        pa_threaded_mainloop_unlock(ml);
        pa_threaded_mainloop_stop(ml);
        pa_threaded_mainloop_free(ml);
        close(pfd[0]); close(pfd[1]);
        return;
    }
    pa_context_set_state_callback(ctx, audio_state_cb, NULL);
    if (pa_context_connect(ctx, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0) {
        pa_context_unref(ctx);
        pa_threaded_mainloop_unlock(ml);
        pa_threaded_mainloop_stop(ml);
        pa_threaded_mainloop_free(ml);
        close(pfd[0]); close(pfd[1]);
        return;
    }
    pa_threaded_mainloop_unlock(ml);
    S.audio_ml = ml;
    S.audio_ctx = ctx;
    S.audio_fd = pfd[0];
    S.audio_wr = pfd[1];
}

static void niri_events_init(void) {
    const char *sock = getenv("NIRI_SOCKET");
    if (!sock || !*sock) return;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock) >= sizeof(addr.sun_path)) { close(fd); return; }
    strcpy(addr.sun_path, sock);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { close(fd); return; }
    const char req[] = "\"EventStream\"\n";
    if (send(fd, req, sizeof(req) - 1, MSG_NOSIGNAL) != (ssize_t)(sizeof(req) - 1)) {
        close(fd);
        return;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    S.niri_fd = fd;
}

static void handle_niri_events(void) {
    if (S.niri_fd < 0) return;
    char tmp[1024];
    int changed = 0;
    for (;;) {
        ssize_t n = read(S.niri_fd, tmp, sizeof(tmp));
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            if (S.niri_len + 1 < sizeof(S.niri_buf)) {
                S.niri_buf[S.niri_len++] = tmp[i];
            } else {
                S.niri_len = 0;
            }
            if (tmp[i] == '\n') {
                S.niri_buf[S.niri_len] = '\0';
                if (strstr(S.niri_buf, "Workspace") || strstr(S.niri_buf, "KeyboardLayout")) {
                    changed = 1;
                }
                S.niri_len = 0;
            }
        }
    }
    if (changed) emit(12, 0, 0, 0, 0, 0);
}

static void handle_audio_watch(void) {
    if (S.audio_fd < 0) return;
    char tmp[64];
    int got = 0;
    for (;;) {
        ssize_t n = read(S.audio_fd, tmp, sizeof(tmp));
        if (n <= 0) break;
        got = 1;
    }
    if (got) emit(13, 0, 0, 0, 0, 0);
}

static int create_popup_shell(void) {
    if (S.popup_surf && S.popup_layer) return 1;
    S.popup_surf = wl_compositor_create_surface(S.comp);
    if (!S.popup_surf) return 0;
    wl_surface_add_listener(S.popup_surf, &surface_listener, NULL);
    if (S.bg_effect_mgr) {
        S.popup_bg_effect = ext_background_effect_manager_v1_get_background_effect(S.bg_effect_mgr, S.popup_surf);
    }
    S.popup_layer = zwlr_layer_shell_v1_get_layer_surface(S.layer_shell, S.popup_surf, NULL,
                                                          (uint32_t)S.layer_kind, "bloodbar-popup");
    if (!S.popup_layer) { wl_surface_destroy(S.popup_surf); S.popup_surf = NULL; return 0; }
    zwlr_layer_surface_v1_set_anchor(S.popup_layer,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
    zwlr_layer_surface_v1_set_size(S.popup_layer, 1, 1);
    zwlr_layer_surface_v1_set_exclusive_zone(S.popup_layer, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(S.popup_layer,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    zwlr_layer_surface_v1_add_listener(S.popup_layer, &popup_listener, NULL);
    wl_surface_commit(S.popup_surf);
    wl_display_flush(S.dpy);
    return 1;
}

int bb_start(int pos, int size, int mt, int ml, int mr, int mb, int exclusive, int layer) {
    mallopt(M_ARENA_MAX, 1);
    memset(&S, 0, sizeof(S));
    S.niri_fd = -1;
    S.cfg_watch_fd = -1;
    S.cfg_wd = -1;
    S.audio_fd = -1;
    S.audio_wr = -1;
    S.cfg_pos = pos; S.cfg_size = size;
    S.mt = mt; S.ml = ml; S.mr = mr; S.mb = mb;
    S.exclusive = exclusive; S.layer_kind = layer;
    S.out_w = 0; S.out_h = 0; S.out_scale = 1; S.out_refresh = 60000;
    snprintf(S.font, sizeof(S.font), "%s", "JetBrainsMono Nerd Font Propo");
    snprintf(S.popup_font, sizeof(S.popup_font), "%s", S.font);
    S.font_px = 16.0;
    S.dpy = wl_display_connect(NULL);
    if (!S.dpy) { fprintf(stderr, "bloodbar: cannot connect to Wayland\n"); return 0; }
    S.reg = wl_display_get_registry(S.dpy);
    wl_registry_add_listener(S.reg, &reg_listener, NULL);
    wl_display_roundtrip(S.dpy);
    wl_display_roundtrip(S.dpy);
    if (!S.comp || !S.shm || !S.layer_shell) {
        fprintf(stderr, "bloodbar: compositor lacks wl_compositor/wl_shm/zwlr_layer_shell_v1\n");
        return 0;
    }
    if (!create_popup_shell()) return 0;
    if (!create_bar()) return 0;
    wl_display_roundtrip(S.dpy);
    wl_display_roundtrip(S.dpy);
    if (S.out_w <= 0 || S.out_h <= 0) { S.out_w = 1920; S.out_h = 1080; }
    bb_tray_init();
    niri_events_init();
    audio_watch_init();
    udev_watch_init();
    bb_notif_init();
    media_init();
    nm_init();
    return 1;
}

int bb_reconfigure(int pos, int size, int mt, int ml, int mr, int mb, int exclusive, int layer) {
    int geom_changed = (pos != S.cfg_pos || size != S.cfg_size || mt != S.mt || ml != S.ml ||
                        mr != S.mr || mb != S.mb || exclusive != S.exclusive || layer != S.layer_kind);
    S.cfg_pos = pos; S.cfg_size = size;
    S.mt = mt; S.ml = ml; S.mr = mr; S.mb = mb;
    S.exclusive = exclusive; S.layer_kind = layer;
    if (geom_changed) {
        if (S.popup_visible) { /* popup position depends on bar */ }
        create_bar();
        wl_display_roundtrip(S.dpy);
    }
    return 1;
}

int bb_watch_config(const char *path, size_t len) {
    if (!path || len == 0 || len >= 1024) return 0;
    char raw[1024];
    memcpy(raw, path, len);
    raw[len] = '\0';
    char resolved[PATH_MAX];
    const char *use = realpath(raw, resolved) ? resolved : raw;
    char dirbuf[PATH_MAX];
    snprintf(dirbuf, sizeof(dirbuf), "%s", use);
    char *slash = strrchr(dirbuf, '/');
    const char *dir;
    const char *base;
    if (!slash) {
        dir = ".";
        base = dirbuf;
    } else {
        base = slash + 1;
        if (slash == dirbuf) dir = "/";
        else { *slash = '\0'; dir = dirbuf; }
    }
    if (!*base) return 0;
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) return 0;
    int wd = inotify_add_watch(fd, dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_ATTRIB);
    if (wd < 0) { close(fd); return 0; }
    if (S.cfg_watch_fd >= 0) close(S.cfg_watch_fd);
    S.cfg_watch_fd = fd;
    S.cfg_wd = wd;
    snprintf(S.cfg_name, sizeof(S.cfg_name), "%s", base);
    return 1;
}

int bb_wait(int timeout_ms) {
    if (S.dpy == NULL) return 0;
    while (wl_display_prepare_read(S.dpy) != 0) {
        if (wl_display_dispatch_pending(S.dpy) < 0) return -1;
    }
    wl_display_flush(S.dpy);
    struct pollfd pfds[10];
    int idx_dbus = -1, idx_niri = -1, idx_audio = -1, idx_udev = -1, idx_notif = -1, idx_cfg = -1, idx_media = -1, idx_icon = -1, idx_nm = -1;
    int nfds = 0;
    pfds[nfds].fd = wl_display_get_fd(S.dpy);
    pfds[nfds].events = POLLIN;
    pfds[nfds].revents = 0;
    nfds++;
    int dfd = bb_tray_fd();
    if (dfd >= 0) {
        idx_dbus = nfds;
        pfds[nfds].fd = dfd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    if (S.niri_fd >= 0) {
        idx_niri = nfds;
        pfds[nfds].fd = S.niri_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    if (S.audio_fd >= 0) {
        idx_audio = nfds;
        pfds[nfds].fd = S.audio_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    if (S.udev_fd >= 0) {
        idx_udev = nfds;
        pfds[nfds].fd = S.udev_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    int nfd = bb_notif_fd();
    if (nfd >= 0) {
        idx_notif = nfds;
        pfds[nfds].fd = nfd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    int ifd = bb_notif_icon_fd();
    if (ifd >= 0) {
        idx_icon = nfds;
        pfds[nfds].fd = ifd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    if (S.cfg_watch_fd >= 0) {
        idx_cfg = nfds;
        pfds[nfds].fd = S.cfg_watch_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    if (g_media_fd >= 0) {
        idx_media = nfds;
        pfds[nfds].fd = g_media_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    if (g_nm_fd >= 0) {
        idx_nm = nfds;
        pfds[nfds].fd = g_nm_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    int pr = poll(pfds, (nfds_t)nfds, timeout_ms);
    if (pr > 0 && (pfds[0].revents & POLLIN)) {
        if (wl_display_read_events(S.dpy) < 0) { wl_display_cancel_read(S.dpy); return -1; }
        if (wl_display_dispatch_pending(S.dpy) < 0) return -1;
    } else {
        wl_display_cancel_read(S.dpy);
    }
    if (idx_dbus >= 0 && (pfds[idx_dbus].revents & (POLLIN | POLLERR | POLLHUP))) {
        bb_tray_dispatch();
    }
    if (idx_niri >= 0 && (pfds[idx_niri].revents & (POLLIN | POLLERR | POLLHUP))) {
        handle_niri_events();
    }
    if (idx_audio >= 0 && (pfds[idx_audio].revents & (POLLIN | POLLERR | POLLHUP))) {
        handle_audio_watch();
    }
    if (idx_udev >= 0 && (pfds[idx_udev].revents & POLLIN)) {
        int got = 0;
        for (;;) {
            struct udev_device *dev = udev_monitor_receive_device(S.udev_mon);
            if (!dev) break;
            got = 1;
            udev_device_unref(dev);
        }
        if (got) emit(15, 0, 0, 0, 0, 0);
    }
    if (idx_notif >= 0 && (pfds[idx_notif].revents & (POLLIN | POLLERR | POLLHUP))) {
        bb_notif_dispatch();
    }
    if (idx_icon >= 0 && (pfds[idx_icon].revents & POLLIN)) {
        bb_notif_icon_dispatch();
        emit(19, 0, 0, 0, 0, 0);
    }
    if (idx_cfg >= 0 && (pfds[idx_cfg].revents & (POLLIN | POLLERR | POLLHUP))) {
        char ibuf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
        int changed = 0;
        for (;;) {
            ssize_t n = read(S.cfg_watch_fd, ibuf, sizeof ibuf);
            if (n <= 0) break;
            for (char *p = ibuf; p < ibuf + n; ) {
                struct inotify_event *ev = (struct inotify_event *)p;
                if (ev->len == 0 || strcmp(ev->name, S.cfg_name) == 0) changed = 1;
                p += sizeof(struct inotify_event) + ev->len;
            }
        }
        if (changed) emit(17, 0, 0, 0, 0, 0);
    }
    if (idx_media >= 0 && (pfds[idx_media].revents & (POLLIN | POLLERR | POLLHUP))) {
        media_dispatch();
    }
    if (g_media_changed) {
        g_media_changed = 0;
        emit(18, 0, 0, 0, 0, 0);
    }
    if (idx_nm >= 0 && (pfds[idx_nm].revents & (POLLIN | POLLERR | POLLHUP))) {
        nm_dispatch();
    }
    if (g_nm_changed) {
        g_nm_changed = 0;
        emit(20, 0, 0, 0, 0, 0);
    }
    if (bb_notif_take_changed()) emit(16, 0, 0, 0, 0, 0);
    flush_pointer_leave();
    if (bb_tray_refresh_pending() && mono_ms() - S.last_scroll_ms >= 250) {
        bb_tray_pump_pending();
    }
    if (bb_tray_take_changed()) emit(10, 0, 0, 0, 0, 0);
    return pr;
}

int bb_next_event(struct bb_event *out) {
    if (S.ev_head == S.ev_tail) return 0;
    *out = S.events[S.ev_head];
    S.ev_head = (S.ev_head + 1) % MAX_EVENTS;
    return 1;
}

int bb_bar_width(void) { return S.bar_w > 0 ? S.bar_w : S.cfg_size; }
int bb_bar_height(void) { return S.bar_h > 0 ? S.bar_h : (S.out_h > 0 ? S.out_h : 1080); }
int bb_frame_ns(void) {
    int mhz = S.out_refresh > 0 ? S.out_refresh : 60000;
    long long ns = 1000000000000LL / mhz;
    if (ns < 4000000LL) ns = 4000000LL;
    if (ns > 16666667LL) ns = 16666667LL;
    return (int)ns;
}

int bb_screen_width(void) { return S.out_w > 0 ? S.out_w : 1920; }
int bb_screen_height(void) { return S.out_h > 0 ? S.out_h : 1080; }

void bb_set_font(const char *family, size_t len) {
    size_t n = len < sizeof(S.font) - 1 ? len : sizeof(S.font) - 1;
    memcpy(S.font, family, n);
    S.font[n] = '\0';
}

static void clear_wrap_cache(void);
void bb_set_popup_font(const char *family, size_t len) {
    size_t n = len < sizeof(S.popup_font) - 1 ? len : sizeof(S.popup_font) - 1;
    memcpy(S.popup_font, family, n);
    S.popup_font[n] = '\0';
    clear_wrap_cache();
}

static int popup_surface_w(void) {
    return S.popup_w + ((S.cfg_pos == 0 || S.cfg_pos == 1) ? S.popup_gap : 0);
}
static int popup_surface_h(void) {
    return S.popup_h + ((S.cfg_pos == 2 || S.cfg_pos == 3) ? S.popup_gap : 0);
}

static int start_frame(int which, uint32_t bg) {
    int w = (which == 1) ? popup_surface_w() : S.bar_w;
    int h = (which == 1) ? popup_surface_h() : S.bar_h;
    if (w <= 0 || h <= 0) return 0;
    size_t stride = (size_t)w * 4;
    struct shm_buf *sb = shm_acquire(w, h);
    if (!sb) return 0;

    S.csurf = cairo_image_surface_create_for_data(sb->data, CAIRO_FORMAT_ARGB32, w, h, (int)stride);
    S.cr = cairo_create(S.csurf);
    S.playout = pango_cairo_create_layout(S.cr);
    S.pfd = pango_font_description_new();
    S.drawing = which;
    S.draw_w = w; S.draw_h = h;
    S.shm_data = sb->data; S.shm_size = sb->size;
    S.frame_nhits = 0;
    cairo_set_operator(S.cr, CAIRO_OPERATOR_SOURCE);
    if (which == 1) {
        cairo_set_source_rgba(S.cr, 0, 0, 0, 0);
        cairo_paint(S.cr);
        cairo_set_operator(S.cr, CAIRO_OPERATOR_OVER);
        cairo_translate(S.cr, S.popup_dx, S.popup_dy);
    } else {
        cairo_set_source_rgba(S.cr, ((bg >> 16) & 0xff) / 255.0, ((bg >> 8) & 0xff) / 255.0,
                              (bg & 0xff) / 255.0, ((bg >> 24) & 0xff) / 255.0);
        cairo_paint(S.cr);
        cairo_set_operator(S.cr, CAIRO_OPERATOR_OVER);
    }
    // Keep wl_buffer pointer in data for commit: stash via surface user data? Use sb->buf field.
    // We find it via cairo user data on csurf.
    cairo_surface_set_user_data(S.csurf, (const cairo_user_data_key_t *)&S, sb, NULL);
    return 1;
}

void bb_begin_bar(uint32_t bg) { start_frame(0, bg); }
void bb_begin_popup(uint32_t bg) { if (S.popup_visible && S.popup_configured) start_frame(1, bg); }

void bb_rect(int x, int y, int w, int h, uint32_t color) {
    if (!S.cr) return;
    double a = ((color >> 24) & 0xff) / 255.0;
    cairo_set_source_rgba(S.cr, ((color >> 16) & 0xff) / 255.0, ((color >> 8) & 0xff) / 255.0,
                          (color & 0xff) / 255.0, a);
    cairo_rectangle(S.cr, x, y, w, h);
    cairo_fill(S.cr);
}

void bb_clip(int x, int y, int w, int h) {
    if (!S.cr) return;
    cairo_save(S.cr);
    cairo_rectangle(S.cr, x, y, w, h);
    cairo_clip(S.cr);
}

void bb_unclip(void) {
    if (!S.cr) return;
    cairo_restore(S.cr);
}

static void bb_text_font(const char *font, int x, int y, int w, int h, const char *text, size_t len,
                         int size, uint32_t color, int align, int bold) {
    if (!S.cr || !text || len == 0) return;
    if (len == 1 && text[0] == ' ') return;
    cairo_set_source_rgba(S.cr, ((color >> 16) & 0xff) / 255.0, ((color >> 8) & 0xff) / 255.0,
                          (color & 0xff) / 255.0, ((color >> 24) & 0xff) / 255.0);
    PangoLayout *layout = S.playout;
    PangoFontDescription *fd = S.pfd;
    pango_font_description_set_family(fd, font);
    pango_font_description_set_absolute_size(fd, (double)size * PANGO_SCALE);
    pango_font_description_set_weight(fd, bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(layout, fd);
    pango_layout_set_text(layout, text, (int)len);
    pango_layout_set_single_paragraph_mode(layout, TRUE);
    if (w > 0) {
        pango_layout_set_width(layout, w * PANGO_SCALE);
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
        pango_layout_set_alignment(layout, align == 0 ? PANGO_ALIGN_LEFT : (align == 1 ? PANGO_ALIGN_CENTER : PANGO_ALIGN_RIGHT));
    } else {
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_NONE);
        pango_layout_set_width(layout, -1);
    }
    int tw = 0, th = 0;
    pango_layout_get_pixel_size(layout, &tw, &th);
    int ty = y + (h - th) / 2;
    if (ty < y) ty = y;
    cairo_move_to(S.cr, x, ty);
    pango_cairo_show_layout(S.cr, layout);
}

void bb_text(int x, int y, int w, int h, const char *text, size_t len,
             int size, uint32_t color, int align, int bold) {
    bb_text_font(S.drawing == 1 ? S.popup_font : S.font, x, y, w, h, text, len, size, color, align, bold);
}

void bb_text_icon(int x, int y, int w, int h, const char *text, size_t len,
                  int size, uint32_t color, int align) {
    bb_text_font(S.font, x, y, w, h, text, len, size, color, align, 0);
}

void bb_text_wrap(int x, int y, int w, int h, const char *text, size_t len,
                  int size, uint32_t color, int bold) {
    (void)h;
    if (!S.cr || !text || len == 0) return;
    if (len == 1 && text[0] == ' ') return;
    cairo_set_source_rgba(S.cr, ((color >> 16) & 0xff) / 255.0, ((color >> 8) & 0xff) / 255.0,
                          (color & 0xff) / 255.0, ((color >> 24) & 0xff) / 255.0);
    PangoLayout *layout = S.playout;
    PangoFontDescription *fd = S.pfd;
    pango_font_description_set_family(fd, S.popup_font);
    pango_font_description_set_absolute_size(fd, (double)size * PANGO_SCALE);
    pango_font_description_set_weight(fd, bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(layout, fd);
    pango_layout_set_text(layout, text, (int)len);
    pango_layout_set_single_paragraph_mode(layout, FALSE);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_NONE);
    pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_width(layout, w * PANGO_SCALE);
    pango_layout_set_alignment(layout, PANGO_ALIGN_LEFT);
    cairo_move_to(S.cr, x, y);
    pango_cairo_show_layout(S.cr, layout);
}

void bb_hit(int x, int y, int w, int h, int id) {
    if (S.cr && S.frame_nhits < MAX_HITS) {
        if (S.drawing == 1) { x += S.popup_dx; y += S.popup_dy; }
        S.frame_hits[S.frame_nhits++] = (struct hit){ x, y, w, h, id };
    }
}

static void bar_frame_done(void *data, struct wl_callback *cb, uint32_t time) {
    (void)data; (void)time;
    if (S.bar_frame == cb) S.bar_frame = NULL;
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener bar_frame_listener = { .done = bar_frame_done };

int bb_frame_ready(void) {
    return S.bar_frame == NULL;
}

void bb_end(void) {
    if (!S.cr) return;
    if (S.playout) { g_object_unref(S.playout); S.playout = NULL; }
    if (S.pfd) { pango_font_description_free(S.pfd); S.pfd = NULL; }
    cairo_destroy(S.cr);
    S.cr = NULL;
    cairo_surface_flush(S.csurf);
    struct shm_buf *sb = cairo_surface_get_user_data(S.csurf, (const cairo_user_data_key_t *)&S);
    cairo_surface_destroy(S.csurf);
    S.csurf = NULL;
    int which = S.drawing;
    S.drawing = 0;
    struct wl_surface *surf = which == 1 ? S.popup_surf : S.bar_surf;
    if (surf && sb) {
        if (which == 1) {
            memcpy(S.popup_hits, S.frame_hits, sizeof(struct hit) * (size_t)S.frame_nhits);
            S.popup_nhits = S.frame_nhits;
        } else {
            memcpy(S.bar_hits, S.frame_hits, sizeof(struct hit) * (size_t)S.frame_nhits);
            S.bar_nhits = S.frame_nhits;
        }
        if (which == 1 && S.popup_bg_effect && S.comp) {
            // Blur exactly the popup content rect as it slides inside the fixed surface.
            struct wl_region *reg = wl_compositor_create_region(S.comp);
            if (reg) {
                wl_region_add(reg, S.popup_dx, S.popup_dy, S.popup_w, S.popup_h);
                ext_background_effect_surface_v1_set_blur_region(S.popup_bg_effect, reg);
                wl_region_destroy(reg);
            }
        }
        if (which == 0 && S.bar_surf && S.bar_frame == NULL) {
            S.bar_frame = wl_surface_frame(S.bar_surf);
            if (S.bar_frame) wl_callback_add_listener(S.bar_frame, &bar_frame_listener, NULL);
        }
        wl_surface_attach(surf, sb->buf, 0, 0);
        wl_surface_damage_buffer(surf, 0, 0, S.draw_w, S.draw_h);
        wl_surface_commit(surf);
        wl_display_flush(S.dpy);
    }
}

static cairo_surface_t *M_surf;
static cairo_t *M_cr;
static PangoLayout *M_layout;
static PangoFontDescription *M_fd;

#define MCACHE_SIZE 256
#define MCACHE_TEXT 96
struct meas_entry {
    int used;
    int size;
    int bold;
    uint64_t hash;
    int w;
    int h;
    char text[MCACHE_TEXT];
};
static struct meas_entry mcache[MCACHE_SIZE];

static uint64_t meas_hash(const char *text, size_t len, int size, int bold) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char)text[i];
        h *= 1099511628211ULL;
    }
    h ^= (uint64_t)(uint32_t)size * 0x9e3779b97f4a7c15ULL;
    h ^= (uint64_t)(uint32_t)bold * 0xbf58476d1ce4e5b9ULL;
    return h ? h : 1;
}

static void measure_compute_font(const char *font, int size, int bold, const char *text, size_t len, int *w, int *h) {
    if (!M_cr) {
        M_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
        M_cr = cairo_create(M_surf);
        M_layout = pango_cairo_create_layout(M_cr);
        M_fd = pango_font_description_new();
    }
    pango_font_description_set_family(M_fd, font);
    pango_font_description_set_absolute_size(M_fd, (double)size * PANGO_SCALE);
    pango_font_description_set_weight(M_fd, bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(M_layout, M_fd);
    pango_layout_set_text(M_layout, text, (int)len);
    pango_layout_set_single_paragraph_mode(M_layout, TRUE);
    pango_layout_set_ellipsize(M_layout, PANGO_ELLIPSIZE_NONE);
    pango_layout_set_width(M_layout, -1);
    int tw = 0, th = 0;
    pango_layout_get_pixel_size(M_layout, &tw, &th);
    *w = tw; *h = th;
}

static void measure_compute_wrap(const char *font, int size, int bold, const char *text, size_t len, int width, int *w, int *h) {
    if (!M_cr) {
        M_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
        M_cr = cairo_create(M_surf);
        M_layout = pango_cairo_create_layout(M_cr);
        M_fd = pango_font_description_new();
    }
    pango_font_description_set_family(M_fd, font);
    pango_font_description_set_absolute_size(M_fd, (double)size * PANGO_SCALE);
    pango_font_description_set_weight(M_fd, bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    pango_layout_set_font_description(M_layout, M_fd);
    pango_layout_set_text(M_layout, text, (int)len);
    pango_layout_set_single_paragraph_mode(M_layout, FALSE);
    pango_layout_set_ellipsize(M_layout, PANGO_ELLIPSIZE_NONE);
    pango_layout_set_wrap(M_layout, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_width(M_layout, width * PANGO_SCALE);
    int tw = 0, th = 0;
    pango_layout_get_pixel_size(M_layout, &tw, &th);
    *w = tw; *h = th;
}

static void measure_compute(int size, int bold, const char *text, size_t len, int *w, int *h) {
    measure_compute_font(S.font, size, bold, text, len, w, h);
}

#define WCACHE_SIZE 512
struct wrap_entry {
    int used;
    int size;
    int bold;
    int width;
    uint64_t hash;
    int w;
    int h;
};
static struct wrap_entry wcache[WCACHE_SIZE];

static void clear_wrap_cache(void) {
    memset(wcache, 0, sizeof(wcache));
}

static uint64_t wrap_hash(const char *text, size_t len, int size, int bold, int width) {
    uint64_t h = meas_hash(text, len, size, bold);
    h ^= (uint64_t)(uint32_t)width * 0x94d049bb133111ebULL;
    h ^= (uint64_t)len * 0x2545f4914f6cdd1dULL;
    h ^= h >> 32;
    return h ? h : 1;
}

static void measure_cached_popup(int size, int bold, const char *text, size_t len, int width,
                                 int *out_w, int *out_h) {
    uint64_t h = wrap_hash(text, len, size, bold, width);
    unsigned idx = (unsigned)(h & (WCACHE_SIZE - 1));
    for (int probe = 0; probe < WCACHE_SIZE; probe++) {
        struct wrap_entry *e = &wcache[idx];
        if (!e->used) break;
        if (e->hash == h && e->size == size && e->bold == bold && e->width == width) {
            *out_w = e->w;
            *out_h = e->h;
            return;
        }
        idx = (idx + 1) & (WCACHE_SIZE - 1);
    }
    if (width > 0) measure_compute_wrap(S.popup_font, size, bold, text, len, width, out_w, out_h);
    else measure_compute_font(S.popup_font, size, bold, text, len, out_w, out_h);
    struct wrap_entry *e = &wcache[idx];
    e->used = 1;
    e->size = size;
    e->bold = bold;
    e->width = width;
    e->hash = h;
    e->w = *out_w;
    e->h = *out_h;
}

void bb_measure_popup(int size, int bold, const char *text, size_t len, struct bb_dims *out) {
    out->w = 0; out->h = 0;
    if (!text || len == 0) return;
    measure_cached_popup(size, bold, text, len, 0, &out->w, &out->h);
}

void bb_measure_popup_wrap(int size, int bold, const char *text, size_t len, int width, struct bb_dims *out) {
    out->w = 0; out->h = 0;
    if (!text || len == 0 || width <= 0) return;
    measure_cached_popup(size, bold, text, len, width, &out->w, &out->h);
}

void bb_measure(int size, int bold, const char *text, size_t len, struct bb_dims *out) {
    out->w = 0; out->h = 0;
    if (!text || len == 0) return;
    if (len >= MCACHE_TEXT) {
        measure_compute(size, bold, text, len, &out->w, &out->h);
        return;
    }
    uint64_t h = meas_hash(text, len, size, bold);
    unsigned idx = (unsigned)(h & (MCACHE_SIZE - 1));
    for (int probe = 0; probe < MCACHE_SIZE; probe++) {
        struct meas_entry *e = &mcache[idx];
        if (!e->used) break;
        if (e->hash == h && e->size == size && e->bold == bold &&
            memcmp(e->text, text, len) == 0 && e->text[len] == '\0') {
            out->w = e->w; out->h = e->h;
            return;
        }
        idx = (idx + 1) & (MCACHE_SIZE - 1);
    }
    measure_compute(size, bold, text, len, &out->w, &out->h);
    struct meas_entry *e = &mcache[idx];
    e->used = 1; e->size = size; e->bold = bold; e->hash = h;
    e->w = out->w; e->h = out->h;
    memcpy(e->text, text, len);
    e->text[len] = '\0';
}

static int clamp_int(int v, int lo, int hi) {
    if (hi < lo) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

int bb_popup_show(int pw, int ph, int gap, int click_x, int click_y) {
    if (!S.comp || !S.layer_shell || pw <= 0 || ph <= 0) return 0;
    if (!create_popup_shell()) return 0;
    int sw = S.out_w > 0 ? S.out_w : 1920;
    int sh = S.out_h > 0 ? S.out_h : 1080;
    int bar_size = S.cfg_size;
    uint32_t anchor = 0;
    int mtop = 0, mright = 0, mbottom = 0, mleft = 0;
    if (S.cfg_pos == 0) { // bar on left -> popup final at right of bar
        anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
        mright = sw - (bar_size + gap) - pw;
        if (mright < 0) mright = 0;
        mtop = clamp_int(click_y - ph / 2, gap, sh - ph - gap);
    } else if (S.cfg_pos == 1) { // bar on right -> popup final at left of bar
        anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
        mleft = sw - (bar_size + gap) - pw;
        if (mleft < 0) mleft = 0;
        mtop = clamp_int(click_y - ph / 2, gap, sh - ph - gap);
    } else if (S.cfg_pos == 2) { // bar on top -> popup final below bar
        anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
        mbottom = sh - (bar_size + gap) - ph;
        if (mbottom < 0) mbottom = 0;
        mleft = clamp_int(click_x - pw / 2, gap, sw - pw - gap);
    } else { // bar on bottom -> popup final above bar
        anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
        mtop = sh - (bar_size + gap) - ph;
        if (mtop < 0) mtop = 0;
        mleft = clamp_int(click_x - pw / 2, gap, sw - pw - gap);
    }
    S.popup_w = pw; S.popup_h = ph;
    S.popup_click_x = click_x; S.popup_click_y = click_y; S.popup_gap = gap;
    S.popup_anchor = anchor;
    S.popup_base_mt = mtop; S.popup_base_mr = mright;
    S.popup_base_mb = mbottom; S.popup_base_ml = mleft;
    zwlr_layer_surface_v1_set_anchor(S.popup_layer, anchor);
    zwlr_layer_surface_v1_set_margin(S.popup_layer, mtop, mright, mbottom, mleft);
    int surf_w = pw + ((S.cfg_pos == 0 || S.cfg_pos == 1) ? gap : 0);
    int surf_h = ph + ((S.cfg_pos == 2 || S.cfg_pos == 3) ? gap : 0);
    zwlr_layer_surface_v1_set_size(S.popup_layer, (uint32_t)surf_w, (uint32_t)surf_h);
    zwlr_layer_surface_v1_set_exclusive_zone(S.popup_layer, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(S.popup_layer,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    int was_visible = S.popup_visible;
    S.popup_visible = 1;
    S.popup_configured = 0;
    S.popup_nhits = 0;
    S.popup_dx = 0;
    S.popup_dy = 0;
    if (!was_visible) {
        wl_surface_attach(S.popup_surf, NULL, 0, 0);
    }
    wl_surface_commit(S.popup_surf);
    wl_display_flush(S.dpy);
    return 1;
}

void bb_popup_hide(void) {
    if (!S.popup_visible) return;
    if (S.popup_surf) {
        if (S.popup_layer && S.popup_w > 0 && S.popup_h > 0) {
            zwlr_layer_surface_v1_set_size(S.popup_layer, (uint32_t)popup_surface_w(), (uint32_t)popup_surface_h());
        }
        wl_surface_attach(S.popup_surf, NULL, 0, 0);
        wl_surface_commit(S.popup_surf);
    }
    S.popup_visible = 0;
    S.popup_configured = 0;
    S.popup_nhits = 0;
    if (S.dpy) wl_display_flush(S.dpy);
}

int bb_popup_resize(int pw, int ph) {
    if (!S.popup_visible) return 0;
    if (pw <= 0 || ph <= 0) return 0;
    if (pw == S.popup_w && ph == S.popup_h) return 1;
    return bb_popup_show(pw, ph, S.popup_gap, S.popup_click_x, S.popup_click_y);
}

// progress 0..1000: 0 = fully hidden beyond the bar-side edge, 1000 = final position.
// The layer surface stays at its final size/position (otherwise niri shrinks it to the
// usable area), and the rendered popup content slides inside it.
void bb_popup_progress(int progress) {
    if (progress < 0) progress = 0;
    if (progress > 1000) progress = 1000;
    int rem_x = ((S.popup_w + S.popup_gap) * (1000 - progress)) / 1000;
    int rem_y = ((S.popup_h + S.popup_gap) * (1000 - progress)) / 1000;
    int gap = S.popup_gap;
    S.popup_dx = 0;
    S.popup_dy = 0;
    if (S.cfg_pos == 0) S.popup_dx = gap - rem_x;
    else if (S.cfg_pos == 1) S.popup_dx = rem_x;
    else if (S.cfg_pos == 2) S.popup_dy = gap - rem_y;
    else S.popup_dy = rem_y;
}

int bb_popup_visible(void) { return S.popup_visible; }

int bb_niri_request(const char *req, size_t req_len, char *out, size_t out_cap) {
    const char *sock = getenv("NIRI_SOCKET");
    if (!sock || !*sock) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock) >= sizeof(addr.sun_path)) { close(fd); return -1; }
    strcpy(addr.sun_path, sock);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { close(fd); return -1; }
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    size_t sent = 0;
    while (sent < req_len) {
        ssize_t n = send(fd, req + sent, req_len - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += (size_t)n;
    }
    if (sent < req_len || send(fd, "\n", 1, MSG_NOSIGNAL) != 1) { close(fd); return -1; }
    size_t total = 0;
    while (total + 1 < out_cap) {
        ssize_t n = recv(fd, out + total, out_cap - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
        out[total] = '\0';
        if (memchr(out, '\n', total)) break;
    }
    out[total] = '\0';
    close(fd);
    return (int)total;
}

void bb_spawn(const char *cmd, size_t len) {
    if (!cmd || len == 0) return;
    char *c = malloc(len + 1);
    if (!c) return;
    memcpy(c, cmd, len);
    c[len] = '\0';
    pid_t p = fork();
    if (p == 0) {
        pid_t p2 = fork();
        if (p2 == 0) {
            setsid();
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, 0); dup2(devnull, 1); dup2(devnull, 2);
                if (devnull > 2) close(devnull);
            }
            execl("/bin/sh", "sh", "-c", c, (char *)NULL);
            _exit(127);
        }
        _exit(p2 < 0 ? 1 : 0);
    } else if (p > 0) {
        int st;
        waitpid(p, &st, 0);
    }
    free(c);
}

__attribute__((constructor))
void bb_ignore_sigpipe(void) {
    signal(SIGPIPE, SIG_IGN);
}
