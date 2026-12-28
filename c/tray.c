// Minimal StatusNotifierItem tray host for bloodbar.
// Owns org.kde.StatusNotifierWatcher when free, tracks SNI items over the
// session bus, loads icons (IconPixmap or PNG from the icon theme), and
// draws/activates items for the bar. Menus (DBusMenu) are not rendered yet.
#define _GNU_SOURCE
#include <dbus/dbus.h>
#include <cairo/cairo.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <pthread.h>
#include <spawn.h>

#define MAX_TRAY 16

struct tray_item {
    int valid;
    char service[192];
    char owner[192];
    char path[192];
    int refresh_needed;
    char icon_name[192];
    char icon_theme_path[PATH_MAX];
    char title[192];
    char id[192];
    char status[32];
    char menu_path[192];
    int item_is_menu;
    cairo_surface_t *icon;
    uint32_t *pix;
    int pix_w, pix_h;
};

static DBusConnection *g_conn;
static int g_fd = -1;
static int g_changed;
static struct tray_item g_items[MAX_TRAY];
static int g_nitems;
static int g_show_passive = 0;

static int tray_item_visible(int i) {
    if (i < 0 || i >= g_nitems) return 0;
    if (g_show_passive) return 1;
    return strcmp(g_items[i].status, "Passive") != 0;
}

static int tray_visible_count(void) {
    int n = 0;
    for (int i = 0; i < g_nitems; i++) if (tray_item_visible(i)) n++;
    return n;
}

static int tray_visible_to_item(int vis) {
    if (vis < 0) return -1;
    int n = 0;
    for (int i = 0; i < g_nitems; i++) {
        if (!tray_item_visible(i)) continue;
        if (n == vis) return i;
        n++;
    }
    return -1;
}

void bb_tray_set_show_passive(int enabled) {
    g_show_passive = enabled ? 1 : 0;
}

static const char *WATCHER_PATH = "/StatusNotifierWatcher";
static const char *WATCHER_IFACE = "org.kde.StatusNotifierWatcher";
static const char *SNI_IFACE = "org.kde.StatusNotifierItem";
static const char *PROPS_IFACE = "org.freedesktop.DBus.Properties";

static void mark_changed(void) { g_changed = 1; }

static void clear_icon(struct tray_item *it) {
    if (it->icon) { cairo_surface_destroy(it->icon); it->icon = NULL; }
    free(it->pix);
    it->pix = NULL;
    it->pix_w = it->pix_h = 0;
}

static int file_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static int find_icon_recursive(const char *dir, const char *filename, char *out, size_t cap, int depth) {
    if (depth > 4) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    int found = 0;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char path[PATH_MAX];
        int n = snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (n <= 0 || (size_t)n >= sizeof(path)) continue;
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        if (S_ISREG(st.st_mode) && !strcmp(e->d_name, filename)) {
            snprintf(out, cap, "%s", path);
            found = 1;
            break;
        }
        if (S_ISDIR(st.st_mode)) {
            if (find_icon_recursive(path, filename, out, cap, depth + 1)) {
                found = 1;
                break;
            }
        }
    }
    closedir(d);
    return found;
}

static int find_icon_ext(const char *name, const char *extra_dir, const char *ext, char *out, size_t cap) {
    if (!name || !*name) return 0;
    char file[256];
    snprintf(file, sizeof(file), "%s.%s", name, ext);
    if (extra_dir && *extra_dir) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", extra_dir, file);
        if (file_exists(p)) { snprintf(out, cap, "%s", p); return 1; }
        if (find_icon_recursive(extra_dir, file, out, cap, 0)) return 1;
    }
    const char *home = getenv("HOME");
    const char *xdg = getenv("XDG_DATA_HOME");
    char roots[8][PATH_MAX];
    int nr = 0;
    if (xdg && *xdg) snprintf(roots[nr++], sizeof(roots[0]), "%s/icons", xdg);
    if (home && *home) {
        snprintf(roots[nr++], sizeof(roots[0]), "%s/.local/share/icons", home);
        snprintf(roots[nr++], sizeof(roots[0]), "%s/.icons", home);
    }
    snprintf(roots[nr++], sizeof(roots[0]), "/usr/local/share/icons");
    snprintf(roots[nr++], sizeof(roots[0]), "/usr/share/icons");
    static const char *subdirs[] = {
        "hicolor/scalable/apps", "hicolor/scalable/status", "hicolor/scalable/panel",
        "hicolor/22x22/apps", "hicolor/22x22/status", "hicolor/22x22/panel",
        "hicolor/24x24/apps", "hicolor/24x24/status", "hicolor/24x24/panel",
        "hicolor/32x32/apps", "hicolor/32x32/status", "hicolor/32x32/panel",
        "hicolor/48x48/apps", "hicolor/48x48/status", "hicolor/48x48/panel",
        "hicolor/64x64/apps", "hicolor/64x64/status", "hicolor/64x64/panel",
        "Adwaita/22x22/status", "Adwaita/24x24/status", "Adwaita/16x16/status",
        "breeze/22x22/apps", "breeze/22x22/status",
        "breeze-dark/22x22/apps", "breeze-dark/22x22/status"
    };
    for (int i = 0; i < nr; i++) {
        for (size_t j = 0; j < sizeof(subdirs) / sizeof(subdirs[0]); j++) {
            char p[PATH_MAX];
            snprintf(p, sizeof(p), "%s/%s/%s", roots[i], subdirs[j], file);
            if (file_exists(p)) { snprintf(out, cap, "%s", p); return 1; }
        }
    }
    const char *pixdirs[] = { "/usr/local/share/pixmaps", "/usr/share/pixmaps" };
    for (size_t i = 0; i < sizeof(pixdirs) / sizeof(pixdirs[0]); i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", pixdirs[i], file);
        if (file_exists(p)) { snprintf(out, cap, "%s", p); return 1; }
    }
    for (int i = 0; i < nr; i++) {
        if (find_icon_recursive(roots[i], file, out, cap, 0)) return 1;
    }
    return 0;
}

