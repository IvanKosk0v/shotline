#include "wayland.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdexcept>
#include <string_view>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using Clock = std::chrono::steady_clock;

void sync_done(void* data, wl_callback* callback, uint32_t) {
    *static_cast<bool*>(data) = true;
    wl_callback_destroy(callback);
}

void sync(Display& display) {
    bool done = false;
    static const wl_callback_listener listener{sync_done};
    wl_callback_add_listener(wl_display_sync(display.connection), &listener, &done);
    display.until(done);
}

const wl_output_listener output_events{
    .geometry = [](void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t,
                   const char*, const char*, int32_t) {},
    .mode = [](void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {},
    .done = [](void*, wl_output*) {},
    .scale = [](void*, wl_output*, int32_t) {},
    .name = [](void* data, wl_output*, const char* name) { static_cast<Output*>(data)->name = name; },
    .description = [](void*, wl_output*, const char*) {}
};

void global(void* data, wl_registry* registry, uint32_t id, const char* interface, uint32_t version) {
    auto& d = *static_cast<Display*>(data);
    auto bind = [&](const wl_interface& type, uint32_t max) {
        return wl_registry_bind(registry, id, &type, std::min(version, max));
    };
    const std::string_view type(interface);
    if (type == wl_compositor_interface.name) d.compositor = static_cast<wl_compositor*>(bind(wl_compositor_interface, 4));
    if (type == wl_subcompositor_interface.name) d.subcompositor = static_cast<wl_subcompositor*>(bind(wl_subcompositor_interface, 1));
    if (type == wl_data_device_manager_interface.name && version >= 3)
        d.data_manager = static_cast<wl_data_device_manager*>(bind(wl_data_device_manager_interface, 3));
    if (type == wl_shm_interface.name) d.shm = static_cast<wl_shm*>(bind(wl_shm_interface, 1));
    if (type == wl_seat_interface.name && !d.seat) d.seat = static_cast<wl_seat*>(bind(wl_seat_interface, 4));
    if (type == zwlr_layer_shell_v1_interface.name) d.layer = static_cast<zwlr_layer_shell_v1*>(bind(zwlr_layer_shell_v1_interface, 1));
    if (type == wp_viewporter_interface.name) d.viewporter = static_cast<wp_viewporter*>(bind(wp_viewporter_interface, 1));
    if (type == wp_cursor_shape_manager_v1_interface.name) d.cursor = static_cast<wp_cursor_shape_manager_v1*>(bind(wp_cursor_shape_manager_v1_interface, 1));
    if (type == ext_output_image_capture_source_manager_v1_interface.name) d.sources = static_cast<ext_output_image_capture_source_manager_v1*>(bind(ext_output_image_capture_source_manager_v1_interface, 1));
    if (type == ext_image_copy_capture_manager_v1_interface.name) d.capture = static_cast<ext_image_copy_capture_manager_v1*>(bind(ext_image_copy_capture_manager_v1_interface, 1));
    if (type == ext_data_control_manager_v1_interface.name) d.clipboard = static_cast<ext_data_control_manager_v1*>(bind(ext_data_control_manager_v1_interface, 1));
    if (type == wl_output_interface.name) {
        auto output = std::make_unique<Output>();
        output->handle = static_cast<wl_output*>(bind(wl_output_interface, 4));
        output->id = id;
        wl_output_add_listener(output->handle, &output_events, output.get());
        d.outputs.push_back(std::move(output));
    }
}

void remove_global(void* data, wl_registry*, uint32_t id) {
    for (auto& output : static_cast<Display*>(data)->outputs)
        if (output->id == id) output->connected = false;
}

struct Capture {
    int width{}, height{};
    bool constraints{}, done{}, success{}, stopped{};
    bool xrgb{}, argb{}, xbgr{}, abgr{};
    uint32_t transform{};
};

const ext_image_copy_capture_session_v1_listener session_events{
    .buffer_size = [](void* d, auto*, uint32_t w, uint32_t h) {
        auto& c = *static_cast<Capture*>(d);
        if (w <= 32768 && h <= 32768) { c.width = w; c.height = h; }
    },
    .shm_format = [](void* d, auto*, uint32_t format) {
        auto& c = *static_cast<Capture*>(d);
        c.xrgb |= format == WL_SHM_FORMAT_XRGB8888;
        c.argb |= format == WL_SHM_FORMAT_ARGB8888;
        c.xbgr |= format == WL_SHM_FORMAT_XBGR8888;
        c.abgr |= format == WL_SHM_FORMAT_ABGR8888;
    },
    .dmabuf_device = [](void*, auto*, wl_array*) {},
    .dmabuf_format = [](void*, auto*, uint32_t, wl_array*) {},
    .done = [](void* d, auto*) { static_cast<Capture*>(d)->constraints = true; },
    .stopped = [](void* d, auto*) {
        auto& c = *static_cast<Capture*>(d);
        c.stopped = c.constraints = c.done = true;
    }
};

const ext_image_copy_capture_frame_v1_listener frame_events{
    .transform = [](void* d, auto*, uint32_t transform) { static_cast<Capture*>(d)->transform = transform; },
    .damage = [](void*, auto*, int32_t, int32_t, int32_t, int32_t) {},
    .presentation_time = [](void*, auto*, uint32_t, uint32_t, uint32_t) {},
    .ready = [](void* d, auto*) {
        auto& c = *static_cast<Capture*>(d);
        c.success = c.done = true;
    },
    .failed = [](void* d, auto*, uint32_t) { static_cast<Capture*>(d)->done = true; }
};

bool write_all(int fd, const unsigned char* data, size_t size) {
    while (size) {
        const auto written = write(fd, data, size);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        data += written;
        size -= written;
    }
    return true;
}

struct Clipboard {
    const std::vector<unsigned char>& png;
    bool finished{};
};

void serve_clipboard(const std::vector<unsigned char>& png, int ready) {
    signal(SIGPIPE, SIG_IGN);
    Display display;
    if (!display.clipboard || !display.seat) throw std::runtime_error("clipboard data control unavailable");
    Clipboard state{png};
    auto* device = ext_data_control_manager_v1_get_data_device(display.clipboard, display.seat);
    static const ext_data_control_offer_v1_listener offer_events{[](void*, auto*, const char*) {}};
    static const ext_data_control_device_v1_listener device_events{
        .data_offer = [](void*, auto*, ext_data_control_offer_v1* offer) {
            ext_data_control_offer_v1_add_listener(offer, &offer_events, nullptr);
        },
        .selection = [](void*, auto*, ext_data_control_offer_v1* offer) {
            if (offer) ext_data_control_offer_v1_destroy(offer);
        },
        .finished = [](void* d, auto*) { static_cast<Clipboard*>(d)->finished = true; },
        .primary_selection = [](void*, auto*, ext_data_control_offer_v1* offer) {
            if (offer) ext_data_control_offer_v1_destroy(offer);
        }
    };
    ext_data_control_device_v1_add_listener(device, &device_events, &state);
    auto* source = ext_data_control_manager_v1_create_data_source(display.clipboard);
    static const ext_data_control_source_v1_listener source_events{
        .send = [](void* d, auto*, const char* type, int32_t fd) {
            auto& bytes = static_cast<Clipboard*>(d)->png;
            if (std::string_view(type) == "image/png") send_bytes(fd, bytes);
            close(fd);
        },
        .cancelled = [](void* d, auto*) { static_cast<Clipboard*>(d)->finished = true; }
    };
    ext_data_control_source_v1_add_listener(source, &source_events, &state);
    ext_data_control_source_v1_offer(source, "image/png");
    ext_data_control_device_v1_set_selection(device, source);
    sync(display);
    if (state.finished) throw std::runtime_error("clipboard ownership was lost");
    const unsigned char success = 1;
    if (!write_all(ready, &success, 1)) return;
    close(ready);
    while (!state.finished && wl_display_dispatch(display.connection) >= 0) {}
}
} // namespace

