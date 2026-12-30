#include "overlay.hpp"

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <signal.h>
#include <stdexcept>
#include <string_view>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;

enum class Destination { file, clipboard, stdout_png };

struct UsageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Options {
    bool region{};
    bool list{};
    bool help{};
    bool version{};
    bool edit{};
    std::optional<Destination> destination;
    fs::path output_path;
    fs::path config_path;
    std::string monitor;
};

struct Config {
    fs::path save_dir;
    Color accent{0.38, 0.87, 0.74};
};

const char* help = R"(Shotline captures screenshots on Wayland.

Usage:
  shotline region [--edit] [--monitor NAME] [--output PATH | --copy | --stdout]
  shotline monitor [--monitor NAME] [--output PATH | --copy | --stdout]
  shotline monitors
  shotline --help | --version

Options:
  --config PATH    Use this config file instead of the default.
  --monitor NAME   Use a named monitor. Defaults to the first advertised output.
  --output PATH    Save PNG to a new file.
  --copy           Copy PNG to the Wayland clipboard.
  --stdout         Write PNG bytes to standard output.
  --edit           Keep the region toolbar open after selection.

Region with no output flag opens the editor. Monitor with no output flag
saves to the configured directory.

In the region editor, choose Zoom (5), drag around a detail, then click
inside the crop to place a 2× inset. Choose Steps (6) and click inside
the crop to place numbered markers. Undo makes a removed number reusable,
and a fresh selection starts at 1. Use Color for new annotations.
Choose Text (7) and click to add or edit a single-line label. Use Left,
Right, Home, End, Backspace, Delete or Ctrl+A. Enter commits the change
or removes an empty label. Esc cancels. Ctrl+Z or Undo reverses typing
during editing and committed changes afterward.
Choose Pin to close the editor and show the crop above other windows at
half size, capped at 35% of each monitor dimension. Hover to reveal the
controls. Drag the four-way arrow to move the pin. Click the square or
double-click the move handle to resize it. Click × to dismiss it. Drag the
upload arrow or the screenshot to share the full-resolution PNG.
File drops use a private temporary PNG for about a minute. A confirmed
drop closes the pin.
Click the pencil to resume editing with undo history. Pin updates in place.
Esc closes the picker or cancels a draft first. Otherwise Esc restores the
previous pin or cancels the initial editor with exit status 3.
)";

std::string_view trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
}

Options parse(int argc, char** argv) {
    Options result;
    if (argc == 1 || (argc == 2 && std::string_view(argv[1]) == "--help")) {
        result.help = true;
        return result;
    }
    const std::string_view mode(argv[1]);
    if (argc == 2 && mode == "--version") { result.version = true; return result; }
    if (mode != "region" && mode != "monitor" && mode != "monitors")
        throw UsageError("expected region, monitor, or monitors");
    result.region = mode == "region";
    result.list = mode == "monitors";
    if (result.list && argc != 2) throw UsageError("monitors takes no arguments");
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        auto value = [&]() -> std::string {
            if (++i == argc || !*argv[i] || std::string_view(argv[i]).starts_with("--"))
                throw UsageError("missing value for " + std::string(arg));
            return argv[i];
        };
        auto choose = [&](Destination destination) {
            if (result.destination) throw UsageError("choose one output destination");
            result.destination = destination;
        };
        if (arg == "--monitor") result.monitor = value();
        else if (arg == "--config") result.config_path = value();
        else if (arg == "--output") { choose(Destination::file); result.output_path = value(); }
        else if (arg == "--copy") choose(Destination::clipboard);
        else if (arg == "--stdout") choose(Destination::stdout_png);
        else if (arg == "--edit" && result.region) result.edit = true;
        else if (arg == "--help") result.help = true;
        else throw UsageError("unknown option: " + std::string(arg));
    }
    result.edit |= result.region && !result.destination;
    return result;
}

Color parse_accent(std::string_view value) {
    if (value.size() != 7 || value.front() != '#') throw std::runtime_error("accent must be #RRGGBB");
    unsigned rgb{};
    auto end = value.data() + value.size();
    const auto res = std::from_chars(value.data() + 1, end, rgb, 16);
    if (res.ec != std::errc{} || res.ptr != end) throw std::runtime_error("accent must be #RRGGBB");
    return {((rgb >> 16) & 255) / 255.0, ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0};
}

