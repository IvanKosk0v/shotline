#include "overlay.hpp"
#include "pin.hpp"
#include "toolbar-style.hpp"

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
#include <variant>
#include <xkbcommon/xkbcommon.h>

namespace {
using Clock = std::chrono::steady_clock;
struct Point { double x{}, y{}; };

struct Rect {
    double x{}, y{}, w{}, h{};
    bool contains(Point p) const {
        return p.x >= x && p.x < x + w && p.y >= y && p.y < y + h;
    }

    bool encloses(Rect r) const {
        return r.x >= x && r.y >= y && r.x + r.w <= x + w && r.y + r.h <= y + h;
    }

    Point constrain(Point p) const {
        return {std::clamp(p.x, x, x + w), std::clamp(p.y, y, y + h)};
    }
};

Rect bounds(Point a, Point b) {
    return {std::min(a.x, b.x), std::min(a.y, b.y), std::abs(a.x - b.x), std::abs(a.y - b.y)};
}

Rect outward_pixels(Rect r, double sx, double sy) {
    const double left = std::floor(r.x * sx), top = std::floor(r.y * sy);
    return {left, top, std::ceil((r.x + r.w) * sx) - left, std::ceil((r.y + r.h) * sy) - top};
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

enum class Tool { arrow, box, pen, redact, zoom, steps, text, palette, move, undo, copy, save, pin };
constexpr std::array tools{Tool::arrow, Tool::box, Tool::pen, Tool::redact, Tool::zoom, Tool::steps,
                           Tool::text, Tool::palette, Tool::move, Tool::undo, Tool::copy, Tool::save, Tool::pin};
constexpr std::array names{"Arrow", "Box", "Pen", "Redact", "Zoom", "Steps", "Text",
                           "Color", "Move", "Undo", "Copy", "Save", "Pin"};
constexpr std::array<double, tools.size()> widths{55, 47, 47, 66, 55, 54, 48, 55, 55, 54, 59, 59, 46};
constexpr double bar_width = [] {
    double total = 12;
    for (auto width : widths) total += width;
    return total;
}();
constexpr double bar_height = toolbar_style::height;
using toolbar_style::ink;
constexpr double swatch_size = 28;
constexpr double palette_padding = 6;

constexpr Color rgb(unsigned hex) {
    return {((hex >> 16) & 255) / 255.0, ((hex >> 8) & 255) / 255.0, (hex & 255) / 255.0};
}

constexpr std::array swatch_colors{
    rgb(0xff626c), rgb(0xffa04c), rgb(0xffdc5c), rgb(0x6bdb79),
    rgb(0x70a9ff), rgb(0xc594ff), rgb(0xffffff),
};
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

void draw_icon(cairo_t* cr, Tool tool, double x, double y, Color annotation_color) {
    cairo_save(cr);
    // Text labels leave a current point that cairo_arc would otherwise connect to.
    cairo_new_path(cr);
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
        case Tool::zoom:
            cairo_arc(cr, 7.5, 7.5, 5, 0, 2 * std::numbers::pi);
            move(cr, {11, 11}); line(cr, {16, 16});
            move(cr, {5, 7.5}); line(cr, {10, 7.5});
            move(cr, {7.5, 5}); line(cr, {7.5, 10});
            break;
        case Tool::steps:
            move(cr, {2.5, 4.5}); line(cr, {4.5, 2.5}); line(cr, {4.5, 7.5});
            move(cr, {2.5, 11.5});
            cairo_curve_to(cr, 3, 9.5, 6.5, 10, 5.5, 12.5);
            line(cr, {2.5, 15.5}); line(cr, {6, 15.5});
            move(cr, {9, 5}); line(cr, {16, 5});
            move(cr, {9, 13}); line(cr, {16, 13});
            break;
        case Tool::text:
            move(cr, {3, 4}); line(cr, {15, 4});
            move(cr, {9, 4}); line(cr, {9, 15});
            move(cr, {6, 15}); line(cr, {12, 15});
            break;
        case Tool::palette:
            rounded(cr, {2, 2, 14, 14}, 4);
            color(cr, annotation_color);
            cairo_fill_preserve(cr);
            color(cr, ink, .6);
            cairo_set_line_width(cr, 1);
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
        case Tool::pin:
            move(cr, {6, 3}); line(cr, {12, 3}); line(cr, {12, 7});
            line(cr, {15, 11}); line(cr, {3, 11}); line(cr, {6, 7});
            cairo_close_path(cr);
            move(cr, {9, 11}); line(cr, {9, 16});
            break;
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

struct Mark {
    Tool tool;
    Color color;
    std::vector<Point> points;
};

struct Callout {
    // Both rectangles are in native screenshot pixels.
    Rect detail, inset;
    Color color;
};

struct Step {
    Point position;  // Native screenshot pixels.
    Color color;
    size_t number;
};

struct TextLabel {
    Point position;  // Native screenshot pixels.
    Color color;
    std::string text;
};

struct TextChange {
    size_t start, inserted;
    std::string removed;
    size_t cursor{}; // UTF-8 byte offset
    bool selected{};
};

struct TextDraft {
    TextLabel label;
    size_t index;
    size_t cursor{};
    bool selected{};
    std::vector<TextChange> history{};

    size_t previous() const {
        if (!cursor) return 0;
        size_t pos = cursor - 1;
        while (pos && (label.text[pos] & 0xc0) == 0x80) --pos;
        return pos;
    }

    size_t next() const {
        if (cursor == label.text.size()) return cursor;
        size_t pos = cursor + 1;
        while (pos < label.text.size() && (label.text[pos] & 0xc0) == 0x80) ++pos;
        return pos;
    }

    void replace(size_t begin, size_t end, std::string_view value) {
        if (selected) {
            begin = 0;
            end = label.text.size();
        }
        if (begin == end && value.empty()) return;
        history.push_back({begin, value.size(), label.text.substr(begin, end - begin), cursor, selected});
        label.text.replace(begin, end - begin, value);
        cursor = begin + value.size();
        selected = false;
    }
};

struct LabelChange {
    size_t count, index;
    TextLabel original;
    bool removed;
};

void label_font(cairo_t* cr) {
    cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 16);
}

double advance(cairo_t* cr, const std::string& text) {
    cairo_text_extents_t extents{};
    cairo_text_extents(cr, text.c_str(), &extents);
    return extents.x_advance;
}

void draw_text_label(cairo_t* cr, const TextLabel& text, const cairo_matrix_t& matrix,
                     const TextDraft* draft = nullptr) {
    cairo_save(cr);
    cairo_identity_matrix(cr);
    cairo_translate(cr, matrix.x0, matrix.y0);
    const auto [x, y] = text.position;
    label_font(cr);
    if (draft && draft->selected) {
        cairo_set_source_rgba(cr, .2, .5, 1, .65);
        cairo_rectangle(cr, x, y, advance(cr, text.text) + 2, 20);
        cairo_fill(cr);
    }
    cairo_new_path(cr);
    cairo_move_to(cr, x + 1, y + 16);
    cairo_text_path(cr, text.text.c_str());
    const auto [r, g, b] = text.color;
    color(cr, .2126 * r + .7152 * g + .0722 * b > .48 ? rgb(0x11151e) : rgb(0xffffff));
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_width(cr, 2.5);
    cairo_stroke_preserve(cr);
    color(cr, text.color);
    cairo_fill(cr);
    if (draft && !draft->selected) {
        const double offset = advance(cr, text.text.substr(0, draft->cursor));
        cairo_rectangle(cr, x + 2 + offset, y + 2, 2, 17);
        cairo_fill(cr);
    }
    cairo_restore(cr);
}

void draw_step(cairo_t* cr, const Step& step, const cairo_matrix_t& matrix) {
    cairo_save(cr);
    cairo_identity_matrix(cr);
    cairo_translate(cr, matrix.x0, matrix.y0);
    cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 16);
    const auto text = std::to_string(step.number);
    cairo_text_extents_t glyph{};
    cairo_text_extents(cr, text.c_str(), &glyph);
    const auto [x, y] = step.position;
    constexpr double radius = 13;
    const double half_width = std::max(radius, glyph.width / 2 + 6);
    rounded(cr, {x - half_width, y - radius, 2 * half_width, 2 * radius}, radius);
    color(cr, step.color);
    cairo_fill_preserve(cr);
    const auto [r, g, b] = step.color;
    const auto foreground = .2126 * r + .7152 * g + .0722 * b > .48 ? rgb(0x11151e) : rgb(0xffffff);
    color(cr, foreground);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    cairo_move_to(cr, x - glyph.x_bearing - glyph.width / 2, y - glyph.y_bearing - glyph.height / 2);
    cairo_show_text(cr, text.c_str());
    cairo_new_path(cr);
    cairo_restore(cr);
}

constexpr int zoom_factor = 2;

Point center(Rect r) { return {r.x + r.w / 2, r.y + r.h / 2}; }

std::optional<Callout> place_callout(Rect detail, Rect crop, Point pointer, Color color) {
    const double w = detail.w * zoom_factor, h = detail.h * zoom_factor;
    const Point desired{std::round(pointer.x - w / 2), std::round(pointer.y - h / 2)};
    // A non-overlapping inset must fit entirely on at least one side of the detail.
    const std::array spaces{
        Rect{crop.x, crop.y, detail.x - crop.x, crop.h},
        Rect{detail.x + detail.w, crop.y, crop.x + crop.w - detail.x - detail.w, crop.h},
        Rect{crop.x, crop.y, crop.w, detail.y - crop.y},
        Rect{crop.x, detail.y + detail.h, crop.w, crop.y + crop.h - detail.y - detail.h},
    };
    std::optional<Callout> best;
    double best_distance{};
    for (const auto space : spaces) {
        if (space.w < w || space.h < h) continue;
        const Point pos = Rect{space.x, space.y, space.w - w, space.h - h}.constrain(desired);
        const double distance = std::hypot(pos.x - desired.x, pos.y - desired.y);
        if (!best || distance < best_distance) {
            best = Callout{detail, {pos.x, pos.y, w, h}, color};
            best_distance = distance;
        }
    }
    return best;
}

void draw_mark(cairo_t* cr, const Mark& mark) {
    const auto a = mark.points.front(), b = mark.points.back();
    cairo_save(cr);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_width(cr, 3.0);
    color(cr, mark.color);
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
        case Tool::box:
        case Tool::zoom: rectangle(cr, bounds(a, b)); break;
        case Tool::pen:
            move(cr, a);
            for (auto point : mark.points) line(cr, point);
            break;
        case Tool::redact: {
            // Round outward in device pixels so no covered edge keeps source data.
            cairo_matrix_t matrix;
            cairo_get_matrix(cr, &matrix);
            cairo_identity_matrix(cr);
            cairo_translate(cr, matrix.x0, matrix.y0);
            cairo_set_antialias(cr, CAIRO_ANTIALIAS_NONE);
            cairo_set_source_rgb(cr, 0, 0, 0);
            rectangle(cr, outward_pixels(bounds(a, b), matrix.xx, matrix.yy));
            cairo_fill(cr);
            break;
        }
        default: break;
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

struct EditorState {
    std::optional<Rect> selection;
    std::optional<SelectionDrag> drag;
    Tool tool{Tool::arrow};
    bool palette_open{};
    size_t selected_color{};
    std::vector<std::variant<Mark, Callout, Step, TextLabel>> edits;
    std::optional<Mark> pending;
    std::optional<Rect> zoom_detail;
    std::optional<TextDraft> text_draft;
    // Appends undo by popping. Track only in-place changes between appends.
    std::vector<LabelChange> changes;
};

class Overlay : private EditorState {
public:
    Overlay(Display& display, Output& output, Image& source, bool edit, Color accent,
            const ExportImage& export_image, const EditorState& state, const Pin* previous)
        : EditorState(state), display(display), output(output), source(source), edit(edit), accent(accent),
          export_image(export_image), previous(previous) {}
    ~Overlay();
    bool run();
    EditorState take_state() { return std::move(*this); }
    std::unique_ptr<Pin> take_pin() { return std::move(pin); }

private:
    Display& display;
    Output& output;
    Image& source;
    bool edit;
    Color accent;
    const ExportImage& export_image;
    const Pin* previous;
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
    std::optional<ExportAction> requested_export;
    bool requested_pin{};
    std::unique_ptr<Pin> pin;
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
    Rect palette() const;
    Rect swatch(size_t index) const;
    Color annotation_color(size_t index) const;
    void draw_palette(cairo_t* cr);
    std::optional<Tool> hovered() const;
    void update_cursor();
    void set_pointer(Point p);
    void add_step(Point point);
    void place_point_annotation(Point point);
    void press(bool down);
    void activate(Tool selected);
    void key(uint32_t key);
    void type_label(uint32_t code, xkb_keysym_t symbol, bool ctrl);
    Rect pixel_bounds(Rect r) const;
    Point pixel_point(Point point) const;
    std::optional<Callout> zoom_preview() const;
    void draw_callout(cairo_t* cr, cairo_surface_t* background, Rect crop, const Callout& callout);
    void draw_edits(cairo_t* cr, cairo_surface_t* background, Rect region, bool preview);
    void draw_tool_hint(cairo_t* cr);
    void redraw();
    std::optional<Rect> feedback_panel() const;
    void draw_feedback(cairo_t* cr);
    void finish_export();
    void finish_pin();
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

Rect Overlay::palette() const {
    const auto bar = toolbar();
    const auto anchor = button(static_cast<size_t>(Tool::palette));
    const double scale = toolbar_scale();
    const double w = ((swatch_colors.size() + 1) * swatch_size + 2 * palette_padding) * scale;
    const double h = (swatch_size + 2 * palette_padding) * scale;
    const double x = std::clamp(center(anchor).x - w / 2, 8.0, std::max(8.0, width - w - 8));
    const double below = bar.y + bar.h + 5;
    const double y = below + h <= height - 8 ? below : bar.y - h - 5;
    return {x, std::clamp(y, 8.0, std::max(8.0, height - h - 8)), w, h};
}

Rect Overlay::swatch(size_t index) const {
    const auto panel = palette();
    const auto scale = toolbar_scale();
    const auto size = swatch_size * scale;
    return {panel.x + (palette_padding * scale) + index * size,
            panel.y + palette_padding * scale, size, size};
}

Color Overlay::annotation_color(size_t index) const {
    return index == 0 ? accent : swatch_colors[index - 1];
}

void Overlay::update_cursor() {
    if (!cursor || !cursor_serial) return;
    uint32_t shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR;
    if (drag) {
        if (drag->kind == DragKind::move) shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING;
        if (drag->kind == DragKind::resize) shape = resize_cursor(drag->edges);
    } else if (selection && !pending) {
        if (hovered() || (palette_open && palette().contains(mouse))) {
            shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
        } else if (const auto edges = resize_edges(*selection, mouse); !zoom_detail && edges) {
            shape = resize_cursor(edges);
        } else if (tool == Tool::move && selection->contains(mouse)) {
            shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB;
        } else if (tool == Tool::text && selection->contains(mouse)) {
            shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;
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

void Overlay::add_step(Point point) {
    size_t number = 1;
    for (auto edit = edits.rbegin(); edit != edits.rend(); ++edit) {
        if (const auto* step = std::get_if<Step>(&*edit)) {
            number = step->number + 1;
            break;
        }
    }
    const auto position = pixel_point(point);
    edits.emplace_back(Step{position, annotation_color(selected_color), number});
}

void Overlay::place_point_annotation(Point point) {
    if (tool == Tool::steps) {
        add_step(point);
        return;
    }
    const Point p = pixel_point(point);
    text_draft = TextDraft{{p, annotation_color(selected_color), {}}, edits.size()};
    auto* surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1, 1);
    auto* cr = cairo_create(surface);
    label_font(cr);
    for (size_t i = edits.size(); i-- > 0;) {
        const auto* label = std::get_if<TextLabel>(&edits[i]);
        if (!label) continue;
        const auto [x, y] = label->position;
        if (!Rect{x, y, advance(cr, label->text) + 3, 20}.contains(p)) continue;
        auto& draft = *text_draft;
        draft.label = *label;
        draft.index = i;
        double left = x + 1;
        while (draft.cursor < label->text.size()) {
            const size_t next = draft.next();
            const double right = left + advance(cr, label->text.substr(draft.cursor, next - draft.cursor));
            if (p.x < (left + right) / 2) break;
            draft.cursor = next;
            left = right;
        }
        break;
    }
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
}

void Overlay::press(bool down) {
    if (done || exported || requested_export || requested_pin) return;
    if (text_draft) {
        if (down && hovered() == Tool::undo) activate(Tool::undo);
        return;
    }
    if (down) {
        if (palette_open && palette().contains(mouse)) {
            for (size_t i = 0; i <= swatch_colors.size(); ++i) {
                if (swatch(i).contains(mouse)) {
                    selected_color = i;
                    palette_open = false;
                    break;
                }
            }
            update_cursor();
            dirty = true;
            return;
        }
        const auto hit = hovered();
        if (hit != Tool::palette) palette_open = false;
        if (!selection) {
            drag = SelectionDrag{DragKind::select, mouse};
        } else if (hit) {
            activate(*hit);
        } else if (const auto panel = feedback_panel(); !toolbar().contains(mouse) &&
                   (!panel || !panel->contains(mouse))) {
            if (zoom_detail) {
                if (const auto callout = zoom_preview(); selection->contains(mouse) && callout) {
                    edits.emplace_back(*callout);
                    zoom_detail.reset();
                } else if (!callout && selection->contains(mouse)) {
                    zoom_detail.reset();
                    pending = Mark{Tool::zoom, annotation_color(selected_color), {mouse, mouse}};
                }
            } else if (const auto edges = resize_edges(*selection, mouse); edges) {
                drag = SelectionDrag{DragKind::resize, mouse, *selection, edges};
            } else if (!selection->contains(mouse)) {
                drag = SelectionDrag{DragKind::select, mouse};
            } else if (tool == Tool::move) {
                drag = SelectionDrag{DragKind::move, mouse, *selection};
            } else if (tool == Tool::steps || tool == Tool::text) {
                place_point_annotation(mouse);
            } else {
                pending = Mark{tool, annotation_color(selected_color), {mouse, mouse}};
            }
        }
    } else if (drag) {
        const auto rect = drag->region(mouse, width, height);
        // A click just inside an edge can place a point annotation. Dragging still resizes.
        if ((tool == Tool::steps || tool == Tool::text) && drag->kind == DragKind::resize
            && drag->original.contains(drag->anchor)
            && std::hypot(mouse.x - drag->anchor.x, mouse.y - drag->anchor.y) < minimum_region) {
            place_point_annotation(drag->anchor);
        } else if (rect.w >= minimum_region && rect.h >= minimum_region) {
            if (drag->kind == DragKind::select) {
                edits.clear();
                changes.clear();
            }
            selection = rect;
            if (!edit) requested_export = ExportAction::default_destination;
        }
        drag.reset();
    } else if (pending) {
        set_pointer(mouse);
        const auto a = pending->points.front(), b = pending->points.back();
        const auto size = bounds(a, b);
        const bool area = size.w >= 1 && size.h >= 1;
        if (pending->tool == Tool::zoom) {
            if (area) zoom_detail = pixel_bounds(size);
        } else if ((pending->tool == Tool::box || pending->tool == Tool::redact)
                       ? area : (size.w + size.h >= 1 || pending->points.size() > 2)) {
            edits.emplace_back(std::move(*pending));
        }
        pending.reset();
    }
    update_cursor();
    dirty = true;
}

void Overlay::activate(Tool selected) {
    palette_open = selected == Tool::palette && !palette_open;
    if (selected == Tool::palette) {
        update_cursor();
        dirty = true;
        return;
    }
    if (selected == Tool::copy || selected == Tool::save) {
        requested_export = selected == Tool::copy ? ExportAction::copy : ExportAction::save;
    } else if (selected == Tool::pin) {
        requested_pin = true;
    } else if (selected == Tool::undo) {
        if (text_draft) {
            auto& draft = *text_draft;
            if (!draft.history.empty()) {
                auto& last = draft.history.back();
                draft.label.text.replace(last.start, last.inserted, last.removed);
                draft.cursor = last.cursor;
                draft.selected = last.selected;
                draft.history.pop_back();
            }
        } else if (!changes.empty() && changes.back().count == edits.size()) {
            auto& change = changes.back();
            if (change.removed)
                edits.insert(edits.begin() + change.index, std::move(change.original));
            else
                edits[change.index] = std::move(change.original);
            changes.pop_back();
        } else if (!edits.empty()) {
            edits.pop_back();
        }
    } else {
        if (tool != selected) {
            zoom_detail.reset();
            if (pending && pending->tool == Tool::zoom) pending.reset();
        }
        tool = selected;
    }
    update_cursor();
    dirty = true;
}

void Overlay::type_label(uint32_t code, xkb_keysym_t symbol, bool ctrl) {
    auto& draft = *text_draft;
    auto& text = draft.label.text;
    if (symbol == XKB_KEY_Escape) {
        text_draft.reset();
    } else if (symbol == XKB_KEY_Return || symbol == XKB_KEY_KP_Enter) {
        const bool remove = text.find_first_not_of(' ') == std::string::npos;
        if (draft.index == edits.size()) {
            if (!remove) edits.emplace_back(std::move(draft.label));
        } else {
            auto& original = std::get<TextLabel>(edits[draft.index]);
            if (original.text != text) {
                changes.push_back({edits.size() - remove, draft.index, std::move(original), remove});
                if (remove) edits.erase(edits.begin() + draft.index);
                else edits[draft.index] = std::move(draft.label);
            }
        }
        text_draft.reset();
    } else if (ctrl && xkb_keysym_to_lower(symbol) == XKB_KEY_z) {
        activate(Tool::undo);
    } else if (ctrl && xkb_keysym_to_lower(symbol) == XKB_KEY_a) {
        draft.selected = !text.empty();
        draft.cursor = text.size();
    } else if (symbol == XKB_KEY_Left || symbol == XKB_KEY_Home) {
        draft.cursor = draft.selected || symbol == XKB_KEY_Home ? 0 : draft.previous();
        draft.selected = false;
    } else if (symbol == XKB_KEY_Right || symbol == XKB_KEY_End) {
        draft.cursor = draft.selected || symbol == XKB_KEY_End ? text.size() : draft.next();
        draft.selected = false;
    } else if (symbol == XKB_KEY_BackSpace) {
        draft.replace(draft.previous(), draft.cursor, {});
    } else if (symbol == XKB_KEY_Delete) {
        draft.replace(draft.cursor, draft.next(), {});
    } else if (!ctrl) {
        const auto character = xkb_state_key_get_utf32(keys, code);
        if (character >= 0x20 && !(character >= 0x7f && character <= 0x9f)
            && character != 0x2028 && character != 0x2029) {
            char utf8[8]{};
            const int length = xkb_state_key_get_utf8(keys, code, utf8, sizeof utf8);
            if (length > 0 && length < static_cast<int>(sizeof utf8))
                draft.replace(draft.cursor, draft.cursor, {utf8, size_t(length)});
        }
    }
    dirty = true;
}

void Overlay::key(uint32_t code) {
    if (!keys || done || requested_pin) return;
    code += 8;
    const auto symbol = xkb_state_key_get_one_sym(keys, code);
    const bool ctrl = xkb_state_mod_name_is_active(keys, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
    if (text_draft) {
        type_label(code, symbol, ctrl);
        return;
    }
    const bool drawing_zoom = pending && pending->tool == Tool::zoom;
    if (symbol == XKB_KEY_Escape) {
        if (palette_open) {
            palette_open = false;
            update_cursor();
            dirty = true;
        } else if (zoom_detail || pending || drag) {
            drag.reset();
            zoom_detail.reset();
            pending.reset();
            update_cursor();
            dirty = true;
        } else {
            done = true;
        }
        return;
    }
    if (!selection || done || exported || requested_export || drag || (pending && !drawing_zoom)) return;
    if (symbol == XKB_KEY_Return || symbol == XKB_KEY_KP_Enter)
        requested_export = ExportAction::default_destination;
    if (ctrl && symbol == XKB_KEY_c) activate(Tool::copy);
    if (ctrl && symbol == XKB_KEY_s) activate(Tool::save);
    if (ctrl && symbol == XKB_KEY_z) activate(Tool::undo);
    if (!ctrl && symbol >= XKB_KEY_1 && symbol <= XKB_KEY_7) activate(tools[symbol - XKB_KEY_1]);
    if (!ctrl && symbol == XKB_KEY_m) activate(Tool::move);
    if (!ctrl && symbol == XKB_KEY_r) {
        palette_open = false;
        selection.reset();
        edits.clear();
        changes.clear();
        zoom_detail.reset();
        pending.reset();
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
        palette_open = false;
        zoom_detail.reset();
        pending.reset();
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

void Overlay::finish_pin() {
    try {
        auto window = std::make_unique<Pin>(display, output);
        window->open(render_selection(), double(source.width) / width, selection->x, selection->y, previous, accent);
        pin = std::move(window);
        exported = done = true;
    } catch (const std::exception& error) {
        std::cerr << "shotline: " << error.what() << '\n';
        feedback = {"Pin failed", error.what()};
        dirty = true;
    }
    requested_pin = false;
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

Rect Overlay::pixel_bounds(Rect r) const {
    auto pixels = outward_pixels(r, double(source.width) / width, double(source.height) / height);
    pixels.w = std::min(pixels.w, source.width - pixels.x);
    pixels.h = std::min(pixels.h, source.height - pixels.y);
    return pixels;
}

std::optional<Callout> Overlay::zoom_preview() const {
    if (!zoom_detail) return {};
    return place_callout(*zoom_detail, pixel_bounds(*selection), pixel_point(mouse), annotation_color(selected_color));
}

Point Overlay::pixel_point(Point point) const {
    return {point.x * source.width / width, point.y * source.height / height};
}

void Overlay::draw_callout(cairo_t* cr, cairo_surface_t* background, Rect crop, const Callout& callout) {
    const auto& [detail, inset, outline] = callout;
    if (!crop.encloses(detail) || !crop.encloses(inset)) return;

    cairo_save(cr);
    rectangle(cr, inset);
    cairo_clip(cr);
    cairo_translate(cr, inset.x, inset.y);
    cairo_scale(cr, zoom_factor, zoom_factor);
    cairo_translate(cr, -detail.x, -detail.y);
    cairo_set_source_surface(cr, background, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
    cairo_paint(cr);
    // Use the original pixels with every committed redaction, including later edits.
    cairo_set_source_rgb(cr, 0, 0, 0);
    for (const auto& edit : edits) {
        const auto* mark = std::get_if<Mark>(&edit);
        if (mark && mark->tool == Tool::redact)
            rectangle(cr, pixel_bounds(bounds(mark->points.front(), mark->points.back())));
    }
    cairo_fill(cr);
    cairo_restore(cr);

    cairo_save(cr);
    // Keep the outlines and connector off the source and the doubled pixels.
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
    rectangle(cr, crop);
    rectangle(cr, detail);
    rectangle(cr, inset);
    cairo_clip(cr);
    color(cr, outline);
    cairo_set_line_width(cr, 2);
    move(cr, center(detail));
    line(cr, center(inset));
    cairo_stroke(cr);
    cairo_set_line_width(cr, 4);
    rectangle(cr, detail);
    rectangle(cr, inset);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void Overlay::draw_edits(cairo_t* cr, cairo_surface_t* background, Rect region, bool preview) {
    const auto crop = pixel_bounds(region);
    cairo_save(cr);
    cairo_matrix_t matrix;
    cairo_get_matrix(cr, &matrix);
    cairo_identity_matrix(cr);
    cairo_translate(cr, matrix.x0, matrix.y0);
    for (const auto& edit : edits)
        if (const auto* callout = std::get_if<Callout>(&edit))
            draw_callout(cr, background, crop, *callout);
    if (preview)
        if (const auto callout = zoom_preview())
            draw_callout(cr, background, crop, *callout);
    cairo_restore(cr);
    for (size_t i = 0; i < edits.size(); ++i) {
        if (preview && text_draft && i == text_draft->index) continue;
        const auto& edit = edits[i];
        if (const auto* mark = std::get_if<Mark>(&edit)) draw_mark(cr, *mark);
        if (const auto* step = std::get_if<Step>(&edit)) draw_step(cr, *step, matrix);
        if (const auto* text = std::get_if<TextLabel>(&edit)) draw_text_label(cr, *text, matrix);
    }
    if (preview && text_draft) draw_text_label(cr, text_draft->label, matrix, &*text_draft);
}

void Overlay::draw_palette(cairo_t* cr) {
    const auto panel = palette();
    const auto scale = toolbar_scale();
    cairo_save(cr);
    rounded(cr, panel, 10 * scale);
    color(cr, {.085, .10, .14});
    cairo_fill_preserve(cr);
    color(cr, {.28, .31, .38});
    cairo_set_line_width(cr, scale);
    cairo_stroke(cr);
    for (size_t i = 0; i <= swatch_colors.size(); ++i) {
        const auto r = swatch(i);
        const auto p = center(r);
        cairo_new_sub_path(cr);
        cairo_arc(cr, p.x, p.y, 9 * scale, 0, 2 * std::numbers::pi);
        color(cr, annotation_color(i));
        cairo_fill(cr);
        if (i == selected_color || r.contains(mouse)) {
            cairo_arc(cr, p.x, p.y, 12 * scale, 0, 2 * std::numbers::pi);
            color(cr, ink, i == selected_color ? 1 : .55);
            cairo_stroke(cr);
        }
    }
    cairo_restore(cr);
}

void Overlay::draw_tool_hint(cairo_t* cr) {
    if (exported) return;
    const char* hint;
    if (tool == Tool::zoom) {
        hint = !zoom_detail ? "Drag around a detail"
             : zoom_preview() ? "Click to place the 2× inset"
                              : "Drag a smaller detail";
    } else if (tool == Tool::text) {
        hint = text_draft ? "Enter to commit · Esc to discard" : "Click to add or edit a label";
    } else {
        return;
    }
    cairo_save(cr);
    cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 12);
    cairo_text_extents_t extents;
    cairo_text_extents(cr, hint, &extents);
    const double w = extents.x_advance + 24;
    if (w + 16 > width) {
        cairo_restore(cr);
        return;
    }
    const double x = (width - w) / 2;
    const double y = selection->y < 48 && selection->y + selection->h < height - 48 ? height - 40 : 10;
    rounded(cr, {x, y, w, 30}, 10);
    color(cr, {.085, .10, .14}, .98);
    cairo_fill(cr);
    color(cr, ink);
    label(cr, {x + 12, y + 19}, hint, 12, true);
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
            draw_edits(cr, background, *region, true);
        if (pending) draw_mark(cr, *pending);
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
        rounded(cr, {0, 4, bar_width, bar_height}, toolbar_style::radius);
        cairo_fill(cr);
        color(cr, toolbar_style::background);
        rounded(cr, {0, 0, bar_width, bar_height}, toolbar_style::radius);
        cairo_fill_preserve(cr);
        color(cr, toolbar_style::border, .86);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
        for (size_t i = 0; i < tools.size(); ++i) {
            const auto selected = tools[i];
            auto r = button(i);
            r = {(r.x - bar.x) / scale, 6, r.w / scale, 42};
            if (selected == tool || selected == hit || selected == Tool::copy ||
                (selected == Tool::palette && palette_open)) {
                toolbar_style::highlight(cr, r.x, r.w, selected == tool || selected == Tool::copy ? accent : ink,
                                         selected == hit ? .25 : .16);
            }
            const bool can_undo = text_draft ? !text_draft->history.empty() : !edits.empty() || !changes.empty();
            color(cr, selected == tool || selected == Tool::copy ? accent : ink,
                  selected == Tool::undo && !can_undo ? .38 : 1);
            draw_icon(cr, selected, r.x + (r.w - 18) / 2, 10, annotation_color(selected_color));
            toolbar_style::label(cr, r.x + r.w / 2, names[i]);
        }
        cairo_restore(cr);
        draw_tool_hint(cr);
        draw_feedback(cr);
        if (palette_open) draw_palette(cr);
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
    const auto crop = pixel_bounds(r);
    Image image(crop.w, crop.h);
    auto* target = image.surface();
    auto* cr = cairo_create(target);
    auto* background = source.surface();
    cairo_set_source_surface(cr, background, -crop.x, -crop.y);
    cairo_paint(cr);
    cairo_translate(cr, -crop.x, -crop.y);
    cairo_scale(cr, double(source.width) / width, double(source.height) / height);
    draw_edits(cr, background, r, false);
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
        .enter = [](void* data, auto*, uint32_t serial, wl_surface* surface, wl_fixed_t x, wl_fixed_t y) {
            auto& self = *static_cast<Overlay*>(data);
            if (surface != self.surface) return;
            self.cursor_serial = serial;
            self.set_pointer({wl_fixed_to_double(x), wl_fixed_to_double(y)});
        },
        .leave = [](void* data, auto*, uint32_t, wl_surface*) { static_cast<Overlay*>(data)->cursor_serial = 0; },
        .motion = [](void* data, auto*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
            auto& self = *static_cast<Overlay*>(data);
            if (self.cursor_serial) self.set_pointer({wl_fixed_to_double(x), wl_fixed_to_double(y)});
        },
        .button = [](void* data, auto*, uint32_t, uint32_t, uint32_t button, uint32_t state) {
            auto& self = *static_cast<Overlay*>(data);
            if (self.cursor_serial && button == BTN_LEFT) self.press(state == WL_POINTER_BUTTON_STATE_PRESSED);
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
        if (requested_pin) finish_pin();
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
    std::unique_ptr<Pin> pin;
    EditorState committed;
    for (;;) {
        {
            // The previous pin and committed edits survive until a replacement
            // is visible. Escape simply discards this working copy.
            Overlay overlay(display, output, image, edit, accent, export_image, committed, pin.get());
            if (overlay.run()) {
                auto replacement = overlay.take_pin();
                if (!replacement) return true; // Copy, Save or stdout.
                committed = overlay.take_state();
                pin = std::move(replacement);
            } else if (!pin) {
                return false;
            }
        }
        if (!pin->wait()) return true;
    }
}