#define ICON_CACHE_SIZE 64
struct icon_cache_entry {
    int used;
    char name[192];
    char extra[PATH_MAX];
    int found;
    char path[PATH_MAX];
};
static struct icon_cache_entry g_icon_cache[ICON_CACHE_SIZE];
static int g_icon_cache_n;
static pthread_mutex_t g_icon_cache_mu = PTHREAD_MUTEX_INITIALIZER;

static int find_icon_file(const char *name, const char *extra_dir, char *out, size_t cap) {
    if (!name || !*name) return 0;
    const char *extra = extra_dir ? extra_dir : "";
    pthread_mutex_lock(&g_icon_cache_mu);
    for (int i = 0; i < g_icon_cache_n; i++) {
        struct icon_cache_entry *e = &g_icon_cache[i];
        if (!strcmp(e->name, name) && !strcmp(e->extra, extra)) {
            int found = e->found;
            if (found && out && cap > 0) snprintf(out, cap, "%s", e->path);
            pthread_mutex_unlock(&g_icon_cache_mu);
            return found;
        }
    }
    pthread_mutex_unlock(&g_icon_cache_mu);
    int found = 0;
    char found_path[PATH_MAX];
    found_path[0] = '\0';
    for (const char *ext = "svg"; ; ext = ext[0] == 's' ? "png" : "") {
        if (!*ext) break;
        if (find_icon_ext(name, extra_dir, ext, found_path, sizeof(found_path))) { found = 1; break; }
    }
    if (found && out && cap > 0) snprintf(out, cap, "%s", found_path);
    pthread_mutex_lock(&g_icon_cache_mu);
    for (int i = 0; i < g_icon_cache_n; i++) {
        struct icon_cache_entry *e = &g_icon_cache[i];
        if (!strcmp(e->name, name) && !strcmp(e->extra, extra)) {
            found = e->found;
            if (found && out && cap > 0) snprintf(out, cap, "%s", e->path);
            pthread_mutex_unlock(&g_icon_cache_mu);
            return found;
        }
    }
    if (g_icon_cache_n < ICON_CACHE_SIZE) {
        struct icon_cache_entry *e = &g_icon_cache[g_icon_cache_n++];
        e->used = 1;
        snprintf(e->name, sizeof(e->name), "%s", name);
        snprintf(e->extra, sizeof(e->extra), "%s", extra);
        e->found = found;
        if (found) snprintf(e->path, sizeof(e->path), "%s", found_path);
    }
    pthread_mutex_unlock(&g_icon_cache_mu);
    return found;
}

static cairo_surface_t *load_svg_icon(const char *path, int size) {
    char tmpl[] = "/tmp/bloodbar-tray-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) return NULL;
    close(fd);
    char dim[16];
    snprintf(dim, sizeof(dim), "%d", size);
    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) { unlink(tmpl); return NULL; }
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDWR, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_RDWR, 0);
    char *argv[] = { "rsvg-convert", "-w", dim, "-h", dim, "-o", tmpl, path, NULL };
    pid_t pid = -1;
    int rc = posix_spawnp(&pid, "rsvg-convert", &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) { unlink(tmpl); return NULL; }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        unlink(tmpl);
        return NULL;
    }
    cairo_surface_t *surf = cairo_image_surface_create_from_png(tmpl);
    unlink(tmpl);
    if (surf && cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    return surf;
}

static int find_icon_variants(const char *name, const char *extra_dir, char *out, size_t cap) {
    if (!name || !*name) return 0;
    if (find_icon_file(name, extra_dir, out, cap)) return 1;
    char alt[192];
    snprintf(alt, sizeof(alt), "%s", name);
    size_t al = strlen(alt);
    if (al > 9 && !strcmp(alt + al - 9, "-symbolic")) {
        alt[al - 9] = 0;
        if (find_icon_file(alt, extra_dir, out, cap)) return 1;
    }
    char *dash = strrchr(alt, '-');
    if (dash && dash != alt) {
        *dash = 0;
        if (find_icon_file(alt, extra_dir, out, cap)) return 1;
    }
    return 0;
}

static cairo_surface_t *load_icon_path(const char *path, int size) {
    size_t plen = strlen(path);
    cairo_surface_t *s;
    if (plen >= 4 && !strcmp(path + plen - 4, ".svg")) s = load_svg_icon(path, size);
    else s = cairo_image_surface_create_from_png(path);
    if (s && cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(s);
        return NULL;
    }
    return s;
}

cairo_surface_t *bb_icon_load(const char *icon_name, const char *app_name, int size) {
    if (size <= 0) size = 64;
    char path[PATH_MAX];
    if (icon_name && *icon_name) {
        const char *n = icon_name;
        if (!strncmp(n, "file://", 7)) n += 7;
        if (n[0] == '/') {
            if (file_exists(n)) {
                cairo_surface_t *s = load_icon_path(n, size);
                if (s) return s;
            }
        } else if (find_icon_variants(n, NULL, path, sizeof(path))) {
            cairo_surface_t *s = load_icon_path(path, size);
            if (s) return s;
        }
    }
    if (app_name && *app_name) {
        if (find_icon_variants(app_name, NULL, path, sizeof(path))) {
            cairo_surface_t *s = load_icon_path(path, size);
            if (s) return s;
        }
        char norm[128];
        size_t o = 0;
        for (size_t i = 0; app_name[i] && o + 1 < sizeof(norm); i++) {
            unsigned char c = (unsigned char)app_name[i];
            if (c == ' ' || c == '\t') norm[o++] = '-';
            else norm[o++] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
        }
        norm[o] = 0;
        if (o > 0 && find_icon_variants(norm, NULL, path, sizeof(path))) {
            cairo_surface_t *s = load_icon_path(path, size);
            if (s) return s;
        }
        if (strstr(norm, "telegram")) {
            static const char *aliases[] = { "org.telegram.desktop", "telegram", "telegram-panel" };
            for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
                if (find_icon_variants(aliases[i], NULL, path, sizeof(path))) {
                    cairo_surface_t *s = load_icon_path(path, size);
                    if (s) return s;
                }
            }
        }
    }
    return NULL;
}

