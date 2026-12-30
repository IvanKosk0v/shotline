#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>

#include "wlr-virtual-pointer-unstable-v1.h"

static void add_global(void *data, struct wl_registry *registry, uint32_t name,
                       const char *interface, uint32_t version) {
    (void)version;
    struct zwlr_virtual_pointer_manager_v1 **manager = data;
    if (!strcmp(interface, zwlr_virtual_pointer_manager_v1_interface.name))
        *manager = wl_registry_bind(registry, name, &zwlr_virtual_pointer_manager_v1_interface, 1);
}

static void remove_global(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

static int move(struct wl_display *display, struct zwlr_virtual_pointer_v1 *pointer,
                int x, int y, int width, int height) {
    zwlr_virtual_pointer_v1_motion_absolute(pointer, 0, x, y, width, height);
    zwlr_virtual_pointer_v1_frame(pointer);
    const int result = wl_display_roundtrip(display);
    // Give the nested compositor a frame to apply motion before the next button event.
    const struct timespec frame = {0, 50 * 1000 * 1000};
    nanosleep(&frame, NULL);
    return result;
}

int main(int argc, char **argv) {
    const int drop = argc == 8 && !strcmp(argv[1], "--drop");
    if (drop) {
        ++argv;
        --argc;
    }
    if (argc != 5 && argc != 7) {
        fputs("usage: drag [--drop] X Y [X2 Y2] WIDTH HEIGHT\n", stderr);
        return 2;
    }
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) return 1;

    struct zwlr_virtual_pointer_manager_v1 *manager = NULL;
    struct wl_registry *registry = wl_display_get_registry(display);
    const struct wl_registry_listener listener = {add_global, remove_global};
    wl_registry_add_listener(registry, &listener, &manager);
    int status = 1;
    if (wl_display_roundtrip(display) >= 0 && manager) {
        struct zwlr_virtual_pointer_v1 *pointer =
            zwlr_virtual_pointer_manager_v1_create_virtual_pointer(manager, NULL);
        const int width = atoi(argv[argc - 2]), height = atoi(argv[argc - 1]);
        status = move(display, pointer, atoi(argv[1]), atoi(argv[2]), width, height) < 0;
        if (status == 0 && argc == 7) {
            status = 1;
            zwlr_virtual_pointer_v1_button(pointer, 1, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
            zwlr_virtual_pointer_v1_frame(pointer);
            if (wl_display_roundtrip(display) >= 0 &&
                // Cross the threshold inside the pin before entering the receiver.
                (!drop || move(display, pointer, atoi(argv[1]) + 10, atoi(argv[2]), width, height) >= 0) &&
                move(display, pointer, atoi(argv[3]), atoi(argv[4]), width, height) >= 0) {
                zwlr_virtual_pointer_v1_button(pointer, 2, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
                zwlr_virtual_pointer_v1_frame(pointer);
                status = wl_display_roundtrip(display) < 0;
            }
        }
        zwlr_virtual_pointer_v1_destroy(pointer);
        zwlr_virtual_pointer_manager_v1_destroy(manager);
    } else {
        fputs("virtual pointer unavailable on test compositor\n", stderr);
    }
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return status;
}
