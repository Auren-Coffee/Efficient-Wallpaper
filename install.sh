#!/usr/bin/env bash
set -euo pipefail

REPO="Auren-Coffee/Efficient-Wallpaper"
RELEASE_TAG="v1.0.0"
BINARY_URL="https://github.com/${REPO}/releases/download/${RELEASE_TAG}/vwall-linux-x86_64.tar.gz"
SOURCE_URL="https://github.com/${REPO}/archive/refs/heads/main.tar.gz"

INSTALL_DIR="$HOME/.local/bin"
DATA_DIR="$HOME/.local/share/wallpaper"
TOGGLE_PATH="$INSTALL_DIR/wallpaper-toggle"
BINARY_PATH="$INSTALL_DIR/wallpaper"
DEFAULT_VIDEO="$DATA_DIR/wallpaper.mp4"

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

mkdir -p "$INSTALL_DIR" "$DATA_DIR"

echo "Downloading wallpaper binary..."
curl -fL "$BINARY_URL" -o "$TMP_DIR/binary.tar.gz"

echo "Extracting binary..."
mkdir -p "$TMP_DIR/binary"
tar -xzf "$TMP_DIR/binary.tar.gz" -C "$TMP_DIR/binary"

BINARY_FILE="$(find "$TMP_DIR/binary" -type f -name vwall -print -quit)"

if [[ -z "$BINARY_FILE" ]]; then
    echo "ERROR: Could not find the vwall binary in the release archive."
    exit 1
fi

install -m 755 "$BINARY_FILE" "$BINARY_PATH"

echo "Downloading project assets..."
curl -fL "$SOURCE_URL" -o "$TMP_DIR/source.tar.gz"

mkdir -p "$TMP_DIR/source"
tar -xzf "$TMP_DIR/source.tar.gz" -C "$TMP_DIR/source"

SOURCE_DIR="$(find "$TMP_DIR/source" -type f -path '*/assets/wallpaper.mp4' -print -quit)"
SOURCE_DIR="${SOURCE_DIR%/assets/wallpaper.mp4}"

if [[ -f "$SOURCE_DIR/assets/wallpaper.mp4" ]]; then
    install -m 644 "$SOURCE_DIR/assets/wallpaper.mp4" "$DEFAULT_VIDEO"
    echo "Installed actual wallpaper: $DEFAULT_VIDEO"
else
    echo "WARNING: assets/wallpaper.mp4 was not found in the source archive."
fi

cat > "$TOGGLE_PATH" <<'TOGGLE'
#!/usr/bin/env bash
set -euo pipefail

BINARY="$HOME/.local/bin/wallpaper"
VIDEO="$HOME/.local/share/wallpaper/wallpaper.mp4"

if pgrep -x wallpaper >/dev/null 2>&1; then
    pkill -INT -x wallpaper
else
    if [[ ! -x "$BINARY" ]]; then
        echo "Wallpaper binary not found: $BINARY"
        exit 1
    fi

    if [[ ! -f "$VIDEO" ]]; then
        echo "Wallpaper video not found: $VIDEO"
        exit 1
    fi

    nohup "$BINARY" "$VIDEO" >/dev/null 2>&1 &
fi
TOGGLE

chmod +x "$TOGGLE_PATH"

# Add ~/.local/bin to PATH for common shells.
for rc in "$HOME/.profile" "$HOME/.bashrc" "$HOME/.zshrc"; do
    if [[ -f "$rc" ]] && ! grep -Fq 'export PATH="$HOME/.local/bin:$PATH"' "$rc"; then
        printf '\nexport PATH="$HOME/.local/bin:$PATH"\n' >> "$rc"
    fi
done

echo
echo "Installation complete."
echo "Binary: $BINARY_PATH"
echo "Toggle script: $TOGGLE_PATH"
echo "Default wallpaper: $DEFAULT_VIDEO"
echo
echo "Add this line to your Hyprland configuration:"
echo "bind = SUPER, W, exec, $TOGGLE_PATH"
echo
echo "Then reload Hyprland with: hyprctl reload"
