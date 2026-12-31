from pathlib import Path
import re
import sys

root = Path(__file__).resolve().parent
readme = root / "README.md"

# Verify the assets referenced by the README exist.
required = [
    root / "assets/demo.gif",
    root / "assets/wallpaper.mp4",
]

for path in required:
    if not path.is_file():
        sys.exit(f"ERROR: Required file not found: {path}")

content = readme.read_text(encoding="utf-8")

# Replace the complete Demo section.
demo = """## Demo

<p align="center">
  <img
    src="assets/demo.gif"
    alt="Efficient Wallpaper demonstration"
    width="1280"
  >
</p>

> The GIF is demonstration footage only. It is not installed as the default wallpaper.

"""

content, count = re.subn(
    r"## Demo\s.*?(?=## Features)",
    demo,
    content,
    count=1,
    flags=re.DOTALL,
)

if count != 1:
    sys.exit("ERROR: Could not locate the Demo section. README was not written.")

# Correct the installer asset description.
content = content.replace(
    """- The repository archive, to install `scripts/wallpaper-toggle` and the
  committed `assets/recording.mp4` demo (installed as the default
  `wallpaper.mp4`).""",
    """- The repository archive, to install `scripts/wallpaper-toggle` and
  `assets/wallpaper.mp4` as the default wallpaper."""
)

# Clarify the distinction between the demo GIF and actual wallpaper.
content = content.replace(
    "The `assets/recording.mp4` file is only the README demonstration.",
    "The `assets/demo.gif` file is only the README demonstration and is not installed."
)

# Remove any remaining obsolete recording.mp4 references.
if "recording.mp4" in content:
    sys.exit(
        "ERROR: Obsolete recording.mp4 references remain. "
        "README was not written."
    )

readme.write_text(content, encoding="utf-8")

print("README updated successfully.")
print("Demo: assets/demo.gif")
print("Installed wallpaper: assets/wallpaper.mp4")
print("No source code or installation scripts were modified.")