static void parse_pixmap_prop(DBusMessageIter *var, struct tray_item *it) {
    if (dbus_message_iter_get_arg_type(var) != DBUS_TYPE_ARRAY) return;
    DBusMessageIter arr;
    dbus_message_iter_recurse(var, &arr);
    int best_w = 0, best_h = 0;
    uint8_t *best = NULL;
    while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRUCT) {
        DBusMessageIter st, bytes;
        dbus_message_iter_recurse(&arr, &st);
        int32_t w = 0, h = 0;
        if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_INT32) {
            dbus_message_iter_get_basic(&st, &w);
            dbus_message_iter_next(&st);
        }
        if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_INT32) {
            dbus_message_iter_get_basic(&st, &h);
            dbus_message_iter_next(&st);
        }
        if (w > 0 && h > 0 && dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_ARRAY) {
            dbus_message_iter_recurse(&st, &bytes);
            int n = 0;
            const uint8_t *data = NULL;
            dbus_message_iter_get_fixed_array(&bytes, &data, &n);
            size_t need = (size_t)w * (size_t)h * 4;
            if (data && (size_t)n >= need && w * h > best_w * best_h) {
                uint8_t *copy = malloc(need);
                if (copy) {
                    memcpy(copy, data, need);
                    free(best);
                    best = copy;
                    best_w = w; best_h = h;
                }
            }
        }
        dbus_message_iter_next(&arr);
    }
    free(it->pix);
    it->pix = NULL;
    it->pix_w = it->pix_h = 0;
    if (best && best_w > 0 && best_h > 0) {
        size_t count = (size_t)best_w * (size_t)best_h;
        it->pix = malloc(count * sizeof(uint32_t));
        if (it->pix) {
            for (size_t i = 0; i < count; i++) {
                uint8_t a = best[4 * i + 0];
                uint8_t r = best[4 * i + 1];
                uint8_t g = best[4 * i + 2];
                uint8_t b = best[4 * i + 3];
                it->pix[i] = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
            }
            it->pix_w = best_w;
            it->pix_h = best_h;
        }
    }
    free(best);
}

static int parse_properties_reply(DBusMessage *reply, struct tray_item *it) {
    DBusMessageIter iter, arr, entry;
    if (!dbus_message_iter_init(reply, &iter)) return 0;
    if (dbus_message_iter_get_arg_type(&iter) != DBUS_TYPE_ARRAY) return 0;
    dbus_message_iter_recurse(&iter, &arr);
    int got_any = 0;
    while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
        got_any = 1;
        dbus_message_iter_recurse(&arr, &entry);
        const char *key = NULL;
        if (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
            dbus_message_iter_get_basic(&entry, &key);
        }
        dbus_message_iter_next(&entry);
        if (!key || dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_VARIANT) {
            dbus_message_iter_next(&arr);
            continue;
        }
        DBusMessageIter var;
        dbus_message_iter_recurse(&entry, &var);
        int vt = dbus_message_iter_get_arg_type(&var);
        if (!strcmp(key, "IconName") && vt == DBUS_TYPE_STRING) {
            const char *s = NULL;
            dbus_message_iter_get_basic(&var, &s);
            if (s) snprintf(it->icon_name, sizeof(it->icon_name), "%s", s);
        } else if (!strcmp(key, "IconThemePath") && vt == DBUS_TYPE_STRING) {
            const char *s = NULL;
            dbus_message_iter_get_basic(&var, &s);
            if (s) snprintf(it->icon_theme_path, sizeof(it->icon_theme_path), "%s", s);
        } else if (!strcmp(key, "Title") && vt == DBUS_TYPE_STRING) {
            const char *s = NULL;
            dbus_message_iter_get_basic(&var, &s);
            if (s) snprintf(it->title, sizeof(it->title), "%s", s);
        } else if (!strcmp(key, "Id") && vt == DBUS_TYPE_STRING) {
            const char *s = NULL;
            dbus_message_iter_get_basic(&var, &s);
            if (s) snprintf(it->id, sizeof(it->id), "%s", s);
        } else if (!strcmp(key, "Status") && vt == DBUS_TYPE_STRING) {
            const char *s = NULL;
            dbus_message_iter_get_basic(&var, &s);
            if (s) snprintf(it->status, sizeof(it->status), "%s", s);
        } else if (!strcmp(key, "Menu") && (vt == DBUS_TYPE_OBJECT_PATH || vt == DBUS_TYPE_STRING)) {
            const char *s = NULL;
            dbus_message_iter_get_basic(&var, &s);
            if (s) snprintf(it->menu_path, sizeof(it->menu_path), "%s", s);
        } else if (!strcmp(key, "ItemIsMenu") && vt == DBUS_TYPE_BOOLEAN) {
            dbus_bool_t b = FALSE;
            dbus_message_iter_get_basic(&var, &b);
            it->item_is_menu = b ? 1 : 0;
        } else if (!strcmp(key, "IconPixmap")) {
            parse_pixmap_prop(&var, it);
        }
        dbus_message_iter_next(&arr);
    }
    return got_any;
}

