#pragma once

#include "overlay.hpp"
#include "wayland.hpp"
#include <chrono>
#include <string_view>

class Pin {
public:
    Pin(Display& display, Output& output) : display(display), output(output) {}
    ~Pin();
    Pin(const Pin&) = delete;
    Pin& operator=(const Pin&) = delete;

    void open(Image image, double scale, int x, int y, const Pin* previous, Color accent);
    bool wait();

private:
    Display& display;
    Output& output;
    wl_surface* surface{};
    wl_surface* panel{};
    wl_surface* bar{};
    wl_subsurface* bar_subsurface{};
    wp_viewport* bar_viewport{};
    wl_surface* controls_surface{};
    wl_subsurface* controls_subsurface{};
    wp_viewport* controls_viewport{};
    zwlr_layer_surface_v1* layer{};
    wl_subsurface* subsurface{};
    wp_viewport* viewport{};
    wp_viewport* panel_viewport{};
    wl_region* input{};
    wl_callback* frame{};
    wl_pointer* pointer{};
    wp_cursor_shape_device_v1* cursor{};
    std::unique_ptr<SharedBuffer> background, content;

    struct Size {
        int image_width{}, image_height{}, width{}, controls_height{};
        std::unique_ptr<SharedBuffer> chrome, controls;
    };
    Size compact, full;
    std::vector<unsigned char> png;
    wl_data_device* device{};
    std::vector<wl_data_offer*> offers;
    wl_data_source* source{};
    wl_surface* icon{};
    wp_viewport* icon_viewport{};
    using Clock = std::chrono::steady_clock;
    struct Transfer {
        int fd;
        std::string_view bytes;
        size_t offset;
        Clock::time_point deadline;
    };
    std::vector<Transfer> transfers;
    std::string temporary, file_uri;
    Clock::time_point confirmation_deadline{};
    uint32_t press_serial{};
    bool edit_pressed{}, editing{}, dropped{}, confirmed{}, sent{}, failed{};
    void start_drag();
    bool queue_transfer(const char* mime, int fd);
    void write_transfers();
    void end_drag(bool finished);
    bool expanded{}, resize_pressed{}, clicked{};
    uint32_t click_time{};
    double click_x{}, click_y{};
    int output_width{}, output_height{};
    int x{}, y{}, width{}, height{};
    double mouse_x{}, mouse_y{}, drag_x{}, drag_y{};
    uint32_t cursor_serial{};
    bool configured{}, shown{}, closed{}, dragging{}, close_pressed{};

    void resize();
    void position(int left, int top);
    void motion(double left, double top);
    void button(bool pressed, uint32_t time, uint32_t serial);
    int control_at_pointer() const;
    void update_controls();
    void update_cursor();
};
