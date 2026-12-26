// The generated wlr-layer-shell protocol types table references xdg_popup_interface
// even though bloodbar never creates xdg popups. Satisfy the linker without xdg-shell.
#include <wayland-client.h>
const struct wl_interface xdg_popup_interface = {
    "xdg_popup", 1, 0, NULL, 0, NULL
};
