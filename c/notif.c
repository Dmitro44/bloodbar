// Notification center for bloodbar.
// Owns org.freedesktop.Notifications when the name is free (built-in daemon),
// or watches standard Notify calls on the session bus when any other daemon
// (mako, dunst, swaync, ...) owns the name. Seen notifications are stored
// persistently until the user clears them.
#define _GNU_SOURCE
#include <dbus/dbus.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NOTIF_IFACE "org.freedesktop.Notifications"
#define NOTIF_PATH "/org/freedesktop/Notifications"
#define STATE_MAGIC "BBN4"
#define MAX_LOAD 65536

struct notif_entry {
    uint64_t seq;
    uint32_t ext_id;
    uint8_t source; // 0 = bloodbar built-in daemon, 1 = legacy mako import, 2 = bus monitor
    uint8_t hidden; // dismissed by the user via the per-notification cross
    char owner[64];
    char summary[512];
    char body[1024];
};

struct pending_call {
    int used;
    char caller[64];
    uint32_t serial;
    uint64_t seq;
};

static DBusConnection *g_conn;
static DBusConnection *g_ctrl;
static int g_fd = -1;
static int g_active;  // bloodbar owns org.freedesktop.Notifications
static int g_monitor; // session-bus monitor for an external daemon
static int g_changed;
static uint32_t g_next_id = 1;
static char g_cleared_owner[64];
static uint32_t g_cleared_id;
static char g_ext_owner[64];
static struct pending_call g_pending[64];
static struct notif_entry *g_items;
static int g_n;
static int g_cap;
static uint64_t g_seq;

static void copy_utf8(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    size_t cut = n;
    if (n >= cap) {
        cut = cap - 1;
        while (cut > 0 && (((unsigned char)src[cut]) & 0xC0) == 0x80) cut--;
    }
    memcpy(dst, src, cut);
    dst[cut] = '\0';
}

static void state_path(char *out, size_t cap) {
    const char *xdg = getenv("XDG_STATE_HOME");
    const char *home = getenv("HOME");
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) snprintf(out, cap, "%s/bloodbar/notifications.bin", xdg);
    else if (home && *home) snprintf(out, cap, "%s/.local/state/bloodbar/notifications.bin", home);
    else if (rt && *rt) snprintf(out, cap, "%s/bloodbar-notifications.bin", rt);
    else snprintf(out, cap, "/tmp/bloodbar-notifications-%d.bin", (int)getuid());
}

static void ensure_parent_dir(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (!slash) return;
    *slash = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0700);
            *p = '/';
        }
    }
    mkdir(tmp, 0700);
}

static int ensure_cap(int need) {
    if (need <= g_cap) return 1;
    int nc = g_cap > 0 ? g_cap : 16;
    while (nc < need) nc *= 2;
    struct notif_entry *ni = realloc(g_items, sizeof(*ni) * (size_t)nc);
    if (!ni) return 0;
    g_items = ni;
    g_cap = nc;
    return 1;
}

static void save_state(void) {
    char path[1024], tmp[1100];
    state_path(path, sizeof(path));
    ensure_parent_dir(path);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    fwrite(STATE_MAGIC, 1, 4, f);
    uint32_t owner_len = (uint32_t)strlen(g_cleared_owner);
    fwrite(&owner_len, 4, 1, f);
    if (owner_len) fwrite(g_cleared_owner, 1, owner_len, f);
    fwrite(&g_cleared_id, 4, 1, f);
    uint32_t count = (uint32_t)g_n;
    fwrite(&count, 4, 1, f);
    for (int i = 0; i < g_n; i++) {
        const struct notif_entry *e = &g_items[i];
        uint16_t olen = (uint16_t)strlen(e->owner);
        uint32_t slen = (uint32_t)strlen(e->summary);
        uint32_t blen = (uint32_t)strlen(e->body);
        fwrite(&e->seq, 8, 1, f);
        fwrite(&e->ext_id, 4, 1, f);
        fwrite(&e->source, 1, 1, f);
        fwrite(&e->hidden, 1, 1, f);
        fwrite(&olen, 2, 1, f);
        if (olen) fwrite(e->owner, 1, olen, f);
        fwrite(&slen, 4, 1, f);
        fwrite(e->summary, 1, slen, f);
        fwrite(&blen, 4, 1, f);
        fwrite(e->body, 1, blen, f);
    }
    fclose(f);
    rename(tmp, path);
}

