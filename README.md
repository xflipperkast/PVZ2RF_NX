<div align="center">

<img src="icon.jpg" alt="pvz2_rf_nx" width="160">

# pvz2_rf_nx

**Plants vs. Zombies 2: Reflourished on Nintendo Switch**

An unofficial Nintendo Switch port of
**Plants vs. Zombies 2: Reflourished**
1.0.0 supports 1.4.2
1.0.1+ supports 1.5.0

Built on the `pvz2_nx` Nintendo Switch runtime.

[![Switch](https://img.shields.io/badge/Nintendo_Switch-Homebrew-E60012?style=for-the-badge\&logo=nintendoswitch\&logoColor=white)](#)
[![Reflourished](https://img.shields.io/badge/PvZ2-Reflourished-66BB44?style=for-the-badge)](#)
[![Ko-fi](https://img.shields.io/badge/Support_on_Ko--fi-FF5E5B?style=for-the-badge\&logo=ko-fi\&logoColor=white)](https://ko-fi.com/flippyy)

</div>

---

## About

`pvz2_rf_nx` is an experimental Nintendo Switch port of **Plants vs. Zombies 2: Reflourished**.

The project builds on the existing `pvz2_nx` runtime and provides the Switch-side compatibility layer required to run the Android version of Reflourished under Horizon OS.

> This repository does **not** include Plants vs. Zombies 2, Reflourished game assets, APK files, OBB files, or other proprietary game content.

---

## Controls

PVZ2 Reflourished NX supports both touchscreen and Nintendo Switch controller input.

Controller behaviour changes automatically depending on whether you are navigating menus, selecting plants, or actively playing a level.

### General

| Input | Action |
| --- | --- |
| Left Stick | Move the leaf cursor freely. On the lawn, sun under its path is collected. |
| D-pad | Move one tile at a time on the lawn. Hold to repeat. Move the pointer in menus, on the seed chooser, and at the power-up bar. |
| A | Plant the highlighted seed packet on the current lawn tile, subject to the game's sun and cooldown rules. Tap or drag with the pointer elsewhere. Confirm in dialogs. |
| B | On the lawn, hold to pick up the shovel, then release to dig at the cursor. Outside play, send Back. |
| X | Hold to pick up plant food, move to a plant, then release. |
| L / R | Cycle from the first highlighted packet and pick up the new seed when the game allows it. Expensive and recharging packets still get a highlight. Page through swipeable menus and port dialogs. |
| ZR | Hold to collect all sun and coins on the lawn in normal controller mode. |
| Y | Toggle the level's own fast-forward button. |
| Minus | Switch between touch mode and controller mode. |
| ZL | Move the cursor to the power-up bar or return it to the lawn. |
| Plus | Pause or resume a level, or activate Let's Rock when the seed chooser is visible. |
| R3 | Toggle between left- and right-stick pointer control. With the right stick active, ZR also taps and drags. |
| Touchscreen | Tap or drag directly, including two simultaneous fingers. |
| Hold L + R, then press Plus | Exit the port. |

### Plant Selection

Plant selection remains pointer-based instead of using the 9×5 lawn grid.

* **Left Stick** moves the cursor freely.
* **D-Pad** moves the cursor in larger steps.
* **A** selects plants and presses UI buttons.
* **B** goes back.
* **Touchscreen** remains available in handheld mode.

---

## Build

### Requirements

* [devkitPro](https://devkitpro.org/)
* devkitA64
* libnx
* GNU Make
* WSL or a compatible Linux development environment
* Your own legally obtained Reflourished Android game files

### Clone

```bash
git clone <repository-url>
cd pvz2_rf_nx
```

### devkitPro Environment

Make sure devkitPro is configured:

```bash
export DEVKITPRO=/opt/devkitpro
export DEVKITA64=$DEVKITPRO/devkitA64
```

### Compile

You can build directly with:

```bash
make -j
```

### Clean Rebuild

```bash
make clean
make -j
```

---

## Running

Create the following folder on your SD card:

```text
sd:/switch/pvz2_rf_nx/
```

Place the NRO inside it:

```text
sd:/switch/pvz2_rf_nx/pvz2_rf_nx.nro
```

Then place the required Reflourished APK in the same folder:

```text
sd:/switch/pvz2_rf_nx/pvz2ref.apk
```

Your folder should initially look similar to:

```text
sd:/switch/pvz2_rf_nx/
├── pvz2_rf_nx.nro
└── pvz2ref.apk
```

Launch `pvz2_rf_nx`.

The installer will prepare the required game files and Reflourished data.
After a successful installation, the original APK is no longer required and is automatically removed.

---

## Important: Full Memory Mode Required
PVZ2 Reflourished NX should be launched with access to the Switch's full application memory.
Hold **R** while launching a game from the HOME Menu to open the Homebrew Menu in full-memory mode, then start `pvz2_rf_nx`.

## Status

`pvz2_rf_nx` is still under active development.
Although the project is based on the existing `pvz2_nx` runtime, Reflourished introduces additional native code, assets, behaviour, and runtime requirements that need separate compatibility work.

Version naming may look like:

```text
Stable: 1.0.0
Development: 1.0.1-dev
```

---

## Support

If you like the project and want to support development:

<div align="center">

[![Support me on Ko-fi](https://img.shields.io/badge/☕_Support_me_on_Ko--fi-FF5E5B?style=for-the-badge\&logo=ko-fi\&logoColor=white)](https://ko-fi.com/flippyy)

</div>

---

## Contribution

Contributions are welcome.

If you are able to make meaningful improvements to the port—such as fixing bugs, improving performance, implementing missing Android functionality, improving controller support, or cleaning up runtime code—feel free to contribute.

For bugs:

* Open an issue.
* Explain how to reproduce the problem.
* Include relevant crash logs when available.
* Include the exact build/version being used.

For code changes:

* Create a pull request.
* Clearly explain what was changed.
* Explain why the change is required.
* Document any new hooks, offsets, compatibility workarounds, or platform behaviour.
* Test the change on real Nintendo Switch hardware where possible.

Please avoid adding temporary hacks or fake game behaviour where the underlying Android/runtime functionality can reasonably be implemented correctly.

---

## Disclaimer

This is an unofficial fan-made project.

It is not affiliated with, sponsored by, or endorsed by **PopCap Games**, **Electronic Arts**, or the **Plants vs. Zombies 2: Reflourished** development team.

Plants vs. Zombies 2 and all related trademarks, artwork, audio, game assets, and other copyrighted material belong to their respective owners.

Reflourished is a community-created modification and belongs to its respective developers and contributors.

This repository contains only the compatibility/runtime code required for the Nintendo Switch port and does not distribute proprietary Plants vs. Zombies 2 game files.
