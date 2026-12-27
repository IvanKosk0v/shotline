#include "overlay.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <linux/input-event-codes.h>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

namespace {
using Clock = std::chrono::steady_clock;
struct Point { double x{}, y{}; };

struct Rect {
    double x{}, y{}, w{}, h{};
    bool contains(Point p) const {
        return p.x >= x && p.x < x + w && p.y >= y && p.y < y + h;
    }

    Point constrain(Point p) const {
        return {std::clamp(p.x, x, x + w), std::clamp(p.y, y, y + h)};
    }
};

Rect bounds(Point a, Point b) {
    return {std::min(a.x, b.x), std::min(a.y, b.y), std::abs(a.x - b.x), std::abs(a.y - b.y)};
}

void rectangle(cairo_t* cr, Rect rect) { cairo_rectangle(cr, rect.x, rect.y, rect.w, rect.h); }

void color(cairo_t* cr, Color rgb, double alpha = 1) {
    cairo_set_source_rgba(cr, rgb[0], rgb[1], rgb[2], alpha);
}

void rounded(cairo_t* cr, Rect r, double radius) {
    const double x = r.x, y = r.y, right = x + r.w, bottom = y + r.h;
    constexpr double pi = std::numbers::pi;
    cairo_new_sub_path(cr);
    cairo_arc(cr, right - radius, y + radius, radius, -pi / 2, 0);
    cairo_arc(cr, right - radius, bottom - radius, radius, 0, pi / 2);
    cairo_arc(cr, x + radius, bottom - radius, radius, pi / 2, pi);
    cairo_arc(cr, x + radius, y + radius, radius, pi, 3 * pi / 2);
    cairo_close_path(cr);
}

void label(cairo_t* cr, Point at, std::string_view text, double size, bool bold = false) {
    cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL,
                           bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, size);
    cairo_move_to(cr, at.x, at.y);
    cairo_show_text(cr, std::string(text).c_str());
}

std::string fit_feedback(cairo_t* cr, std::string text, double width) {
    for (char& ch : text)
        if (static_cast<unsigned char>(ch) < ' ') ch = ' ';
    cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 12);
    auto fits = [&](const std::string& value) {
        cairo_text_extents_t extents{};
        cairo_text_extents(cr, value.c_str(), &extents);
        return extents.x_advance <= width;
    };
    if (fits(text)) return text;

    std::vector<size_t> starts;
    for (size_t i = 0; i < text.size(); ++i)
        if ((static_cast<unsigned char>(text[i]) & 0xc0) != 0x80) starts.push_back(i);
    if (starts.empty()) return {};
    const auto prefix = text.substr(0, starts[std::min<size_t>(18, starts.size() / 2)]) + "…";
    auto first = starts.begin() + starts.size() / 2, last = starts.end();
    while (first < last) {
        auto mid = first + (last - first) / 2;
        if (fits(prefix + text.substr(*mid))) last = mid;
        else first = mid + 1;
    }
    return first == starts.end() ? prefix : prefix + text.substr(*first);
}

enum class Tool { arrow, box, pen, redact, move, undo, copy, save };
constexpr std::array tools{Tool::arrow, Tool::box, Tool::pen, Tool::redact, Tool::move,
                           Tool::undo, Tool::copy, Tool::save};
constexpr std::array names{"Arrow", "Box", "Pen", "Redact", "Move", "Undo", "Copy", "Save"};
constexpr std::array<double, tools.size()> widths{55, 47, 47, 66, 55, 54, 59, 59};
constexpr double bar_width = [] {
    double total = 12;
    for (auto width : widths) total += width;
    return total;
}();
constexpr double bar_height = 54;
constexpr Color ink{0.95, 0.96, 0.99};
constexpr double minimum_region = 2;
constexpr double edge_hit_area = 6;

struct Edges {
    int horizontal{}, vertical{};
    explicit operator bool() const { return horizontal || vertical; }
};

Edges resize_edges(Rect region, Point point) {
    const Rect reach{region.x - edge_hit_area, region.y - edge_hit_area,
                     region.w + 2 * edge_hit_area, region.h + 2 * edge_hit_area};
    if (!reach.contains(point)) return {};
    auto edge = [](double position, double start, double size) {
        const double near = std::abs(position - start);
        const double far = std::abs(position - start - size);
        if (std::min(near, far) > edge_hit_area) return 0;
        return near <= far ? -1 : 1;
    };
    return {edge(point.x, region.x, region.w), edge(point.y, region.y, region.h)};
}

