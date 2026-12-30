// A small Wayland drop target on the right edge of the private test output.
#include "wayland.hpp"
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <unistd.h>

struct Receiver {
    std::string mode;
    wl_data_offer* offer{};
    bool ready{}, png{}, uri{}, dropped{}, left{};
};

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    Receiver r{argv[1]};
    Display display;
    auto* surface = wl_compositor_create_surface(display.compositor);
    auto* layer = zwlr_layer_shell_v1_get_layer_surface(display.layer, surface, nullptr,
        ZWLR_LAYER_SHELL_V1_LAYER_TOP, "shotline-receiver");
    static const zwlr_layer_surface_v1_listener config{
        [](void* data, auto* layer, uint32_t serial, uint32_t, uint32_t) {
            zwlr_layer_surface_v1_ack_configure(layer, serial);
            static_cast<Receiver*>(data)->ready = true;
        }, [](void*, auto*) {}
    };
    zwlr_layer_surface_v1_add_listener(layer, &config, &r);
    zwlr_layer_surface_v1_set_anchor(layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(layer, 240, 600);
    wl_surface_commit(surface);
    display.until(r.ready);
    auto* device = wl_data_device_manager_get_data_device(display.data_manager, display.seat);
    static const wl_data_device_listener events{
        .data_offer = [](void* data, auto*, wl_data_offer* offer) {
            static const wl_data_offer_listener types{
                [](void* data, auto*, const char* mime) {
                    auto& r = *static_cast<Receiver*>(data);
                    r.png |= !strcmp(mime, "image/png");
                    r.uri |= !strcmp(mime, "text/uri-list");
                }, [](void*, auto*, uint32_t) {}, [](void*, auto*, uint32_t) {}
            };
            wl_data_offer_add_listener(offer, &types, data);
        },
        .enter = [](void* data, auto*, uint32_t serial, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer* offer) {
            auto& r = *static_cast<Receiver*>(data);
            r.offer = offer;
            const uint32_t action = r.mode == "reject" ? 0 : WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
            wl_data_offer_set_actions(offer, action, action);
            wl_data_offer_accept(offer, serial, !action ? nullptr :
                                 (r.mode == "fail" || r.mode == "stall") ? "image/png" : r.mode.c_str());
        },
        .leave = [](void* data, auto*) { static_cast<Receiver*>(data)->left = true; },
        .motion = [](void*, auto*, uint32_t, wl_fixed_t, wl_fixed_t) {},
        .drop = [](void* data, auto*) { static_cast<Receiver*>(data)->dropped = true; },
        .selection = [](void*, auto*, wl_data_offer* offer) { if (offer) wl_data_offer_destroy(offer); }
    };
    wl_data_device_add_listener(device, &events, &r);
    SharedBuffer buffer(display.shm, 240, 600, WL_SHM_FORMAT_XRGB8888);
    wl_surface_attach(surface, buffer.handle, 0, 0);
    wl_surface_damage(surface, 0, 0, 240, 600);
    wl_surface_commit(surface);
    while (!r.dropped && !r.left)
        if (wl_display_dispatch(display.connection) < 0) return 1;
    if (!r.png || !r.uri || !r.offer) return 3;
    if (r.mode == "reject") return 0;
    if (!r.dropped) return 4;
    int fds[2];
    if (pipe(fds)) return 5;
    if (r.mode == "fail") close(fds[0]);
    if (r.mode == "stall") {
        // Fill the pipe up front so even a tiny PNG would block a synchronous sender.
        const int flags = fcntl(fds[1], F_GETFL);
        if (flags < 0 || fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) < 0) return 5;
        const char padding[4096]{};
        while (write(fds[1], padding, sizeof padding) > 0) {}
    }
    wl_data_offer_receive(r.offer, (r.mode == "fail" || r.mode == "stall") ? "image/png" : r.mode.c_str(), fds[1]);
    close(fds[1]);
    wl_display_flush(display.connection);
    if (r.mode == "stall") {
        if (wl_display_roundtrip(display.connection) < 0) return 1;
        std::cout << "waiting\n" << std::flush;
        // Keep the offer and read end open without consuming or confirming it.
        while (wl_display_dispatch(display.connection) >= 0) {}
        return 1;
    }
    if (r.mode != "fail") {
        char bytes[8192];
        for (ssize_t n; (n = read(fds[0], bytes, sizeof bytes)) > 0;)
            std::cout.write(bytes, n);
        close(fds[0]);
    }
    wl_data_offer_finish(r.offer);
    wl_data_offer_destroy(r.offer);
    return wl_display_roundtrip(display.connection) < 0;
}