bool send_bytes(int fd, const std::vector<unsigned char>& png) {
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return false;
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    size_t offset = 0;
    while (offset < png.size()) {
        const auto written = write(fd, png.data() + offset, png.size() - offset);
        if (written > 0) {
            offset += written;
            continue;
        }
        if (written < 0 && errno == EINTR) continue;
        if (written >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) return false;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining <= 0) return false;
        pollfd event{fd, POLLOUT, 0};
        const int status = poll(&event, 1, remaining);
        if (status < 0 && errno == EINTR) continue;
        if (status <= 0 || !(event.revents & POLLOUT)) return false;
    }
    return true;
}

std::vector<unsigned char> Image::encode() {
    std::vector<unsigned char> png;
    auto* surface = this->surface();
    const auto status = cairo_surface_write_to_png_stream(surface, [](void* data, const unsigned char* bytes,
                                                                     unsigned size) -> cairo_status_t {
        auto& output = *static_cast<std::vector<unsigned char>*>(data);
        try { output.insert(output.end(), bytes, bytes + size); }
        catch (...) { return CAIRO_STATUS_WRITE_ERROR; }
        return CAIRO_STATUS_SUCCESS;
    }, &png);
    cairo_surface_destroy(surface);
    if (status != CAIRO_STATUS_SUCCESS) throw std::runtime_error(cairo_status_to_string(status));
    return png;
}

