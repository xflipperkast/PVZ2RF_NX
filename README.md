<div align="center">

<img src="icon.jpg" alt="pvz2_rf_nx" width="160">

# pvz2_rf_nx

**Plants vs. Zombies 2: Reflourished on Nintendo Switch**

An unofficial Nintendo Switch port of
**Plants vs. Zombies 2: Reflourished 1.4.2**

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

| Input           | Action                                             |
| --------------- | -------------------------------------------------- |
| **A**           | Tap / select / confirm                             |
| **B**           | Back in menus                                      |
| **Left Stick**  | Move the cursor                                    |
| **D-Pad**       | Move the cursor / focus                            |
| **Minus (-)**   | Show / hide the controller cursor or focus overlay |
| **Touchscreen** | Native touch controls in handheld mode             |

### During a Level

| Input                    | Action                                       |
| ------------------------ | -------------------------------------------- |
| **Left Stick**           | Move freely over the lawn                    |
| **D-Pad**                | Move between the 9×5 lawn cells              |
| **A**                    | Plant the selected plant on the focused cell |
| **L / R**                | Select the previous / next seed packet       |
| **Plus (+)**             | Pause / resume                               |
| **Double-tap B**         | Use the shovel on the focused plant          |
| **Double-tap X**         | Use Plant Food on the focused plant          |
| **Hold ZL + Left Stick** | Temporarily switch to the free cursor        |
| **Hold ZL + A**          | Tap / drag using the free cursor             |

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
