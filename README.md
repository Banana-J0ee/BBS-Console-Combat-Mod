# Console Combat Overhaul

A mod for **Kingdom Hearts Birth by Sleep Final Mix** (Steam, HD 1.5+2.5 ReMIX) that brings the combat of the
numbered Kingdom Hearts games to BBS: their command menu, SP instead of command reloads, Command Styles and
finishers as offers instead of forced, revenge values on bosses, faster pacing and a better camera.

It is a single DLL that the OpenKH mod loader starts with the game. It patches the game in memory only; no game
file is changed, and removing the mod puts everything back.

## What it changes

**Command menu and SP**
- A command menu like the numbered titles' (Attack / Magic / Items / D-Link) replaces the scrolling deck.
- Shortcuts: hold L1 to use deck commands with the face buttons. They're set in the camp menu and kept per save.
- R2 switches lock-on targets, which leaves L1 free for shortcuts.
- Commands cost SP instead of reloading. When the bar runs out, it recharges.
- Your maximum SP grows with your number of deck slots and your level.
- Cure spells use up all your remaining SP.
- Ethers, Elixirs, save points and SP orbs dropped by enemies restore SP.

**Command Styles and finishers**
- Command Styles and finishers are offered instead of forced. Press the style button to take one, or ignore it and
  keep attacking.
- A Command Style lasts 17.5 seconds, with a timer bar showing how long is left.

**Combat**
- Attacks, commands and items have faster animations.
- You can move out of attacks early, and you fall right away after aerial attacks.
- Commands can be cancelled near the end of their animation, so you can chain them together smoothly.
- Spells go off and recover at the same speed as in the numbered titles.
- New combo system: a command replaces the next attack in your combo, so you can mix commands into your regular and
  style combos.
- Dodging, guarding or using an item ends your combo.

**New abilities** (switch them on in the camp's Abilities menu)
- **Combo Master**: your combo keeps going even when your attacks miss.
- **Focus Exchange**: physical commands cost Focus instead of SP.
- **Link Charge**: starting a D-Link fully restores your SP, but the D-Link gauge drains twice as fast.

**Reworked abilities**
- **SP Haste** (was Magic Haste): SP recharges faster.
- **SP Rage** (was Attack Haste): taking damage restores some SP.
- **Berserker** (was Reload Boost): you deal more damage while SP is recharging.
- **Quickload** (D-Link ability): speeds up SP recharge while that D-Link is active.
- **Haste** (D-Link ability): toned down from 2x speed to 1.5x.

**Humanoid bosses**
- Revenge values: bosses take your combo until a hidden value fills, then break out with a counter. They no longer
  escape on a random chance with every hit. Large bosses are untouched.
- More aggressive: less waiting and walking between attacks, and some attacks leave openings to punish.
- Bosses later in the story have more HP. The Final Mix superbosses are unchanged.

**Misc**
- The minimum damage from EXP Zero is always applied on Critical.
- Retrying after a Game Over refills your SP and your deck's item slots.
- The camera sits further back and can tilt further up and down.
- You fly freely on the world map instead of snapping onto routes.
- Regular enemies attack more often.

## Requirements

- Steam version of KINGDOM HEARTS HD 1.5+2.5 ReMIX.
- [OpenKH](https://github.com/OpenKH/OpenKh) Mod Manager set up for the PC version **with the mod loader
  (Panacea)**. The mod is a DLL the mod loader starts together with the game; the Mod Manager's "patch the game
  files" way of installing mods will not load it.

## Install

1. Download [`dist/Console-Combat.zip`](dist/Console-Combat.zip).
2. In the Mod Manager choose **Birth by Sleep** as the game.
3. *Mods > Install a New Mod > Select and install Mod Archive*, pick the zip.
4. Tick the mod, then *Mod Loader > Build and Run* (or *Build Only* and start the game yourself).

To remove it, untick it and build again.

## Settings

Everything can be changed or switched off in `bbskh2.ini`, which is installed next to the DLL
(`<OpenKH mod folder>/bbs/dll/`). The file explains each setting; it is read when the game starts, and deleting a
line gives that setting its default back.

| Section | What it holds |
|---|---|
| `[MP]`, `[Cost]`, `[Bar]` | maximum SP, recharge, what commands cost, the SP bar's place, size and look (the sections keep their old names) |
| `[Menu]` | the command menu: positions, texts, list headers and colours, button behaviour |
| `[Shortcuts]` | the L1 shortcut list |
| `[Style]` | Command Style and finisher offers |
| `[Speed]`, `[CommandSpeed]` | action speed, walk-out, air behaviour, cast times; a speed for any single command |
| `[Combat]`, `[Bundle]` | damage floor, and the camera / walk-out / revenge-value parts |
| `[Safety]` | a 2D texture guard (on by default) |

Two files appear next to the game's exe while the mod is in use: `bbskh2_shortcuts.ini` (your shortcuts, per
character) and `bbskh2_log.txt` (what the mod did at start-up, and details should the game crash). A file named
`bbskh2_off.txt` there makes the mod load without changing anything.

## Building

The mod is plain C, cross-compiled for Windows with [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) or any
x86_64 mingw-w64 compiler:

```sh
CC=/path/to/x86_64-w64-mingw32-clang ./build.sh   # -> out/dinput8.dll
tools/package.sh                                  # -> dist/Console-Combat.zip
```

It only works with the game build it was written for: at start-up every place it patches is compared with the
bytes it expects, and if anything differs nothing is changed.

## Tests

`test/run.sh` maps your own copy of the game's executable into memory on Linux (x86-64, gcc), applies every patch
and runs the patched game code natively:

```sh
BBS_EXE="/path/to/KINGDOM HEARTS Birth by Sleep FINAL MIX.exe" test/run.sh
```

Some tests also need files extracted from the game (layouts and textures, named by `BBS_...` environment
variables in `test/run.c`); they are skipped when those are not set. No game files are part of this repository.

## Layout

| Path | Contents |
|---|---|
| `src/` | the mod: `menu.c` command menu, `mp.c` SP and the bar (MP in the code), `style.c` offers, `speed.c` pacing, `shortcut.c` / `sccamp.c` shortcuts, `bundle.c` camera and revenge values, `tex.c` added art, `guard.c` 2D safety checks, `core.c` patching |
| `bundle_src/` | sources of the revenge-value boss scripts and the camera / walk-out data patches |
| `tools/` | generators for the art, hooks and package |
| `test/` | the offline tests |
| `docs/` | notes on how the game works and why each part of the mod is built the way it is |
| `modmanager/` | the Mod Manager package's `mod.yml`, readme and images |
| `dist/` | the built package and the default `bbskh2.ini` |

## Credits

Built with [Claude](https://claude.com/claude-code). Loaded by OpenKH's Panacea. Not affiliated with or endorsed
by Square Enix or Disney; Kingdom Hearts is their property, and you need your own copy of the game.