static int tray_fetch(struct tray_item *it) {
    if (!g_conn) return 0;
    DBusMessage *m = dbus_message_new_method_call(it->service, it->path,
        PROPS_IFACE, "GetAll");
    if (!m) return 0;
    const char *iface = SNI_IFACE;
    dbus_message_append_args(m, DBUS_TYPE_STRING, &iface, DBUS_TYPE_INVALID);
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(g_conn, m, 300, &err);
    dbus_message_unref(m);
    if (!reply) {
        dbus_error_free(&err);
        return 0;
    }
    // Reuse the decoded theme icon when the icon name did not change.
    cairo_surface_t *prev_icon = NULL;
    char prev_name[192] = "", prev_theme[PATH_MAX] = "";
    if (it->icon && it->icon_name[0]) {
        prev_icon = it->icon;
        it->icon = NULL;
        snprintf(prev_name, sizeof(prev_name), "%s", it->icon_name);
        snprintf(prev_theme, sizeof(prev_theme), "%s", it->icon_theme_path);
    }
    // Reset fields before parsing, keep identity and default path.
    clear_icon(it);
    it->icon_name[0] = 0;
    it->icon_theme_path[0] = 0;
    it->title[0] = 0;
    it->id[0] = 0;
    it->status[0] = 0;
    it->menu_path[0] = 0;
    it->item_is_menu = 0;
    int ok = parse_properties_reply(reply, it);
    dbus_message_unref(reply);
    if (!ok) {
        if (prev_icon) cairo_surface_destroy(prev_icon);
        return 0;
    }

    int have_icon = 0;
    if (it->icon_name[0] && prev_icon && !strcmp(prev_name, it->icon_name) &&
        !strcmp(prev_theme, it->icon_theme_path)) {
        it->icon = prev_icon;
        prev_icon = NULL;
        have_icon = 1;
    }
    if (prev_icon) cairo_surface_destroy(prev_icon);
    if (!have_icon && it->icon_name[0]) {
        char path[PATH_MAX];
        if (find_icon_variants(it->icon_name, it->icon_theme_path, path, sizeof(path))) {
            cairo_surface_t *s = load_icon_path(path, 64);
            if (s) { it->icon = s; have_icon = 1; }
        }
    }
    if (!have_icon && it->pix && it->pix_w > 0 && it->pix_h > 0) {
        it->icon = cairo_image_surface_create_for_data((unsigned char *)it->pix,
            CAIRO_FORMAT_ARGB32, it->pix_w, it->pix_h, it->pix_w * 4);
    }
    return 1;
}

int bb_tray_refresh_pending(void) {
    for (int i = 0; i < g_nitems; i++)
        if (g_items[i].refresh_needed) return 1;
    return 0;
}

void bb_tray_pump_pending(void) {
    if (!g_conn) return;
    int i = 0, removed = 0, fetched = 0;
    while (i < g_nitems) {
        if (!g_items[i].refresh_needed) { i++; continue; }
        g_items[i].refresh_needed = 0;
        if (!tray_fetch(&g_items[i])) {
            clear_icon(&g_items[i]);
            if (i + 1 < g_nitems) {
                memmove(&g_items[i], &g_items[i + 1],
                    sizeof(struct tray_item) * (size_t)(g_nitems - i - 1));
            }
            g_nitems--;
            removed = 1;
            continue;
        }
        fetched = 1;
        i++;
    }
    if (fetched || removed) mark_changed();
}

static void tray_add_item(const char *spec, const char *sender) {
    char service[192] = {0};
    char path[192] = "/StatusNotifierItem";
    if (!spec || !*spec) return;
    if (spec[0] == '/') {
        if (sender) snprintf(service, sizeof(service), "%s", sender);
        snprintf(path, sizeof(path), "%s", spec);
    } else {
        const char *slash = strchr(spec, '/');
        if (slash && slash != spec) {
            size_t sl = (size_t)(slash - spec);
            if (sl >= sizeof(service)) sl = sizeof(service) - 1;
            memcpy(service, spec, sl);
            service[sl] = 0;
            snprintf(path, sizeof(path), "%s", slash);
        } else {
            snprintf(service, sizeof(service), "%s", spec);
        }
    }
    if (!service[0]) return;
    for (int i = 0; i < g_nitems; i++) {
        if (!strcmp(g_items[i].service, service) && !strcmp(g_items[i].path, path)) {
            if (sender) snprintf(g_items[i].owner, sizeof(g_items[i].owner), "%s", sender);
            g_items[i].refresh_needed = 1;
            mark_changed();
            return;
        }
    }
    if (g_nitems >= MAX_TRAY) return;
    struct tray_item *it = &g_items[g_nitems++];
    memset(it, 0, sizeof(*it));
    it->valid = 1;
    snprintf(it->service, sizeof(it->service), "%s", service);
    if (sender) snprintf(it->owner, sizeof(it->owner), "%s", sender);
    snprintf(it->path, sizeof(it->path), "%s", path);
    it->refresh_needed = 1;
    mark_changed();
}

static void send_empty_reply(DBusConnection *conn, DBusMessage *msg) {
    DBusMessage *r = dbus_message_new_method_return(msg);
    if (r) {
        dbus_connection_send(conn, r, NULL);
        dbus_message_unref(r);
    }
}

static void emit_watcher_signal(DBusConnection *conn, const char *member, const char *arg) {
    DBusMessage *sig = dbus_message_new_signal(WATCHER_PATH, WATCHER_IFACE, member);
    if (!sig) return;
    if (arg) {
        dbus_message_append_args(sig, DBUS_TYPE_STRING, &arg, DBUS_TYPE_INVALID);
    }
    dbus_connection_send(conn, sig, NULL);
    dbus_message_unref(sig);
    dbus_connection_flush(conn);
}

