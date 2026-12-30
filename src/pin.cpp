#include "pin.hpp"
#include "toolbar-style.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdexcept>
#include <iostream>
#include <sys/wait.h>
#include <unistd.h>

namespace {
constexpr int frame_edge = 3;
constexpr int button_width = 24;
constexpr int button_step = 28;
constexpr int controls_height = 36;
constexpr int minimum_controls_width = 150;
constexpr auto drop_idle_timeout = std::chrono::seconds(2);

enum class Control { move, share, edit, resize, close };
constexpr std::array controls{Control::move, Control::share, Control::edit, Control::resize, Control::close};

struct Toolbar {
    double width, scale;

    Toolbar(int image_width, int image_height)
        : width(image_width), scale(std::min({1.0, image_width / double(minimum_controls_width),
                                            image_height / double(controls_height)})) {}

    double left(Control control) const {
        const int index = static_cast<int>(control);
        return index < 2 ? 6 + index * button_step
                         : width / scale - 6 - button_width - (4 - index) * button_step;
    }

};

void draw_control(cairo_t* cr, Control control, double left, bool expanded, Color accent) {
    const bool share = control == Control::share;
    toolbar_style::color(cr, toolbar_style::background, .88);
    constexpr double radius = 6, top = 6, bottom = top + button_width;
    const double right = left + button_width;
    constexpr double pi = std::numbers::pi;
    cairo_new_sub_path(cr);
    cairo_arc(cr, right - radius, top + radius, radius, -pi / 2, 0);
    cairo_arc(cr, right - radius, bottom - radius, radius, 0, pi / 2);
    cairo_arc(cr, left + radius, bottom - radius, radius, pi / 2, pi);
    cairo_arc(cr, left + radius, top + radius, radius, pi, 3 * pi / 2);
    cairo_close_path(cr);
    cairo_fill(cr);
    toolbar_style::color(cr, share ? accent : toolbar_style::ink);
    cairo_save(cr);
    cairo_translate(cr, left + (button_width - 18) / 2.0, 9);
    cairo_set_line_width(cr, 1.65);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    auto path = [&](std::initializer_list<std::array<double, 2>> points) {
        auto point = points.begin();
        cairo_move_to(cr, (*point)[0], (*point)[1]);
        for (++point; point != points.end(); ++point) cairo_line_to(cr, (*point)[0], (*point)[1]);
    };
    switch (control) {
        case Control::move:
            path({{2, 9}, {16, 9}});
            path({{9, 2}, {9, 16}});
            path({{5, 6}, {2, 9}, {5, 12}});
            path({{13, 6}, {16, 9}, {13, 12}});
            path({{6, 5}, {9, 2}, {12, 5}});
            path({{6, 13}, {9, 16}, {12, 13}});
            break;
        case Control::share:
            path({{3, 12}, {3, 16}, {15, 16}, {15, 12}});
            path({{9, 11}, {9, 2}});
            path({{5, 6}, {9, 2}, {13, 6}});
            break;
        case Control::edit:
            path({{3, 15}, {4, 11}, {12, 3}, {15, 6}, {7, 14}, {3, 15}});
            path({{10, 5}, {13, 8}});
            break;
        case Control::resize:
            if (expanded) {
                cairo_rectangle(cr, 3, 7, 8, 8);
                path({{7, 3}, {15, 3}, {15, 11}});
            } else {
                cairo_rectangle(cr, 3, 3, 12, 12);
            }
            break;
        case Control::close:
            path({{5, 5}, {13, 13}});
            path({{13, 5}, {5, 13}});
            break;
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

std::unique_ptr<SharedBuffer> make_chrome(wl_shm* shm, int width, int height, double scale,
                                         const Toolbar* toolbar, bool expanded, Color accent) {
    const int native_width = std::max(1L, std::lround(width * scale));
    const int native_height = std::max(1L, std::lround(height * scale));
    auto buffer = std::make_unique<SharedBuffer>(shm, native_width, native_height, WL_SHM_FORMAT_ARGB8888);
    auto* target = cairo_image_surface_create_for_data(buffer->data, CAIRO_FORMAT_ARGB32,
                                                      native_width, native_height, native_width * 4);
    auto* cr = cairo_create(target);
    cairo_scale(cr, double(native_width) / width, double(native_height) / height);
    if (toolbar) {
        cairo_scale(cr, toolbar->scale, toolbar->scale);
        for (auto control : controls) draw_control(cr, control, toolbar->left(control), expanded, accent);
    } else {
        const double right = width - .5, bottom = height - .5;
        const double radius = std::min({7.0, (width - 1) / 2.0, (height - 1) / 2.0});
        cairo_move_to(cr, .5 + radius, .5);
        cairo_line_to(cr, right - radius, .5);
        cairo_curve_to(cr, right, .5, right, .5, right, .5 + radius);
        cairo_line_to(cr, right, bottom - radius);
        cairo_curve_to(cr, right, bottom, right, bottom, right - radius, bottom);
        cairo_line_to(cr, .5 + radius, bottom);
        cairo_curve_to(cr, .5, bottom, .5, bottom, .5, bottom - radius);
        cairo_line_to(cr, .5, .5 + radius);
        cairo_curve_to(cr, .5, .5, .5, .5, .5 + radius, .5);
        cairo_close_path(cr);
        toolbar_style::color(cr, toolbar_style::background);
        cairo_fill_preserve(cr);
        toolbar_style::color(cr, toolbar_style::border);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
    }
    const auto status = cairo_status(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(target);
    if (status != CAIRO_STATUS_SUCCESS)
        throw std::runtime_error(cairo_status_to_string(status));

    return buffer;
}
}

Pin::~Pin() {
    end_drag(false);
    if (device) wl_data_device_release(device);
    if (cursor) wp_cursor_shape_device_v1_destroy(cursor);
    if (pointer) wl_pointer_release(pointer);
    if (frame) wl_callback_destroy(frame);
    if (input) wl_region_destroy(input);
    if (controls_viewport) wp_viewport_destroy(controls_viewport);
    if (controls_subsurface) wl_subsurface_destroy(controls_subsurface);
    if (controls_surface) wl_surface_destroy(controls_surface);
    if (bar_viewport) wp_viewport_destroy(bar_viewport);
    if (bar_subsurface) wl_subsurface_destroy(bar_subsurface);
    if (bar) wl_surface_destroy(bar);
    if (panel_viewport) wp_viewport_destroy(panel_viewport);
    if (viewport) wp_viewport_destroy(viewport);
    if (subsurface) wl_subsurface_destroy(subsurface);
    if (panel) wl_surface_destroy(panel);
    if (layer) zwlr_layer_surface_v1_destroy(layer);
    if (surface) wl_surface_destroy(surface);
    wl_display_flush(display.connection);
}

void Pin::open(Image image, double scale, int left, int top, const Pin* previous, Color accent) {
    if (!display.subcompositor || !output.connected)
        throw std::runtime_error("cannot pin on this output");

    // A stationary transparent surface supplies pointer coordinates while the panel moves.
    // Its input region follows the panel so the rest of the desktop remains interactive.
    surface = wl_compositor_create_surface(display.compositor);
    layer = zwlr_layer_shell_v1_get_layer_surface(display.layer, surface, output.handle,
                                                  ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "shotline-pin");
    static const zwlr_layer_surface_v1_listener layer_events{
        .configure = [](void* data, auto* layer, uint32_t serial, uint32_t w, uint32_t h) {
            auto& self = *static_cast<Pin*>(data);
            zwlr_layer_surface_v1_ack_configure(layer, serial);
            if (!w || !h || w > 32768 || h > 32768 ||
                (self.configured && (int(w) != self.output_width || int(h) != self.output_height))) {
                self.closed = self.shown = self.configured = true;
                return;
            }
            self.output_width = w;
            self.output_height = h;
            self.configured = true;
        },
        .closed = [](void* data, auto*) {
            auto& self = *static_cast<Pin*>(data);
            self.closed = self.shown = self.configured = true;
        }
    };
    zwlr_layer_surface_v1_add_listener(layer, &layer_events, this);
    zwlr_layer_surface_v1_set_anchor(layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                           ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(layer, 0, 0);
    zwlr_layer_surface_v1_set_exclusive_zone(layer, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_commit(surface);
    display.until(configured);
    if (closed || output_height <= frame_edge + 1) throw std::runtime_error("compositor could not configure the pin");

    png = image.encode();
    auto prepare = [&](Size& size, double factor, bool expanded) {
        const int max_width = std::max(1, int(output_width * factor));
        const int max_height = std::max(1, int(output_height * factor) - 2 * frame_edge);
        const int max_image_width = std::max(1, max_width - 2 * frame_edge);
        const double fit = std::min({(expanded ? 1.0 : .5) / scale,
                                     double(max_image_width) / image.width, double(max_height) / image.height});
        size.image_width = std::max(1, int(std::lround(image.width * fit)));
        size.image_height = std::max(1, int(std::lround(image.height * fit)));
        size.width = std::min(max_width, size.image_width + 2 * frame_edge);
        size.chrome = make_chrome(display.shm, size.width, size.image_height + 2 * frame_edge,
                                  scale, nullptr, expanded, accent);
        const Toolbar toolbar(size.image_width, size.image_height);
        size.controls_height = std::max(1, int(std::ceil(controls_height * toolbar.scale)));
        size.controls = make_chrome(display.shm, size.image_width, size.controls_height,
                                    scale, &toolbar, expanded, accent);
    };
    prepare(compact, .35, false);
    prepare(full, 1, true);

    background = std::make_unique<SharedBuffer>(display.shm, 1, 1, WL_SHM_FORMAT_ARGB8888);
    content = std::make_unique<SharedBuffer>(display.shm, image.width, image.height, WL_SHM_FORMAT_XRGB8888);
    std::memcpy(content->data, image.pixels.data(), image.pixels.size() * sizeof(uint32_t));

    panel = wl_compositor_create_surface(display.compositor);
    subsurface = wl_subcompositor_get_subsurface(display.subcompositor, panel, surface);
    viewport = wp_viewporter_get_viewport(display.viewporter, surface);
    panel_viewport = wp_viewporter_get_viewport(display.viewporter, panel);
    wp_viewport_set_destination(viewport, output_width, output_height);
    bar = wl_compositor_create_surface(display.compositor);
    bar_subsurface = wl_subcompositor_get_subsurface(display.subcompositor, bar, surface);
    bar_viewport = wp_viewporter_get_viewport(display.viewporter, bar);
    wl_subsurface_place_below(bar_subsurface, panel);
    controls_surface = wl_compositor_create_surface(display.compositor);
    controls_subsurface = wl_subcompositor_get_subsurface(display.subcompositor, controls_surface, surface);
    controls_viewport = wp_viewporter_get_viewport(display.viewporter, controls_surface);
    input = wl_compositor_create_region(display.compositor);
    wl_surface_set_input_region(panel, input);
    wl_surface_set_input_region(bar, input);
    wl_surface_set_input_region(controls_surface, input);

    static const wl_pointer_listener pointer_events{
        .enter = [](void* data, auto*, uint32_t serial, wl_surface* surface, wl_fixed_t x, wl_fixed_t y) {
            auto& self = *static_cast<Pin*>(data);
            if (surface != self.surface) return;
            self.cursor_serial = serial;
            self.update_controls();
            wl_surface_commit(self.surface);
            self.motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
        },
        .leave = [](void* data, auto*, uint32_t, wl_surface*) {
            auto& self = *static_cast<Pin*>(data);
            self.cursor_serial = 0;
            self.update_controls();
            wl_surface_commit(self.surface);
            self.press_serial = 0;
            self.edit_pressed = self.dragging = self.close_pressed = self.resize_pressed = false;
        },
        .motion = [](void* data, auto*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
            auto& self = *static_cast<Pin*>(data);
            if (self.cursor_serial) self.motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
        },
        .button = [](void* data, auto*, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
            auto& self = *static_cast<Pin*>(data);
            if (self.cursor_serial && button == BTN_LEFT)
                self.button(state == WL_POINTER_BUTTON_STATE_PRESSED, time, serial);
        },
        .axis = [](void*, auto*, uint32_t, uint32_t, wl_fixed_t) {},
        .frame = nullptr, .axis_source = nullptr, .axis_stop = nullptr, .axis_discrete = nullptr,
#ifdef WL_POINTER_AXIS_VALUE120_SINCE_VERSION
        .axis_value120 = nullptr,
#endif
#ifdef WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION
        .axis_relative_direction = nullptr,
#endif
#ifdef WL_POINTER_WARP_SINCE_VERSION
        .warp = nullptr,
#endif
    };
    pointer = wl_seat_get_pointer(display.seat);
    wl_pointer_add_listener(pointer, &pointer_events, this);
    if (display.cursor)
        cursor = wp_cursor_shape_manager_v1_get_pointer(display.cursor, pointer);

    static const wl_callback_listener frame_events{[](void* data, wl_callback* callback, uint32_t) {
        auto& self = *static_cast<Pin*>(data);
        wl_callback_destroy(callback);
        self.frame = nullptr;
        self.shown = true;
    }};
    frame = wl_surface_frame(surface);
    wl_callback_add_listener(frame, &frame_events, this);
    wl_surface_attach(surface, background->handle, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, 1, 1);
    expanded = previous && previous->expanded;
    resize();
    if (previous) position(previous->x, previous->y);
    else position(left - (width - compact.image_width) / 2, top - frame_edge);
    display.until(shown);
    if (closed) throw std::runtime_error("compositor closed the pin before it opened");
}

void Pin::resize() {
    const auto& size = expanded ? full : compact;
    width = size.width;
    height = size.image_height + 2 * frame_edge;
    // Reattach the same native pixels so Hyprland repaints the resized viewport.
    wp_viewport_set_destination(panel_viewport, size.image_width, size.image_height);
    wl_surface_attach(panel, content->handle, 0, 0);
    wl_surface_damage(panel, 0, 0, size.image_width, size.image_height);
    wl_surface_commit(panel);
    wp_viewport_set_destination(bar_viewport, width, height);
    wl_surface_attach(bar, size.chrome->handle, 0, 0);
    wl_surface_damage(bar, 0, 0, width, height);
    wl_surface_commit(bar);
    update_controls();
}

void Pin::update_controls() {
    const auto& size = expanded ? full : compact;
    wp_viewport_set_destination(controls_viewport, size.image_width, size.controls_height);
    wl_surface_attach(controls_surface, cursor_serial ? size.controls->handle : nullptr, 0, 0);
    wl_surface_damage(controls_surface, 0, 0, size.image_width, size.controls_height);
    wl_surface_commit(controls_surface);
}

void Pin::position(int left, int top) {
    x = std::clamp(left, 0, output_width - width);
    y = std::clamp(top, 0, output_height - height);
    wl_region_subtract(input, 0, 0, output_width, output_height);
    const auto& size = expanded ? full : compact;
    const int left_edge = x + (width - size.image_width) / 2;
    wl_region_add(input, left_edge, y + frame_edge, size.image_width, size.image_height);
    wl_surface_set_input_region(surface, input);
    wl_subsurface_set_position(bar_subsurface, x, y);
    wl_subsurface_set_position(subsurface, left_edge, y + frame_edge);
    wl_subsurface_set_position(controls_subsurface, left_edge, y + frame_edge);
    wl_surface_commit(surface);
}

int Pin::control_at_pointer() const {
    const auto& size = expanded ? full : compact;
    const Toolbar toolbar(size.image_width, size.image_height);
    const double row = (mouse_y - y - frame_edge) / toolbar.scale;
    if (row < 6 || row >= 6 + button_width) return -1;
    const double position = (mouse_x - x - (width - size.image_width) / 2) / toolbar.scale;
    for (auto control : controls) {
        const double left = toolbar.left(control);
        if (position >= left && position < left + button_width) return static_cast<int>(control);
    }
    return -1;
}

void Pin::update_cursor() {
    if (!cursor || !cursor_serial) return;
    const int control = control_at_pointer();
    const auto shape = dragging ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING
                     : control >= static_cast<int>(Control::edit) ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER
                     : control == static_cast<int>(Control::move) ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE
                     : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB;
    wp_cursor_shape_device_v1_set_shape(cursor, cursor_serial, shape);
}

void Pin::motion(double left, double top) {
    mouse_x = left;
    mouse_y = top;
    if (press_serial && std::hypot(left - click_x, top - click_y) > 4) start_drag();
    if (dragging && std::hypot(left - click_x, top - click_y) > 4) clicked = false;
    if (dragging) position(std::lround(left - drag_x), std::lround(top - drag_y));
    update_cursor();
}

void Pin::button(bool pressed, uint32_t time, uint32_t serial) {
    if (editing) return;
    // A new pointer press means the compositor has returned normal input.
    // A receiver may still hold the previous offer without completing it.
    if (pressed && source) end_drag(false);
    press_serial = 0;
    bool toggle = false;
    const int control = control_at_pointer();
    if (pressed) {
        close_pressed = (control == static_cast<int>(Control::close));
        resize_pressed = (control == static_cast<int>(Control::resize));
        if (control < 0 || control == static_cast<int>(Control::share)) press_serial = serial;
        edit_pressed = (control == static_cast<int>(Control::edit));
        dragging = control == static_cast<int>(Control::move);
        toggle = dragging && clicked && time - click_time <= 350 &&
                 std::hypot(mouse_x - click_x, mouse_y - click_y) <= 4;
        if (toggle) dragging = false;
        clicked = dragging;
        click_time = time;
        click_x = mouse_x;
        click_y = mouse_y;
        drag_x = mouse_x - x;
        drag_y = mouse_y - y;
    } else {
        if (close_pressed && (control == static_cast<int>(Control::close))) closed = true;
        toggle = resize_pressed && (control == static_cast<int>(Control::resize));
        if (edit_pressed && (control == static_cast<int>(Control::edit))) editing = true;
        edit_pressed = dragging = close_pressed = resize_pressed = false;
    }
    if (toggle) {
        expanded = !expanded;
        resize();
        position(x, y);
    }
    update_cursor();
}

bool Pin::wait() {
    editing = false;
    std::vector<pollfd> events;
    while (!closed && !editing && output.connected) {
        write_transfers();
        if (confirmed && transfers.empty()) end_drag(true);
        if (confirmation_deadline != Clock::time_point{} && Clock::now() >= confirmation_deadline)
            end_drag(false);
        if (closed) break;
        events.clear();
        if (!transfers.empty()) {
            // Display::dispatch_for owns the first slot for the Wayland connection.
            events.emplace_back();
            for (const auto& transfer : transfers) events.push_back({transfer.fd, POLLOUT, 0});
        }
        const int timeout = !transfers.empty() || confirmation_deadline != Clock::time_point{} ? 100 : -1;
        display.dispatch_for(timeout, events);
    }
    return editing && !closed && output.connected;
}

// A receiver can queue the file for upload after finishing the Wayland drop.
// Detach the timer from both the caller's pipes and the Wayland connection.
static void expire_file(const char* path) {
    const auto child = fork();
    if (child == 0) {
        close_range(0, ~0U, 0);
        setsid();
        const auto timer = fork();
        if (timer > 0) _exit(0);
        sleep(60);
        unlink(path);
        _exit(0);
    }
    if (child < 0) unlink(path);
    else while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
}

bool Pin::queue_transfer(const char* mime, int fd) {
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return false;

    std::string_view bytes;
    if (std::strcmp(mime, "image/png") == 0) {
        bytes = {reinterpret_cast<const char*>(png.data()), png.size()};
    } else if (std::strcmp(mime, "text/uri-list") == 0) {
        if (temporary.empty()) {
            char path[] = "/tmp/shotline-XXXXXX.png";
            const int file = mkstemps(path, 4);
            if (file < 0) throw std::runtime_error("cannot create temporary PNG");
            const bool written = send_bytes(file, png);
            if (close(file) != 0 || !written) {
                unlink(path);
                throw std::runtime_error("cannot write temporary PNG");
            }
            temporary = path;
            file_uri = "file://" + temporary + "\r\n";
        }
        bytes = file_uri;
    } else {
        return false;
    }
    // Some compositors deliver the MIME request before reporting the drop.
    confirmation_deadline = Clock::now() + drop_idle_timeout;
    transfers.push_back({fd, bytes, 0, confirmation_deadline});
    return true;
}

void Pin::write_transfers() {
    std::erase_if(transfers, [this](Transfer& transfer) {
        bool complete = transfer.offset == transfer.bytes.size();
        if (!complete) {
            const auto remaining = transfer.bytes.size() - transfer.offset;
            const auto written = write(transfer.fd, transfer.bytes.data() + transfer.offset, remaining);
            if (written > 0) {
                transfer.offset += written;
                transfer.deadline = Clock::now() + drop_idle_timeout;
                confirmation_deadline = transfer.deadline;
            }
            complete = transfer.offset == transfer.bytes.size();
            const bool fatal = written == 0 ||
                (written < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK);
            if (!complete && !fatal && Clock::now() < transfer.deadline) return false;
        }
        sent |= complete;
        failed |= !complete;
        close(transfer.fd);
        return true;
    });
}

void Pin::end_drag(bool finished) {
    if (finished && dropped && sent && !failed) closed = true;
    for (const auto& transfer : transfers) close(transfer.fd);
    transfers.clear();
    confirmed = false;
    confirmation_deadline = {};
    file_uri.clear();
    if (!temporary.empty()) {
        // Browsers may read the URI before acceptance and keep using it
        // asynchronously even if the compositor reports cancellation.
        expire_file(temporary.c_str());
        temporary.clear();
    }
    if (source) wl_data_source_destroy(source);
    for (auto* offer : offers) wl_data_offer_destroy(offer);
    offers.clear();
    if (icon_viewport) wp_viewport_destroy(icon_viewport);
    if (icon) wl_surface_destroy(icon);
    source = nullptr;
    icon_viewport = nullptr;
    icon = nullptr;
}

void Pin::start_drag() {
    const auto serial = press_serial;
    press_serial = 0;
    if (!display.data_manager) return;
    if (!device) {
        device = wl_data_device_manager_get_data_device(display.data_manager, display.seat);
        // Source only. Ignore clipboard changes and decline incoming drops.
        static const wl_data_device_listener events{
            .data_offer = [](void* data, auto*, wl_data_offer* offer) {
                auto& self = *static_cast<Pin*>(data);
                // Hyprland offers the drag back to its origin. Destroying that
                // offer mid-drag can prematurely finish the source.
                if (self.source) self.offers.push_back(offer);
                else wl_data_offer_destroy(offer);
            },
            .enter = [](void*, auto*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer*) {},
            .leave = [](void*, auto*) {},
            .motion = [](void*, auto*, uint32_t, wl_fixed_t, wl_fixed_t) {},
            .drop = [](void*, auto*) {},
            .selection = [](void*, auto*, wl_data_offer*) {}
        };
        wl_data_device_add_listener(device, &events, this);
    }
    static const wl_data_source_listener events{
        .target = [](void*, auto*, const char*) {},
        .send = [](void* data, auto*, const char* mime, int fd) {
            auto& self = *static_cast<Pin*>(data);
            try { if (self.queue_transfer(mime, fd)) return; }
            catch (const std::exception& error) {
                std::cerr << "shotline: " << error.what() << '\n';
            }
            self.failed = true;
            close(fd);
        },
        .cancelled = [](void* data, auto*) { static_cast<Pin*>(data)->end_drag(false); },
        .dnd_drop_performed = [](void* data, auto*) {
            auto& self = *static_cast<Pin*>(data);
            self.dropped = true;
            self.confirmation_deadline = Clock::now() + drop_idle_timeout;
        },
        .dnd_finished = [](void* data, auto*) { static_cast<Pin*>(data)->confirmed = true; },
        .action = [](void*, auto*, uint32_t) {}
    };
    dropped = sent = failed = false;
    source = wl_data_device_manager_create_data_source(display.data_manager);
    wl_data_source_add_listener(source, &events, this);
    wl_data_source_offer(source, "image/png");
    wl_data_source_offer(source, "text/uri-list");
    wl_data_source_set_actions(source, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    icon = wl_compositor_create_surface(display.compositor);
    icon_viewport = wp_viewporter_get_viewport(display.viewporter, icon);
    const double fit = std::min({1., 128. / compact.image_width, 96. / compact.image_height});
    wp_viewport_set_destination(icon_viewport, std::max(1, int(compact.image_width * fit)),
                                               std::max(1, int(compact.image_height * fit)));
    wl_data_device_start_drag(device, source, surface, icon, serial);
    wl_surface_attach(icon, content->handle, 0, 0);
    wl_surface_damage(icon, 0, 0, 128, 96);
    wl_surface_commit(icon);
}
