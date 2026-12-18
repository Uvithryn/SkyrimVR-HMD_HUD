# Head-Locked HUD VR (Skyrim VR)

An SKSE plugin for Skyrim VR that tethers the HUD to your headset, like a fighter pilot's helmet display. It copies the game's own HUD elements, live and pixel for pixel, onto head-locked planes drawn by ImGui VR Helper, where each one can be moved, resized, styled and shown only when you want it. It also adds a vanilla-style shout meter, a breath meter and an optional crosshair, and it picks up other mods' SkyUI widgets automatically.

**Download and full description:** [Head-Locked HUD VR on Nexus Mods](https://www.nexusmods.com/skyrimspecialedition/mods/200697)

## Building

The plugin is built with [ClibDT](https://www.nexusmods.com/skyrimspecialedition/mods/154240) (xmake, MSVC 2022, C++23) against [CommonLibVR](https://github.com/alandtse/CommonLibVR) at commit `94faaed0c60eddd8347767f2d4d29a97c93bde8c`.

### With ClibDT

1. Install ClibDT, with CommonLibVR at the commit above as its CommonLib source.
2. Add this folder as a ClibDT project.
3. Build for Skyrim VR (release). The plugin, `SkyrimVR-HMD_HUD.dll`, ends up in the build folder.

### Without ClibDT

`xmake.lua` finds CommonLib through the `CLIBDT_COMMONLIB_SOURCE` environment variable. Point it at a CommonLibVR checkout (at the commit above), then:

```
set CLIBDT_COMMONLIB_SOURCE=C:\path\to\CommonLibVR
xmake f -m release --skyrim_vr=y
xmake
```

xmake fetches the other dependencies (ImGui, nlohmann/json) itself, at the versions in `xmake-requires.lock`.

### Papyrus

`src/HeadLockedHUD.psc` declares the plugin's native functions. Compile it with the Creation Kit's Papyrus compiler, against Skyrim's base scripts, to get `HeadLockedHUD.pex`.

## Layout

- `src/main.cpp`: the plugin.
- `src/HMDHUD_API.h`: the SKSE messaging interface other plugins use to add states (such as Visor Overlay's "Visor down") and custom meters.
- `src/HeadLockedHUD.psc`: Papyrus functions for custom meters.
- `src/Uvi_ImGuiVR_Settings.h`: the shared protocol that links the settings windows of ImGui VR Helper mods, and shares the grip-tap gesture between them.
- `src/IVHApi.cpp`, `extern/imgui-vr-helper/api/`: the ImGui VR Helper client API (LGPL-3.0, see its `COPYING` and `COPYING.LESSER`).
- `package/`: the mod's FOMOD installer (`fomod/`) and its optional config files (`Options/`).

## Configuration

Settings live in `Data/SKSE/Plugins/SkyrimVR-HMD_HUD/`. Every `.json` file there is loaded in alphabetical order, and later files override earlier ones (comments are allowed):

- `00_default.json`: the defaults, with every setting explained in comments. The plugin writes it from the copy built into `main.cpp`, and replaces it when the defaults version goes up.
- `10_*.json`: headset presets.
- `30_*.json`: the installer's optional settings.
- `99_user.json`: the player's changes from the in-game settings window, saved as a difference from everything before it.

Elements are matched by their `"path"`, so a file only needs the settings it changes. Other mods can ship their own file (numbered between 31 and 98) to give their widgets or meters a default place and look.

## For mod authors

`HMDHUD_API.h`, `HeadLockedHUD.psc` and `Uvi_ImGuiVR_Settings.h` are dedicated to the public domain ([CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/)): copy them into your own mod, under any license. Each file explains how to use it.

## License

Head-Locked HUD VR is free software, released under the [GNU General Public License v3.0](LICENSE).

The ImGui VR Helper client API in `extern/imgui-vr-helper/api/` is by alandtse, under the GNU Lesser General Public License v3.0. The API headers and Papyrus script listed above are CC0.

## Credits

- [alandtse](https://www.nexusmods.com/profile/alandtse), for [ImGui VR Helper](https://github.com/alandtse/imgui-vr-helper) and [CommonLibSSE-NG](https://github.com/alandtse/CommonLibSSE-NG).
- The SKSE team, for [SKSEVR](https://skse.silverlock.org/).
- [powerofthree](https://www.nexusmods.com/skyrimspecialedition/users/2148728), whose [Oxygen Meter](https://www.nexusmods.com/skyrimspecialedition/mods/57452) showed how to read the player's breath.
- [Supertron](https://www.nexusmods.com/skyrimspecialedition/users/4273180), for [ClibDT](https://www.nexusmods.com/skyrimspecialedition/mods/154240).