static void append_items_array(DBusMessageIter *iter) {
    DBusMessageIter arr;
    dbus_message_iter_open_container(iter, DBUS_TYPE_ARRAY, "s", &arr);
    for (int i = 0; i < g_nitems; i++) {
        char spec[400];
        if (!strcmp(g_items[i].path, "/StatusNotifierItem"))
            snprintf(spec, sizeof(spec), "%s", g_items[i].service);
        else
            snprintf(spec, sizeof(spec), "%s%s", g_items[i].service, g_items[i].path);
        const char *s = spec;
        dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &s);
    }
    dbus_message_iter_close_container(iter, &arr);
}

static void append_prop_variant(DBusMessageIter *dict, const char *name) {
    DBusMessageIter entry, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &name);
    if (!strcmp(name, "RegisteredStatusNotifierItems")) {
        dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "as", &var);
        append_items_array(&var);
        dbus_message_iter_close_container(&entry, &var);
    } else if (!strcmp(name, "IsStatusNotifierHostRegistered")) {
        dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "b", &var);
        dbus_bool_t b = TRUE;
        dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &b);
        dbus_message_iter_close_container(&entry, &var);
    } else if (!strcmp(name, "ProtocolVersion")) {
        dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "i", &var);
        dbus_int32_t v = 0;
        dbus_message_iter_append_basic(&var, DBUS_TYPE_INT32, &v);
        dbus_message_iter_close_container(&entry, &var);
    }
    dbus_message_iter_close_container(dict, &entry);
}