static void load_state(void) {
    char path[1024];
    state_path(path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char magic[4];
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, STATE_MAGIC, 4) != 0) {
        fclose(f);
        return;
    }
    uint32_t owner_len = 0;
    if (fread(&owner_len, 4, 1, f) != 1 || owner_len >= sizeof(g_cleared_owner)) {
        fclose(f);
        return;
    }
    if (owner_len && fread(g_cleared_owner, 1, owner_len, f) != owner_len) {
        fclose(f);
        return;
    }
    g_cleared_owner[owner_len] = '\0';
    if (fread(&g_cleared_id, 4, 1, f) != 1) { fclose(f); return; }
    uint32_t count = 0;
    if (fread(&count, 4, 1, f) != 1 || count > MAX_LOAD) { fclose(f); return; }
    for (uint32_t i = 0; i < count; i++) {
        struct notif_entry e;
        memset(&e, 0, sizeof(e));
        uint16_t olen = 0;
        uint32_t slen = 0, blen = 0;
        if (fread(&e.seq, 8, 1, f) != 1 ||
            fread(&e.ext_id, 4, 1, f) != 1 ||
            fread(&e.source, 1, 1, f) != 1 ||
            fread(&e.hidden, 1, 1, f) != 1 ||
            fread(&olen, 2, 1, f) != 1 ||
            olen >= sizeof(e.owner)) {
            fclose(f);
            return;
        }
        if (olen && fread(e.owner, 1, olen, f) != olen) { fclose(f); return; }
        e.owner[olen] = '\0';
        if (fread(&slen, 4, 1, f) != 1 || slen == 0 || slen >= sizeof(e.summary)) {
            fclose(f);
            return;
        }
        if (fread(e.summary, 1, slen, f) != slen) { fclose(f); return; }
        e.summary[slen] = '\0';
        if (fread(&blen, 4, 1, f) != 1 || blen >= sizeof(e.body)) {
            fclose(f);
            return;
        }
        if (blen && fread(e.body, 1, blen, f) != blen) { fclose(f); return; }
        e.body[blen] = '\0';
        if (!ensure_cap(g_n + 1)) { fclose(f); return; }
        g_items[g_n++] = e;
        if (e.seq > g_seq) g_seq = e.seq;
    }
    fclose(f);
}

static int find_entry(uint8_t source, const char *owner, uint32_t ext_id) {
    for (int i = 0; i < g_n; i++) {
        if (g_items[i].source == source && g_items[i].ext_id == ext_id &&
            strcmp(g_items[i].owner, owner) == 0)
            return i;
    }
    return -1;
}

static int set_entry_text(struct notif_entry *e, const char *summary, const char *body) {
    char ns[sizeof(e->summary)], nb[sizeof(e->body)];
    copy_utf8(ns, sizeof(ns), summary);
    copy_utf8(nb, sizeof(nb), body);
    int changed = strcmp(e->summary, ns) != 0 || strcmp(e->body, nb) != 0;
    memcpy(e->summary, ns, sizeof(ns));
    memcpy(e->body, nb, sizeof(nb));
    return changed;
}

static struct notif_entry *prepend_entry(uint8_t source, const char *owner, uint32_t ext_id) {
    if (!ensure_cap(g_n + 1)) return NULL;
    for (int i = g_n; i > 0; i--) g_items[i] = g_items[i - 1];
    g_n++;
    struct notif_entry *e = &g_items[0];
    memset(e, 0, sizeof(*e));
    e->source = source;
    e->ext_id = ext_id;
    e->seq = ++g_seq;
    copy_utf8(e->owner, sizeof(e->owner), owner);
    return e;
}

