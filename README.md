<h1 align="center">Efficient Wallpaper</h1>

<p align="center">
  A lightweight, looping video wallpaper for Wayland, built around AMD VA-API decoding and DMA-BUF frame sharing.
</p>

<p align="center">
  <a href="https://github.com/Auren-Coffee/Efficient-Wallpaper/releases/latest">Latest release</a>
  ·
  <a href="https://github.com/Auren-Coffee/Efficient-Wallpaper/releases/tag/v1.0.0">v1.0.0</a>
  ·
  <a href="https://github.com/Auren-Coffee/Efficient-Wallpaper/issues">Issues</a>
</p>

<p align="center">
  <a href="https://github.com/Auren-Coffee/Efficient-Wallpaper/releases/download/v1.0.0/vwall-linux-x86_64.tar.gz">
    <strong>Download prebuilt Linux x86_64 binary</strong>
  </a>
</p>

---


## Demo

<p align="center">
  <video src="https://raw.githubusercontent.com/Auren-Coffee/Efficient-Wallpaper/main/assets/recording.mp4" controls muted playsinline width="90%">
    Your browser does not support embedded video.
  </video>
</p>

<p align="center">
  <a href="https://raw.githubusercontent.com/Auren-Coffee/Efficient-Wallpaper/main/assets/recording.mp4" target="_blank">Open or download the demo recording</a>
</p>

> Add your demonstration video to the repository at `assets/recording.mp4`.
> GitHub's README renderer may not play repository-hosted video inline in every
> client. The link above remains available as a fallback.

## Features

- **Wayland wallpaper layer:** displays a looping video behind normal windows.
- **AMD hardware decoding:** uses VA-API for H.264 decoding on an AMD GPU.
- **DMA-BUF sharing:** exports decoded GPU surfaces for compositor import,
  avoiding a CPU pixel-copy path.
- **Low, bounded presentation rate:** presents at up to 30 FPS.
- **Small runtime footprint:** FFmpeg components used by the player are linked
  into the executable; a separate FFmpeg command-line installation is not
  required at runtime.
- **Simple toggle:** start or stop the wallpaper with one command or keybind.

## Quick install

The installer downloads the prebuilt `vwall` release binary and the repository's
toggle script. It installs both under your home directory; it does not require
`sudo`.

### One-line installer

```bash
curl -fsSL https://raw.githubusercontent.com/Auren-Coffee/Efficient-Wallpaper/main/install.sh | bash
```

### Download and inspect the installer first

```bash
curl -fL \
  https://raw.githubusercontent.com/Auren-Coffee/Efficient-Wallpaper/main/install.sh \
  -o install.sh

less install.sh
bash install.sh
```

The installer downloads:

- `vwall-linux-x86_64.tar.gz` from the `v1.0.0` GitHub Release.
- The repository archive, to install `scripts/wallpaper-toggle` and the
  committed `assets/recording.mp4` demo (installed as the default
  `wallpaper.mp4`).

It installs:

| File | Installation path |
|---|---|
| Player executable | `~/.local/bin/wallpaper` |
| Toggle script | `~/.local/bin/wallpaper-toggle` |
| Default wallpaper asset | `~/.local/share/efficient-wallpaper/assets/wallpaper.mp4` |

The installer adds `~/.local/bin` to common shell startup files when needed.
Open a new terminal if the command is not immediately available.

## Try it

Run the player directly:

```bash
~/.local/bin/wallpaper \
  "$HOME/.local/share/efficient-wallpaper/assets/wallpaper.mp4"
```

Or use the toggle script:

```bash
~/.local/bin/wallpaper-toggle
```

The toggle script checks for the exact process name `wallpaper`. If it is
already running, it sends `SIGINT` so the player can exit cleanly. Otherwise,
it launches the player with the default video. No PID file is used.

To use a different video:

```bash
~/.local/bin/wallpaper-toggle "/absolute/path/to/video.mp4"
```

If no default video was installed, place a compatible file at:

```text
~/.local/share/efficient-wallpaper/assets/wallpaper.mp4
```

## Hyprland keybind

The installer prints the keybind line at the end. Add it to
`~/.config/hypr/hyprland.conf`:

```ini
bind = SUPER, W, exec, /home/YOUR_USERNAME/.local/bin/wallpaper-toggle
```

Replace `YOUR_USERNAME` with your Linux username. Then reload Hyprland:

```bash
hyprctl reload
```

Press **Super + W** to toggle the wallpaper.

The toggle script is located at:

```text
~/.local/bin/wallpaper-toggle
```

You can use that exact path in any other compositor's keybinding configuration.

## Supported environment

| Component | Requirement |
|---|---|
| Operating system | Linux, Wayland session |
| GPU | AMD GPU with a working Mesa VA-API driver |
| Video container | MP4 |
| Video codec | 8-bit H.264 |
| Video duration | Up to approximately 10 seconds |
| Presentation | Up to 30 FPS |
| Compositor protocol | `wlr-layer-shell` and Linux DMA-BUF |
| Monitors | One; the compositor selects the output |
| Audio | Ignored |

Compositors with the required protocols include Hyprland, Sway, river, niri
and KDE Plasma. GNOME does not provide the required `wlr-layer-shell`
protocol and is not supported.

