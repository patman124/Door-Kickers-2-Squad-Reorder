# Door Kickers 2: Squad Reorder (Modloader version)

> This branch is the version for the [Door Kickers 2 Modloader](https://github.com/gabrweu/doorkickers-modloader) (dk2ml).
> For the standalone version, which needs no modloader, see the [`main` branch](../../tree/main).

Change the order of troopers within a squad, in game.

Hold **Ctrl**, drag a trooper's card, and drop it on another trooper **in the same squad** of the same class (or an interchangeable one, see below). The two swap places. The new order is saved to your roster right away.

It works on the squad screen. On other screens, such as mission planning, dragging a card behaves exactly as in the stock game.

Troopers normally swap only within their class, because the game groups a squad's troopers by class and classes differ in gear (e.g. Rangers, CIA and SWAT). If the game's data shows two classes are interchangeable (same class settings and the same equipment, like Blue Vector's chalks), troopers can also swap across them: the two trade places and classes, and each keeps their own stats, loadout and upgrades.

## Which version should I use?

- **Modloader version (this branch):** install the Door Kickers 2 Modloader once, then subscribe to the mod on the Steam Workshop.
- **Standalone version ([`main`](../../tree/main)):** a single `winmm.dll` you copy into the game folder. No modloader needed.

Don't install both: Squad Reorder would run twice, and both copies would react to every Ctrl+drag. If you switch to this version, delete the standalone `winmm.dll` from the game folder.

## Install

### Steam Workshop

1. Install the [Door Kickers 2 Modloader](https://github.com/gabrweu/doorkickers-modloader) (see its install steps).
2. Subscribe to Squad Reorder on the Steam Workshop and enable it in the game's Mods menu.
3. Quit the game and start it again through Steam. The game's own quick restart after enabling a mod doesn't load mod code. The modloader asks for permission before it runs a Workshop mod's code: choose Continue.

### Manual (no Workshop, e.g. GOG)

1. Install the [Door Kickers 2 Modloader](https://github.com/gabrweu/doorkickers-modloader).
2. In the game folder (next to `DoorKickers2.exe`), create a folder named `mods_native` if it doesn't exist.
3. Copy `squad_reorder.dll` into `mods_native`.

### Linux / Steam Deck (Proton)

The modloader needs this launch option (Steam → right-click Door Kickers 2 → Properties → Launch Options):
```
WINEDLLOVERRIDES="dbghelp=n,b" %command%
```

### Check that it's working

`dk2ml.log` in the game folder should contain a line from `squad_reorder.dll` starting with `OK:`, and every swap adds a line.

## Game updates

The plugin finds every game function and data layout it uses by name in the `DoorKickers2.pdb` the game ships with, so it usually keeps working after an update. If an update removes a name it needs, the plugin switches itself off (Ctrl+drag does nothing special) and `dk2ml.log` says which name is missing.

## How it works

The plugin puts modloader safe hooks on the game's roster-panel code:

- **Pressing a card with Ctrl held** starts a drag, even on screens where the game normally doesn't allow dragging.
- **Every GUI update** the dragged card is moved under the mouse.
- **Dropping it** on a trooper of the same (or an interchangeable) class in the same squad swaps the two troopers' data, including their "new trooper" and "new promotion" markers (across interchangeable classes the two class names are swapped back, so each person takes the other's class), saves the roster and rebuilds the panel on the next update.

The game's code itself is never patched.

## Building from source

With [Zig](https://ziglang.org/) (also available through `pip install ziglang`):

```
zig cc -target x86_64-windows-gnu -shared -O2 -s -o squad_reorder.dll squad_reorder_plugin.c
```

or with MinGW-w64:

```
x86_64-w64-mingw32-gcc -shared -O2 -s -o squad_reorder.dll squad_reorder_plugin.c
```

Put the DLL in a `native` folder inside the mod folder (`<mod>\native\squad_reorder.dll`), or in `mods_native` in the game folder.

`dk2ml/dk2ml.h` is the modloader's plugin API header, copied unchanged from the modloader (MIT, see `dk2ml/LICENSE`).

## License

MIT. See [LICENSE](LICENSE). You can use, modify and share the source, including in your own mods, as long as the copyright notice comes with it.

Door Kickers 2 is made by KillHouse Games. This is an unofficial fan mod and isn't affiliated with them.
