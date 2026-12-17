# BO2 Zombies Split-Screen (PC)

A mod that adds console-style split-screen for **Call of Duty: Black Ops II Zombies** on PC. 1 to 4 players on one screen.

- **Windows only.** The mod is built and tested for Windows. SteamOS and other Linux systems (Steam Deck, Proton)
  are not supported: there is no installer for them and controllers were not made to work there.
- **Game version:** made for the Steam version of **10 December 2026** (Steam build 26246213), the current one at
  the time of this release. The mod is tied to one exact version of the game: on any other version it stays off
  and the game runs without split-screen. After a game update, wait for a new mod release. (Mod 0.1.x was for
  the 10 September 2026 version, build 24784239.)

> **Offline only.** The mod only runs while Steam is in **offline mode**. The mod will close the game if a match ever goes online. This is on purpose and cannot be turned off: taking a modified game online can get a Steam account banned.

## What you need

- A Windows PC.
- Your own copy of *Call of Duty: Black Ops II* on Steam.
- Steam set up so you can use **offline mode**.
- One controller per player.
- Free space: about 18 GB of free disk space (the installer makes a separate copy of the game, so the game in your
  Steam library stays untouched).


## Usage

### Windows

#### Install (once)

1. Download the latest `bo2-zombies-splitscreen-<version>.zip` from the **Releases** page and unzip it anywhere.
2. Double-click **`Install.bat`**. It finds Black Ops II in your Steam library, copies it to
   `C:\Games\bo2-splitscreen` and adds the mod to that copy. The first time takes a while (about 18 GB).
   When it says "Done", press any key to close the window.

   If Windows shows a blue "Windows protected your PC" box, click **More info**, then **Run anyway**.

#### Set up controllers 🎮


##### Xbox controllers

Nothing to set up. Xbox controllers should work as is either wired, wireless adapter, or via Bluetooth.


#### Playstation controllers

To play with Playstation/Dualshock controllers on Windows, you must use [DS4Windows](https://github.com/hbashton/DS4Windows). \
<small>The game only understands Xbox-style controllers. DS4Windows is a free app that makes Windows see your PlayStation controller as an Xbox controller. It has to be open while you play.</small>

[DS4Windows installation instructions](https://github.com/hbashton/DS4Windows#get-playing)


#### Play

1. Open Steam and switch it to offline mode: click **Steam** (top-left corner of the Steam window), then
   **Go Offline...**, then **Restart in offline mode**.
2. Turn on and connect your controllers.
3. Double-click **`Play.bat`**.
4. At the game's main menu choose **SPLIT-SCREEN**, pick a map and mode, then each extra player presses **A**/**×** to join. Press **B**/**○** to leave. Then choose **Start Match**.
5. Any player can press **START**/**Options** to pause. Every player gets their own menu, including their own
   **Options** for look sensitivity, inverted look, vibration and button layout.

Each controller vibrates for its own player. A controller's buttons are changed in that player's own pause menu,
under **Options** → **Controls**: the game offers a choice of ready-made button layouts and stick layouts for
controllers (it has no "press a button to assign it" screen for them; that one is for the keyboard).

The first controller to press A at the menu is player 1, the next one is player 2, and so on.

**Uninstall**: delete the `C:\Games\bo2-splitscreen` folder. Your Steam copy of the game was never changed.





## Settings

Settings live in `t6mod.ini` next to the game (`C:\Games\bo2-splitscreen`). Most can stay as they
are. Useful ones:

| Setting                          | Default    | What it does                                                                 |
|----------------------------------|------------|------------------------------------------------------------------------------|
| `pad_shift`                      | `0`        | `1` = player 1 uses keyboard and mouse, the first controller is player 2     |
| `feature_aimassist`              | `1`        | console-style aim slow-down over zombies for controller players (`0` = off)  |
| `per_player_profiles`            | `1`        | players 2-4 keep their own Options (look sensitivity, inversion, layout ...) |
| `launch_on_start` / `launch_cmd` | `1` / Town | pressing START at the main menu starts Town with everyone who joined         |
| `relaunch`                       | `1`        | after a game over, the next game can start straight away                     |

## Troubleshooting

- **"Steam must be offline" message and the game closes**: Steam is online. Switch Steam to offline mode and
  start again. The game also closes if Steam does not answer within two minutes.
- **A controller does nothing**: PlayStation controller? Open DS4Windows before starting the game.
  Otherwise press A on it at the main menu to join.
- **The game starts but there is no split-screen**: either the game is not the version this mod release was
  made for (see **Game version** at the top; `t6mod.log` then says "this is not the game version it was made
  for"), or the mod is not loaded. Start the game with
  `Play.bat` (not from Steam).
- **Stutter or slow frames**: `t6mod.log` gets a `perf:` line for every 10 seconds in which a frame took longer
  than 50 ms. On a handheld, check its power mode and whether it is plugged in.
- **Anything else**: `t6mod.log` in the game folder says what the mod did. Please attach it to an issue.



## Known issues

- With two players, the "Round" text shown for a few seconds at the start of a match stands a little right of
  the centre in player 2's view.
- A report of player 1's HUD (ammo, points, round) missing after a long pause during which the display was
  unplugged or its resolution changed. Not reproduced so far; if it happens, please attach `t6mod.log` to an
  issue.

## Disclaimers

This project contains **no game files** and no code from the game. It is a small add-on file that changes the
game while it runs, plus one small game script of our own (the game's version of it ships only with online play).

## License and credits

MIT, see [LICENSE](LICENSE). Not affiliated with or endorsed by Activision, Treyarch or Valve. Call of Duty and
Black Ops are trademarks of Activision Publishing, Inc. Use at your own risk.

Thanks to the authors of [gsc-tool](https://github.com/xensik/gsc-tool) (script compiler) and
[DS4Windows](https://github.com/hbashton/DS4Windows) (PlayStation controllers on Windows).
