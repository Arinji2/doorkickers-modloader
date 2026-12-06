# dk2ml: Door Kickers 2 Modloader
dk2ml lets mods for *Door Kickers 2: Task Force North* ship DLLs, making much more complex mods possible.

### Why?
Door Kickers 2's built-in modding is limited. I've become slightly addicted to the game but found some aspects deeply annoying, and these couldn't be fixed without external code.

### How?
The loader takes the place of `dbghelp.dll`, a DLL the game loads at startup, and forwards the game's own calls to the real one. It then connects mod DLLs to the game's code. Game functions, globals, struct fields and enums are found by name in the `DoorKickers2.pdb` the game ships with, so mods don't depend on addresses that move between game builds. When a game update ships without its matching PDB (1.13's first builds did), the loader reads the same names from a symbol pack, `dk2ml-symbols-<build>.dk2sym`, included in each release for the game builds it supports. On Linux (Steam Proton) the loader reads the PDB itself, because Wine's dbghelp loses some type information and would resolve wrong struct layouts.

The loader changes nothing about how the game plays and modifies no game files. It hooks into relevant game functions in memory and passes them to mods as events.

Mods with code (plugins) are distributed through the Steam Workshop like any other mod. Their code runs only after the player
enables the mod in the game and allows it in a permission prompt (after restart). The prompt comes back whenever the mod's code changes.

------

> [!WARNING]
> DLLs loaded through the Steam Workshop (or installed manually) are not limited to the modloader's API. **They can run any code and can make your machine vulnerable.**
>
> Reading the mod's source code **and** decompiling the shipped DLLs are good steps to take, but there's no realistic way to guarantee the quality, reliability or safety of random mod DLLs.
>
> ⚠️ **DO NOT RUN MODS FROM SOURCES YOU DO NOT TRUST.** ⚠️

> [!NOTE]
> AI was used both as an assistant in research and to generate most of the code. Claude Code, Opus 5.5.

## Installation steps (for players)
1. Download `dk2ml-loader` from [Releases](../../releases) and close the game.
2. Copy `dk2ml.dll`, `dbghelp.dll` and the `dk2ml-symbols-*.dk2sym` file(s) into the root folder of Door Kickers 2. To get there, in Steam, right-click Door Kickers 2 > Manage > Browse local files. You're looking for the folder containing the game's `.exe`.
3. Download mods that require the Modloader from the Steam Workshop.
4. Open the game, enable the mod you downloaded.
5. Manually quit the game and restart it through Steam. Restarting via the prompt in the mod page will not load DLLs.
6. You should see a Windows prompt telling you external code is being loaded. Choose Continue and play. Profit.

**Modloader screen.** The main menu gets a **Modloader** button on the bottom right, above "Send Feedback". There you'll see all the mods registered with the Modloader; they each have their own tab with settings (if they have any settings to change). 

## Loading mods
The game applies changes from the normal "Mods menu" without (actually) restarting, but mod code coming from a DLL can only load when the game starts. So:
- A plugin you disable is switched off right away. Its code stays in memory doing nothing until you quit.
- A plugin you enable starts working the next time you start the game.

The **Modloader** button shows a "!" while a change is waiting for a restart. Its screen also tells you whether each mod's code loaded (and why not), and can open the mod's Workshop page and folders.

**After a game update.** If the update ships its matching `DoorKickers2.pdb`, mods keep working. If it doesn't, the game starts without mods (`dk2ml.log` in the game folder says "no symbol pack for this build") until a loader release includes a symbol pack for that build. Then copy the new release's files over the old ones.

## Uninstalling
Delete `dk2ml.dll`, `dbghelp.dll` and `dk2ml-symbols-*.dk2sym` from the game folder (and `dk2ml.ini` and the logs, if you like). The game is back to normal. Plugins keep their settings in `%LOCALAPPDATA%\KillHouseGames\DoorKickers2\dk2ml`.

## For developers
For humans, check [docs/overview-for-humans.md](docs/overview-for-humans.md). For robots, [docs/for-agents](docs/for-agents/) should be more interesting.
There is a template project under [template](template). Also downloadable with each [release](../../releases).

## License
Overall, just don't be a dick.
MIT (see [LICENSE](LICENSE)). Includes [MinHook](https://github.com/TsudaKageyu/minhook) (BSD-2-Clause).
Door Kickers 2 is © KillHouse Games; this project isn't affiliated with them.
