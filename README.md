<p align="center">
  <img src="docs/logo.png" alt="Racing Dynamite 3DS" height="200" />
</p>

<p align="center">
  <a href="https://github.com/F1r3f0x/RacingDynamite-3DS/actions/workflows/release.yml"><img src="https://github.com/F1r3f0x/RacingDynamite-3DS/actions/workflows/release.yml/badge.svg?branch=master" alt="Build &amp; Release 3DS" /></a>
  <a href="https://github.com/F1r3f0x/RacingDynamite-3DS/releases"><img src="https://img.shields.io/github/v/release/F1r3f0x/RacingDynamite-3DS?include_prereleases&amp;sort=date&amp;display_name=tag" alt="Latest Release" /></a>
  <img src="https://img.shields.io/badge/platform-Nintendo%203DS-ce181e" alt="Platform: Nintendo 3DS" />
  <a href="LICENSE"><img src="https://img.shields.io/github/license/F1r3f0x/RacingDynamite-3DS" alt="License" /></a>
</p>

# Racing Dynamite 3DS

Nintendo 3DS port of *Ignition* (1997) with PICA200 hardware 3D rendering, Hor+ `400×240` widescreen, hardware Stereoscopic 3D (menus, races, pause, and results), and dual-channel `ndsp` audio, built on top of the unmodified OS-free C++20 `rd_core` engine from [F1r3f0x/RacingDynamite](https://github.com/F1r3f0x/RacingDynamite) via the `upstream/` Git submodule. Targets both **Old 3DS / 2DS** and **New 3DS / New 2DS XL** (automatic 804 MHz + L2 speedup on New 3DS).

Original retail game assets are required and are not included in this repository. Prebuilt `.3dsx` binaries and SD-card release archives are published automatically via GitHub Actions on tagged [Releases](https://github.com/F1r3f0x/RacingDynamite-3DS/releases).

It targets the original 3DS and it's currently running at locked 60 in singleplayer with 3D enabled.

See [docs/roadmap.md](docs/roadmap.md) for current phase status and exit criteria, and [docs/architecture.md](docs/architecture.md) for the full design, HAL mapping, and dual-screen plan.

## Screenshots

Tap **CAR** for live telemetry or **HUD** to move the race gauges to the touch screen. Turn signs stay on the top screen in both layouts.

| Snake Island · Live telemetry | Yodel Peaks · Touch screen HUD |
| :---: | :---: |
| ![Cars splashing through a flooded stretch of Snake Island](docs/screenshots/snake-island.png)<br>![Touch screen showing speed, gear, RPM, lap time and turbo charge](docs/screenshots/snake-island-telemetry.png) | ![A police car chasing a yellow car past a chalet on Yodel Peaks](docs/screenshots/yodel-peaks.png)<br>![Touch screen with the race timers, position, speedometer and turbo gauge](docs/screenshots/yodel-peaks-hud.png) |

<details>
<summary>Car selection and five more tracks</summary>

| Car selection | Moosejaw Falls |
| :---: | :---: |
| ![The red Coop and its performance ratings](docs/screenshots/car-selection.png) | ![Two cars lined up under the starting lights between golden fields](docs/screenshots/moosejaw-falls.png) |

| Gold Rush | Lost Ruins |
| :---: | :---: |
| ![Cars kicking up dust and leaving skid marks on a desert bend](docs/screenshots/gold-rush.png) | ![A school bus chasing two rivals along a winding jungle road](docs/screenshots/lost-ruins.png) |

| Cape Thor | Tokyo Bullet |
| :---: | :---: |
| ![Racers crossing a green field between stone walls](docs/screenshots/cape-thor.png) | ![Four vehicles racing past illuminated signs on a city street at night](docs/screenshots/tokyo-bullet.png) |

</details>

Captured in Azahar at native 3DS resolution (400×240 top screen, 320×240 touch screen).

## Building on Linux

### Prerequisites

- **Podman** (runs the cached/pulled `docker.io/devkitpro/devkitarm:20260610` image containing `devkitARM` GCC 16.1.0, `libctru`, `citro3d`, `citro2d`, `libvorbisidec`, CMake, and Ninja).
- For `./dev test-host`: native host `cmake`, `ninja`, C/C++20 compiler, `python3`, `pkg-config`, `libsndfile`, and `nlohmann_json`.

### Clone

```sh
git clone --recurse-submodules https://github.com/F1r3f0x/RacingDynamite-3DS.git
cd RacingDynamite-3DS
```

### Commands

| Command | Description |
| :--- | :--- |
| `./dev build` | Cross-compile `build/3ds/RacingDynamite.3dsx` (`.elf` + `.smdh` + `.3dsx`) inside Podman |
| `./dev build-core` | Cross-compile only `rd_core` into `build/3ds/upstream/port/librd_core.a` inside Podman |
| `./dev emu` | Build `RacingDynamite.3dsx` and launch it in Azahar (`~/Applications/azahar.AppImage`, override via `AZAHAR_BIN`) |
| `./dev send <3DS_IP> [--log]` | Build `RacingDynamite.3dsx` and send it over Wi-Fi via `3dslink` (`--log` streams live logs to `build/3ds-device.log` and `SELECT+X` / `'s'+Enter` screenshots to `build/3ds-screenshots/`) |
| `./dev logs` | Listen on TCP `17491` for live 3DS logs & screenshots without re-uploading (`build/3ds-device.log`, `build/3ds-screenshots/`) |
| `./dev test-3ds` | Build `RacingDynamite.3dsx` and run the automated Azahar smoke/regression test (saves `build/test-3ds/{report.json,*.png}`) |
| `./dev test-3ds --realtime --all-tracks` | Drive all seven tracks using normal race timing and check telemetry, audio queues and stereo captures when enabled |
| `./dev test-3ds --track 2 --realtime --debug-tab --race-ticks 600` | Open Debug on Snake Island and check the bottom screen, partial redraws and GPU wait samples |
| `./dev test-3ds --track 2 --results --race-ticks 260` | Finish without pausing, check the first Results frame, animate two rows and verify the live background |
| `./dev test-3ds --net-role host --race-ticks 150` | Run a live TCP cross-play test in Azahar against the Linux `ctr_net_peer` binary (use `--net-role join` for Linux host ↔ Azahar join) |
| `./dev test-host` | Run the upstream engine and 3DS adapter tests under ASan and UBSan in `build/host-tests/` with portable SoftExt80 |
| `./dev prepare-assets <SRC> [--azahar \| --out DIR]` | Extract and validate retail Ignition `data/` and `music/` from a GOG install, `game.gog`/ISO, or `data/` folder |
| `./dev update-upstream` | Pull the latest `master` into the `upstream/` submodule (refuses if dirty) |
| `./dev editor` | Copy `devkitARM` and `libctru` from the container into `.editor-sdk/` for IDE IntelliSense |
| `./dev clean` | Remove the `build/` directory |

## SD Card Layout & Testing

Use `./dev prepare-assets` to extract and validate retail game data (and OGG/WAV music tracks) from a GOG install folder, `game.gog`/ISO image, or existing `data/` folder:

```sh
# Populate Azahar's configured virtual SD card automatically
./dev prepare-assets "/path/to/GOG/Ignition" --azahar

# Or target a mounted 3DS SD card (or staging directory)
./dev prepare-assets "/path/to/GOG/Ignition" --out /run/media/$USER/3DS/3ds/RacingDynamite
```

Keep the source separate from the destination. The importer needs room for a temporary copy of the game data and any music it imports. It validates the staged data before switching directories. Use `--force` to drop extra files from the installed `data/` directory. If an installation is interrupted, check for `.data.previous` or `.music.previous` before retrying.

Target directory layout:

```text
sdmc:/3ds/RacingDynamite/
├── RacingDynamite.3dsx   # 3DS homebrew binary
├── data/                 # Retail Ignition data files (same as Linux build/port-assets/data/)
├── music/                # Optional track02.ogg .. track08.ogg (or .wav)
├── profile/              # IGN_WIN.BTZ + GHOSTS/*.GST (compatible with Linux/Windows), controls.cfg, network.cfg
└── debug.log             # Runtime diagnostics & memory log (previous run saved as debug.log.prev)
```

- **Audio**: Requires `sdmc:/3ds/dspfirm.cdc` (dumped from real 3DS hardware via Rosalina/DSP1) for `ndsp` SFX and music playback on both real hardware and Azahar; the app falls back to silent mode automatically if absent.
- **Testing targets**: Both real 3DS hardware (SD card or Homebrew Launcher network loader via `3dslink`) and Linux emulators (**Azahar** / **Citra**).

Settings, ghosts and control bindings use a temporary file and a recoverable backup. Leave any `.bak` files in place so the game can recover a missing save on the next launch. Check the SD card and free space if a save warning appears.

## Controls

| 3DS Input | Racing (Default — Remappable) | Menus / Pause / Results |
| :--- | :--- | :--- |
| **Circle Pad** | Analog steering (15% deadzone) | Navigate menus |
| **D-Pad** | Digital steering | Navigate menus |
| **`A`** | Accelerate | Confirm / localized `Yes` (`A`) |
| **`B`** | Brake / Reverse | Back / `No` (`B`) |
| **`R`** | Turbo boost & horn | — |
| **`L`** | Look back (rear view) | — |
| **`Y`** | Shift Up (manual gearbox) | — |
| **`X`** | Shift Down (manual gearbox) | — |
| **`START`** | Pause / Resume | Skip intro / Cancel / Back (`Esc`) |
| **`SELECT`** | Cycle camera / toggle debug overlay | Cycle results camera (`Tab`) / debug overlay |
| **`SELECT + L / R`** | Toggle Hor+ Full / 4:3 aspect and Linear / Nearest filter | Same |
| **Touch Screen** | **HUD** moves the gauges to the bottom screen. **CAR** shows live telemetry. **DBG** opens settings and **INFO** shows credits. | The main menu opens on **INFO**. **CHEATS** replaces **HUD** and **CAR** is greyed out until racing. Driver names use the 3DS keyboard. |
| **3D Depth Slider** | Live hardware Stereoscopic 3D (`GFX_LEFT` + `GFX_RIGHT`) | Stereoscopic 3D backdrop & spinning 3D cars |
| **`L + R + START + SELECT`** | Exit to Homebrew Launcher | Exit to Homebrew Launcher |

### Bottom screen

The touch screen has a four-tab sidebar on the left and a content pane on the right.

- **CHEATS / HUD** (top tab): In menus, **CHEATS** lists Ignition's cheat codes—tap any row to check or uncheck it. Codes can be combined, last until you close the game, and turning off an unlock restores the cars or tracks available through your progress. During races, this tab becomes **HUD**, moving the race gauges (timers, position, speedometer, gear, turbo, and pursuit bar) to the bottom screen while keeping turn signs, start lights, and race banners on top. While paused, the HUD stays on the top screen. (2-player **Splitscreen** and **Player 2 Options** are disabled and greyed out in the menus on 3DS.)
- **CAR**: Displays live telemetry (position, lap, speed, gear, RPM bar, current/best/total lap times, and turbo charge) while leaving the classic HUD on the top screen. **BEST** tracks your fastest completed lap in the current race, including laps driven with another tab open. This tab is greyed out outside races.
- **DBG**: Shows live performance, renderer, audio, and memory stats, with footer buttons to toggle **Aspect** (`Hor+` / `4:3`), **Filter** (`Linear` / `Near`), and **Controls** (a touch remapper with **RESET** that saves to `profile/controls.cfg`).
- **INFO**: Shows port credits and build information.

The game opens on **INFO**. Starting a race switches to **CAR** (or **HUD** if you used it in a previous race), and returning to the menus goes back to **INFO**, while **DBG** stays open across transitions. Entering a driver name opens the 3DS on-screen keyboard.

### Multiplayer (Local Wireless & Wi-Fi LAN)

**Multiplayer → Network Game** supports two modes selectable on the bottom screen (saved to `profile/network.cfg`):
- **Local Wireless (`nwm::UDS`)**: Router-free ad-hoc multiplayer between up to 8 Nintendo 3DS consoles. Choose **HOST GAME** to advertise a room, or **JOIN GAME** to scan and tap a nearby host room (no IP address needed; Wi-Fi pauses while Local Wireless is active and restores automatically on exit).
- **Wi-Fi LAN (`soc:U` TCP)**: Local-network multiplayer compatible with other 3DS consoles, Azahar, and the **Racing Dynamite PC port** (both Original and Enhanced Edition) on default TCP port `31990`, using the native 3DS numpad for host IPv4 and port entry.

While hosting or waiting in the lobby, a teal top banner on the bottom screen shows the active room channel or LAN IP:port and connected peer count.

## Documentation

- [3DS Port Roadmap & Status](docs/roadmap.md)
- [3DS Port Architecture](docs/architecture.md)
- [Module Intent (`src/md`)](src/md/README.md)
- [Upstream README](upstream/README.md)
- [Upstream `SoftExt80` Design](upstream/docs/soft_ext80.md)
- [Upstream Portable C++20 Plan](upstream/docs/portable_cpp_plan.md)

## Credits & Special Thanks

- **Nintendo 3DS Port**: [F1r3f0x](https://plabin.cl) — [GitHub](https://github.com/F1r3f0x/RacingDynamite-3DS)
- **Special Thanks**: Thank you to the original developers at **Unique Development Studios (UDS)** and **Virgin Interactive** for creating *Ignition* (1997)!

## License & Attribution

See [LICENSE](LICENSE) and [AUTHORS](AUTHORS). All original game assets and trademarks belong to their respective owners.