enum class DragKind { select, move, resize };

struct SelectionDrag {
    DragKind kind;
    Point anchor;
    Rect original{};
    Edges edges{};

    Rect region(Point point, int width, int height) const {
        if (kind == DragKind::select) return bounds(anchor, point);
        const double dx = point.x - anchor.x, dy = point.y - anchor.y;
        if (kind == DragKind::move) {
            return {std::clamp(original.x + dx, 0.0, width - original.w),
                    std::clamp(original.y + dy, 0.0, height - original.h),
                    original.w, original.h};
        }
        auto resize = [](double first, double last, double delta, int edge, double limit) {
            if (edge < 0) first = std::clamp(first + delta, 0.0, last - minimum_region);
            if (edge > 0) last = std::clamp(last + delta, first + minimum_region, limit);
            return std::array{first, last};
        };
        const auto [left, right] = resize(original.x, original.x + original.w, dx, edges.horizontal, width);
        const auto [top, bottom] = resize(original.y, original.y + original.h, dy, edges.vertical, height);
        return {left, top, right - left, bottom - top};
    }
};

uint32_t resize_cursor(Edges edges) {
    constexpr uint32_t shapes[3][3]{
        {WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE,
         WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE},
        {WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR,
         WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE},
        {WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE,
         WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE}
    };
    return shapes[edges.vertical + 1][edges.horizontal + 1];
}

void line(cairo_t* cr, Point p) { cairo_line_to(cr, p.x, p.y); }
void move(cairo_t* cr, Point p) { cairo_move_to(cr, p.x, p.y); }

