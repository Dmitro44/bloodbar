// Minimal org.freedesktop.Notifications server for bloodbar.
// Owns the standard session-bus name when no other notification daemon is
// running, keeps the latest notifications, and sends standard signals.
#define _GNU_SOURCE
#include <dbus/dbus.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NOTIF_IFACE "org.freedesktop.Notifications"
#define NOTIF_PATH "/org/freedesktop/Notifications"
#define MAX_NOTIFS 64

struct notif_entry {
    uint32_t id;
    char app[128];
    char summary[512];
    char body[1024];
};

static DBusConnection *g_conn;
static int g_fd = -1;
static int g_active;
static int g_changed;
static uint32_t g_next_id = 1;
static struct notif_entry g_items[MAX_NOTIFS];
static int g_n;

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

static void emit_closed(uint32_t id, uint32_t reason) {
    if (!g_conn) return;
    DBusMessage *sig = dbus_message_new_signal(NOTIF_PATH, NOTIF_IFACE, "NotificationClosed");
    if (!sig) return;
    dbus_message_append_args(sig, DBUS_TYPE_UINT32, &id, DBUS_TYPE_UINT32, &reason, DBUS_TYPE_INVALID);
    dbus_connection_send(g_conn, sig, NULL);
    dbus_message_unref(sig);
}

static uint32_t store_notification(const char *app, uint32_t replaces,
                                   const char *summary, const char *body) {
    if (replaces != 0) {
        for (int i = 0; i < g_n; i++) {
            if (g_items[i].id == replaces) {
                copy_utf8(g_items[i].app, sizeof(g_items[i].app), app);
                copy_utf8(g_items[i].summary, sizeof(g_items[i].summary), summary);
                copy_utf8(g_items[i].body, sizeof(g_items[i].body), body);
                g_changed = 1;
                return replaces;
            }
        }
    }
    if (g_n >= MAX_NOTIFS) g_n = MAX_NOTIFS - 1;
    for (int i = g_n; i > 0; i--) g_items[i] = g_items[i - 1];
    g_n++;
    uint32_t id = g_next_id++;
    if (g_next_id == 0) g_next_id = 1;
    struct notif_entry *e = &g_items[0];
    memset(e, 0, sizeof(*e));
    e->id = id;
    copy_utf8(e->app, sizeof(e->app), app);
    copy_utf8(e->summary, sizeof(e->summary), summary);
    copy_utf8(e->body, sizeof(e->body), body);
    g_changed = 1;
    return id;
}

static int remove_notification(uint32_t id, uint32_t reason, int signal) {
    for (int i = 0; i < g_n; i++) {
        if (g_items[i].id == id) {
            for (int j = i; j + 1 < g_n; j++) g_items[j] = g_items[j + 1];
            g_n--;
            g_changed = 1;
            if (signal) emit_closed(id, reason);
            return 1;
        }
    }
    return 0;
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
        remove_notification(id, 3, 1);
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

int bb_notif_init(void) {
    if (g_active) return 1;
    DBusError err;
    dbus_error_init(&err);
    DBusConnection *conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    if (!conn) {
        fprintf(stderr, "bloodbar: notifications disabled (no session bus: %s)\n",
                err.message ? err.message : "unknown");
        dbus_error_free(&err);
        return 0;
    }
    dbus_connection_set_exit_on_disconnect(conn, FALSE);
    int res = dbus_bus_request_name(conn, NOTIF_IFACE, DBUS_NAME_FLAG_DO_NOT_QUEUE, &err);
    if (res != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
        fprintf(stderr, "bloodbar: notifications disabled (%s is owned by another daemon)\n", NOTIF_IFACE);
        dbus_error_free(&err);
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
        return 0;
    }
    if (!dbus_connection_register_object_path(conn, NOTIF_PATH, &notif_vtable, NULL)) {
        fprintf(stderr, "bloodbar: notifications disabled (cannot register object path)\n");
        dbus_bus_release_name(conn, NOTIF_IFACE, NULL);
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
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
    return 1;
}

int bb_notif_fd(void) { return g_active ? g_fd : -1; }

void bb_notif_dispatch(void) {
    if (!g_conn) return;
    dbus_connection_read_write(g_conn, 0);
    while (dbus_connection_dispatch(g_conn) == DBUS_DISPATCH_DATA_REMAINS) {}
    dbus_connection_flush(g_conn);
}

int bb_notif_take_changed(void) {
    int c = g_changed;
    g_changed = 0;
    return c;
}

int bb_notif_builtin(void) { return g_active ? 1 : 0; }

int bb_notif_count(void) { return g_n; }

long long bb_notif_id(int i) {
    if (i < 0 || i >= g_n) return 0;
    return (long long)g_items[i].id;
}

int bb_notif_summary(int i, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (i < 0 || i >= g_n) return 0;
    snprintf(out, cap, "%s", g_items[i].summary);
    return (int)strlen(out);
}

int bb_notif_body(int i, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (i < 0 || i >= g_n) return 0;
    snprintf(out, cap, "%s", g_items[i].body);
    return (int)strlen(out);
}

void bb_notif_clear_all(void) {
    for (int i = g_n - 1; i >= 0; i--) emit_closed(g_items[i].id, 2);
    g_n = 0;
    if (g_conn) dbus_connection_flush(g_conn);
}
