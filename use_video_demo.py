from pathlib import Path
import re

ROOT = Path(__file__).resolve().parent
README = ROOT / "README.md"
GIF = ROOT / "assets" / "demo.gif"
MP4 = ROOT / "assets" / "recording.mp4"

if not README.exists():
    raise SystemExit("README.md not found.")

if not MP4.exists():
    raise SystemExit("assets/recording.mp4 not found.")

print("Paste the GitHub video attachment URL.")
print("It should look like:")
print("https://github.com/user-attachments/assets/xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx")
url = input("\nGitHub video URL: ").strip()

if not re.fullmatch(
    r"https://github\.com/user-attachments/assets/[A-Za-z0-9-]+",
    url
):
    raise SystemExit("Invalid GitHub video attachment URL.")

readme = README.read_text(encoding="utf-8")

pattern = re.compile(
    r"(?ms)^## Demo\s*\n.*?(?=^## Features\s*$)"
)

demo = f"""## Demo

<p align="center">
  {url}
</p>

<p align="center">
  <a href="assets/recording.mp4">Download the original MP4 demo</a>
</p>

> This is demonstration footage only. The actual default wallpaper is
> `assets/wallpaper.mp4`.

"""

updated, count = pattern.subn(demo, readme, count=1)

if count != 1:
    raise SystemExit(
        "Could not find the Demo section followed by Features. "
        "README was not changed."
    )

# Remove the generated GIF.
if GIF.exists():
    GIF.unlink()
    print("Removed assets/demo.gif")
else:
    print("No demo.gif found.")

README.write_text(updated, encoding="utf-8")

print("\nREADME updated successfully.")
print("Demo uses GitHub-hosted MP4 attachment.")
print("Original recording.mp4 preserved.")
print("Actual wallpaper.mp4 preserved.")