Config load_config(const fs::path& explicit_path) {
    const char* home_env = std::getenv("HOME");
    const auto home = home_env && *home_env ? fs::path(home_env) : fs::current_path();
    Config config;
    config.save_dir = home / "Pictures" / "Screenshots";
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const auto root = xdg && *xdg && fs::path(xdg).is_absolute() ? fs::path(xdg) : home / ".config";
    const auto path = explicit_path.empty() ? root / "shotline" / "config" : explicit_path;
    if (explicit_path.empty() && !fs::exists(path)) return config;
    std::ifstream stream(path);
    if (!stream) throw std::runtime_error("cannot read config: " + path.string());
    std::string line;
    size_t number = 0;
    while (std::getline(stream, line)) {
        ++number;
        const auto text = trim(line);
        if (text.empty() || text.starts_with('#')) continue;
        const auto split = text.find('=');
        try {
            if (split == std::string_view::npos) throw std::runtime_error("expected key=value");
            const auto key = trim(text.substr(0, split));
            const auto value = trim(text.substr(split + 1));
            if (key == "save_dir" && !value.empty()) {
                config.save_dir = value.starts_with("~/") ? home / value.substr(2) : fs::path(value);
                if (!config.save_dir.is_absolute()) config.save_dir = path.parent_path() / config.save_dir;
            } else if (key == "accent") {
                config.accent = parse_accent(value);
            } else {
                throw std::runtime_error("unknown key or empty value");
            }
        } catch (const std::exception& e) {
            throw std::runtime_error(path.string() + ":" + std::to_string(number) + ": " + e.what());
        }
    }
    if (stream.bad()) throw std::runtime_error("cannot read config: " + path.string());
    return config;
}

void write_png(int fd, const std::vector<unsigned char>& png) {
    size_t offset = 0;
    while (offset < png.size()) {
        const auto count = write(fd, png.data() + offset, png.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw std::runtime_error(std::string("cannot write PNG: ") + std::strerror(errno));
        offset += count;
    }
}

fs::path save_png(fs::path path, const fs::path& directory, const std::vector<unsigned char>& png) {
    const bool automatic = path.empty();
    if (automatic) {
        fs::create_directories(directory);
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        if (!localtime_r(&now, &local)) throw std::runtime_error("cannot determine current time");
        char timestamp[32]{};
        std::strftime(timestamp, sizeof(timestamp), "shotline-%Y%m%d-%H%M%S", &local);
        path = directory / (std::string(timestamp) + ".png");
    }
    std::string pattern = (path.parent_path() / ".shotline-XXXXXX").string();
    int fd = mkstemp(pattern.data());
    if (fd < 0) throw std::runtime_error("cannot create file for " + path.string() + ": " + std::strerror(errno));
    try {
        write_png(fd, png);
        const int close_status = close(fd);
        fd = -1;
        if (close_status != 0) throw std::runtime_error(std::strerror(errno));
        auto candidate = path;
        for (int suffix = 1; link(pattern.c_str(), candidate.c_str()) != 0; ++suffix) {
            if (errno != EEXIST || !automatic || suffix > 1000)
                throw std::runtime_error("cannot save " + candidate.string() + ": " + std::strerror(errno));
            candidate = path.parent_path() / (path.stem().string() + "-" + std::to_string(suffix) + ".png");
        }
        unlink(pattern.c_str());
        return candidate;
    } catch (...) {
        if (fd >= 0) close(fd);
        unlink(pattern.c_str());
        throw;
    }
}

ExportFeedback export_image(Image& image, ExportAction action, const Options& options,
                            const Config& config, const Display& display) {
    auto destination = options.destination.value_or(Destination::file);
    if (action == ExportAction::copy) destination = Destination::clipboard;
    if (action == ExportAction::save) destination = Destination::file;
    auto png = image.encode();
    switch (destination) {
        case Destination::clipboard:
            if (!display.clipboard || !display.seat)
                throw std::runtime_error("Wayland clipboard data control is unavailable");
            copy_png(png, wl_display_get_fd(display.connection));
            return {"Copied to clipboard", {}};
        case Destination::stdout_png:
            write_png(STDOUT_FILENO, png);
            return {};
        case Destination::file: {
            const auto path = save_png(options.output_path, config.save_dir, png).string();
            std::cout << path << std::endl;
            const char* home = std::getenv("HOME");
            if (home && *home) {
                const auto prefix = (fs::path(home) / "").string();
                if (path.starts_with(prefix)) return {"Screenshot saved", "~/" + path.substr(prefix.size())};
            }
            return {"Screenshot saved", path};
        }
    }
    throw std::logic_error("unknown export destination");
}

int run(int argc, char** argv) {
    const auto options = parse(argc, argv);
    if (options.help) { std::cout << help; return 0; }
    if (options.version) { std::cout << "shotline 0.3.0\n"; return 0; }
    if (options.list) {
        Display display;
        for (const auto& out : display.outputs)
            if (out->connected) std::cout << out->name << '\n';
        return 0;
    }
    const auto config = load_config(options.config_path);
    Display display;
    auto& output = display.output(options.monitor);
    auto image = capture_monitor(display, output);
    if (options.region) {
        const bool exported = select_region(display, output, image, options.edit, config.accent,
            [&](Image& selection, ExportAction action) {
                return export_image(selection, action, options, config, display);
            });
        return exported ? 0 : 3;
    }
    export_image(image, ExportAction::default_destination, options, config, display);
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    try { return run(argc, argv); }
    catch (const UsageError& e) { std::cerr << "shotline: " << e.what() << '\n'; return 2; }
    catch (const std::exception& e) { std::cerr << "shotline: " << e.what() << '\n'; return 1; }
}
