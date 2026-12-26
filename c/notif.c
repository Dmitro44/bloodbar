// Notification center for bloodbar.
// Owns org.freedesktop.Notifications when the name is free (built-in daemon),
// or reads active + history from mako over D-Bus when mako owns the name.
// Seen notifications are stored persistently until the user clears them.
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
    uint8_t source; // 0 = bloodbar built-in daemon, 1 = mako fallback
    uint8_t hidden; // dismissed by the user via the per-notification cross
    char owner[64];
    char summary[512];
    char body[1024];
};

struct nlist {
    struct notif_entry *items;
    int n;
    int cap;
};

static DBusConnection *g_conn;
static int g_fd = -1;
static int g_active; // bloodbar owns org.freedesktop.Notifications
static int g_mako;   // using mako D-Bus API as fallback
static int g_changed;
static uint32_t g_next_id = 1;
static char g_cleared_owner[64];
static uint32_t g_cleared_id;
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

static void nlist_push(struct nlist *l, const struct notif_entry *e) {
    if (!l) return;
    if (l->n >= l->cap) {
        int nc = l->cap > 0 ? l->cap * 2 : 16;
        struct notif_entry *ni = realloc(l->items, sizeof(*ni) * (size_t)nc);
        if (!ni) return;
        l->items = ni;
        l->cap = nc;
    }
    l->items[l->n++] = *e;
}

static int cmp_ext_asc(const void *a, const void *b) {
    const struct notif_entry *x = a, *y = b;
    if (x->ext_id > y->ext_id) return 1;
    if (x->ext_id < y->ext_id) return -1;
    return 0;
}

static void parse_mako_into(DBusMessage *reply, struct nlist *list) {
    if (!reply) return;
    DBusMessageIter it;
    if (!dbus_message_iter_init(reply, &it) ||
        dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY)
        return;
    DBusMessageIter arr;
    dbus_message_iter_recurse(&it, &arr);
    while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_ARRAY) {
        DBusMessageIter dict;
        dbus_message_iter_recurse(&arr, &dict);
        struct notif_entry e;
        memset(&e, 0, sizeof(e));
        while (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
            DBusMessageIter ent, var;
            dbus_message_iter_recurse(&dict, &ent);
            const char *key = NULL;
            if (dbus_message_iter_get_arg_type(&ent) == DBUS_TYPE_STRING) {
                dbus_message_iter_get_basic(&ent, &key);
                if (key && dbus_message_iter_next(&ent) &&
                    dbus_message_iter_get_arg_type(&ent) == DBUS_TYPE_VARIANT) {
                    dbus_message_iter_recurse(&ent, &var);
                    int vt = dbus_message_iter_get_arg_type(&var);
                    if (!strcmp(key, "summary") && vt == DBUS_TYPE_STRING) {
                        const char *sv = NULL;
                        dbus_message_iter_get_basic(&var, &sv);
                        copy_utf8(e.summary, sizeof(e.summary), sv);
                    } else if (!strcmp(key, "body") && vt == DBUS_TYPE_STRING) {
                        const char *sv = NULL;
                        dbus_message_iter_get_basic(&var, &sv);
                        copy_utf8(e.body, sizeof(e.body), sv);
                    } else if (!strcmp(key, "id") && vt == DBUS_TYPE_UINT32) {
                        dbus_uint32_t id = 0;
                        dbus_message_iter_get_basic(&var, &id);
                        e.ext_id = id;
                    }
                }
            }
            dbus_message_iter_next(&dict);
        }
        if (e.ext_id != 0) nlist_push(list, &e);
        dbus_message_iter_next(&arr);
    }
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

static DBusMessage *mako_call(const char *member) {
    if (!g_conn) return NULL;
    DBusMessage *m = dbus_message_new_method_call(NOTIF_IFACE,
        "/fr/emersion/Mako", "fr.emersion.Mako", member);
    if (!m) return NULL;
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *r = dbus_connection_send_with_reply_and_block(g_conn, m, 500, &err);
    dbus_error_free(&err);
    dbus_message_unref(m);
    return r;
}

static void append_dict_bool(DBusMessageIter *arr, const char *key, dbus_bool_t val) {
    DBusMessageIter ent, var;
    dbus_message_iter_open_container(arr, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
    dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "b", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &val);
    dbus_message_iter_close_container(&ent, &var);
    dbus_message_iter_close_container(arr, &ent);
}

static void append_dict_u32(DBusMessageIter *arr, const char *key, dbus_uint32_t val) {
    DBusMessageIter ent, var;
    dbus_message_iter_open_container(arr, DBUS_TYPE_DICT_ENTRY, NULL, &ent);
    dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&ent, DBUS_TYPE_VARIANT, "u", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_UINT32, &val);
    dbus_message_iter_close_container(&ent, &var);
    dbus_message_iter_close_container(arr, &ent);
}