static DBusHandlerResult watcher_handler(DBusConnection *conn, DBusMessage *msg, void *user) {
    (void)user;
    const char *iface = dbus_message_get_interface(msg);
    const char *member = dbus_message_get_member(msg);
    if (!iface || !member) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

    if (dbus_message_is_method_call(msg, WATCHER_IFACE, "RegisterStatusNotifierItem")) {
        const char *spec = NULL;
        if (dbus_message_get_args(msg, NULL, DBUS_TYPE_STRING, &spec, DBUS_TYPE_INVALID)) {
            tray_add_item(spec, dbus_message_get_sender(msg));
            send_empty_reply(conn, msg);
            emit_watcher_signal(conn, "StatusNotifierItemRegistered", spec);
            return DBUS_HANDLER_RESULT_HANDLED;
        }
    } else if (dbus_message_is_method_call(msg, WATCHER_IFACE, "RegisterStatusNotifierHost")) {
        send_empty_reply(conn, msg);
        emit_watcher_signal(conn, "StatusNotifierHostRegistered", NULL);
        return DBUS_HANDLER_RESULT_HANDLED;
    } else if (dbus_message_is_method_call(msg, PROPS_IFACE, "Get")) {
        const char *piface = NULL, *prop = NULL;
        if (!dbus_message_get_args(msg, NULL, DBUS_TYPE_STRING, &piface,
                                   DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID) || !prop) {
            return DBUS_HANDLER_RESULT_HANDLED;
        }
        DBusMessage *r = dbus_message_new_method_return(msg);
        DBusMessageIter it, var;
        dbus_message_iter_init_append(r, &it);
        if (!strcmp(prop, "RegisteredStatusNotifierItems")) {
            dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "as", &var);
            append_items_array(&var);
            dbus_message_iter_close_container(&it, &var);
        } else if (!strcmp(prop, "IsStatusNotifierHostRegistered")) {
            dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "b", &var);
            dbus_bool_t b = TRUE;
            dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &b);
            dbus_message_iter_close_container(&it, &var);
        } else if (!strcmp(prop, "ProtocolVersion")) {
            dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "i", &var);
            dbus_int32_t v = 0;
            dbus_message_iter_append_basic(&var, DBUS_TYPE_INT32, &v);
            dbus_message_iter_close_container(&it, &var);
        } else {
            dbus_message_unref(r);
            DBusMessage *err = dbus_message_new_error(msg, "org.freedesktop.DBus.Error.UnknownProperty", "unknown property");
            if (err) { dbus_connection_send(conn, err, NULL); dbus_message_unref(err); }
            return DBUS_HANDLER_RESULT_HANDLED;
        }
        dbus_connection_send(conn, r, NULL);
        dbus_message_unref(r);
        return DBUS_HANDLER_RESULT_HANDLED;
    } else if (dbus_message_is_method_call(msg, PROPS_IFACE, "GetAll")) {
        DBusMessage *r = dbus_message_new_method_return(msg);
        DBusMessageIter it, arr;
        dbus_message_iter_init_append(r, &it);
        dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &arr);
        append_prop_variant(&arr, "RegisteredStatusNotifierItems");
        append_prop_variant(&arr, "IsStatusNotifierHostRegistered");
        append_prop_variant(&arr, "ProtocolVersion");
        dbus_message_iter_close_container(&it, &arr);
        dbus_connection_send(conn, r, NULL);
        dbus_message_unref(r);
        return DBUS_HANDLER_RESULT_HANDLED;
    } else if (dbus_message_is_method_call(msg, "org.freedesktop.DBus.Introspectable", "Introspect")) {
        static const char xml[] =
            "<node><interface name=\"org.kde.StatusNotifierWatcher\">"
            "<method name=\"RegisterStatusNotifierItem\"><arg name=\"service\" type=\"s\" direction=\"in\"/></method>"
            "<method name=\"RegisterStatusNotifierHost\"><arg name=\"service\" type=\"s\" direction=\"in\"/></method>"
            "<property name=\"RegisteredStatusNotifierItems\" type=\"as\" access=\"read\"/>"
            "<property name=\"IsStatusNotifierHostRegistered\" type=\"b\" access=\"read\"/>"
            "<property name=\"ProtocolVersion\" type=\"i\" access=\"read\"/>"
            "<signal name=\"StatusNotifierItemRegistered\"><arg type=\"s\"/></signal>"
            "<signal name=\"StatusNotifierItemUnregistered\"><arg type=\"s\"/></signal>"
            "<signal name=\"StatusNotifierHostRegistered\"/>"
            "<signal name=\"StatusNotifierHostUnregistered\"/>"
            "</interface></node>";
        DBusMessage *r = dbus_message_new_method_return(msg);
        const char *s = xml;
        dbus_message_append_args(r, DBUS_TYPE_STRING, &s, DBUS_TYPE_INVALID);
        dbus_connection_send(conn, r, NULL);
        dbus_message_unref(r);
        return DBUS_HANDLER_RESULT_HANDLED;
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static const DBusObjectPathVTable watcher_vtable = {
    .unregister_function = NULL,
    .message_function = watcher_handler,
};

static DBusHandlerResult signal_filter(DBusConnection *conn, DBusMessage *msg, void *user) {
    (void)conn; (void)user;
    if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_SIGNAL)
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    if (dbus_message_is_signal(msg, "org.freedesktop.DBus", "NameOwnerChanged")) {
        DBusMessageIter it;
        const char *name = NULL;
        if (!dbus_message_iter_init(msg, &it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING)
            return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        dbus_message_iter_get_basic(&it, &name);
        if (!name) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
        for (int i = 0; i < g_nitems; i++) {
            if (!strcmp(g_items[i].service, name) || !strcmp(g_items[i].owner, name)) {
                g_items[i].refresh_needed = 1;
                mark_changed();
            }
        }
    } else if (dbus_message_is_signal(msg, SNI_IFACE, "NewIcon") ||
               dbus_message_is_signal(msg, SNI_IFACE, "NewIconThemePath") ||
               dbus_message_is_signal(msg, SNI_IFACE, "NewTitle") ||
               dbus_message_is_signal(msg, SNI_IFACE, "NewStatus") ||
               dbus_message_is_signal(msg, SNI_IFACE, "NewAttentionIcon")) {
        const char *sender = dbus_message_get_sender(msg);
        if (sender) {
            for (int i = 0; i < g_nitems; i++) {
                if (!strcmp(g_items[i].owner, sender) || !strcmp(g_items[i].service, sender)) {
                    g_items[i].refresh_needed = 1;
                    mark_changed();
                }
            }
        }
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static void tray_init_connection(void) {
    if (g_conn) return;
    DBusError err;
    dbus_error_init(&err);
    DBusConnection *conn = dbus_bus_get(DBUS_BUS_SESSION, &err);
    if (!conn) {
        fprintf(stderr, "bloodbar: tray disabled (no session bus: %s)\n",
                err.message ? err.message : "unknown");
        dbus_error_free(&err);
        return;
    }
    dbus_connection_set_exit_on_disconnect(conn, FALSE);
    int res = dbus_bus_request_name(conn, WATCHER_IFACE, DBUS_NAME_FLAG_DO_NOT_QUEUE, &err);
    if (res != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
        fprintf(stderr, "bloodbar: tray disabled (another StatusNotifierWatcher owns the name)\n");
        dbus_error_free(&err);
        dbus_connection_unref(conn);
        return;
    }
    if (!dbus_connection_register_object_path(conn, WATCHER_PATH, &watcher_vtable, NULL)) {
        fprintf(stderr, "bloodbar: tray disabled (cannot register watcher path)\n");
        dbus_connection_unref(conn);
        return;
    }
    dbus_connection_add_filter(conn, signal_filter, NULL, NULL);
    dbus_bus_add_match(conn, "type='signal',interface='org.freedesktop.DBus',member='NameOwnerChanged'", NULL);
    dbus_bus_add_match(conn, "type='signal',interface='org.kde.StatusNotifierItem'", NULL);
    char host_name[128];
    snprintf(host_name, sizeof(host_name), "org.kde.StatusNotifierHost-%d", (int)getpid());
    dbus_bus_request_name(conn, host_name, DBUS_NAME_FLAG_DO_NOT_QUEUE, NULL);
    dbus_connection_flush(conn);
    g_conn = conn;
    dbus_connection_get_unix_fd(conn, &g_fd);
    if (g_fd >= 0) {
        int flags = fcntl(g_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(g_fd, F_SETFL, flags | O_NONBLOCK);
    }
}

int bb_tray_init(void) {
    tray_init_connection();
    return g_conn ? 1 : 0;
}

int bb_tray_fd(void) { return g_conn ? g_fd : -1; }

void bb_tray_dispatch(void) {
    if (!g_conn) return;
    dbus_connection_read_write(g_conn, 0);
    while (dbus_connection_dispatch(g_conn) == DBUS_DISPATCH_DATA_REMAINS) {}
    dbus_connection_read_write(g_conn, 0);
    dbus_connection_flush(g_conn);
}

int bb_tray_take_changed(void) {
    int c = g_changed;
    g_changed = 0;
    return c;
}

int bb_tray_count(void) { return tray_visible_count(); }

int bb_tray_icon(int idx, int x, int y, int size, void *cr_ptr) {
    int real = tray_visible_to_item(idx);
    if (real < 0 || !cr_ptr) return 0;
    struct tray_item *it = &g_items[real];
    if (!it->icon) return 0;
    cairo_t *cr = (cairo_t *)cr_ptr;
    int iw = cairo_image_surface_get_width(it->icon);
    int ih = cairo_image_surface_get_height(it->icon);
    if (iw <= 0 || ih <= 0) return 0;
    cairo_save(cr);
    cairo_rectangle(cr, x, y, size, size);
    cairo_clip(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, (double)size / (double)iw, (double)size / (double)ih);
    cairo_pattern_t *pat = cairo_pattern_create_for_surface(it->icon);
    cairo_pattern_set_filter(pat, CAIRO_FILTER_BEST);
    cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
    cairo_set_source(cr, pat);
    cairo_paint(cr);
    cairo_pattern_destroy(pat);
    cairo_restore(cr);
    return 1;
}


#define MAX_MENU_NODES 256
struct menu_node {
    int32_t id;
    char label[192];
    int enabled;
    int visible;
    int separator;
    int submenu;
    int first_child;
    int next_sibling;
};
static struct menu_node g_menu_nodes[MAX_MENU_NODES];
static int g_menu_n;
static int g_menu_root = -1;
static int g_menu_view = -1;
static int g_menu_stack[16];
static int g_menu_depth;
static int g_menu_view_items[MAX_MENU_NODES];
static int g_menu_view_n;
static char g_menu_service[192];
static char g_menu_path[192];
static char g_menu_title[192];

static void menu_clean_label(const char *src, char *dst, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; src && src[i] && o + 1 < cap; i++) {
        if (src[i] == '_') {
            if (src[i + 1] == '_') { dst[o++] = '_'; i++; }
            continue;
        }
        dst[o++] = src[i];
    }
    dst[o] = '\0';
}

static void menu_parse_props(DBusMessageIter *props, struct menu_node *n) {
    if (dbus_message_iter_get_arg_type(props) != DBUS_TYPE_ARRAY) return;
    DBusMessageIter arr, ent;
    dbus_message_iter_recurse(props, &arr);
    while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_DICT_ENTRY) {
        dbus_message_iter_recurse(&arr, &ent);
        const char *key = NULL;
        if (dbus_message_iter_get_arg_type(&ent) == DBUS_TYPE_STRING)
            dbus_message_iter_get_basic(&ent, &key);
        dbus_message_iter_next(&ent);
        if (key && dbus_message_iter_get_arg_type(&ent) == DBUS_TYPE_VARIANT) {
            DBusMessageIter var;
            dbus_message_iter_recurse(&ent, &var);
            int vt = dbus_message_iter_get_arg_type(&var);
            if (!strcmp(key, "label") && vt == DBUS_TYPE_STRING) {
                const char *s = NULL;
                dbus_message_iter_get_basic(&var, &s);
                if (s) menu_clean_label(s, n->label, sizeof(n->label));
            } else if (!strcmp(key, "enabled") && vt == DBUS_TYPE_BOOLEAN) {
                dbus_bool_t b = TRUE;
                dbus_message_iter_get_basic(&var, &b);
                n->enabled = b ? 1 : 0;
            } else if (!strcmp(key, "visible") && vt == DBUS_TYPE_BOOLEAN) {
                dbus_bool_t b = TRUE;
                dbus_message_iter_get_basic(&var, &b);
                n->visible = b ? 1 : 0;
            } else if (!strcmp(key, "type") && vt == DBUS_TYPE_STRING) {
                const char *s = NULL;
                dbus_message_iter_get_basic(&var, &s);
                if (s && !strcmp(s, "separator")) n->separator = 1;
            } else if (!strcmp(key, "children-display") && vt == DBUS_TYPE_STRING) {
                const char *s = NULL;
                dbus_message_iter_get_basic(&var, &s);
                if (s && !strcmp(s, "submenu")) n->submenu = 1;
            }
        }
        dbus_message_iter_next(&arr);
    }
}

static int menu_parse_node(DBusMessageIter *st_in, int parent, int *prev_sib) {
    if (g_menu_n >= MAX_MENU_NODES) return -1;
    int idx = g_menu_n++;
    struct menu_node *n = &g_menu_nodes[idx];
    memset(n, 0, sizeof(*n));
    n->enabled = 1;
    n->visible = 1;
    n->first_child = -1;
    n->next_sibling = -1;
    DBusMessageIter st = *st_in;
    if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_INT32) {
        dbus_message_iter_get_basic(&st, &n->id);
        dbus_message_iter_next(&st);
    }
    if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_ARRAY) {
        menu_parse_props(&st, n);
        dbus_message_iter_next(&st);
    }
    if (parent >= 0) {
        if (prev_sib && *prev_sib >= 0) g_menu_nodes[*prev_sib].next_sibling = idx;
        else g_menu_nodes[parent].first_child = idx;
        if (prev_sib) *prev_sib = idx;
    }
    if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_ARRAY) {
        DBusMessageIter carr;
        dbus_message_iter_recurse(&st, &carr);
        int last = -1;
        while (dbus_message_iter_get_arg_type(&carr) == DBUS_TYPE_VARIANT) {
            DBusMessageIter var;
            dbus_message_iter_recurse(&carr, &var);
            if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRUCT) {
                DBusMessageIter cst;
                dbus_message_iter_recurse(&var, &cst);
                menu_parse_node(&cst, idx, &last);
            }
            dbus_message_iter_next(&carr);
        }
    }
    return idx;
}

