#pragma once
#include <poll.h>
#include <span>

#include <cairo.h>
#include <wayland-client.h>
#include <memory>
#include <string>
#include <vector>

#include "cursor-shape-v1.h"
#include "ext-data-control-v1.h"
#include "ext-image-capture-source-v1.h"
#include "ext-image-copy-capture-v1.h"
#include "viewporter.h"
#include "wlr-layer-shell-unstable-v1.h"

class Image {
public:
    Image(int width, int height);
    int width, height;
    std::vector<uint32_t> pixels;
    cairo_surface_t* surface();
    std::vector<unsigned char> encode();
};

struct Output {
    wl_output* handle{};
    uint32_t id{};
    std::string name;
    bool connected{true};
};

class Display {
public:
    Display();
    ~Display();
    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;

    wl_display* connection{};
    wl_compositor* compositor{};
    wl_subcompositor* subcompositor{};
    wl_shm* shm{};
    wl_data_device_manager* data_manager{};
    wl_seat* seat{};
    zwlr_layer_shell_v1* layer{};
    wp_viewporter* viewporter{};
    wp_cursor_shape_manager_v1* cursor{};
    ext_output_image_capture_source_manager_v1* sources{};
    ext_image_copy_capture_manager_v1* capture{};
    ext_data_control_manager_v1* clipboard{};
    std::vector<std::unique_ptr<Output>> outputs;

    Output& output(const std::string& name);
    bool dispatch_for(int timeout_ms, std::span<pollfd> events = {});
    void until(const bool& done, int timeout_ms = 4000);
};

class SharedBuffer {
public:
    SharedBuffer(wl_shm* shm, int width, int height, uint32_t format);
    ~SharedBuffer();
    SharedBuffer(const SharedBuffer&) = delete;
    SharedBuffer& operator=(const SharedBuffer&) = delete;
    wl_buffer* handle{};
    unsigned char* data{};
private:
    size_t size{};
};

Image capture_monitor(Display& display, Output& output);
bool send_bytes(int fd, const std::vector<unsigned char>& bytes);
void copy_png(const std::vector<unsigned char>& png, int parent_wayland_fd);