static void mako_dismiss(uint32_t id, dbus_bool_t all) {
    if (!g_conn) return;
    DBusMessage *m = dbus_message_new_method_call(NOTIF_IFACE,
        "/fr/emersion/Mako", "fr.emersion.Mako", "DismissNotifications");
    if (!m) return;
    DBusMessageIter it, arr;
    dbus_message_iter_init_append(m, &it);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &arr);
    append_dict_u32(&arr, "id", id);
    append_dict_bool(&arr, "group", FALSE);
    append_dict_bool(&arr, "history", FALSE);
    append_dict_bool(&arr, "all", all);
    dbus_message_iter_close_container(&it, &arr);
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *r = dbus_connection_send_with_reply_and_block(g_conn, m, 500, &err);
    if (r) dbus_message_unref(r);
    dbus_error_free(&err);
    dbus_message_unref(m);
}

static void mako_dismiss_all(void) { mako_dismiss(0, TRUE); }

int bb_notif_init(void) {
    if (g_active || g_mako) return 1;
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
    // Name is taken: if it is mako, read active + history through its D-Bus API.
    DBusMessage *probe = dbus_message_new_method_call(NOTIF_IFACE,
        "/fr/emersion/Mako", "fr.emersion.Mako", "ListHistory");
    DBusError perr;
    dbus_error_init(&perr);
    DBusMessage *pr = probe ? dbus_connection_send_with_reply_and_block(conn, probe, 400, &perr) : NULL;
    if (probe) dbus_message_unref(probe);
    dbus_error_free(&perr);
    if (pr) {
        dbus_message_unref(pr);
        g_conn = conn;
        g_mako = 1;
        load_state();
        return 1;
    }
    fprintf(stderr, "bloodbar: notifications disabled (%s is owned by an unsupported daemon)\n", NOTIF_IFACE);
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
    load_state();
    return 0;
}

int bb_notif_fd(void) { return g_active ? g_fd : -1; }

void bb_notif_dispatch(void) {
    if (!g_conn || !g_active) return;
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
    if (g_active || !g_mako || !g_conn) return;
    char owner[64];
    bus_name_owner(g_conn, NOTIF_IFACE, owner, sizeof(owner));
    const char *oname = owner;
    uint32_t skip_id = strcmp(oname, g_cleared_owner) == 0 ? g_cleared_id : 0;

    struct nlist list = {0};
    DBusMessage *ra = mako_call("ListNotifications");
    if (ra) { parse_mako_into(ra, &list); dbus_message_unref(ra); }
    DBusMessage *rh = mako_call("ListHistory");
    if (rh) { parse_mako_into(rh, &list); dbus_message_unref(rh); }
    if (list.n > 1) qsort(list.items, (size_t)list.n, sizeof(list.items[0]), cmp_ext_asc);

    int changed = 0;
    for (int i = 0; i < list.n; i++) {
        struct notif_entry *r = &list.items[i];
        if (r->ext_id == 0) continue;
        if (skip_id != 0 && r->ext_id <= skip_id) continue;
        if (i > 0 && list.items[i - 1].ext_id == r->ext_id) continue;
        int idx = find_entry(1, oname, r->ext_id);
        if (idx >= 0) {
            if (set_entry_text(&g_items[idx], r->summary, r->body)) changed = 1;
        } else {
            struct notif_entry *e = prepend_entry(1, oname, r->ext_id);
            if (e) set_entry_text(e, r->summary, r->body);
            changed = 1;
        }
    }
    free(list.items);
    if (changed) save_state();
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
        } else if (g_mako) {
            mako_dismiss(g_items[i].ext_id, FALSE);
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
    } else if (g_mako && g_conn) {
        char owner[64];
        bus_name_owner(g_conn, NOTIF_IFACE, owner, sizeof(owner));
        const char *oname = owner;
        uint32_t maxid = 0;
        int same_owner = strcmp(oname, g_cleared_owner) == 0;
        if (same_owner) maxid = g_cleared_id;
        for (int i = 0; i < g_n; i++) {
            if (g_items[i].source == 1 && strcmp(g_items[i].owner, oname) == 0 &&
                g_items[i].ext_id > maxid)
                maxid = g_items[i].ext_id;
        }
        copy_utf8(g_cleared_owner, sizeof(g_cleared_owner), oname);
        g_cleared_id = maxid;
        mako_dismiss_all();
    }
    g_n = 0;
    save_state();
}
