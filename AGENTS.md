# Working on Racing Dynamite 3DS

## Intent
This project follows https://srcmd.org, with the Markdown in `src/md`.
Read [src/md/README.md](src/md/README.md) first before working on 3DS code under `src/`. Update the relevant `src/md/` file (and the `## File Index` in `src/md/README.md` when adding or removing files) alongside code when intent, design decisions, or subtleties change.

## Rules
- **Keep `upstream/` untouched**: All 3DS-specific code lives outside `upstream/` (`src/`, root `CMakeLists.txt`, `dev`, `docs/`). Never leave local edits inside `upstream/`; push any needed core portability fixes to `F1r3f0x/RacingDynamite` and pull them with `./dev update-upstream`.
- **3DS hardware & memory discipline**: Target both **Old 3DS** (268 MHz ARM11, ~64 MB app RAM) and **New 3DS** (804 MHz + L2 cache via `osSetSpeedupEnable(true)`, ~124 MB app RAM). Always heap-allocate `rd::EngineContext` (`std::make_unique`), export `__stacksize__` >= `512 * 1024`, preserve core math/aliasing flags (`-fsigned-char -fwrapv -ffp-contract=off -fno-fast-math -fno-strict-aliasing`), and handle missing `data/` or `dspfirm.cdc` gracefully without crashing.
- **Build & Verification**: Run 3DS builds through `./dev` using Podman (`docker.io/devkitpro/devkitarm:20260610`) and `./dev test-host` for host CTest verification. Test 3DS changes on real hardware (`3dslink` / SD card) or Azahar/Citra as appropriate.
- **Git Hygiene**: Stage explicit files only; keep `build/`, `.editor-sdk/`, `*.3dsx`, `*.elf`, `*.smdh`, `*.map`, logs, and retail game assets outside Git.
- **Docs & Roadmap Maintenance**: Follow [docs/architecture.md](docs/architecture.md) for design decisions. Whenever phases progress or architecture, commands, controls, or project scope change, update `docs/` (including [docs/architecture.md](docs/architecture.md)), [docs/roadmap.md](docs/roadmap.md), and [README.md](README.md) in the same commit.