Image::Image(int w, int h) : width(w), height(h), pixels(static_cast<size_t>(w) * h) {}

cairo_surface_t* Image::surface() {
    return cairo_image_surface_create_for_data(reinterpret_cast<unsigned char*>(pixels.data()),
                                               CAIRO_FORMAT_RGB24, width, height, width * 4);
}

Display::Display() {
    connection = wl_display_connect(nullptr);
    if (!connection) throw std::runtime_error("cannot connect to a Wayland compositor");
    try {
        static const wl_registry_listener events{global, remove_global};
        auto* registry = wl_display_get_registry(connection);
        wl_registry_add_listener(registry, &events, this);
        sync(*this);
        sync(*this);
    } catch (...) {
        wl_display_disconnect(connection);
        throw;
    }
}

Display::~Display() { wl_display_disconnect(connection); }

Output& Display::output(const std::string& name) {
    for (auto& output : outputs)
        if (output->connected && (name.empty() || output->name == name)) return *output;
    throw std::runtime_error(name.empty() ? "no monitors found" : "monitor not found: " + name);
}

bool Display::dispatch_for(int timeout_ms, std::span<pollfd> events) {
    const int pending = wl_display_dispatch_pending(connection);
    if (pending < 0) throw std::runtime_error("Wayland connection closed");
    const int flushed = wl_display_flush(connection);
    if (flushed < 0 && errno != EAGAIN) throw std::runtime_error("Wayland connection closed");
    if (pending > 0) return true;
    pollfd fd{wl_display_get_fd(connection), static_cast<short>(POLLIN | (flushed < 0 ? POLLOUT : 0)), 0};
    if (events.empty()) events = {&fd, 1};
    else events.front() = fd;
    const int ready = poll(events.data(), events.size(), timeout_ms);
    fd.revents = events.front().revents;
    if (ready < 0 && errno == EINTR) return true;
    if (ready == 0) return false;
    if (ready < 0 || fd.revents & (POLLERR | POLLHUP | POLLNVAL) ||
        ((fd.revents & POLLIN) && wl_display_dispatch(connection) < 0))
        throw std::runtime_error("Wayland connection closed");
    return true;
}

void Display::until(const bool& done, int timeout_ms) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!done) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining <= 0 || !dispatch_for(remaining))
            throw std::runtime_error("Wayland request timed out");
    }
}

SharedBuffer::SharedBuffer(wl_shm* shm, int width, int height, uint32_t format) {
    if (!shm || width <= 0 || height <= 0 || width > 32768 || height > 32768 ||
        static_cast<uint64_t>(width) * height * 4 > 512 * 1024 * 1024)
        throw std::runtime_error("unsupported Wayland buffer size");
    size = static_cast<size_t>(width) * height * 4;
    int fd = memfd_create("shotline", MFD_CLOEXEC);
    if (fd < 0) throw std::runtime_error("cannot create shared memory");
    if (ftruncate(fd, size) != 0) {
        close(fd);
        throw std::runtime_error("cannot allocate shared memory");
    }
    auto* mapping = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        close(fd);
        throw std::runtime_error("cannot map shared memory");
    }
    data = static_cast<unsigned char*>(mapping);
    auto* pool = wl_shm_create_pool(shm, fd, size);
    close(fd);
    handle = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, format);
    wl_shm_pool_destroy(pool);
}

SharedBuffer::~SharedBuffer() {
    wl_buffer_destroy(handle);
    munmap(data, size);
}