The player currently has no software-decoding fallback. It exits if the AMD
VA-API device or required Wayland protocols cannot be initialized.

## Runtime dependencies

FFmpeg is not needed as a separate runtime executable. The binary still
requires the system VA-API, DRM and Mesa driver libraries.

**Arch Linux**

```bash
sudo pacman -S libva libdrm mesa
```

**Ubuntu 24.04**

```bash
sudo apt update
sudo apt install libva2 libva-drm2 libdrm2 mesa-va-drivers
```

The published binary is built on Ubuntu 24.04 and requires glibc 2.39 or newer.

## Preparing a wallpaper video

For lower ongoing decode and GPU cost, prepare a silent 8-bit H.264 video at
30 FPS or less, no longer than 10 seconds, and preferably at your display's
native resolution.

Example using FFmpeg:

```bash
ffmpeg -i input.mp4 \
  -t 10 -an \
  -vf "fps=30,scale=1920:-2" \
  -c:v libx264 \
  -profile:v high \
  -pix_fmt yuv420p \
  -crf 20 \
  -x264-params ref=1:bframes=0 \
  -movflags +faststart \
  wallpaper.mp4
```

Change `1920` to the width appropriate for your display. This conversion is
performed once when preparing the video; FFmpeg is not needed by the player
at runtime.

## Memory measurement

A sample measurement from the author's system, while the wallpaper process
was running:

| Metric | Observed value |
|---|---:|
| Resident Set Size (RSS) | **25.11 MiB** |
| Proportional Set Size (PSS) | **14.13 MiB** |
| Private dirty memory | **10,940 KiB** |
| Swap | **0 KiB** |

The measurement was one sample from the process launched as:

```text
/home/user/.local/bin/wallpaper /home/user/wallpapers/Samurai Live Wallpaper 4K ...mp4
```

These values are a reference observation, not a guaranteed footprint. Actual
memory use varies with the video, driver, compositor, display resolution and
runtime state. Ordinary process RSS/PSS may not include all GPU allocations.

To inspect the running process without manually supplying a PID:

```bash
pid="$(pgrep -n -x wallpaper)" || {
  echo "Wallpaper process is not running."
  exit 1
}

grep -E '^(Rss|Pss|Private_Dirty|Swap):' "/proc/$pid/smaps_rollup"
```

If `sysstat` is installed, monitor CPU usage with:

```bash
pidstat -C wallpaper 1
```

On drivers that expose DRM memory counters through fdinfo, inspect them with:

```bash
pid="$(pgrep -n -x wallpaper)"
grep -H -E 'drm-(memory|resident)' "/proc/$pid"/fdinfo/* 2>/dev/null
```

## Build from source

The GitHub Actions workflow builds a minimal static FFmpeg configuration and
then builds the Rust executable.

Build dependencies on Ubuntu:

```bash
sudo apt update
sudo apt install -y build-essential git pkg-config nasm clang libclang-dev \
  libva-dev libdrm-dev
```

Build FFmpeg and the Rust project using the configuration in
`.github/workflows/build.yml`. Then build the executable:

```bash
PKG_CONFIG_PATH="$PWD/ffmin/lib/pkgconfig" cargo build --release
```

The executable is created at `target/release/vwall`.

## Tests and checks

Run the Rust test suite:

```bash
cargo test
```

Build the optimized executable:

```bash
cargo build --release
```

Inspect its dynamic dependencies:

```bash
ldd target/release/vwall
```

The CI workflow also checks that the executable does not depend on shared
FFmpeg libraries. Hardware playback still needs to be tested on a compatible
AMD GPU and Wayland compositor.

## Troubleshooting

| Symptom | Check |
|---|---|
| `no AMD GPU render node found` | Confirm an AMD GPU is present and `/dev/dri/renderD*` is accessible. |
| VA-API initialization fails | Check Mesa VA-API packages and `vainfo` output. |
| Missing `wlr-layer-shell` | Use a compositor that supports the required protocol. |
| DMA-BUF import or modifier error | Check GPU driver and compositor format/modifier compatibility. |
| Unsupported video profile | Re-encode to 8-bit H.264 MP4 with `yuv420p`. |
| Toggle says video is missing | Place a compatible file at the default asset path or pass a video path to the toggle script. |

## Uninstall

Stop the wallpaper first using the toggle keybind or:

```bash
pkill -INT -x wallpaper
```

Then remove the installed player, toggle script and data directory:

```bash
rm -f "$HOME/.local/bin/wallpaper" \
      "$HOME/.local/bin/wallpaper-toggle"
rm -rf "$HOME/.local/share/efficient-wallpaper"
```

This removes only the files installed by this project. It does not remove
system packages or edit your shell startup files.

## Install script

The installer is available at
[`install.sh`](https://github.com/Auren-Coffee/Efficient-Wallpaper/blob/main/install.sh).

Run it directly:

```bash
curl -fsSL https://raw.githubusercontent.com/Auren-Coffee/Efficient-Wallpaper/main/install.sh | bash
```

Or download it from the
[GitHub repository](https://github.com/Auren-Coffee/Efficient-Wallpaper)
and inspect it before running.

## License

No license file was included in the supplied project archive. Add the
project's intended license before redistributing the source or binary.
