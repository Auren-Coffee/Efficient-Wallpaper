from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parent
README = ROOT / "README.md"
INSTALLER = ROOT / "install.sh"
TOGGLE = ROOT / "scripts" / "wallpaper-toggle"

DEMO_URL = (
    "https://raw.githubusercontent.com/"
    "Auren-Coffee/Efficient-Wallpaper/main/assets/recording.mp4"
)

WALLPAPER_PATH = "~/.local/share/wallpaper/wallpaper.mp4"

def replace_section(content, heading, next_heading, replacement):
    start = content.find(heading)
    if start == -1:
        raise RuntimeError(f"Could not find README section: {heading}")

    end = content.find(next_heading, start + len(heading))
    if end == -1:
        raise RuntimeError(f"Could not find following section: {next_heading}")

    return content[:start] + replacement.rstrip() + "\n" + content[end:]


def require_file(path):
    if not path.is_file():
        raise RuntimeError(f"Required file is missing: {path}")


def main():
    for path in (README, INSTALLER, TOGGLE):
        require_file(path)

    for name in ("recording.mp4", "wallpaper.mp4"):
        require_file(ROOT / "assets" / name)

    readme = README.read_text(encoding="utf-8")

    # 1. Replace demo section.
    demo = f"""## Demo

<p align="center">
  <video src="{DEMO_URL}" controls muted playsinline width="90%">
    Your browser does not support embedded video.
  </video>
</p>

<p align="center">
  <a href="{DEMO_URL}" target="_blank">Open or download the demo recording</a>
</p>

> The demo recording is for demonstration purposes only. It is not installed as the default wallpaper.
"""
    readme = replace_section(
        readme, "## Demo", "## Features", demo
    )

    # 2. Correct installer description.
    readme = re.sub(
        r"(?m)^\s*\* The repository archive,.*$",
        "  * The repository archive, to install `scripts/wallpaper-toggle` "
        "and the actual sample wallpaper from `assets/wallpaper.mp4`. "
        "`assets/recording.mp4` is only used for the README demo.",
        readme,
        count=1,
    )

    # 3. Correct all old wallpaper paths.
    readme = readme.replace(
        "~/.local/share/efficient-wallpaper/assets/wallpaper.mp4",
        WALLPAPER_PATH,
    )

    # 4. Replace Try it section with accurate toggle instructions.
    try_it = f"""## Try it

Run the player directly:

    ~/.local/bin/wallpaper \\
      "$HOME/.local/share/wallpaper/wallpaper.mp4"

Or use the toggle script:

    ~/.local/bin/wallpaper-toggle

The toggle script checks for the exact process name `wallpaper`.
If it is already running, it sends `SIGINT` so the player can exit
cleanly. Otherwise, it launches the player with the default wallpaper.
No PID file is used.

If no default wallpaper was installed, place a compatible video at:

    {WALLPAPER_PATH}

The default wallpaper is `assets/wallpaper.mp4` from the repository.
The `assets/recording.mp4` file is only the README demonstration.
"""
    readme = replace_section(
        readme, "## Try it", "## Hyprland keybind", try_it
    )

    # 5. Correct malformed toggle path formatting in Hyprland section.
    readme = readme.replace(
        "    `~/.local/bin/wallpaper-toggle\n    `",
        "    ~/.local/bin/wallpaper-toggle",
    )

    # 6. Correct malformed memory measurement command formatting.
    readme = readme.replace(
        "    `/home/user/.local/bin/wallpaper /home/user/wallpapers/Samurai Live Wallpaper 4K ...mp4\n    `",
        "    /home/user/.local/bin/wallpaper /path/to/your/wallpaper.mp4",
    )

    # 7. Fix troubleshooting text: toggle does not accept a custom path.
    readme = re.sub(
        r"(?m)^Toggle says video is missing\s*\|.*$",
        "Toggle says video is missing  | Place a compatible file at "
        f"`{WALLPAPER_PATH}`.",
        readme,
    )

    # 8. Fix uninstall path to match the installer.
    readme = readme.replace(
        'rm -rf "$HOME/.local/share/efficient-wallpaper"',
        'rm -rf "$HOME/.local/share/wallpaper"',
    )

    # 9. Write updated README.
    README.write_text(readme, encoding="utf-8")

    # 10. Verify installer and toggle use the same default wallpaper.
    installer = INSTALLER.read_text(encoding="utf-8")
    toggle = TOGGLE.read_text(encoding="utf-8")

    checks = {
        "Installer uses wallpaper.mp4": "assets/wallpaper.mp4" in installer,
        "Installer uses correct data directory":
            '$HOME/.local/share/wallpaper' in installer,
        "Installer does not select recording.mp4":
            "assets/recording.mp4" not in installer,
        "Toggle uses correct wallpaper":
            '$HOME/.local/share/wallpaper/wallpaper.mp4' in toggle,
        "Toggle does not use a PID file": "PIDFILE" not in toggle.upper(),
    }

    print("\nRepository checks:")
    failed = False

    for description, passed in checks.items():
        print(f"[{'OK' if passed else 'FAIL'}] {description}")
        if not passed:
            failed = True

    # 11. Check shell syntax.
    for script in (INSTALLER, TOGGLE):
        result = subprocess.run(
            ["bash", "-n", str(script)],
            capture_output=True,
            text=True,
        )
        passed = result.returncode == 0
        print(f"[{'OK' if passed else 'FAIL'}] Bash syntax: {script.name}")
        if not passed:
            print(result.stderr)
            failed = True

    # 12. Verify demo and wallpaper are separate files.
    print("\nVideo assets:")
    print("[OK] Demo recording: assets/recording.mp4")
    print("[OK] Actual wallpaper: assets/wallpaper.mp4")

    if failed:
        print("\nSome checks failed. Review the messages above.")
        sys.exit(1)

    print("\nAll checks passed.")
    print("Updated: README.md")
    print("Rust source and video files were not modified.")


if __name__ == "__main__":
    main()
