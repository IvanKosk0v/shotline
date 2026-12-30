#pragma once

#include "overlay.hpp"
#include <numbers>

namespace toolbar_style {
inline constexpr Color background{.085, .10, .14};
inline constexpr Color border{.28, .31, .38};
inline constexpr Color ink{.95, .96, .99};
inline constexpr double height = 54;
inline constexpr double radius = 14;

inline void color(cairo_t* cr, Color rgb, double alpha = 1) {
    cairo_set_source_rgba(cr, rgb[0], rgb[1], rgb[2], alpha);
}

inline void highlight(cairo_t* cr, double x, double width, Color accent, double alpha) {
    constexpr double r = 9;
    constexpr double top = 6, bottom = 48;
    const double left = x + 2, right = x + width - 2;
    constexpr double pi = std::numbers::pi;
    cairo_new_sub_path(cr);
    cairo_arc(cr, right - r, top + r, r, -pi / 2, 0);
    cairo_arc(cr, right - r, bottom - r, r, 0, pi / 2);
    cairo_arc(cr, left + r, bottom - r, r, pi / 2, pi);
    cairo_arc(cr, left + r, top + r, r, pi, 3 * pi / 2);
    cairo_close_path(cr);
    color(cr, accent, alpha);
    cairo_fill(cr);
}

inline void label(cairo_t* cr, double center, const char* text) {
    cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 10);
    cairo_text_extents_t bounds;
    cairo_text_extents(cr, text, &bounds);
    cairo_move_to(cr, center - bounds.x_advance / 2, 42);
    cairo_show_text(cr, text);
}
}