static void menu_build_view(void) {
    g_menu_view_n = 0;
    if (g_menu_view < 0 || g_menu_view >= g_menu_n) return;
    for (int c = g_menu_nodes[g_menu_view].first_child; c >= 0; c = g_menu_nodes[c].next_sibling) {
        if (!g_menu_nodes[c].visible) continue;
        if (g_menu_view_n < MAX_MENU_NODES) g_menu_view_items[g_menu_view_n++] = c;
    }
}

static int tray_menu_fetch(const char *service, const char *path) {
    if (!g_conn) return 0;
    DBusMessage *about = dbus_message_new_method_call(service, path, "com.canonical.dbusmenu", "AboutToShow");
    if (about) {
        dbus_int32_t zero = 0;
        dbus_message_append_args(about, DBUS_TYPE_INT32, &zero, DBUS_TYPE_INVALID);
        DBusError e;
        dbus_error_init(&e);
        DBusMessage *r = dbus_connection_send_with_reply_and_block(g_conn, about, 300, &e);
        if (r) dbus_message_unref(r);
        dbus_error_free(&e);
        dbus_message_unref(about);
    }
    DBusMessage *m = dbus_message_new_method_call(service, path, "com.canonical.dbusmenu", "GetLayout");
    if (!m) return 0;
    DBusMessageIter it, arr;
    dbus_message_iter_init_append(m, &it);
    dbus_int32_t parent_id = 0, depth = -1;
    dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &parent_id);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &depth);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &arr);
    dbus_message_iter_close_container(&it, &arr);
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(g_conn, m, 500, &err);
    dbus_message_unref(m);
    if (!reply) { dbus_error_free(&err); return 0; }
    dbus_error_free(&err);
    g_menu_n = 0;
    g_menu_root = -1;
    DBusMessageIter rit, lst;
    if (dbus_message_iter_init(reply, &rit)) {
        if (dbus_message_iter_get_arg_type(&rit) == DBUS_TYPE_UINT32) dbus_message_iter_next(&rit);
        if (dbus_message_iter_get_arg_type(&rit) == DBUS_TYPE_STRUCT) {
            dbus_message_iter_recurse(&rit, &lst);
            g_menu_root = menu_parse_node(&lst, -1, NULL);
        }
    }
    dbus_message_unref(reply);
    if (g_menu_root < 0) return 0;
    snprintf(g_menu_service, sizeof(g_menu_service), "%s", service);
    snprintf(g_menu_path, sizeof(g_menu_path), "%s", path);
    g_menu_view = g_menu_root;
    g_menu_depth = 0;
    menu_build_view();
    return g_menu_view_n;
}