void draw_icon(cairo_t* cr, Tool tool, double x, double y) {
    cairo_save(cr);
    cairo_translate(cr, x, y);
    cairo_set_line_width(cr, 1.65);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    switch (tool) {
        case Tool::arrow:
            move(cr, {3, 15}); line(cr, {15, 3});
            move(cr, {8, 3}); line(cr, {15, 3}); line(cr, {15, 10});
            break;
        case Tool::box: rounded(cr, {2, 3, 14, 12}, 2); break;
        case Tool::pen:
            move(cr, {2, 13});
            cairo_curve_to(cr, 6, 4, 8, 5, 9, 10);
            cairo_curve_to(cr, 10, 15, 13, 13, 16, 4);
            break;
        case Tool::redact:
            rounded(cr, {2, 4, 14, 10}, 2);
            cairo_fill(cr);
            break;
        case Tool::move:
            move(cr, {2, 9}); line(cr, {16, 9});
            move(cr, {9, 2}); line(cr, {9, 16});
            move(cr, {5, 6}); line(cr, {2, 9}); line(cr, {5, 12});
            move(cr, {13, 6}); line(cr, {16, 9}); line(cr, {13, 12});
            move(cr, {6, 5}); line(cr, {9, 2}); line(cr, {12, 5});
            move(cr, {6, 13}); line(cr, {9, 16}); line(cr, {12, 13});
            break;
        case Tool::undo:
            move(cr, {2, 7}); line(cr, {5, 4});
            move(cr, {2, 7}); line(cr, {5, 10});
            move(cr, {2, 7}); line(cr, {11, 7});
            cairo_curve_to(cr, 17, 7, 17, 14, 11, 14);
            line(cr, {7, 14});
            break;
        case Tool::copy:
            rounded(cr, {6, 6, 10, 10}, 2);
            move(cr, {3, 12}); line(cr, {3, 4}); line(cr, {11, 4});
            break;
        case Tool::save:
            move(cr, {9, 2}); line(cr, {9, 11});
            move(cr, {5, 7}); line(cr, {9, 11}); line(cr, {13, 7});
            move(cr, {3, 12}); line(cr, {3, 16}); line(cr, {15, 16}); line(cr, {15, 12});
            break;
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

struct Mark {
    Tool tool;
    std::vector<Point> points;
};

void draw_mark(cairo_t* cr, const Mark& mark, Color accent) {
    const auto a = mark.points.front(), b = mark.points.back();
    cairo_save(cr);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_width(cr, 3.0);
    color(cr, accent);
    switch (mark.tool) {
        case Tool::arrow: {
            const double length = std::hypot(b.x - a.x, b.y - a.y);
            if (length == 0) break;
            const double angle = std::atan2(b.y - a.y, b.x - a.x);
            const double head = std::min(15.0, length * 0.4);
            move(cr, a); line(cr, b);
            move(cr, {b.x - head * std::cos(angle - .55), b.y - head * std::sin(angle - .55)});
            line(cr, b);
            line(cr, {b.x - head * std::cos(angle + .55), b.y - head * std::sin(angle + .55)});
            break;
        }
        case Tool::box: rectangle(cr, bounds(a, b)); break;
        case Tool::pen:
            move(cr, a);
            for (auto point : mark.points) line(cr, point);
            break;
        case Tool::redact: {
            // Round outward in device pixels so no covered edge keeps source data.
            auto r = bounds(a, b);
            double x = r.x, y = r.y, right = r.x + r.w, bottom = r.y + r.h;
            cairo_user_to_device(cr, &x, &y);
            cairo_user_to_device(cr, &right, &bottom);
            cairo_identity_matrix(cr);
            cairo_set_antialias(cr, CAIRO_ANTIALIAS_NONE);
            cairo_set_source_rgb(cr, 0, 0, 0);
            rectangle(cr, {std::floor(x), std::floor(y),
                           std::ceil(right) - std::floor(x), std::ceil(bottom) - std::floor(y)});
            cairo_fill(cr);
            break;
        }
        default: break;
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

class Overlay {
public:
    Overlay(Display& display, Output& output, Image& source, bool edit, Color accent,
            const ExportImage& export_image)
        : display(display), output(output), source(source), edit(edit), accent(accent),
          export_image(export_image) {}
    ~Overlay();
    bool run();

private:
    Display& display;
    Output& output;
    Image& source;
    bool edit;
    Color accent;
    const ExportImage& export_image;
    wl_surface* surface{};
    zwlr_layer_surface_v1* layer{};
    wp_viewport* viewport{};
    wl_pointer* pointer{};
    wp_cursor_shape_device_v1* cursor{};
    wl_keyboard* keyboard{};
    wl_callback* frame{};
    xkb_context* key_context{};
    xkb_state* keys{};
    int width{}, height{};
    bool configured{}, done{}, dirty{true};
    Point mouse{};
    std::optional<Rect> selection;
    std::optional<SelectionDrag> drag;
    Tool tool{Tool::arrow};
    std::vector<Mark> marks;
    std::optional<Mark> pending;
    std::optional<ExportAction> requested_export;
    ExportFeedback feedback;
    bool exported{};
    Clock::time_point feedback_until;
    uint32_t cursor_serial{};

    struct Slot {
        std::unique_ptr<SharedBuffer> buffer;
        bool busy{};
    };
    std::array<Slot, 3> buffers;

    Rect toolbar() const;
    double toolbar_scale() const;
    Rect button(size_t index) const;
    std::optional<Tool> hovered() const;
    void update_cursor();
    void set_pointer(Point p);
    void press(bool down);
    void activate(Tool selected);
    void key(uint32_t key);
    void redraw();
    std::optional<Rect> feedback_panel() const;
    void draw_feedback(cairo_t* cr);
    void finish_export();
    Image render_selection();
};

Overlay::~Overlay() {
    if (frame) wl_callback_destroy(frame);
    if (cursor) wp_cursor_shape_device_v1_destroy(cursor);
    if (pointer) wl_pointer_release(pointer);
    if (keyboard) wl_keyboard_release(keyboard);
    if (viewport) wp_viewport_destroy(viewport);
    if (layer) zwlr_layer_surface_v1_destroy(layer);
    if (surface) wl_surface_destroy(surface);
    if (keys) xkb_state_unref(keys);
    if (key_context) xkb_context_unref(key_context);
    wl_display_flush(display.connection);
}

double Overlay::toolbar_scale() const {
    return std::min(1.0, std::max(0.1, (width - 16.0) / bar_width));
}

Rect Overlay::toolbar() const {
    const auto r = *selection;
    const double scale = toolbar_scale(), w = bar_width * scale, h = bar_height * scale;
    const double gap = 9;
    const double x = std::clamp(r.x + (r.w - w) / 2, 8.0, std::max(8.0, width - w - 8));
    double y = r.y + r.h + gap;
    if (y + h > height - 8) y = r.y - gap - h;
    return {x, std::clamp(y, 8.0, std::max(8.0, height - h - 8)), w, h};
}

Rect Overlay::button(size_t index) const {
    const auto bar = toolbar();
    const double scale = toolbar_scale();
    double x = bar.x + 6 * scale;
    for (size_t i = 0; i < index; ++i) x += widths[i] * scale;
    return {x, bar.y + 6 * scale, widths[index] * scale, bar.h - 12 * scale};
}

std::optional<Tool> Overlay::hovered() const {
    if (!selection) return {};
    for (size_t i = 0; i < tools.size(); ++i)
        if (button(i).contains(mouse)) return tools[i];
    return {};
}

void Overlay::update_cursor() {
    if (!cursor || !cursor_serial) return;
    uint32_t shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR;
    if (drag) {
        if (drag->kind == DragKind::move) shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING;
        if (drag->kind == DragKind::resize) shape = resize_cursor(drag->edges);
    } else if (selection && !pending) {
        if (hovered()) {
            shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
        } else if (const auto edges = resize_edges(*selection, mouse); edges) {
            shape = resize_cursor(edges);
        } else if (tool == Tool::move && selection->contains(mouse)) {
            shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB;
        }
    }
    wp_cursor_shape_device_v1_set_shape(cursor, cursor_serial, shape);
}

void Overlay::set_pointer(Point p) {
    mouse = Rect{0, 0, double(width), double(height)}.constrain(p);
    if (pending) {
        Point end = selection->constrain(mouse);
        if (tool == Tool::pen) {
            const auto tail = pending->points.back();
            if (std::hypot(end.x - tail.x, end.y - tail.y) >= 0.75)
                pending->points.push_back(end);
        } else {
            pending->points.back() = end;
        }
    }
    update_cursor();
    dirty = true;
}

void Overlay::press(bool down) {
    if (done || exported || requested_export) return;
    if (down) {
        if (!selection) {
            drag = SelectionDrag{DragKind::select, mouse};
        } else if (auto hit = hovered()) {
            activate(*hit);
        } else if (const auto panel = feedback_panel(); !toolbar().contains(mouse) &&
                   (!panel || !panel->contains(mouse))) {
            if (const auto edges = resize_edges(*selection, mouse); edges) {
                drag = SelectionDrag{DragKind::resize, mouse, *selection, edges};
            } else if (!selection->contains(mouse)) {
                drag = SelectionDrag{DragKind::select, mouse};
            } else if (tool == Tool::move) {
                drag = SelectionDrag{DragKind::move, mouse, *selection};
            } else {
                pending = Mark{tool, {mouse, mouse}};
            }
        }
    } else if (drag) {
        const auto rect = drag->region(mouse, width, height);
        if (rect.w >= minimum_region && rect.h >= minimum_region) {
            if (drag->kind == DragKind::select) marks.clear();
            selection = rect;
            if (!edit) requested_export = ExportAction::default_destination;
        }
        drag.reset();
    } else if (pending) {
        set_pointer(mouse);
        const auto a = pending->points.front(), b = pending->points.back();
        const auto size = bounds(a, b);
        const bool area_tool = tool == Tool::box || tool == Tool::redact;
        if (area_tool ? (size.w >= 1 && size.h >= 1) : (size.w + size.h >= 1 || pending->points.size() > 2))
            marks.push_back(std::move(*pending));
        pending.reset();
    }
    update_cursor();
    dirty = true;
}

void Overlay::activate(Tool selected) {
    if (selected == Tool::copy || selected == Tool::save) {
        requested_export = selected == Tool::copy ? ExportAction::copy : ExportAction::save;
    } else if (selected == Tool::undo) {
        if (!marks.empty()) marks.pop_back();
    } else {
        tool = selected;
    }
    update_cursor();
    dirty = true;
}

void Overlay::key(uint32_t code) {
    if (!keys) return;
    const auto symbol = xkb_state_key_get_one_sym(keys, code + 8);
    const bool ctrl = xkb_state_mod_name_is_active(keys, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
    if (symbol == XKB_KEY_Escape) done = true;
    if (!selection || done || exported || requested_export || drag || pending) return;
    if (symbol == XKB_KEY_Return || symbol == XKB_KEY_KP_Enter)
        requested_export = ExportAction::default_destination;
    if (ctrl && symbol == XKB_KEY_c) activate(Tool::copy);
    if (ctrl && symbol == XKB_KEY_s) activate(Tool::save);
    if (ctrl && symbol == XKB_KEY_z) activate(Tool::undo);
    if (!ctrl && symbol >= XKB_KEY_1 && symbol <= XKB_KEY_4) activate(tools[symbol - XKB_KEY_1]);
    if (!ctrl && symbol == XKB_KEY_m) activate(Tool::move);
    if (!ctrl && symbol == XKB_KEY_r) {
        selection.reset();
        marks.clear();
        feedback = {};
        update_cursor();
        dirty = true;
    }
}

void Overlay::finish_export() {
    const auto action = *requested_export;
    requested_export.reset();
    try {
        auto image = render_selection();
        feedback = export_image(image, action);
        exported = true;
        if (!edit || feedback.title.empty()) {
            done = true;
        } else {
            feedback_until = Clock::now() + std::chrono::milliseconds(1400);
        }
    } catch (const std::exception& error) {
        if (!edit) throw;
        std::cerr << "shotline: " << error.what() << '\n';
        feedback = {"Export failed", error.what()};
    }
    dirty = true;
}

std::optional<Rect> Overlay::feedback_panel() const {
    if (feedback.title.empty() || !selection) return {};
    const double panel_width = std::min(500.0, width - 24.0);
    if (panel_width < 80) return {};
    const double panel_height = exported ? (feedback.detail.empty() ? 40 : 62) : 83;
    const auto bar = toolbar();
    double y = bar.y + bar.h + 9;
    if (y + panel_height > height - 8) y = bar.y - panel_height - 9;
    return Rect{
        std::clamp(bar.x + (bar.w - panel_width) / 2, 12.0, width - panel_width - 12),
        std::clamp(y, 8.0, std::max(8.0, height - panel_height - 8)),
        panel_width, panel_height
    };
}

void Overlay::draw_feedback(cairo_t* cr) {
    const auto bounds = feedback_panel();
    if (!bounds) return;
    const auto panel = *bounds;
    const Color highlight = exported ? accent : Color{1, .64, .59};
    cairo_save(cr);
    rounded(cr, panel, 12);
    color(cr, {.085, .10, .14});
    cairo_fill_preserve(cr);
    color(cr, highlight, .65);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    rectangle(cr, {panel.x + 14, panel.y, panel.w - 28, panel.h});
    cairo_clip(cr);
    color(cr, highlight);
    label(cr, {panel.x + 15, panel.y + 25}, feedback.title, 14, true);
    color(cr, ink, .86);
    label(cr, {panel.x + 15, panel.y + 46}, fit_feedback(cr, feedback.detail, panel.w - 30), 12);
    if (!exported) {
        color(cr, {.68, .72, .80});
        label(cr, {panel.x + 15, panel.y + 67}, "Retry or choose another output", 12);
    }
    cairo_restore(cr);
}

void Overlay::redraw() {
    if (!dirty || !configured || frame) return;
    auto slot = std::find_if(buffers.begin(), buffers.end(), [](const Slot& s) { return !s.busy; });
    if (slot == buffers.end()) return;
    if (!slot->buffer) {
        slot->buffer = std::make_unique<SharedBuffer>(display.shm, source.width, source.height, WL_SHM_FORMAT_XRGB8888);
        static const wl_buffer_listener events{[](void* data, wl_buffer*) {
            static_cast<Slot*>(data)->busy = false;
        }};
        wl_buffer_add_listener(slot->buffer->handle, &events, &*slot);
    }
    auto* target = cairo_image_surface_create_for_data(slot->buffer->data, CAIRO_FORMAT_RGB24,
                                                      source.width, source.height, source.width * 4);
    auto* cr = cairo_create(target);
    auto* background = source.surface();
    cairo_set_source_surface(cr, background, 0, 0);
    cairo_paint(cr);
    cairo_scale(cr, double(source.width) / width, double(source.height) / height);
    const auto region = drag ? std::optional(drag->region(mouse, width, height)) : selection;
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
    cairo_rectangle(cr, 0, 0, width, height);
    if (region) rectangle(cr, *region);
    color(cr, {0.025, 0.034, 0.057}, .56);
    cairo_fill(cr);
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
    if (region) {
        cairo_save(cr);
        rectangle(cr, *region);
        cairo_clip(cr);
        if (!drag || drag->kind != DragKind::select)
            for (const auto& mark : marks) draw_mark(cr, mark, accent);
        if (pending) draw_mark(cr, *pending, accent);
        cairo_restore(cr);
        rectangle(cr, *region);
        color(cr, {0.025, 0.034, 0.057}, .9);
        cairo_set_line_width(cr, 3.5);
        cairo_stroke_preserve(cr);
        color(cr, accent);
        cairo_set_line_width(cr, 1.55);
        cairo_stroke(cr);
        if (selection && !drag && !pending) {
            const auto r = *region;
            auto handle = [&](double x, double y) { rounded(cr, {x - 2.5, y - 2.5, 5, 5}, 1); };
            handle(r.x, r.y);
            handle(r.x + r.w, r.y);
            handle(r.x, r.y + r.h);
            handle(r.x + r.w, r.y + r.h);
            if (r.w >= 24) {
                handle(r.x + r.w / 2, r.y);
                handle(r.x + r.w / 2, r.y + r.h);
            }
            if (r.h >= 24) {
                handle(r.x, r.y + r.h / 2);
                handle(r.x + r.w, r.y + r.h / 2);
            }
            cairo_fill_preserve(cr);
            color(cr, {0.025, 0.034, 0.057}, .9);
            cairo_set_line_width(cr, 1);
            cairo_stroke(cr);
        }
    }
    if (selection && edit && !drag) {
        const auto bar = toolbar();
        const auto scale = toolbar_scale();
        const auto hit = hovered();
        cairo_save(cr);
        cairo_translate(cr, bar.x, bar.y);
        cairo_scale(cr, scale, scale);
        color(cr, {0.01, .015, .026}, .44);
        rounded(cr, {0, 4, bar_width, bar_height}, 14);
        cairo_fill(cr);
        color(cr, {.085, .10, .14});
        rounded(cr, {0, 0, bar_width, bar_height}, 14);
        cairo_fill_preserve(cr);
        color(cr, {.28, .31, .38}, .86);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
        for (size_t i = 0; i < tools.size(); ++i) {
            const auto selected = tools[i];
            auto r = button(i);
            r = {(r.x - bar.x) / scale, 6, r.w / scale, 42};
            if (selected == tool || selected == hit || selected == Tool::copy) {
                rounded(cr, {r.x + 2, r.y, r.w - 4, r.h}, 9);
                color(cr, selected == tool || selected == Tool::copy ? accent : ink, selected == hit ? .25 : .16);
                cairo_fill(cr);
            }
            color(cr, selected == tool || selected == Tool::copy ? accent : ink,
                  selected == Tool::undo && marks.empty() ? .38 : 1);
            draw_icon(cr, selected, r.x + (r.w - 18) / 2, 10);
            cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
            cairo_set_font_size(cr, 10);
            cairo_text_extents_t extents;
            cairo_text_extents(cr, names[i], &extents);
            label(cr, {r.x + (r.w - extents.x_advance) / 2, 42}, names[i], 10, true);
        }
        cairo_restore(cr);
        draw_feedback(cr);
    } else if (!region && width >= 300 && height >= 80) {
        const double x = (width - 252.0) / 2;
        rounded(cr, {x, 18, 252, 33}, 11);
        color(cr, {.085, .10, .14}, .98);
        cairo_fill(cr);
        color(cr, ink);
        label(cr, {x + 14, 39}, "Drag to select", 13, true);
        color(cr, {.68, .72, .80});
        label(cr, {x + 147, 39}, "Esc to cancel", 12);
    }
    cairo_destroy(cr);
    cairo_surface_destroy(background);
    cairo_surface_destroy(target);
    slot->busy = true;
    dirty = false;
    wl_surface_attach(surface, slot->buffer->handle, 0, 0);
    wl_surface_damage(surface, 0, 0, width, height);
    static const wl_callback_listener events{[](void* data, wl_callback* cb, uint32_t) {
        static_cast<Overlay*>(data)->frame = nullptr;
        wl_callback_destroy(cb);
    }};
    frame = wl_surface_frame(surface);
    wl_callback_add_listener(frame, &events, this);
    wl_surface_commit(surface);
}

Image Overlay::render_selection() {
    const auto r = *selection;
    const double sx = static_cast<double>(source.width) / width;
    const double sy = static_cast<double>(source.height) / height;
    const int x = std::clamp(static_cast<int>(std::floor(r.x * sx)), 0, source.width - 1);
    const int y = std::clamp(static_cast<int>(std::floor(r.y * sy)), 0, source.height - 1);
    const int right = std::clamp(static_cast<int>(std::ceil((r.x + r.w) * sx)), x + 1, source.width);
    const int bottom = std::clamp(static_cast<int>(std::ceil((r.y + r.h) * sy)), y + 1, source.height);
    Image image(right - x, bottom - y);
    auto* target = image.surface();
    auto* cr = cairo_create(target);
    auto* background = source.surface();
    cairo_set_source_surface(cr, background, -x, -y);
    cairo_paint(cr);
    cairo_translate(cr, -x, -y);
    cairo_scale(cr, sx, sy);
    for (const auto& mark : marks) draw_mark(cr, mark, accent);
    cairo_destroy(cr);
    cairo_surface_destroy(background);
    cairo_surface_destroy(target);
    return image;
}

bool Overlay::run() {
    if (!display.layer || !display.compositor || !display.viewporter || !display.seat || !display.shm)
        throw std::runtime_error("compositor lacks layer shell, viewporter, shared memory, or an input seat");
    key_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!key_context) throw std::runtime_error("cannot create a keyboard context");
    surface = wl_compositor_create_surface(display.compositor);
    layer = zwlr_layer_shell_v1_get_layer_surface(display.layer, surface, output.handle,
                                                  ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "shotline");
    viewport = wp_viewporter_get_viewport(display.viewporter, surface);
    static const zwlr_layer_surface_v1_listener layer_events{
        .configure = [](void* data, auto* layer, uint32_t serial, uint32_t w, uint32_t h) {
            auto& self = *static_cast<Overlay*>(data);
            zwlr_layer_surface_v1_ack_configure(layer, serial);
            if (!w || !h || w > 32768 || h > 32768) { self.done = self.configured = true; return; }
            if (self.configured && (int(w) != self.width || int(h) != self.height)) {
                self.done = true;
                return;
            }
            self.width = w;
            self.height = h;
            wp_viewport_set_destination(self.viewport, w, h);
            self.configured = self.dirty = true;
        },
        .closed = [](void* data, auto*) {
            auto& self = *static_cast<Overlay*>(data);
            self.done = self.configured = true;
        }
    };
    zwlr_layer_surface_v1_add_listener(layer, &layer_events, this);
    zwlr_layer_surface_v1_set_anchor(layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                           ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(layer, 0, 0);
    zwlr_layer_surface_v1_set_exclusive_zone(layer, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
    static const wl_pointer_listener pointer_events{
        .enter = [](void* data, auto*, uint32_t serial, wl_surface*, wl_fixed_t x, wl_fixed_t y) {
            auto& self = *static_cast<Overlay*>(data);
            self.cursor_serial = serial;
            self.set_pointer({wl_fixed_to_double(x), wl_fixed_to_double(y)});
        },
        .leave = [](void* data, auto*, uint32_t, wl_surface*) { static_cast<Overlay*>(data)->cursor_serial = 0; },
        .motion = [](void* data, auto*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
            static_cast<Overlay*>(data)->set_pointer({wl_fixed_to_double(x), wl_fixed_to_double(y)});
        },
        .button = [](void* data, auto*, uint32_t, uint32_t, uint32_t button, uint32_t state) {
            if (button == BTN_LEFT) static_cast<Overlay*>(data)->press(state == WL_POINTER_BUTTON_STATE_PRESSED);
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
    static const wl_keyboard_listener keyboard_events{
        .keymap = [](void* data, auto*, uint32_t format, int32_t fd, uint32_t size) {
            auto& self = *static_cast<Overlay*>(data);
            if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size) {
                auto* map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
                if (map != MAP_FAILED) {
                    auto* keymap = xkb_keymap_new_from_buffer(self.key_context, static_cast<const char*>(map),
                                                            size - 1, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                            XKB_KEYMAP_COMPILE_NO_FLAGS);
                    if (keymap) {
                        if (self.keys) xkb_state_unref(self.keys);
                        self.keys = xkb_state_new(keymap);
                        xkb_keymap_unref(keymap);
                    }
                    munmap(map, size);
                }
            }
            close(fd);
        },
        .enter = [](void*, auto*, uint32_t, wl_surface*, wl_array*) {},
        .leave = [](void*, auto*, uint32_t, wl_surface*) {},
        .key = [](void* data, auto*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
            if (state == WL_KEYBOARD_KEY_STATE_PRESSED) static_cast<Overlay*>(data)->key(key);
        },
        .modifiers = [](void* data, auto*, uint32_t, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
            auto* keys = static_cast<Overlay*>(data)->keys;
            if (keys) xkb_state_update_mask(keys, depressed, latched, locked, 0, 0, group);
        },
        .repeat_info = [](void*, auto*, int32_t, int32_t) {}
    };
    static const wl_seat_listener seat_events{
        .capabilities = [](void* data, auto* seat, uint32_t caps) {
            auto& self = *static_cast<Overlay*>(data);
            if (!self.pointer && (caps & WL_SEAT_CAPABILITY_POINTER)) {
                self.pointer = wl_seat_get_pointer(seat);
                wl_pointer_add_listener(self.pointer, &pointer_events, &self);
                if (self.display.cursor)
                    self.cursor = wp_cursor_shape_manager_v1_get_pointer(self.display.cursor, self.pointer);
            }
            if (!self.keyboard && (caps & WL_SEAT_CAPABILITY_KEYBOARD)) {
                self.keyboard = wl_seat_get_keyboard(seat);
                wl_keyboard_add_listener(self.keyboard, &keyboard_events, &self);
            }
        },
        .name = [](void*, auto*, const char*) {}
    };
    // Request capabilities on a fresh seat proxy. Its initial event may have
    // arrived before the capture completed on the registry's seat proxy.
    auto* registry = wl_display_get_registry(display.connection);
    struct SeatBinding { Overlay* self; wl_seat* seat{}; } binding{this};
    static const wl_registry_listener registry_events{
        .global = [](void* data, auto* reg, uint32_t id, const char* type, uint32_t version) {
            auto& b = *static_cast<SeatBinding*>(data);
            if (!b.seat && std::string_view(type) == wl_seat_interface.name) {
                b.seat = static_cast<wl_seat*>(wl_registry_bind(reg, id, &wl_seat_interface, std::min(version, 4u)));
                wl_seat_add_listener(b.seat, &seat_events, b.self);
            }
        },
        .global_remove = [](void*, auto*, uint32_t) {}
    };
    std::unique_ptr<wl_registry, decltype(&wl_registry_destroy)> registry_guard(registry, wl_registry_destroy);
    wl_registry_add_listener(registry, &registry_events, &binding);
    wl_surface_commit(surface);
    display.until(configured);
    while (!done) {
        if (requested_export) finish_export();
        if (done) break;
        redraw();
        if (exported) {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(feedback_until - Clock::now()).count();
            if (remaining <= 0 || !display.dispatch_for(remaining)) break;
        } else if (wl_display_dispatch(display.connection) < 0) {
            throw std::runtime_error("overlay lost its Wayland connection");
        }
    }
    if (binding.seat) wl_seat_destroy(binding.seat);
    return exported;
}
} // namespace

bool select_region(Display& display, Output& output, Image& image, bool edit, Color accent,
                   const ExportImage& export_image) {
    return Overlay(display, output, image, edit, accent, export_image).run();
}