static void emit_closed(uint32_t id, uint32_t reason) {
    if (!g_conn) return;
    DBusMessage *sig = dbus_message_new_signal(NOTIF_PATH, NOTIF_IFACE, "NotificationClosed");
    if (!sig) return;
    dbus_message_append_args(sig, DBUS_TYPE_UINT32, &id, DBUS_TYPE_UINT32, &reason, DBUS_TYPE_INVALID);
    dbus_connection_send(g_conn, sig, NULL);
    dbus_message_unref(sig);
}

static void send_reply(DBusConnection *conn, DBusMessage *reply) {
    if (!reply) return;
    dbus_connection_send(conn, reply, NULL);
    dbus_message_unref(reply);
    dbus_connection_flush(conn);
}

static DBusHandlerResult send_invalid(DBusConnection *conn, DBusMessage *msg) {
    DBusMessage *err = dbus_message_new_error(msg, DBUS_ERROR_INVALID_ARGS, "invalid arguments");
    send_reply(conn, err);
    return DBUS_HANDLER_RESULT_HANDLED;
}

static uint32_t store_notification(const char *app, uint32_t replaces,
                                   const char *summary, const char *body) {
    if (replaces != 0) {
        int idx = find_entry(0, "", replaces);
        if (idx >= 0 && !g_items[idx].hidden) {
            if (set_entry_text(&g_items[idx], summary, body)) {
                g_changed = 1;
                save_state();
            }
            return replaces;
        }
    }
    uint32_t id = g_next_id++;
    if (g_next_id == 0) g_next_id = 1;
    struct notif_entry *e = prepend_entry(0, "", id);
    if (!e) return id;
    e->ext_id = id;
    (void)app;
    set_entry_text(e, summary, body);
    g_changed = 1;
    save_state();
    return id;
}