int bb_tray_menu_open(int idx) {
    int real = tray_visible_to_item(idx);
    if (!g_conn || real < 0) return 0;
    struct tray_item *it = &g_items[real];
    if (!it->menu_path[0]) return 0;
    int n = tray_menu_fetch(it->service, it->menu_path);
    if (n > 0) {
        const char *name = it->title[0] ? it->title : (it->id[0] ? it->id : "Menu");
        snprintf(g_menu_title, sizeof(g_menu_title), "%s", name);
    }
    return n;
}

int bb_tray_menu_title(char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    snprintf(out, cap, "%s", g_menu_title);
    return (int)strlen(out);
}

int bb_tray_menu_count(void) { return g_menu_view_n; }
int bb_tray_menu_depth(void) { return g_menu_depth; }

int bb_tray_menu_item_kind(int i) {
    if (i < 0 || i >= g_menu_view_n) return 0;
    struct menu_node *n = &g_menu_nodes[g_menu_view_items[i]];
    return (n->enabled ? 1 : 0) | (n->separator ? 2 : 0) | (n->submenu ? 4 : 0);
}

int bb_tray_menu_item_label(int i, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (i < 0 || i >= g_menu_view_n) return 0;
    struct menu_node *n = &g_menu_nodes[g_menu_view_items[i]];
    snprintf(out, cap, "%s", n->label);
    return (int)strlen(out);
}

int bb_tray_menu_activate(int i) {
    if (i < 0 || i >= g_menu_view_n) return 0;
    int node_idx = g_menu_view_items[i];
    struct menu_node *n = &g_menu_nodes[node_idx];
    if (n->separator || !n->enabled) return 1;
    if (n->submenu) {
        if (g_menu_depth < 16) g_menu_stack[g_menu_depth++] = g_menu_view;
        g_menu_view = node_idx;
        menu_build_view();
        return 1;
    }
    if (g_conn && g_menu_service[0] && g_menu_path[0]) {
        DBusMessage *m = dbus_message_new_method_call(g_menu_service, g_menu_path,
            "com.canonical.dbusmenu", "Event");
        if (m) {
            DBusMessageIter it, var;
            dbus_message_iter_init_append(m, &it);
            dbus_int32_t id = n->id;
            dbus_message_iter_append_basic(&it, DBUS_TYPE_INT32, &id);
            const char *ev = "clicked";
            dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &ev);
            dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "i", &var);
            dbus_int32_t zero = 0;
            dbus_message_iter_append_basic(&var, DBUS_TYPE_INT32, &zero);
            dbus_message_iter_close_container(&it, &var);
            dbus_uint32_t ts = 0;
            dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &ts);
            dbus_connection_send(g_conn, m, NULL);
            dbus_message_unref(m);
            dbus_connection_flush(g_conn);
        }
    }
    return 0;
}

int bb_tray_menu_back(void) {
    if (g_menu_depth <= 0) return 0;
    g_menu_view = g_menu_stack[--g_menu_depth];
    menu_build_view();
    return 1;
}

int bb_tray_click(int idx, int right) {
    int real = tray_visible_to_item(idx);
    if (!g_conn || real < 0) return 0;
    struct tray_item *it = &g_items[real];
    const char *member = right ? "ContextMenu" : "Activate";
    DBusMessage *m = dbus_message_new_method_call(it->service, it->path, SNI_IFACE, member);
    if (!m) return 0;
    dbus_int32_t x = 0, y = 0;
    dbus_message_append_args(m, DBUS_TYPE_INT32, &x, DBUS_TYPE_INT32, &y, DBUS_TYPE_INVALID);
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(g_conn, m, 250, &err);
    int ok = 0;
    if (reply) {
        if (dbus_message_get_type(reply) != DBUS_MESSAGE_TYPE_ERROR) ok = 1;
        dbus_message_unref(reply);
    }
    dbus_error_free(&err);
    dbus_message_unref(m);
    return ok;
}
