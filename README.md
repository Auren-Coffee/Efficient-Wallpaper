# SwayMusic

A small music player that shows up inside `swaync-client -t`.
FFmpeg decodes (your system libraries, nothing bundled), ALSA plays.

## Install

```sh
tar xf swaymusic.tar.gz && cd swaymusic
./install.sh           # or: ./install.sh --hifi
```

Then open any song from your file manager and run `swaync-client -t`.

Undo with `./install.sh --remove`.

## What you get in the panel

- Full square cover as the card: embedded picture, else `cover/folder/front/album.(jpg|png|webp)`
- Title and artist
- Live progress line with time (updates while the panel is open)
- Previous, play/pause, next: walks the current folder in natural order
- -10 s and +10 s on the outer buttons. These are SwayNC's shuffle and repeat buttons
  restyled, so another music app with shuffle/repeat would show the same icons

The card disappears when you run `swaymusic quit`, or 10 minutes after the folder ends.

## Audio quality

- FLAC goes to ALSA at its own rate and bit depth, without resampling or volume scaling
- The default device goes through PipeWire, so your volume slider keeps working.
  PipeWire may resample to 48 kHz; `--hifi` lets it follow the song's rate
  (then `systemctl --user restart pipewire pipewire-pulse`)
- Direct to hardware (bit-perfect): find the card with `aplay -l`, then use
  `Exec=env SWAYMUSIC_DEVICE=hw:0,0 /home/YOU/.local/bin/swaymusic %f`
  in `~/.local/share/applications/swaymusic.desktop`.
  While it plays, other apps can't use that card and the volume slider has no effect.
  If the card is busy, the player falls back to the default device
- More than two channels are mixed down to stereo

## Commands (for Hyprland keybinds)

```sh
swaymusic toggle | next | prev | quit
swaymusic seek 500   # 0-1000
SWAYMUSIC_DEBUG=1 swaymusic song.flac   # print the output format
```

`SWAYMUSIC_NO_BAR=1` hides the text progress line.

## Manual SwayNC setup

Only needed if the installer can't parse your `config.json`.
Add `"mpris"` to `widgets`, and this to `widget-config`:

```json
"mpris": { "show-album-art": "never" }
```

Append `swaymusic.css` to `~/.config/swaync/style.css`, and copy both `.svg` icons next to it.

## Rebuild from source

```sh
gcc -std=c11 -O2 swaymusic.c -o swaymusic $(pkg-config --cflags --libs \
  libavformat libavcodec libswresample libavutil alsa gio-unix-2.0) -pthread -lm
```
