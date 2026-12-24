# FirstPersonHeadShadow (SKSE plugin)

Companion for Improved Camera SE (Skyrim SE/AE). Improved Camera hides the player's head in first person by scaling the
head bone to almost zero, which also removes the head from the shadow. With this plugin the head stays full size
(`bEnableHead=1` in the camera profile): the plugin only skips the head shapes in the main view and leaves the shadow
passes untouched, so the shadow keeps head, hair, helmet, horns and masks.

How: vtable hook of `BSLightingShaderProperty` / `BSEffectShaderProperty::GetRenderPasses` (0x2A). Shadow maps use another
function (0x2B). Settings: `SKSE/Plugins/FirstPersonHeadShadow.ini`.

Build: `python tools/fetch_dependencies.py`, `cmake -S . -B build -A x64`, `cmake --build build --config Release`.
GitHub Actions builds on push to `main` and publishes the DLL/PDB to the `dist` branch.

Dependency setup follows Wingflight 0.4.5 (GPL-3.0-or-later). License: GPL-3.0-or-later.

Add-on shadows: animated armour parts with their own fade node (e.g. animated wings) are moved to the first person model
by the engine, which marks them `kAlwaysDraw` and never removes the mark, so they lose their main shadow. The plugin
removes the mark (`FixAddonShadow`). In first person it hangs the part on the same bone of the body, so it casts a
shadow there too (`FixAddonShadowFirstPerson`).