static DBusHandlerResult notif_message(DBusConnection *conn, DBusMessage *msg, void *user) {
    (void)user;
    if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    const char *iface = dbus_message_get_interface(msg);
    const char *member = dbus_message_get_member(msg);
    if (!member) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

    if ((!iface || !strcmp(iface, NOTIF_IFACE)) && !strcmp(member, "Notify")) {
        DBusMessageIter it;
        if (!dbus_message_iter_init(msg, &it) ||
            dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING)
            return send_invalid(conn, msg);
        const char *app = "";
        dbus_message_iter_get_basic(&it, &app);
        dbus_message_iter_next(&it);
        if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32)
            return send_invalid(conn, msg);
        dbus_uint32_t replaces = 0;
        dbus_message_iter_get_basic(&it, &replaces);
        dbus_message_iter_next(&it);
        if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING)
            return send_invalid(conn, msg);
        const char *icon = "";
        dbus_message_iter_get_basic(&it, &icon);
        (void)icon;
        dbus_message_iter_next(&it);
        if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING)
            return send_invalid(conn, msg);
        const char *summary = "";
        dbus_message_iter_get_basic(&it, &summary);
        dbus_message_iter_next(&it);
        if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING)
            return send_invalid(conn, msg);
        const char *body = "";
        dbus_message_iter_get_basic(&it, &body);
        uint32_t id = store_notification(app, replaces, summary, body);
        DBusMessage *r = dbus_message_new_method_return(msg);
        if (r) {
            dbus_message_append_args(r, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID);
            send_reply(conn, r);
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    if ((!iface || !strcmp(iface, NOTIF_IFACE)) && !strcmp(member, "CloseNotification")) {
        DBusMessageIter it;
        if (!dbus_message_iter_init(msg, &it) ||
            dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32)
            return send_invalid(conn, msg);
        dbus_uint32_t id = 0;
        dbus_message_iter_get_basic(&it, &id);
        // Keep the notification in bloodbar (as history) until the user clears it.
        emit_closed(id, 3);
        dbus_connection_flush(conn);
        send_reply(conn, dbus_message_new_method_return(msg));
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    if ((!iface || !strcmp(iface, NOTIF_IFACE)) && !strcmp(member, "GetCapabilities")) {
        DBusMessage *r = dbus_message_new_method_return(msg);
        if (r) {
            DBusMessageIter it, arr;
            dbus_message_iter_init_append(r, &it);
            dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &arr);
            const char *cap = "body";
            dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &cap);
            dbus_message_iter_close_container(&it, &arr);
            send_reply(conn, r);
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    if ((!iface || !strcmp(iface, NOTIF_IFACE)) && !strcmp(member, "GetServerInformation")) {
        DBusMessage *r = dbus_message_new_method_return(msg);
        if (r) {
            const char *name = "bloodbar";
            const char *vendor = "bloodbar";
            const char *version = "0.1.0";
            const char *spec = "1.2";
            dbus_message_append_args(r,
                DBUS_TYPE_STRING, &name,
                DBUS_TYPE_STRING, &vendor,
                DBUS_TYPE_STRING, &version,
                DBUS_TYPE_STRING, &spec,
                DBUS_TYPE_INVALID);
            send_reply(conn, r);
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    if (iface && !strcmp(iface, "org.freedesktop.DBus.Introspectable") && !strcmp(member, "Introspect")) {
        DBusMessage *r = dbus_message_new_method_return(msg);
        if (r) {
            const char *xml =
                "<node>"
                "<interface name=\"org.freedesktop.Notifications\">"
                "<method name=\"Notify\">"
                "<arg name=\"app_name\" type=\"s\" direction=\"in\"/>"
                "<arg name=\"replaces_id\" type=\"u\" direction=\"in\"/>"
                "<arg name=\"app_icon\" type=\"s\" direction=\"in\"/>"
                "<arg name=\"summary\" type=\"s\" direction=\"in\"/>"
                "<arg name=\"body\" type=\"s\" direction=\"in\"/>"
                "<arg name=\"actions\" type=\"as\" direction=\"in\"/>"
                "<arg name=\"hints\" type=\"a{sv}\" direction=\"in\"/>"
                "<arg name=\"expire_timeout\" type=\"i\" direction=\"in\"/>"
                "<arg name=\"id\" type=\"u\" direction=\"out\"/>"
                "</method>"
                "<method name=\"CloseNotification\">"
                "<arg name=\"id\" type=\"u\" direction=\"in\"/>"
                "</method>"
                "<method name=\"GetCapabilities\">"
                "<arg name=\"capabilities\" type=\"as\" direction=\"out\"/>"
                "</method>"
                "<method name=\"GetServerInformation\">"
                "<arg name=\"name\" type=\"s\" direction=\"out\"/>"
                "<arg name=\"vendor\" type=\"s\" direction=\"out\"/>"
                "<arg name=\"version\" type=\"s\" direction=\"out\"/>"
                "<arg name=\"spec_version\" type=\"s\" direction=\"out\"/>"
                "</method>"
                "<signal name=\"NotificationClosed\">"
                "<arg name=\"id\" type=\"u\"/>"
                "<arg name=\"reason\" type=\"u\"/>"
                "</signal>"
                "<signal name=\"ActionInvoked\">"
                "<arg name=\"id\" type=\"u\"/>"
                "<arg name=\"action_key\" type=\"s\"/>"
                "</signal>"
                "</interface>"
                "</node>";
            dbus_message_append_args(r, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID);
            send_reply(conn, r);
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }

    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static const DBusObjectPathVTable notif_vtable = {
    .unregister_function = NULL,
    .message_function = notif_message,
};

static void bus_name_owner(DBusConnection *conn, const char *name, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!conn) return;
    DBusMessage *m = dbus_message_new_method_call("org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "GetNameOwner");
    if (!m) return;
    dbus_message_append_args(m, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *r = dbus_connection_send_with_reply_and_block(conn, m, 400, &err);
    dbus_message_unref(m);
    if (r) {
        const char *s = NULL;
        if (dbus_message_get_args(r, &err, DBUS_TYPE_STRING, &s, DBUS_TYPE_INVALID) && s)
            copy_utf8(out, cap, s);
        dbus_message_unref(r);
    }
    dbus_error_free(&err);
}

static void close_external_notification(uint32_t id) {
    if (!g_ctrl || id == 0) return;
    DBusMessage *m = dbus_message_new_method_call(NOTIF_IFACE, NOTIF_PATH, NOTIF_IFACE, "CloseNotification");
    if (!m) return;
    dbus_message_set_no_reply(m, TRUE);
    dbus_message_append_args(m, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID);
    dbus_connection_send(g_ctrl, m, NULL);
    dbus_connection_flush(g_ctrl);
    dbus_message_unref(m);
}

static void pending_add(const char *caller, uint32_t serial, uint64_t seq) {
    if (!caller) caller = "";
    int slot = -1;
    for (int i = 0; i < 64; i++) {
        if (g_pending[i].used && g_pending[i].serial == serial &&
            strcmp(g_pending[i].caller, caller) == 0) {
            slot = i;
            break;
        }
        if (!g_pending[i].used && slot < 0) slot = i;
    }
    if (slot < 0) slot = 0;
    g_pending[slot].used = 1;
    copy_utf8(g_pending[slot].caller, sizeof(g_pending[slot].caller), caller);
    g_pending[slot].serial = serial;
    g_pending[slot].seq = seq;
}

static struct notif_entry *entry_by_seq(uint64_t seq) {
    for (int i = 0; i < g_n; i++) {
        if (g_items[i].seq == seq) return &g_items[i];
    }
    return NULL;
}

static DBusHandlerResult monitor_filter(DBusConnection *conn, DBusMessage *msg, void *user) {
    (void)conn;
    (void)user;
    if (dbus_message_is_method_call(msg, NOTIF_IFACE, "Notify")) {
        DBusMessageIter it;
        if (!dbus_message_iter_init(msg, &it) ||
            dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING)
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        const char *app = "";
        dbus_message_iter_get_basic(&it, &app);
        dbus_message_iter_next(&it);
        if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32)
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        dbus_uint32_t replaces = 0;
        dbus_message_iter_get_basic(&it, &replaces);
        dbus_message_iter_next(&it);
        if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING)
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        const char *icon = "";
        dbus_message_iter_get_basic(&it, &icon);
        (void)icon;
        dbus_message_iter_next(&it);
        if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING)
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        const char *summary = "";
        dbus_message_iter_get_basic(&it, &summary);
        dbus_message_iter_next(&it);
        if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING)
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        const char *body = "";
        dbus_message_iter_get_basic(&it, &body);

        int idx = -1;
        if (replaces != 0 && g_ext_owner[0])
            idx = find_entry(2, g_ext_owner, replaces);
        uint64_t seq = 0;
        if (idx >= 0) {
            if (set_entry_text(&g_items[idx], summary, body)) {
                g_changed = 1;
                save_state();
            }
            seq = g_items[idx].seq;
        } else {
            struct notif_entry *e = prepend_entry(2, "", 0);
            if (!e) return DBUS_HANDLER_RESULT_HANDLED;
            set_entry_text(e, summary, body);
            (void)app;
            seq = e->seq;
            g_changed = 1;
            save_state();
        }
        const char *sender = dbus_message_get_sender(msg);
        uint32_t serial = dbus_message_get_serial(msg);
        pending_add(sender, serial, seq);
        return DBUS_HANDLER_RESULT_HANDLED;
    }
    if (dbus_message_get_type(msg) == DBUS_MESSAGE_TYPE_METHOD_RETURN) {
        const char *dest = dbus_message_get_destination(msg);
        uint32_t reply = dbus_message_get_reply_serial(msg);
        if (!dest || reply == 0) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        for (int i = 0; i < 64; i++) {
            if (!g_pending[i].used || g_pending[i].serial != reply ||
                strcmp(g_pending[i].caller, dest) != 0)
                continue;
            uint64_t seq = g_pending[i].seq;
            g_pending[i].used = 0;
            DBusMessageIter it;
            if (dbus_message_iter_init(msg, &it) &&
                dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_UINT32) {
                dbus_uint32_t id = 0;
                dbus_message_iter_get_basic(&it, &id);
                struct notif_entry *e = entry_by_seq(seq);
                if (e) {
                    e->ext_id = id;
                    const char *sender = dbus_message_get_sender(msg);
                    copy_utf8(e->owner, sizeof(e->owner), sender);
                    if (sender) copy_utf8(g_ext_owner, sizeof(g_ext_owner), sender);
                    save_state();
                }
            }
            return DBUS_HANDLER_RESULT_HANDLED;
        }
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

int bb_notif_init(void) {
    if (g_active || g_monitor) return 1;
    DBusError err;
    dbus_error_init(&err);
    DBusConnection *conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    if (!conn) {
        fprintf(stderr, "bloodbar: notifications unavailable (no session bus: %s)\n",
                err.message ? err.message : "unknown");
        dbus_error_free(&err);
        load_state();
        return 0;
    }
    dbus_connection_set_exit_on_disconnect(conn, FALSE);
    int res = dbus_bus_request_name(conn, NOTIF_IFACE, DBUS_NAME_FLAG_DO_NOT_QUEUE, &err);
    if (res == DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
        if (!dbus_connection_register_object_path(conn, NOTIF_PATH, &notif_vtable, NULL)) {
            fprintf(stderr, "bloodbar: notifications disabled (cannot register object path)\n");
            dbus_bus_release_name(conn, NOTIF_IFACE, NULL);
            dbus_connection_close(conn);
            dbus_connection_unref(conn);
            load_state();
            return 0;
        }
        dbus_connection_flush(conn);
        g_conn = conn;
        dbus_connection_get_unix_fd(conn, &g_fd);
        if (g_fd >= 0) {
            int flags = fcntl(g_fd, F_GETFL, 0);
            if (flags >= 0) fcntl(g_fd, F_SETFL, flags | O_NONBLOCK);
        }
        g_active = 1;
        load_state();
        for (int i = 0; i < g_n; i++) {
            if (g_items[i].source == 0 && g_items[i].ext_id >= g_next_id)
                g_next_id = g_items[i].ext_id + 1;
        }
        if (g_next_id == 0) g_next_id = 1;
        return 1;
    }
    dbus_error_free(&err);
    // Name is taken by any notification daemon: observe standard Notify calls
    // on the session bus, so this works with mako, dunst, swaync, etc.
    bus_name_owner(conn, NOTIF_IFACE, g_ext_owner, sizeof(g_ext_owner));
    dbus_connection_add_filter(conn, monitor_filter, NULL, NULL);
    DBusMessage *m = dbus_message_new_method_call("org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus.Monitoring", "BecomeMonitor");
    DBusMessage *reply = NULL;
    if (m) {
        DBusMessageIter it, arr;
        dbus_message_iter_init_append(m, &it);
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &arr);
        const char *rule1 = "type='method_call',interface='org.freedesktop.Notifications',member='Notify'";
        const char *rule2 = "type='method_return'";
        dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &rule1);
        dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &rule2);
        dbus_message_iter_close_container(&it, &arr);
        dbus_uint32_t flags = 0;
        dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &flags);
        DBusError merr;
        dbus_error_init(&merr);
        reply = dbus_connection_send_with_reply_and_block(conn, m, 500, &merr);
        dbus_error_free(&merr);
        dbus_message_unref(m);
    }
    if (reply) {
        dbus_message_unref(reply);
        g_conn = conn;
        g_monitor = 1;
        dbus_connection_get_unix_fd(conn, &g_fd);
        if (g_fd >= 0) {
            int flags = fcntl(g_fd, F_GETFL, 0);
            if (flags >= 0) fcntl(g_fd, F_SETFL, flags | O_NONBLOCK);
        }
        DBusError cerr;
        dbus_error_init(&cerr);
        g_ctrl = dbus_bus_get_private(DBUS_BUS_SESSION, &cerr);
        if (g_ctrl) dbus_connection_set_exit_on_disconnect(g_ctrl, FALSE);
        dbus_error_free(&cerr);
        load_state();
        return 1;
    }
    fprintf(stderr, "bloodbar: notifications disabled (cannot watch %s; another daemon owns it)\n", NOTIF_IFACE);
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
    load_state();
    return 0;
}

