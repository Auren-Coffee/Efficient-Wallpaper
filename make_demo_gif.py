from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent
SOURCE = ROOT / "assets" / "recording.mp4"
OUTPUT = ROOT / "assets" / "demo.gif"
README = ROOT / "README.md"

def run(command):
    result = subprocess.run(
        command,
        capture_output=True,
        text=True
    )
    if result.returncode:
        print(result.stderr)
        raise RuntimeError("Command failed.")
    return result.stdout.strip()

def main():
    for tool in ("ffmpeg", "ffprobe"):
        if not shutil.which(tool):
            sys.exit(f"{tool} is required. Install FFmpeg first.")

    if not SOURCE.is_file():
        sys.exit(f"Missing source video: {SOURCE}")

    if not README.is_file():
        sys.exit("README.md not found.")

    # Read original video information.
    info = run([
        "ffprobe", "-v", "error",
        "-select_streams", "v:0",
        "-show_entries", "stream=width,height",
        "-of", "csv=s=x:p=0",
        str(SOURCE)
    ])

    duration = run([
        "ffprobe", "-v", "error",
        "-show_entries", "format=duration",
        "-of", "default=noprint_wrappers=1:nokey=1",
        str(SOURCE)
    ])

    print(f"Original resolution: {info}")
    print(f"Video duration: {float(duration):.2f} seconds")

    # Preserve original aspect ratio and resolution up to 960px wide.
    # Reduce frame rate and color count to keep the GIF manageable.
    filters = (
        "[0:v]"
        "fps=12,"
        "scale='min(960,iw)':-1:flags=lanczos,"
        "split[a][b];"
        "[a]palettegen=max_colors=192:stats_mode=diff[p];"
        "[b][p]paletteuse=dither=sierra2_4a"
    )

    print("\nGenerating optimized GIF...")

    run([
        "ffmpeg", "-y",
        "-i", str(SOURCE),
        "-filter_complex", filters,
        "-loop", "0",
        "-an",
        str(OUTPUT)
    ])

    # Optional additional optimization using gifsicle.
    if shutil.which("gifsicle"):
        print("Applying additional GIF optimization...")

        with tempfile.NamedTemporaryFile(
            suffix=".gif",
            dir=OUTPUT.parent,
            delete=False
        ) as temp:
            optimized = Path(temp.name)

        try:
            run([
                "gifsicle", "-O3",
                str(OUTPUT),
                "-o", str(optimized)
            ])
            optimized.replace(OUTPUT)
        finally:
            if optimized.exists():
                optimized.unlink()

    # Replace only the Demo section in README.
    readme = README.read_text(encoding="utf-8")

    start = readme.find("## Demo")
    end = readme.find("## Features", start + 1)

    if start == -1 or end == -1:
        sys.exit("Could not locate Demo and Features sections.")

    demo_section = """## Demo

<p align="center">
  <img
    src="assets/demo.gif"
    alt="Efficient Wallpaper demonstration"
    width="800"
  >
</p>

<p align="center">
  <a href="assets/recording.mp4">Download the original MP4 demo</a>
</p>

> The GIF is demonstration footage only. It is not installed as the default wallpaper.

"""

    updated = readme[:start] + demo_section + readme[end:]
    README.write_text(updated, encoding="utf-8")

    source_size = SOURCE.stat().st_size
    gif_size = OUTPUT.stat().st_size

    print("\nFinished successfully.")
    print(f"GIF: {OUTPUT}")
    print(f"GIF size: {gif_size / 1024 / 1024:.2f} MB")
    print(f"Original MP4 size: {source_size / 1024 / 1024:.2f} MB")
    print(f"README updated: {README}")

    if gif_size > source_size:
        print(
            "\nWARNING: The GIF is larger than the original MP4. "
            "Consider lowering FPS or maximum width."
        )

    print("\nYour actual wallpaper.mp4 was not modified.")

if __name__ == "__main__":
    main()
