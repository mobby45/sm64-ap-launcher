# SM64 AP Launcher

Windows launcher and builder for SM64 PC ports, focused on Archipelago sm64ex.

## Use

1. Unzip into a folder **without spaces** (the existing `...\APJEUX\SM64` folder works: nothing there is overwritten).
2. Setup tab: MSYS2 folder and your own ROM. `baserom.us.z64` / `baserom.jp.z64` next to the exe are picked up automatically.
3. Build tab: pick a preset, then Install / Rebuild. Play tab: server, slot, PLAY.

Compiled source folders next to the exe are registered on first start as **protected** builds:
they can be played and checked for updates, never rebuilt. Duplicate the preset to install a separate copy.

Rebuild with the same repository, branch, region, flags and patches updates in place and only
recompiles what changed (edits in that folder are saved with `git stash`). If any of those differ, it
clones fresh and renames the previous folder to `<name>.old-<date>`, copying texture (`res`) and
DynOS packs over. Delete old folders yourself when you no longer need them.

## Data

`settings.ini` sits next to the exe. The rest is in `launcher\`: `presets\*.ini`, `profiles\`,
`cache\` (safe to delete), and `patches\` (drop `.patch` files there to get them in the patch list).
A preset with `patch_repo=<git URL>` gets a **Get online** button that downloads its patches.
Add a preset by copying an `.ini` file or using New. AP passwords are encrypted for your Windows user,
but the game receives them on its command line.

## Packs

The Packs tab adds texture packs (`.zip`, `.7z`, folder), DynOS packs and single texture replacements
(`.png` named like the original). The download entries are the `catalog\*.ini` files built into the exe.

`requires.ini` (built into the exe) lists patches that need another one, for example `item-hud-jp` needs
`jp-font-on-us` on a US build.

Put your own `launcher\\icon.ico` there to change the window and taskbar icon.

The games offered by "+ Add a game" are built into the exe (`presets\` in the source); your own are in
`launcher\\presets`.

## Build from source

Visual Studio 2022 with C++. Unzip the `Microsoft.Web.WebView2` NuGet package into
`third_party\webview2`, then:

    cmake -S . -B build-msvc -G "Visual Studio 17 2022" -A x64
    cmake --build build-msvc --config Release
    ctest --test-dir build-msvc -C Release
    cpack --config build-msvc/CPackConfig.cmake -C Release -B dist

Running the launcher needs the Edge WebView2 Runtime (included in Windows 11).

## Third-party files

`bundled/*/romhack-camera.patch` is ported from [sm64coopdx](https://github.com/coop-deluxe/sm64coopdx).
`bundled/N00byKing-archipelago/dynosAP.patch` and the files in `extras/` were not written for this
project and belong to their authors. No ROM or game build is included.