int bb_notif_fd(void) { return (g_active || g_monitor) ? g_fd : -1; }

void bb_notif_dispatch(void) {
    if (!g_conn || (!g_active && !g_monitor)) return;
    dbus_connection_read_write(g_conn, 0);
    while (dbus_connection_dispatch(g_conn) == DBUS_DISPATCH_DATA_REMAINS) {}
    dbus_connection_flush(g_conn);
}

int bb_notif_take_changed(void) {
    int c = g_changed;
    g_changed = 0;
    return c;
}

void bb_notif_refresh(void) {
    // Monitor mode receives notifications live; built-in mode stores them directly.
}

static struct notif_entry *entry_by_visible(int vis) {
    if (vis < 0) return NULL;
    int seen = 0;
    for (int i = 0; i < g_n; i++) {
        if (g_items[i].hidden) continue;
        if (seen == vis) return &g_items[i];
        seen++;
    }
    return NULL;
}

int bb_notif_count(void) {
    int n = 0;
    for (int i = 0; i < g_n; i++) if (!g_items[i].hidden) n++;
    return n;
}

long long bb_notif_id(int i) {
    struct notif_entry *e = entry_by_visible(i);
    return e ? (long long)e->seq : 0;
}

int bb_notif_summary(int i, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    struct notif_entry *e = entry_by_visible(i);
    if (!e) return 0;
    snprintf(out, cap, "%s", e->summary);
    return (int)strlen(out);
}