Image capture_monitor(Display& display, Output& output) {
    if (!display.sources || !display.capture)
        throw std::runtime_error("compositor does not expose ext-image-copy-capture and its output source");
    Capture state;
    auto* source = ext_output_image_capture_source_manager_v1_create_source(display.sources, output.handle);
    auto* handle = ext_image_copy_capture_manager_v1_create_session(display.capture, source, 0);
    ext_image_capture_source_v1_destroy(source);
    std::unique_ptr<ext_image_copy_capture_session_v1, decltype(&ext_image_copy_capture_session_v1_destroy)>
        session(handle, ext_image_copy_capture_session_v1_destroy);
    ext_image_copy_capture_session_v1_add_listener(handle, &session_events, &state);
    display.until(state.constraints);
    if (state.stopped) throw std::runtime_error("compositor stopped the capture session");
    if (!state.xrgb && !state.argb && !state.xbgr && !state.abgr)
        throw std::runtime_error("capture requires an RGB shared memory format");
    const auto format = state.xrgb ? WL_SHM_FORMAT_XRGB8888 : state.argb ? WL_SHM_FORMAT_ARGB8888 :
                        state.xbgr ? WL_SHM_FORMAT_XBGR8888 : WL_SHM_FORMAT_ABGR8888;
    const int width = state.width, height = state.height;
    SharedBuffer buffer(display.shm, width, height, format);
    auto* frame_handle = ext_image_copy_capture_session_v1_create_frame(handle);
    std::unique_ptr<ext_image_copy_capture_frame_v1, decltype(&ext_image_copy_capture_frame_v1_destroy)>
        frame(frame_handle, ext_image_copy_capture_frame_v1_destroy);
    ext_image_copy_capture_frame_v1_add_listener(frame_handle, &frame_events, &state);
    ext_image_copy_capture_frame_v1_attach_buffer(frame_handle, buffer.handle);
    ext_image_copy_capture_frame_v1_damage_buffer(frame_handle, 0, 0, width, height);
    ext_image_copy_capture_frame_v1_capture(frame_handle);
    display.until(state.done);
    if (!state.success) throw std::runtime_error("compositor rejected the capture");

    const bool rotated = state.transform & 1;
    const bool flipped = state.transform & 4;
    Image image(rotated ? height : width, rotated ? width : height);
    const auto* pixels = reinterpret_cast<const uint32_t*>(buffer.data);
    const bool swap = format == WL_SHM_FORMAT_XBGR8888 || format == WL_SHM_FORMAT_ABGR8888;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            int dx = flipped ? width - 1 - x : x, dy = y;
            switch (state.transform & 3) {
                case 1: { const int old = dx; dx = dy; dy = width - 1 - old; break; }
                case 2: dx = width - 1 - dx; dy = height - 1 - dy; break;
                case 3: { const int old = dx; dx = height - 1 - dy; dy = old; break; }
            }
            uint32_t value = pixels[static_cast<size_t>(y) * width + x];
            if (swap) value = (value & 0x0000ff00) | ((value & 255) << 16) | ((value >> 16) & 255);
            image.pixels[static_cast<size_t>(dy) * image.width + dx] = value & 0x00ffffff;
        }
    }
    return image;
}

void copy_png(const std::vector<unsigned char>& png, int parent_wayland_fd) {
    int ready[2];
    if (pipe2(ready, O_CLOEXEC) != 0) throw std::runtime_error("cannot create clipboard status pipe");
    const pid_t child = fork();
    if (child < 0) {
        close(ready[0]);
        close(ready[1]);
        throw std::runtime_error("cannot start clipboard process");
    }
    if (child == 0) {
        close(ready[0]);
        close(parent_wayland_fd);
        setsid();
        for (const int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO})
            if (fd != ready[1]) close(fd);
        try { serve_clipboard(png, ready[1]); } catch (...) {}
        _exit(0);
    }
    close(ready[1]);
    pollfd fd{ready[0], POLLIN, 0};
    int status;
    do { status = poll(&fd, 1, 6000); } while (status < 0 && errno == EINTR);
    unsigned char result{};
    const bool success = status > 0 && read(ready[0], &result, 1) == 1 && result == 1;
    close(ready[0]);
    if (!success) {
        kill(child, SIGTERM);
        waitpid(child, nullptr, 0);
        throw std::runtime_error("could not acquire clipboard ownership through Wayland data control");
    }
}
