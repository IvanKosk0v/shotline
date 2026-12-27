#pragma once

#include "wayland.hpp"
#include <array>
#include <functional>

enum class ExportAction { default_destination, copy, save };
using Color = std::array<double, 3>;

struct ExportFeedback {
    std::string title;
    std::string detail;
};

using ExportImage = std::function<ExportFeedback(Image&, ExportAction)>;

bool select_region(Display& display, Output& output, Image& image, bool edit, Color accent,
                   const ExportImage& export_image);