int bb_notif_body(int i, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    struct notif_entry *e = entry_by_visible(i);
    if (!e) return 0;
    snprintf(out, cap, "%s", e->body);
    return (int)strlen(out);
}

void bb_notif_dismiss(long long id) {
    if (id <= 0) return;
    for (int i = 0; i < g_n; i++) {
        if (g_items[i].hidden || g_items[i].seq != (uint64_t)id) continue;
        g_items[i].hidden = 1;
        if (g_items[i].source == 0) {
            emit_closed(g_items[i].ext_id, 2);
            if (g_conn) dbus_connection_flush(g_conn);
        } else if (g_items[i].source == 2 && g_items[i].ext_id != 0 &&
                   g_ext_owner[0] && strcmp(g_items[i].owner, g_ext_owner) == 0) {
            close_external_notification(g_items[i].ext_id);
        }
        save_state();
        return;
    }
}

void bb_notif_clear_all(void) {
    if (g_active) {
        for (int i = g_n - 1; i >= 0; i--) {
            if (!g_items[i].hidden && g_items[i].source == 0) emit_closed(g_items[i].ext_id, 2);
        }
        if (g_conn) dbus_connection_flush(g_conn);
    } else if (g_monitor) {
        for (int i = 0; i < g_n; i++) {
            if (!g_items[i].hidden && g_items[i].source == 2 && g_items[i].ext_id != 0 &&
                g_ext_owner[0] && strcmp(g_items[i].owner, g_ext_owner) == 0)
                close_external_notification(g_items[i].ext_id);
        }
        if (g_ctrl) dbus_connection_flush(g_ctrl);
    }
    g_n = 0;
    save_state();
}
