# Shotline

Shotline is a Wayland-native screenshot utility for Hyprland. Press a hotkey to capture, resize, annotate, and share a region, or pipe a monitor capture from the terminal. Capture, editing, and clipboard transfer all run in one executable.

![Shotline selecting a region in Alacritty, choosing a color, adding a 2× Zoom callout to a Lua error, and saving the screenshot](docs/alacritty-demo.gif)

[Download the Alacritty demo (MP4)](docs/demo.mp4?raw=true)

For a bug report, press **Print** with the Hyprland binding below and drag
a crop. Use **Steps** (`6`) to number the relevant UI, **Zoom** (`5`) to
enlarge a detail, and **Redact** (`4`) to cover private information. Press
**Ctrl+C** to copy the result and **Ctrl+V** in a GitHub issue to attach it.

## Try the release

Download `shotline-v0.3.0-linux-x86_64.tar.gz` from the [v0.3.0 release](https://github.com/IvanKosk0v/shotline/releases/tag/v0.3.0), then unpack it and run Shotline on Hyprland.

```sh
tar -xzf shotline-v0.3.0-linux-x86_64.tar.gz
cd shotline-v0.3.0-linux-x86_64
./shotline region
./shotline monitor --stdout > capture.png
```

The download is a dynamically linked Linux x86-64 build for current Arch and compatible distributions. On Arch, the runtime packages are `wayland cairo libxkbcommon gcc-libs ttf-dejavu`. For older distributions, build locally if the binary requires newer system libraries.

To install the downloaded build with the launcher, icon, and man page, run:

```sh
install -Dm755 shotline "$HOME/.local/bin/shotline"
mkdir -p "$HOME/.local/share"
cp -R share/. "$HOME/.local/share/"
```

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

Run `make install PREFIX="$HOME/.local"` to install for your user. The install
adds a Shotline launcher entry and icon, plus the `man shotline` manual.
Open **Shotline** in Noctalia or another application launcher to start
the region editor. Launchers that support desktop actions can also run
**Copy Monitor Screenshot**. Ensure the launcher inherits a `PATH` that
includes `$HOME/.local/bin`. No config file is required.

## Development checks

Run `make -j check` to build Shotline and check CLI help, version, errors, and
config handling. This check uses temporary directories and runs without a
Wayland session.

From a Wayland desktop, run `make check-hyprland` to test the region editor.
Install Hyprland with Lua config support, Python 3, `swaybg`, `wtype`, `wl-paste`, and FFmpeg
in addition to the build dependencies. The check starts nested Hyprland with
a virtual output, a private Wayland socket, and a synthetic desktop. It checks
crop dimensions, exact 2× inset pixels, annotation colors, the Zoom icon,
redaction, undo, draft cancellation, crop changes, save retry, stdout, and
clipboard persistence. It also checks label editing, pin resizing, and
recovery from a pin allocation failure. It tests PNG and file drops with
a private Wayland receiver, verifies temporary file cleanup, and checks inset
geometry, numbered markers, and text pixels on a rotated output at fractional scale.

## Hyprland Lua

Put `~/.local/bin` on the PATH seen by Hyprland, or use the executable’s absolute path in your binds. Add the bindings you want to your Lua config.

```lua
hl.bind("Print", hl.dsp.exec_cmd("shotline region"))
hl.bind("SHIFT + Print", hl.dsp.exec_cmd("shotline monitor --copy"))
```

## Region editor

Drag to select an area on one monitor. Drag the selection's edges or corners to resize it. Choose **Move** and drag inside the selection to reposition it. Drag from outside the selection to start a fresh one.

Move and resize keep annotations anchored to the screenshot pixels they cover. A fresh selection clears the previous markup.

Open **Color** and choose a swatch for your next arrow, rectangle, pen stroke,
Zoom callout, step marker, or text label. Existing annotations keep their colors. The first swatch
uses the configured accent. Solid redaction stays black.

Choose **Zoom** or press `5`, drag around a detail, then click inside the crop
to place the 2× inset. The preview follows the pointer and snaps to a position
that fits without covering the source. If the inset is too big, drag a smaller
detail. Each placed callout can be undone in one step. Move or resize the crop
to include both the detail and inset whenever you want the callout to appear.
Redactions of the source appear in the inset even if added after placement.

Choose **Steps** or press `6`, then click inside the crop to place markers
starting at **1**. Each click uses the next number. Undoing a marker makes
its number available again. A fresh selection restarts the numbering.

Choose **Text** or press `7`. Click inside the crop to start a single-line
label, or click an existing label where you want to edit it. Move the cursor
with Left, Right, Home or End. Use Backspace or Delete to erase characters
and Ctrl+A to select the whole line. Enter commits the change and keeps the
editor open. Clear the line and press Enter to remove the label. Esc discards
the draft. Ctrl+Z and **Undo** undo typing while editing a label and undo
committed changes after you leave the draft.

Choose **Pin** to show the annotated crop above other windows on the capture
monitor. It opens at half size, capped at 35% of the monitor's width and
height. Hover over the image to reveal its controls. Drag the four-way
arrow to move the pin. Click the square or double-click the move handle to
switch between compact and original size. Click × to close the pin.

Click the pencil to reopen the original screenshot with its crop, editable
markup, color and undo history. Choose **Pin** again to update it in place
at the same size setting. Esc dismisses an active draft or picker first.
Leaving the reopened editor with Esc restores the unchanged pin. Copy and
Save close the session on success. If pinning or exporting fails, the editor
keeps your work available for retry.

Drag the upload arrow or the screenshot into a chat, browser, or file manager. The preview is
small, but the drop contains the full-resolution PNG with committed edits
and redactions. Shotline offers both PNG data and a file link. For file
drops, it creates a private PNG in `/tmp` on demand and removes it about
a minute after the drop. The clipboard and normal save directory stay
untouched. A confirmed transfer closes the pin. Cancelled, rejected or
failed transfers leave it open. You can use the pin controls or try another
drop if the receiver stalls or never confirms. Some targets, including Firefox on
Hyprland, can read the attachment without confirming the drop. Check the
attachment before retrying if the pin stays open. Dragging requires
Wayland data device manager version 3.

| Shortcut | Action |
| --- | --- |
| `1`–`4` | Arrow, rectangle, pen, redaction |
| `5` | Zoom callout |
| `6` | Numbered step markers |
| `7` | Text labels |
| `M` | Move the selection by dragging inside it |
| `Ctrl+Z` | Undo |
| `R` | Start a new selection |
| `Ctrl+C` | Copy |
| `Ctrl+S` | Save |
| `Enter` | Commit a text draft, confirm the selected CLI destination, or save by default |
| `Esc` | Close the color picker, discard an unfinished callout or label, or cancel the editor |

A region command with an explicit output flag exports immediately after selection. Add `--edit` to keep the toolbar open and use Enter to confirm that destination. The toolbar's Copy and Save buttons always perform the named action. PNG exports include the cropped pixels and committed markup. Solid redaction replaces the covered pixels.

The editor shows the save location or confirms clipboard copy before closing. If export fails, the editor keeps the selection and annotations open so you can retry or choose another output. Quick captures with an explicit output flag exit with an error on failure.

## Config and scripting

Optional config lives at `${XDG_CONFIG_HOME:-~/.config}/shotline/config`. Set another path with `--config PATH`.

```ini
save_dir = ~/Pictures/Screenshots
accent = #61DEBD
```

The directory controls automatic saves, and the accent sets the toolbar accent and initial annotation color. An explicit `--output PATH` overrides the automatic location. Shotline preserves existing files. It prints the new path after a file save and emits only PNG bytes with `--stdout`. The default monitor is the first output advertised by Wayland. Pass `--monitor NAME` for a stable target in scripts.

Exit statuses are 0 for success, 1 for capture or output failure, 2 for invalid arguments, and 3 for UI cancellation.

## Compatibility

Tested on Hyprland 0.57.2. The v0.3.0 release was built and verified on Artix Linux. The maintainer verified pin drops in Discord and ChatGPT Desktop and the launcher in Noctalia Shell on their Hyprland desktop. Shotline detects the compositor protocols at runtime. Capture needs `ext-image-copy-capture-v1` and the output image capture source. The overlay needs layer shell and viewporter. Clipboard export uses `ext-data-control-v1` and keeps a small process alive to serve the PNG after the capture command closes. It exits when the compositor replaces the clipboard selection or disconnects.

V1 covers one selected monitor or a region within it. Hyprland is the tested compositor.

## License

Shotline is available under the [MIT License](LICENSE). The [third-party notices](THIRD_PARTY_NOTICES) cover the Wayland protocol bindings.

## Project website

The [Shotline website](https://ivankosk0v.github.io/shotline/) lives in `docs/`. Preview it with
`python3 -m http.server 8000 --directory docs` and open
`http://localhost:8000`.

To publish it for free from the public repository, select **Deploy from a
branch** in **Settings → Pages**, then choose **main** and **/docs**. GitHub
Pages serves the files directly. See the [GitHub Pages setup guide](https://docs.github.com/en/pages/getting-started-with-github-pages/creating-a-github-pages-site).
