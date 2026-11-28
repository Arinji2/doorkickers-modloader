# Changelog

## [2.0.1] - 2026-11-28 (plugin API 3)
- Added some symbols that were missed in the first pass. 

## [2.0.0] - 2026-11-28 (plugin API 3)
- Add custom made symbol pack to find function names. As of 1.13 the .pdb file is not shipped anymore (just... why). We're now shipping our own symbol pack. Any updates will break this and require a new version. The release zip includes the pack for Door Kickers 2 1.13 (build `332BF417E2BD472FA46492480FD58C44-1`, 2026-11-28): copy it into the game folder with the two DLLs.
- Add bespoke initialization for imGUI. On 1.13 the Modloader button, plugins' Esc-menu and HUD buttons, plugins' ImGui windows, `FRAME`, tasks and `STATE_CHANGED` work again. The game now initializes ImGui only in dev mode (again, why), and the loader's frame tick runs inside `ImGui::Render`, so the loader initializes ImGui itself (dev mode stays off), once the game has loaded its fonts.
- API calls are attributed to the right plugin even when the compiler turns them into tail calls (e.g. a task or event callback that ends with `EnableHook`). Before, such calls counted as the loader's own: hooks didn't toggle, and a crash could switch off the loader's hooks. Calls the loader can't attribute to a plugin are now refused and logged.

## [1.2.0] - 2026-10-23 (plugin API 3)
- Added API for adding mod data to replay files. So, if you turn lasers on in-mission, for example, the same actions will play back during the replay.
- Added string showing the Modloader version to the main menu.

## [1.1.0] - 2026-10-18 (plugin API 2)
- Added API for adding buttons to the bottom-right of the ESC menu so plugins don't fight for spots.
- Removed option to disallow mods on the starting prompt as that was a bit confusing for players and generally undercooked. Now you can either abort the game launch or allow the mods the first time it pops up; remove the mod if you don't want to use it.

## [1.0.1] - 2026-10-05 (plugin API 1)
- Change NATIVE MODS to MODLOADER in the main menu to avoid (further) confusion.

## [1.0.0] - 2026-10-04 (plugin API 1)
- First release.
