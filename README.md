# Pool Trainer

x64 DLL with an OpenGL ImGui overlay: Cheat Engine–style scanner, guided Auto-Find for the cue ball, aim and ball array, a cheat table with freezing, a speedhack, and log files.

## Build
Run `build.bat` (Visual Studio 2022+/18 with the C++ workload). Output in `build\`:
- `pool_trainer.dll`
- `injector.exe`

## Use
1. Start the game, then run `build\injector.exe PoolGame.exe` (or a PID).
2. Hotkeys:

| Key | Action |
|---|---|
| Insert | show / hide the menu |
| F1 / F2 / F3 | start Auto-Find: cue ball / aim / all balls |
| F6 | Auto-Find: next step (do what the yellow prompt says first) |
| F7 | Auto-Find: cancel |
| F8 | start / stop recording values to CSV (also logs the current prediction to trainer.log) |
| F9 | show / hide the shot prediction minimap |
| F4 | Auto-Find: camera (needed for drawing on the real table) |
| F5 | re-find the saved balls / camera / aim now |
| F10 | show / hide the prediction drawn on the real table |
| End | unload |

## Auto-Find
Each wizard shows a prompt at the top-left of the game. Do what it says, then press F6.

- **Cue ball (F1):** uses ball-in-hand and only pick-up/place moves, no dragging or shots. Place it far away diagonally, then 3 more placements anywhere, then move the mouse and aim without picking the ball up.
- **Cue ball by shot (menu button):** shoot only the cue ball into open space, twice. Only works if the game doesn't reset the ball afterwards.
- **Aim (F2):** rotate the aim a few times without shooting. The last round is a slow 2-second rotation.
- **All balls (F3):** run this after the cue ball has been found. Nothing needs to move. It looks for the other balls next to the cue ball in memory (fixed stride) and for a pointer array that points to the ball objects.

If a pick looks wrong, the Auto-Find tab lists the other candidates with a **use** button.

## Profile: values remembered between sessions
After the Auto-Finds succeed, the trainer saves `build\pool_trainer_profile.txt`. Heap addresses change every launch, but each object starts with a type pointer into the game's exe that doesn't. So the profile stores "objects of type T, value at offset D" for the balls, camera and aim, plus how to tell the cue ball apart, your Prediction settings, and the measured table.
- **On injection** it scans for those types and finds everything by itself (a second or two). No Auto-Finds needed.
- **Watchdog:** about every second it checks that the tracked objects still exist. If the game recreated them (re-rack, reset, new camera), it re-finds them. A full refresh also runs every 20 s. **F5** re-finds right away.
- **Saving:** changes to settings and table measurements are saved within a couple of seconds.
- **Game updates:** if the game exe changes, the anchors are dropped (run the Auto-Finds once more); table settings are kept.

## Table size, bank shots and pockets
- **Cushions:** measured automatically from real bounces. When a ball's velocity flips on one axis while the other keeps going, its centre just touched that cushion. Each side uses the tightest cluster of hits, which ignores stray ball-on-ball hits. A few shots (fouls are fine) into each of the 4 cushions measure the table.
- **Bounciness:** the same bounces give the cushion restitution (how much speed comes back), so bank angles match the game.
- **Pockets:** corners plus the middle of the long sides. They move to where balls are actually seen dropping. A predicted path that reaches a pocket stops there: green = object ball potted, red = cue ball scratch.
- The Prediction tab shows the measured playing area, cushion-to-cushion size, bounciness, and how many samples each side has.

## Drawing on the real table (F4, then F10)
Run Find camera (F4) after the cue ball and balls are found:
1. Aim so the cue ball **and several other balls** are on screen, with nothing moving, and press F6. It captures the frame and searches memory, which takes a few seconds.
2. Rotate your aim a little (keep several balls on screen), hold still, and press F6.
3. Slowly rotate your aim for about 2 seconds, stop, and press F6. This liveness check throws out copies of the camera that have stopped updating.

How it works:
- **Search:** it tests every matrix in memory that could be a camera (separate projection × view, or one combined matrix) against the known ball positions.
- **Re-check:** only matrices that changed with the camera move are kept. Each candidate is then checked against two captured frames (before and after the move): its projected balls have to land on real balls (colour contrast against the felt), scored as a total over all balls.
- **Liveness:** among tied candidates, the one that keeps changing while the camera turns wins.

**Aim mapping:** the game's aim value may store the table axes swapped or flipped. Once the camera is found, the trainer compares the aim with the camera's direction while you turn, and picks whichever of the 8 axis swaps/flips matches (Prediction tab → Aim, "Auto"). In a game whose camera sits behind the cue, you can also tick "Use camera direction as aim".

Once found, the prediction is drawn in perspective on the table. The ball rings let you check the alignment. If they're off, pick another candidate under Auto-Find → Camera candidates. Details are in `logs\autofind_camera.log`.

## Prediction (tab + F9 minimap)
Needs the cue ball, aim and balls from Auto-Find. It draws a top-down view with:
- the cue ball path (white), with cushion bounces
- the ghost ball (cyan ring) where the cue ball makes contact
- the object ball path (yellow)
- the cue ball's path after contact (faint)

Physics model: equal masses, no spin, no throw (the 90° rule), so real shots with spin will differ.

- **Cushions:** learned from the furthest any ball has been. Until the short side is learned, the table is assumed to be 2:1. Fouls into each cushion teach them quickly, or type the limits in.
- **Ball radius:** half the smallest distance seen between two balls. In a rack, the balls touch.
- **Map orientation:** if the map is mirrored or rotated compared to your view, use Swap axes / Flip H / Flip V. If the aim points backwards, use Reverse aim.

## Logs (`build\logs\`)
| File | What's in it |
|---|---|
| `found_values.txt` | summary: addresses (module+offset), layout, live values, top candidates |
| `autofind_cueball.log`, `autofind_aim.log`, `autofind_balls.log` | every step, candidate counts, ranked candidates with reasons, hex/float memory dumps |
| `scans.log` | every scan: type, values, result count, time |
| `trainer.log` | hook setup, GL version, errors |
| `recording_*.csv` | F8 recordings, about 30 rows/s: cue, aim, every ball, and the cheat table |

## Layout
- `src/gl_hook.cpp`: wglSwapBuffers hook; draws ImGui with its own GL context so the game's GL state isn't touched
- `src/autofind.cpp`: the wizards, candidate ranking, frame-by-frame tracking, ball-array search, report
- `src/scanner.cpp`: scanner (first/next, compare-to-saved, storage that is excluded from its own scans)
- `src/menu.cpp`: UI, HUD, recorder, freezing
- `src/speedhack.cpp`, `src/log.cpp`, `injector/injector.cpp`
