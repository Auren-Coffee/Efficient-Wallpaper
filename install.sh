#!/usr/bin/env bash
# swaymusic installer (user-only, no root).
#   ./install.sh           install player, desktop entry, default opener, SwayNC card
#   ./install.sh --hifi    also let PipeWire follow each song's sample rate
#   ./install.sh --remove  undo
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")" && pwd)
conf=${XDG_CONFIG_HOME:-$HOME/.config}
data=${XDG_DATA_HOME:-$HOME/.local/share}
bin=$HOME/.local/bin/swaymusic
desk=$data/applications/swaymusic.desktop
ncjson=$conf/swaync/config.json
nccss=$conf/swaync/style.css
rates=$conf/pipewire/pipewire.conf.d/90-swaymusic-rates.conf
begin='/* >>> swaymusic >>> */'
end='/* <<< swaymusic <<< */'

command -v jq >/dev/null || { echo "jq is required" >&2; exit 1; }

reload() {
    update-desktop-database "$data/applications" 2>/dev/null || true
    swaync-client -R >/dev/null 2>&1 || true
    swaync-client -rs >/dev/null 2>&1 || true
}

strip_css() {
    [ -f "$nccss" ] || return 0
    local t; t=$(mktemp)
    awk -v b="$begin" -v e="$end" '$0==b{s=1} !s{print} $0==e{s=0}' "$nccss" >"$t"
    cat "$t" >"$nccss"; rm -f "$t"
}

edit_json() {   # $1 = jq program; writes through symlinked dotfiles
    local t; t=$(mktemp)
    if jq --arg bin "$bin" "$1" "$ncjson" >"$t"; then
        cat "$t" >"$ncjson"; rm -f "$t"
    else
        rm -f "$t"
        echo "Could not parse $ncjson (comments in it?). See README.md for manual setup." >&2
        return 1
    fi
}

if [ "${1:-}" = "--remove" ]; then
    "$bin" quit 2>/dev/null || true
    rm -f "$bin" "$desk" "$rates" "$conf/swaync/swaymusic-back10.svg" "$conf/swaync/swaymusic-fwd10.svg"
    if [ -f "$ncjson" ]; then
        prog='.widgets |= map(select(. != "slider#swaymusic")) | del(.["widget-config"]["slider#swaymusic"])'
        # drop the mpris widget only if we were the ones who added it
        if ! jq -e '(.widgets // []) | any(startswith("mpris"))' "$ncjson.before-swaymusic" >/dev/null 2>&1; then
            prog+=' | .widgets |= map(select(. != "mpris"))'
        fi
        # put the thumbnail setting back the way it was
        old=$(jq -c '[.["widget-config"] // {} | to_entries[] | select(.key|startswith("mpris"))
                      | {key, value: .value["show-album-art"]}]' "$ncjson.before-swaymusic" 2>/dev/null || echo '[]')
        prog+=" | reduce (${old}[]) as \$o (.; if \$o.value then .[\"widget-config\"][\$o.key][\"show-album-art\"] = \$o.value else . end)"
        prog+=' | if .["widget-config"].mpris["show-album-art"] == "never" and ('"$old"' | any(.key == "mpris" and .value == "never") | not)
                   then del(.["widget-config"].mpris["show-album-art"]) else . end'
        edit_json "$prog" || true
    fi
    strip_css
    reload
    echo "Removed. Backups of your SwayNC files end in .before-swaymusic"
    exit 0
fi

if ldd "$here/swaymusic" | grep -q 'not found'; then
    echo "Missing libraries:" >&2; ldd "$here/swaymusic" | grep 'not found' >&2; exit 1
fi

# stop a running older player, otherwise it keeps running the old code
"$bin" quit >/dev/null 2>&1 || true
install -Dm755 "$here/swaymusic" "$bin"

types='audio/flac;audio/x-flac;audio/opus;audio/x-opus+ogg;audio/ogg;audio/x-vorbis+ogg;audio/x-flac+ogg;audio/mpeg;audio/mp3;audio/mp4;audio/x-m4a;audio/aac;audio/wav;audio/x-wav;audio/vnd.wave;audio/aiff;audio/x-aiff;audio/x-ape;audio/x-wavpack;audio/x-ms-wma;audio/x-matroska;audio/x-musepack;audio/x-dsf;audio/x-tta;'
mkdir -p "$data/applications"
cat >"$desk" <<EOF
[Desktop Entry]
Type=Application
Name=SwayMusic
Comment=Play music inside the SwayNC control center
Exec="$bin" %f
Icon=audio-x-generic
Terminal=false
NoDisplay=false
Categories=AudioVideo;Audio;Player;
MimeType=$types
StartupNotify=false
EOF

if command -v xdg-mime >/dev/null; then
    IFS=';' read -ra list <<<"$types"
    for m in "${list[@]}"; do
        [ -n "$m" ] && xdg-mime default swaymusic.desktop "$m"
    done
fi

# --- SwayNC widgets ---------------------------------------------------------
mkdir -p "$conf/swaync"
if [ ! -f "$ncjson" ]; then
    cp /etc/xdg/swaync/config.json "$ncjson"
fi
[ -e "$ncjson.before-swaymusic" ] || cp "$ncjson" "$ncjson.before-swaymusic"
edit_json '
  .widgets = ((.widgets // ["title","dnd","notifications"])
    | map(select(. != "slider#swaymusic")))
  # reuse an mpris widget if present, otherwise add one
  | if any(.widgets[]; . == "mpris" or startswith("mpris#")) then . else
      .widgets |= (. as $w
        | ($w | index("volume")) as $v
        | if $v != null then $w[:$v+1] + ["mpris"] + $w[$v+1:]
          else ($w | index("notifications") // ($w|length)) as $n
               | $w[:$n] + ["mpris"] + $w[$n:] end)
    end
  | ([.widgets[] | select(startswith("mpris"))][0]) as $key
  | .["widget-config"][$key]["show-album-art"] = "never"
  # older versions added a seek slider under the card
  | del(.["widget-config"]["slider#swaymusic"])'

[ -f "$nccss" ] && [ ! -e "$nccss.before-swaymusic" ] && cp "$nccss" "$nccss.before-swaymusic"
touch "$nccss"
strip_css
install -m644 "$here/swaymusic-back10.svg" "$here/swaymusic-fwd10.svg" "$conf/swaync/"
{ echo "$begin"; cat "$here/swaymusic.css"; echo "$end"; } >>"$nccss"

if [ "${1:-}" = "--hifi" ]; then
    mkdir -p "$(dirname "$rates")"
    cat >"$rates" <<'EOF'
context.properties = {
    default.clock.allowed-rates = [ 44100 48000 88200 96000 176400 192000 ]
}
EOF
    echo "PipeWire rate switching enabled. Apply with: systemctl --user restart pipewire pipewire-pulse"
fi

reload
echo "Installed. Open any song from your file manager, then: swaync-client -t"
