# Shotline

Shotline is a Wayland-native screenshot utility for Hyprland. Press a hotkey to capture, resize, annotate, and share a region, or pipe a monitor capture from the terminal. Capture, editing, and clipboard transfer all run in one executable.

![Shotline demo showing region selection, resize, an arrow annotation, and save confirmation](docs/demo.gif)

## Try the release

Download `shotline-v0.1.2-linux-x86_64.tar.gz` from the repository’s Releases page, then unpack it and run Shotline on Hyprland.

```sh
tar -xzf shotline-v0.1.2-linux-x86_64.tar.gz
cd shotline-v0.1.2-linux-x86_64
./shotline region
./shotline monitor --stdout > capture.png
```

The download is a dynamically linked Linux x86-64 build for current Arch and compatible distributions. On Arch, the runtime packages are `wayland cairo libxkbcommon gcc-libs ttf-dejavu`. For older distributions, build locally if the binary requires newer system libraries.

To install the downloaded binary for your user, run `install -Dm755 shotline "$HOME/.local/bin/shotline"`.

## Build from source

You need Linux, a C++20 compiler, Make, pkg-config, Wayland client development files and scanner, wayland-protocols, Cairo, and xkbcommon. The source build uses the Wayland protocol XML for image capture, data control, and cursor shape. Cairo uses an installed sans-serif font for the editor.

Install the build dependencies on Arch Linux.

```sh
sudo pacman -S --needed base-devel wayland wayland-protocols cairo libxkbcommon ttf-dejavu
```

```sh
make -j
./build/shotline region
./build/shotline monitor --copy
./build/shotline monitor --stdout > capture.png
./build/shotline monitor --output capture.png
./build/shotline monitors
./build/shotline region --monitor eDP-1 --stdout > region.png
```

Run `make install PREFIX="$HOME/.local"` to install for your user. No config file is required.

## Development checks

Run `make -j check` to build Shotline and check CLI help, version, errors, and
config handling. This check uses temporary directories and runs without a
Wayland session.

From a Wayland desktop, run `make check-hyprland` to test the region editor.
Install Hyprland with Lua config support, Python 3, `swaybg`, `wtype`, and FFmpeg
in addition to the build dependencies. The check starts nested Hyprland with
a virtual output, a private Wayland socket, and temporary files. It verifies
exact crop dimensions, redacted pixels, and that a failed save preserves the
region and redaction so you can retry.

## Hyprland Lua

Put `~/.local/bin` on the PATH seen by Hyprland, or use the executable’s absolute path in your binds. Add the bindings you want to your Lua config.

```lua
hl.bind("Print", hl.dsp.exec_cmd("shotline region"))
hl.bind("SHIFT + Print", hl.dsp.exec_cmd("shotline monitor --copy"))
```

## Region editor

Drag to select an area on one monitor. Drag the selection's edges or corners to resize it. Choose **Move** and drag inside the selection to reposition it. Drag from outside the selection to start a fresh one.

Move and resize keep annotations anchored to the screenshot pixels they cover. A fresh selection clears the previous markup. The toolbar offers arrow, rectangle, freehand, solid redaction, undo, copy, and save.

| Shortcut | Action |
| --- | --- |
| `1`–`4` | Arrow, rectangle, pen, redaction |
| `M` | Move the selection by dragging inside it |
| `Ctrl+Z` | Undo |
| `R` | Start a new selection |
| `Ctrl+C` | Copy |
| `Ctrl+S` | Save |
| `Enter` | Confirm the selected CLI destination, or save by default |
| `Esc` | Cancel |

A region command with an explicit output flag exports immediately after selection. Add `--edit` to keep the toolbar open and use Enter to confirm that destination. The toolbar's Copy and Save buttons always perform the named action. Saved and copied PNGs contain the cropped pixels and flattened markup. Solid redaction replaces the covered pixels.

The editor shows the save location or confirms clipboard copy before closing. If export fails, the editor keeps the selection and annotations open so you can retry or choose another output. Quick captures with an explicit output flag exit with an error on failure.

## Config and scripting

Optional config lives at `${XDG_CONFIG_HOME:-~/.config}/shotline/config`. Set another path with `--config PATH`.

```ini
save_dir = ~/Pictures/Screenshots
accent = #61DEBD
```

The directory controls automatic saves, and the accent controls the toolbar and markup color. An explicit `--output PATH` overrides the automatic location. Shotline preserves existing files. It prints the new path after a file save and emits only PNG bytes with `--stdout`. The default monitor is the first output advertised by Wayland. Pass `--monitor NAME` for a stable target in scripts.

Exit statuses are 0 for success, 1 for capture or output failure, 2 for invalid arguments, and 3 for UI cancellation.

## Compatibility

Built and installed from source in a clean Arch Linux userspace and tested against Hyprland 0.57.2. Shotline detects the compositor protocols at runtime. Capture needs `ext-image-copy-capture-v1` and the output image capture source. The overlay needs layer shell and viewporter. Clipboard export uses `ext-data-control-v1` and keeps a small process alive to serve the PNG after the capture command closes. It exits when the compositor replaces the clipboard selection or disconnects.

V1 covers one selected monitor or a region within it. Hyprland is the tested compositor.

## License

Shotline is available under the [MIT License](LICENSE). The [third-party notices](THIRD_PARTY_NOTICES) cover the Wayland protocol bindings.
