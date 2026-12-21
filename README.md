# Super Smash Bros Moddable

A native port of Super Smash Bros. Melee to the PlayStation 3, built on the
[doldecomp/melee](https://github.com/doldecomp/melee) decompilation. It runs as homebrew on a PS3 with CFW or HEN.
It is built with the open-source [PSL1GHT](https://github.com/ps3dev/PSL1GHT) SDK.

## Install and set up

1. Install `MACE00001.pkg` with the Package Manager on the XMB.
2. Copy your disc image (rename it `Melee` to `/dev_hdd0/game/MACE00001/USRDIR/games/` or to `/dev_usbXXX/games/` on a USB drive.
   Subfolders are fine.
3. Start **Super Smash Bros Moddable** from the Game column.

**Super Smash Bros Moddable does not include any game data.** You need your own disc of the US version, `GALE01` revision 2 (1.02). The files in a mod folder replace disc files with the same path.

Supported disc formats: `.iso`, `.gcm`, `.ciso`, or an extracted disc folder (`sys/` and `files/`).

| Path | Content |
|---|---|
| `/dev_hdd0/game/MACE00001/USRDIR/games/` | Disc images. |
| `/dev_hdd0/game/MACE00001/USRDIR/options.txt` | Settings from the PS3 menu. |
| `/dev_hdd0/game/MACE00001/USRDIR/mods.txt` | Mod on/off states, by folder name. |
| `/dev_hdd0/game/MACE00001/USRDIR/mods/` | Mod folders. Each folder mirrors the disc root. |
| `/dev_hdd0/game/MACE00001/USRDIR/xdelta.txt` | Xdelta patch on/off states, by patch file name. |
| `/dev_hdd0/game/MACE00001/USRDIR/xdelta/` | Xdelta patch files (`.xdelta`, `.xdelta3` or `.vcdiff`). |
| `/dev_hdd0/game/MACE00001/USRDIR/disc.txt` | Optional. A game ID or a path to choose the disc. Without it, the first `GALE01` revision 2 disc is used. |
| `/dev_hdd0/game/MACE00001/USRDIR/card/` | Memory card saves, as GCI files. |

## Mods

Put each mod in its own folder in `/dev_hdd0/game/MACE00001/USRDIR/mods/` or in `/dev_usbXXX/mods/`.
The folder mirrors the disc root:

```
USRDIR/mods/MyMoveset/PlMr.dat                      -> /PlMr.dat
USRDIR/mods/MyMoveset/audio/us/mario.ssm            -> /audio/us/mario.ssm
USRDIR/mods/MySkin/GreenMario/PlMrGr.dat            -> /PlMrGr.dat
USRDIR/mods/MySkin/GreenMario/csp.png               -> green Mario portrait
USRDIR/mods/MySkin/GreenMario/stc.png               -> green Mario stock icon
USRDIR/mods/MySkin/MnSlMap.usd                      -> /MnSlMap.usd
USRDIR/mods/MySkin/MnSlChr.usd.patch                -> optional patch for /MnSlChr.usd
```

Any disc file works: character data (moveset or skin), soundbanks (`.ssm`), sound scripts (`.sem`) and
image archives (`.usd`, `.dat`, `.thp`, `.mth`). A mod can also add a file that the disc does not have;
the game can open it by path. Mods on a USB drive load after the internal mods, so they win when two mods
change the same file. Mods with files directly in `USRDIR/mods/` also work.

Each folder in a mods folder is one mod. The PS3 menu has a **MODS** section to turn mods on and off
without a game reboot. Turn a mod on or off with **A** or left/right. Press **Triangle** (or **Y** on a
GameCube controller) to find new mod folders again. A new mod starts **OFF**. Removed folders drop off
the list.

The state is saved in `USRDIR/mods.txt`, one line for each folder name:

```
GoldenSigma=1
SuperSaiyanMario=0
```

`1` is on and `0` is off. A mod that is not in the file starts off. The new state applies when the game
next opens a file from that mod. Files the game already loaded stay the same until they load again.

### Xdelta patches

The package creates the folder `/dev_hdd0/game/MACE00001/USRDIR/xdelta/`. Put xdelta3 patch files
there or in `/dev_usbXXX/xdelta/`. Do not put them in the `mods` folders. A patch changes one disc
file when the game reads it.
The game finds the disc file from the xdelta3 application header. If the patch has no
application header, name the patch `<disc file name>.xdelta` (for example `PlMr.dat.xdelta`
for `/PlMr.dat`).

The PS3 menu has an **XDELTA PATCHES** section under **MODS**. Each row shows the patch file name.
Turn a patch on or off with **A** or left/right. Only one patch can be on: turning one on turns
the others off. A new patch starts **OFF**. The menu saves your choice to `xdelta.txt` at once
and closes the game. Open the game again to apply the new choice. The selected patch stays on
across normal starts.

The state is saved in `USRDIR/xdelta.txt`, one line for each patch file name:

```
MyPatch.xdelta=1
OtherPatch.xdelta=0
```

`1` is on and `0` is off. A patch that is not in the file starts off. If the game crashes on
boot, the port turns all patches off automatically on the next start. You can also set every
line to `0` (or delete `xdelta.txt`) to turn all patches off. A normal start empties and removes
the boot marker after the first game frame, so the patch stays on for the next start. If the selected
patch is invalid or does not match the disc file, the port turns all patches off automatically.
Xdelta3 patches must use the default VCDIFF format without secondary compression.

### Portraits and icons

A skin can change its CSS portrait (CSP) and CSS stock icon (STC) without a patch file.
Put the costume file and its PNG files in the same subfolder, one skin per subfolder:

```
USRDIR/mods/MySkin/GreenMario/PlMrGr.dat    the green Mario costume
USRDIR/mods/MySkin/GreenMario/csp.png       the green Mario portrait, 136x188
USRDIR/mods/MySkin/GreenMario/stc.png       the green Mario stock icon, 24x24 (optional)
```

The name `csp.png` means the portrait and `stc.png` means the stock icon. The size must
match: 136x188 for `csp.png` and 24x24 for `stc.png`. The port finds the costume by the
`.dat` file in the same folder (`PlMrGr.dat` here), so the folder name is yours to choose.
Keep one costume `.dat` in each skin subfolder. Mods can still keep shared files, such as
`PlMr.dat` or `PlMrAJ.dat`, at the top of the mod folder.

When the game loads `MnSlChr.usd`, the port puts each `csp.png` into that costume's
portrait cell and each `stc.png` into its stock icon cell. It also puts `stc.png` icons
into `IfAll.usd`, `GmRst.usd` and `GmTou3p.usd` for the in-match stock icons. The disc
files are changed in memory only. PNG files can be palette, RGB, RGBA or gray, 8-bit or
smaller palette, without interlacing. Colors are converted to the game's RGB5A3 format.

The old `MnSlChr.usd.patch` file still works. To make one from DAT Texture Wizard PNG
files (for example `MnSlChr.usd_0x316A40_9.png`), put them in the mod folder and run:

```sh
python3 ps3/tools/texpatch.py USRDIR/mods/MySkin
```

The tool writes `<archive>.patch` in that folder. It needs only Python 3. Type 9 (C8) and
type 8 (C4) images are supported. The patch stores the new image and its RGB5A3 palette.
The port finds the palette location in the loaded archive.
Scripts that need m-ex code, such as custom-code `scripts.sem` files, do not run: the port has no m-ex code loader.

## Controls

### DualShock 3

| Input | GameCube |
|---|---|
| Left stick | Control stick |
| Right stick | C-stick |
| **Cross** | A |
| **Square** | B |
| **Circle** | X |
| **Triangle** | Y |
| **R1** | Z |
| **L2 / R2** | L / R (analog) |
| D-pad | D-pad |
| **Start** | Start |
| **Select** | PS3 menu |

### GameCube controller

Plug the Wii U GameCube adapter into a USB port. No setup is needed. Rumble works when the adapter's power plug is
connected.

## PS3 menu

Press **Select** on a DualShock 3, or hold **Z** and press **D-pad Up** on the GameCube controller. The menu opens only
outside matches. **B**, **Start** or **Select** close it. Settings are saved to `options.txt`; mod states are saved
to `mods.txt`. Use **Up/Down** to scroll through the list. **Triangle** (or **Y** on a GameCube controller) refreshes
the mod list.

| Option | Effect |
|---|---|
| Widescreen | 16:9 rendering. Letterboxed on a 4:3 TV. |
| Unlock All | Unlocks everything. |
| Tap Jump | ON or OFF, per controller port. |
| C-Stick | SMASH (default) or TILT attacks, per port. |
| C-Stick 1P | CAMERA (default) or ATTACK. In 1-P modes, ATTACK makes the C-stick attack as in VS instead of moving the camera. |
| D-Pad Swap | The D-pad acts as the control stick. Doesn't work on GameCube controllers. |
| Input Delay | Netplay input delay, 0-7 frames. Default 2. |
| Netplay | Host or join an online match. |
| Mods | Turn each mod folder ON or OFF. Triangle refreshes the list. |
| Xdelta Patches | Turn a patch ON or OFF. Only one patch can be on. The game closes after a change; open it again to apply it. Triangle refreshes the list. |

## Netplay

Online 1v1 with rollback.
- Each player picks their own fighter. The host picks the stage in the normal VS menus.
- Rules are the host's VS rules.

### Play online

1. Both players install the **same build**. A different build refuses the pairing.
2. Host: open the PS3 menu, go to **NETPLAY**, choose **HOST**, press **A**. The row shows an 8-digit code.
3. Joiner: go to **NETPLAY**, choose **JOIN**, press **A**, enter the host's code, press **A**.
4. When the row shows **PLAYER 1** / **PLAYER 2**, close the menu and both start a VS match. Pick any CPU character.

The host opens UDP port **51000** with UPnP. If the router has no UPnP, forward UDP 51000 to the host's PS3 by hand.
The joiner needs no setup.

## Compiling

The build makes `ps3/build/ppu/game/MACE00001.pkg`. The maintainer builds in Docker with `ppu-gcc` 7.2.0.

### Quick build: BUILD_ME

`BUILD_ME.sh` does every step below with Docker:

```sh
sh BUILD_ME.sh /path/to/Melee.iso
```

On Windows 10/11, drag your Melee 1.02 ISO onto `BUILD_ME.bat` (needs Docker Desktop, Git for Windows and Python 3).
The ISO can be clean or modded (m-ex). The script checks the ISO checksum and reports which one it found.
Without an ISO, `sh BUILD_ME.sh` rebuilds from the existing `orig/GALE01` extraction. The package is
`ps3/build/ppu/game/MACE00001.pkg`. Set `JOBS=4` to change the number of parallel compile jobs (default: CPU count, max 8).

The package title on the PS3 is **Super Smash Bros Moddable**, and `ps3/ICON0.PNG` is the Super Smash Bros. Melee logo.

**Mod compatibility note:** this port compiles the vanilla 1.02 code. It has no m-ex code loader, so the extra characters from code mods
(Sonic, Tails, etc.), their character-select slots, alt-costume L-loads and m-ex menus do not work.
The 26 standard characters build and play, and they read the modded `.dat` files from the disc image.
For the PS3, copy the ISO into `/dev_hdd0/game/MACE00001/USRDIR/games/` (or copy the extracted `orig/GALE01`
folder, which now holds `sys/boot.bin` and `sys/fst.bin` for folder mode).

### Release build with GitHub Actions

`.github/workflows/build-release.yml` builds `MACE00001.pkg` on GitHub and puts it on the Releases page.
It needs a link to your own ISO (clean or modded 1.02). Save the link as a repository secret or
variable named `MELEE_ISO_URL` (Settings → Secrets and variables → Actions), or type it in the `iso_url`
field when you start the workflow. Google Drive share links and direct links both work.

1. Put `.github/workflows/build-release.yml` on the `main` branch and turn on Actions for the repo.
2. Push to `main`, or go to **Actions → Build MACE00001.pkg release → Run workflow** and run it.
3. When it ends, open **Releases** and download `MACE00001.pkg` or `Super-Smash-Bros-Moddable.zip`.

The workflow updates one release, `moddable-latest`, with `MACE00001.pkg` and the source zip. It deletes all other
releases and their tags. The zip holds the full source and `BUILD_ME.bat`. Unzip it and drag your ISO onto
`BUILD_ME.bat` to build `MACE00001.pkg` on your Windows PC. The workflow uploads the zip first, so it is on the
release even if the ISO step fails.
If `MELEE_ISO_URL` is not set, `moddable-latest` gets only the source zip.
The runner has no game data; it downloads the ISO from your link for the build only.

### With Docker

`ps3/build.sh` runs `make` in a Docker image named `ps3dev-latest:latest`. Use the same image as NotDC-PS3:

```sh
docker pull mayo2853/ps3dev-latest:latest
docker tag mayo2853/ps3dev-latest:latest ps3dev-latest:latest
```

On Windows, run the scripts from Git Bash with Docker Desktop.

### Steps

1. Extract your disc into the repo:

   ```sh
   python ps3/tools/datgen/extract.py Melee.iso orig/GALE01
   ```

2. Build the `.dat` schema image and generate the native `.dat` readers (the run command is in `datgen.sh`):

   ```sh
   docker build -t melee-datgen:1 ps3/tools/datgen
   ps3/tools/datgen/datgen.sh
   ```

3. Build the package:

   ```sh
   ./ps3/build.sh -j12 game
   ```

### Build commands

| Command | Result |
|---|---|
| `./ps3/build.sh game` | `ps3/build/ppu/game/MACE00001.pkg` |
| `./ps3/build.sh clean` | Deletes `ps3/build/ppu/` |

Port code lives in `ps3/`. Game and SDK sources change only under `TARGET_PC` or `TARGET_PS3`, so the matching
GameCube build stays the same. For the decompilation itself (matching build, tooling, contributing), see
[doldecomp/melee](https://github.com/doldecomp/melee).

## License

The port code in `ps3/` is licensed under the GNU General Public License, version 2 or (at your option) any later
version. See [ps3/LICENSE](../ps3/LICENSE). The files in `ps3/gx/` that come from Dolphin keep their GPLv2+ headers.

The decompilation outside `ps3/` comes from [doldecomp/melee](https://github.com/doldecomp/melee) and keeps its
upstream terms. The tools in `tools/` keep their own licenses. Super Smash Bros. Melee is © Nintendo / HAL
Laboratory. This repository and its releases contain no game data.

## AI disclosure

Super Smash Bros Moddable is an AI-assisted project. The port itself was tested on real PS3 hardware.

## Credits

- [Mayo1970](https://github.com/Mayo1970): The goat that originally ported ssbm to the ps3
- [doldecomp/melee](https://github.com/doldecomp/melee) and its contributors: the decompilation this port is built on.
- [PSL1GHT](https://github.com/ps3dev/PSL1GHT) / [ps3toolchain](https://github.com/ps3dev/ps3toolchain): PS3
  homebrew toolchain and runtime library.
- [Dolphin](https://github.com/dolphin-emu/dolphin): the AX HLE that the SPU audio follows.
