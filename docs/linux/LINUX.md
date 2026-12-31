# NHL24 PC on Linux

NHL24 PC runs as a native Linux application. Wine, PowerShell and the Windows launcher are not
required. The Linux package contains the emulator, a Tk launcher, a command-line installer, a clean
portable configuration and the current NHL 24 memory patch. You must supply your own legally dumped
NHL 24 PKG.

Supported game packages:

- CUSA37933 (US) and CUSA37934 (EU)
- base game 01.00
- update 01.60

## Requirements

- x86-64 Linux on an x86-64-v3 CPU (Intel Haswell or AMD Excavator and newer)
- a Vulkan 1.3-capable GPU with current drivers
- 8 GB RAM minimum; 16 GB recommended
- about 40 GB free for the extracted game
- Python 3.8 or newer
- Tk 8.6 for the graphical launcher (`python3-tk` on Debian/Ubuntu, `tk` on Arch)
- CMake 3.24 or newer when building from source

The emulator build dependencies are the same as upstream shadPS4. Common packages are shown below.

Debian/Ubuntu:

```bash
sudo apt install build-essential clang clang-tools git cmake ninja-build libasound2-dev libpulse-dev \
  libopenal-dev libssl-dev zlib1g-dev libedit-dev libudev-dev libevdev-dev libsdl2-dev \
  libjack-dev libsndio-dev libvulkan-dev vulkan-validationlayers libpng-dev uuid-dev python3-tk
```

Ubuntu 22.04's repository contains CMake 3.22, which is too old. Install a current CMake release or
build in a newer distro/container.

Fedora:

```bash
sudo dnf install clang git cmake ninja-build alsa-lib-devel pipewire-jack-audio-connection-kit-devel \
  openal-soft-devel openssl-devel libevdev-devel systemd-devel libXext-devel libXcursor-devel \
  libXi-devel libXrandr-devel vulkan-devel vulkan-validation-layers libpng-devel libuuid-devel \
  python3-tkinter
```

Arch Linux:

```bash
sudo pacman -S base-devel clang git cmake ninja sdl2 vulkan-validation-layers libpng util-linux python tk
```

## Build

Clone all submodules, configure and build:

```bash
git clone --recursive https://github.com/HajDEO/nhl24pc.git
cd nhl24pc
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build --parallel "$(nproc)"
```

The native executable is `build/nhl24`. No additional patch is required: build the current branch
directly.

## Create a portable Linux package

From the repository root, after building:

```bash
./docs/linux/make-linux-repack.sh
```

The script creates `NHL24-PC-Linux-v<version>.tar.gz` in the current directory using only files from
this repository. To use another binary or output path:

```bash
./docs/linux/make-linux-repack.sh /path/to/nhl24 /path/to/NHL24-PC-Linux.tar.gz
```

Extract the archive somewhere writable. Keep its `nhl24`, Python scripts and `user/` directory
together.

The workflow's prebuilt artifact is named `nhl24-pc-ubuntu-24.04-x64-...` because Ubuntu 24.04 is its
binary compatibility baseline. Build from source for older distributions. `BUILD-INFO.txt` inside the
archive records the exact source commit and required glibc/libstdc++ symbol versions.

## AppImage

The workflow also produces `NHL24-PC-v<version>-x86_64.AppImage`. It contains the emulator, Python,
Tk, launchers, configuration template and game patch in one executable file. GPU drivers remain
provided by the host system.

```bash
chmod +x NHL24-PC-v0.9.5-x86_64.AppImage
./NHL24-PC-v0.9.5-x86_64.AppImage
```

The AppImage is read-only, so installed games, saves, settings and logs are kept in
`${XDG_DATA_HOME:-$HOME/.local/share}/nhl24pc`. Put that data on another drive by supplying an
absolute path:

```bash
NHL24_DATA_ROOT=/mnt/games/NHL24-PC ./NHL24-PC-v0.9.5-x86_64.AppImage
```

The same file exposes the command-line installer:

```bash
./NHL24-PC-v0.9.5-x86_64.AppImage install /path/to/base.pkg /path/to/update.pkg
./NHL24-PC-v0.9.5-x86_64.AppImage play
```

To build an AppImage after compiling `build/nhl24`, install `python3-tk`, `curl` and
`desktop-file-utils`, then run:

```bash
./docs/linux/make-linux-appimage.sh build/nhl24
```

