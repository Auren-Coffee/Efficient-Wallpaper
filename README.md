# vwall

Looping H.264 MP4 wallpaper for Wayland. It accepts only `.mp4` files with
8-bit H.264 (`yuv420p` / NV12) video, up to 10 seconds. Hardware decode on the
AMD GPU (VA-API), zero-copy DMA-BUF to the compositor, capped at 30 presented
frames per second.

    vwall /path/to/video.mp4

## Supported

- `.mp4` files only, containing 8-bit H.264 (`yuv420p`) video, up to 10 seconds. Audio and other tracks are ignored.
- The display rate is capped at 30 fps. Higher-rate sources still need to be decoded before frames can be dropped, so 30 fps input minimizes decoder and GPU work.
- Compositors with wlr-layer-shell: Hyprland, Sway, river, niri, KDE Plasma.
  GNOME is not supported.
- One monitor (the compositor chooses it).

## Runtime packages

FFmpeg is not needed to run vwall. The MP4 reader and the H.264 decode
code are built into the binary. It needs only libva, libdrm and the Mesa driver:

- Arch: `libva libdrm mesa` (older Mesa packaging also needs `libva-mesa-driver`)
- Ubuntu 24.04: `libva2 libva-drm2 libdrm2 mesa-va-drivers`

The binary is built on Ubuntu 24.04, so it needs glibc 2.39 or newer.

## Best input

(The `ffmpeg` command below is only for converting a file once, on any machine.)

For the lowest ongoing decode and GPU cost, re-encode once to 30 fps 8-bit
H.264 at your screen resolution (max 10 s):

    ffmpeg -i in.mp4 -t 10 -an -vf "fps=30,scale=1920:-2" -c:v libx264 -profile:v high \
      -pix_fmt yuv420p -crf 20 -x264-params ref=1:bframes=0 -movflags +faststart wallpaper.mp4

One reference frame and no B-frames let the decoder keep far fewer frames in
GPU memory. The file gets somewhat larger at the same quality.

## Measure

    grep -E '^(Rss|Pss|Private_Dirty)' /proc/$(pidof vwall)/smaps_rollup
    grep -E 'drm-(memory|resident)' /proc/$(pidof vwall)/fdinfo/* | sort -u   # GPU memory

    pidstat -p $(pidof vwall) 1      # CPU
    ps -o rss= -p $(pidof vwall)     # RAM in KiB
