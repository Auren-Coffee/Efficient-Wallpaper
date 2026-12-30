# vwall

Looping MP4 wallpaper for Wayland. Hardware decode on the AMD iGPU (VA-API),
zero-copy DMA-BUF to the compositor, capped at 30 fps.

    vwall /path/to/video.mp4

## Supported

- MP4 files with H.264 or HEVC video. Audio is ignored.
- Compositors with wlr-layer-shell: Hyprland, Sway, river, niri, KDE Plasma.
  GNOME is not supported.
- One monitor (the compositor chooses it).

## Runtime packages

FFmpeg is not needed to run vwall. The MP4 reader and the H.264/HEVC decode
code are built into the binary. It needs only libva, libdrm and the Mesa driver:

- Arch: `libva libdrm mesa` (older Mesa packaging also needs `libva-mesa-driver`)
- Ubuntu 24.04: `libva2 libva-drm2 libdrm2 mesa-va-drivers`

The binary is built on Ubuntu 24.04, so it needs glibc 2.39 or newer.

## Best input

(The `ffmpeg` command below is only for converting a file once, on any machine.)

Re-encode once to 30 fps H.264 at your screen resolution. A 60 fps source is
decoded in full even though only 30 fps are shown.

    ffmpeg -i in.mp4 -an -vf "fps=30,scale=1920:-2" -c:v libx264 -profile:v high \
      -pix_fmt yuv420p -crf 20 -movflags +faststart wallpaper.mp4

## Measure

    pidstat -p $(pidof vwall) 1      # CPU
    ps -o rss= -p $(pidof vwall)     # RAM in KiB