The packager downloads pinned linuxdeploy, appimagetool and AppImage runtime releases and verifies
their published SHA-256 hashes. Like the tar package, the workflow AppImage uses Ubuntu 24.04 as its
binary compatibility baseline.

## Install and play

Graphical launcher:

```bash
./nhl24-launcher.py
```

Click **Install PKG** and select the base-game PKG. After it finishes, use the same button to install
the 01.60 update. The installer checks the package type and region and extracts updates into the
`game-UPDATE/` overlay. Click **PLAY** to start.

Command-line equivalent:

```bash
./nhl24-linux.py install /path/to/base.pkg
./nhl24-linux.py update /path/to/update.pkg
./nhl24-linux.py play
```

The command-line installer can also install both packages in one operation:

```bash
./nhl24-linux.py install /path/to/base.pkg /path/to/update.pkg
```

Other commands:

- `status` shows the installed version and patch state.
- `settings` opens the text settings menu.
- `remove-update` returns to the base game.
- `desktop` recreates application-menu and desktop shortcuts.
- `desktop --remove-wine` also removes obsolete Wine shortcuts created by older packages.
- `gamepad` connects paired Bluetooth gamepads (see below).

The graphical launcher exposes settings implemented by the current source: render resolution,
fullscreen/windowed mode, HDR, VSync, frame limit, FSR, safe readbacks, diagnostics, DualShock 4
compatible mode, Russian game text and keyboard bindings. PS4 Pro mode remains disabled because it is not stable for this title.

The portable archive places the game under `game/`, the update under `game-UPDATE/`, and
saves/configuration under `user/`. Those same folders live under the AppImage data directory described
above. The first launch can stutter or remain black for several minutes while shaders compile.

Logs are stored in `user/log/`:

- `shad_log.txt` is the emulator log.
- `linux_run.log` captures launcher output.
- `extract.log` and `install-gui.log` cover package installation.

## Gamepads (DualShock 4 over Bluetooth)

1. Kernel: `CONFIG_UHID`, `CONFIG_BT_HIDP` and `CONFIG_HID_SONY` (or `CONFIG_HID_PLAYSTATION`).
2. BlueZ: `sudo systemctl enable --now bluetooth`.
3. Access for SDL (gyro, touchpad, light bar): Gentoo `games-util/game-device-udev-rules`,
   other distros `steam-devices`.
4. Pair once: hold **Share + PS** until the light bar double-flashes fast, then

   ```bash
   bluetoothctl --timeout 40 scan bredr          # find "Wireless Controller"
   bluetoothctl pair MAC && bluetoothctl trust MAC && bluetoothctl connect MAC
   ```

   For a second pad keep the scan running (`bluetoothctl scan bredr &`) while pairing it,
   otherwise BlueZ reports it as "not available".

After that, connect the pads with the launcher's **Gamepad** button or `./nhl24-linux.py gamepad`
before pressing PLAY. Both connect every paired gamepad that is not connected yet.

**Third-party DualShock 4 copies** often ignore feature-report requests (`HIDP GET_REPORT request
timed out` in `journalctl -u bluetooth`), do not reconnect with the PS button and do not work
with `hid-sony`. For them: do not load `hid-sony` (`hid-generic` takes the pad), turn it on with
Share + PS and the Gamepad button each time. The scripts start the emulator with
`SDL_JOYSTICK_HIDAPI_PS4=0` ("DualShock 4 compatible mode", on by default; also in `settings`),
otherwise SDL cannot open such a pad, and after one run without it the pad goes silent until it is
switched off. A Sony pad bound to `hid-generic` gets the same treatment automatically. With an
original pad you can turn the mode off to keep gyro and light bar control. When starting the
emulator by hand, set the variable yourself.

## Running from a source checkout

The scripts can be run directly from `docs/linux/`. They discover `build/nhl24` automatically and
seed a clean configuration from `release/user/config.json`:

```bash
./docs/linux/nhl24-launcher.py
```

In this development layout, game data and portable settings are kept beside the executable as
`build/game/`, `build/game-UPDATE/` and `build/user/`. This matches the emulator's executable-relative
lookup. For normal play, the portable archive is recommended.

## Notes

- On Wayland, install XWayland/`xrandr` if automatic display-size detection falls back to 1920x1080.
- A binary built on a newer distribution may require newer glibc/libstdc++ versions. The packaging
  script records both detected symbol-version requirements in `BUILD-INFO.txt` and prints its dynamic
  libraries.
- Do not upload or redistribute game files, PKGs, saves or shader caches.
