# Changelog
There are no prebuilt NROs in any release: each release holds the source and the build scripts. You build the NRO
yourself, from your own copy of the game ([docs/HOW_TO_BUILD.md](docs/HOW_TO_BUILD.md)).

scpt-nx starts from [scct-nx](https://github.com/itouchdennis/scct-nx) v0.3.0, which starts from
[scda-nx](https://github.com/itouchdennis/scda-nx) v0.4.9; their changelogs have the history of the shared code. The
entries below v0.3.4 are scct-nx's.
## v0.4.7
- Real 16:9. The campaign draws a 4:3 picture, which the port stretched to the width of the screen: everything was a
  third too wide. It now shows more of the world to the left and right, everything in its right shape. The displays sit
  at the edges of the wide picture, scopes and binoculars stay round.
- New setting ASPECT RATIO (`aspect_ratio` in `scpt.toml`): `16:9` (the default), `4:3` (the original picture with
  black bars beside it) or `stretched` (as before). It takes effect at once.
- Movies are shown in 4:3, as they were made, whatever the setting.
- With 16:9, MENU ASPECT RATIO (`menus_stretched`) shows the menus and the loading screens, which are 4:3 pictures, over
  the whole screen (the default) or in 4:3.

## v0.4.6
- Far less stutter the first time a mission is played. The port now knows most of the shaders the game's missions need
  and builds them ahead, in the menu, on the loading screens and in the background, the mission being loaded first. A
  few short hitches can remain the first time something new shows; from the second start on everything comes from
  `shaders.vkb`.
- A shader the picture waits for is built at once, before all others, and writing to the SD card no longer holds the
  picture up.
- A `shaders.vkb` cut short (the game closed while it was written) is repaired on the next start. Before, every shader
  after the cut was lost and built again.
- The log notes each wait for a shader and each long frame in a mission, with where its time went.

## v0.4.5
- The first mission: light no longer shines through a hut's wall into the dark yard behind it (seen on the Switch only,
  from one start of the game to the next). The likely cause is fixed: the shadow maps of two lights share an address, and
  their images were made and freed in every frame. Please report it if you still see it, see the next point.
- For bug reports: with `show_position = true` and `logging = true` in `scpt.toml`, holding both sticks in (L3 + R3) for a
  second writes a trace of the frame into the log and its shadow maps into `dumps/`.
- Less work for the CPU on every draw.

## v0.4.4
- Sam no longer blinks when a new game starts or a mission loads. A draw whose shader is still being built now waits
  for it (a short stutter the first time something new appears) instead of being left out for a few frames.
  `shader_wait_ms = 0` in `scpt.toml` brings the old behaviour back (no stutter, things blink in a moment later).

## v0.4.3
- Help for bug reports: the log notes the map, Sam's position and the camera angles every few seconds while he moves,
  and `show_position = true` in `scpt.toml` (near the top, above `[controller]`) shows them under the FPS counter, so a
  screenshot tells where it was taken.

## v0.4.2
- Night vision no longer shows a blurred picture with text over the game. It reads the screen's depth buffer as a
  picture; the port read old memory there instead, which still held the loading screen. It now gets the real
  buffer (its stencil, which the glow uses too), with the depth kept "near" so night vision stays sharp.

## v0.4.1
- No crash in the news video after the TV station (before the last mission). The game's video decoder writes a
  little past the end of a picture buffer; on the Xbox the next allocation lies there, in the port nothing did, and
  depending on where the buffer landed the game crashed. Every allocation now has a little memory behind it.

## v0.4.0
- The searchlights' beams show (the Embassy, part 2: "stay in the light"). Each searchlight has a shadow map the game
  makes by reading a depth map as colour and back as depth at the same address; the renderer now reinterprets such
  surfaces, and it clips what lies in front of the near plane (the lamp's own lens had filled the map).
- The end-of-mission picture is shown whole: it was stretched and cut off, the corner of a smaller surface at the
  same address.
- The clocks are left to the system or your overclocking tool by default (CPU CLOCK "SYSTEM", `cpu_clock = 0`): the
  port set the official clocks before and undid an overclock, and the game is bound by the CPU. A CPU clock picked in
  RECOMP OPTIONS (1020 to 1785 MHz) works as before.
- The Switch's fourth CPU core is used when the game is started from a HOME-menu forwarder (the threads without a
  core of their own share it); `SCPT_CORE3=0` keeps cores 0 to 2.
- Test aids: a console file (`sdmc:/switch/scpt/console.txt`) and `autoexec.txt` run console commands, such as
  `open <map>` or `god`; without these files nothing changes.

## v0.3.7
- The A that opens RECOMP OPTIONS in the pause menu no longer changes the first setting there: the resolution
  switched between 720p and 1080p each time the page opened, so the chosen one seemed not to be kept.
- `docs/LESSONS.md`: what the port learned, and `tools/ue/` to look into the engine's objects in a memory dump.

## v0.3.6
- The depth buffer is 32 bit float on the Switch too: with the console's 24 bits, shadows in the Embassy's courtyard
  flickered light depending on the view. `depth32 = false` in `scpt.toml` goes back to 24 bits.
- The README, the changelog and the build guide name Double Agent's port (scda-nx) and the upstream SCDA-XBERecomp
  again where they mean them.

## v0.3.5

### Changed
- Rename project references from scda to scpt.
- Update builder image references to scpt-nx-builder.
- Align GitHub Actions workflows with the scpt-nx project.

## v0.3.4
The first release of Pandora Tomorrow's campaign (`Offline.xbe`, XDK 1.0.5788) on Linux and the Switch, into the first mission.
- The XDK functions found anew for the older SDK; the launcher relaunches `Offline.xbe` for each mission.
- Rendering: the D3D getters the game reads back (viewport, vertex shader, projection-viewport matrix), visibility
  tests on occlusion queries, the glow and thermal corner passes, stages without a texture as the console reads
  them, vertex registers keeping their last value, and the light passes over walls (depth EQUAL) steady.
- Sound: the stream thread's 10 ms rounds, so speech, music and ambience play at their speed.
- The settings in the game's own menu: RECOMP OPTIONS in the pause menu opens a page in the game's frame with the
  display, graphics and controller settings and gyro aiming. Gyro aiming and the mouse turn the view through the
  right stick, the gyro only while aiming or zooming if asked; draws wait up to 50 ms a frame for their shaders
  instead of vanishing.
- German and Italian: the console reports PAL (with 60 Hz) for them, which the game needs to play them. The fps
  counter shows in Pandora Tomorrow too.
- The builders, the README and the build guide for Pandora Tomorrow; the Docker builder was run from an ISO to the
  NRO.
- F9 on Linux traces a frame with every draw's target, textures and shaders, for debugging.

## v0.3.0
The port's settings in the game's own options menu, and gyro aiming.
- The settings in the game's options menu, as in Double Agent: Options > Recomp Options and Options > Controller,
  each with its sections, A lists a row's values (B goes back), Left and Right step them, a button row rebinds.
- The overlay's rows change with the D-pad's left and right, and A lists their values. The overlay is off now that
  the game's menu has the settings: `settings_overlay = true` in `scct.toml` turns it on.
- Gyro aiming and the stick's horizontal and vertical sensitivity, on the player camera as in Double Agent, and
  while aiming (the gun raised, the sniper scope) their own sensitivities and, if asked for, the gyro alone.
- The options list's entry is RECOMP OPTIONS, one line in each language.

## v0.1.1
The first release (v0.1.0 was never released). On the Switch the game runs from the menus through the briefing into
the first mission.
- `sc3.xbe`, the campaign, recompiled: the XDK functions and data the host replaces or reads found by their code in
  Double Agent's, which uses the same XDK.
- Boots on Linux with Vulkan to the title screen.
- Kernel: a set auto-reset event goes to the thread waiting for it, as on the Xbox; Chaos Theory's loading screen
  otherwise kept the level from ever loading.
- Its own folder on the Switch, `sdmc:/switch/scct/` (`scct.nro`, `scct.toml`), beside Double Agent's.
- The builders (Docker for Windows and Linux, `build-nro.sh` for Arch) and the guides for Chaos Theory.
- Files: the SD card's open files no longer run out: the handles of one file share one stream (the autosave after
  the briefing crashed).
- The settings panel as an overlay: L + R + D-pad right on a controller (F10 on a keyboard) opens it, B closes it.
  Display, graphics, general and controller settings as Double Agent's, the frame rate counter, and the controller's
  buttons rebound by the Xbox controls; what needs Double Agent's game patches (field of view, gyro look, stick
  sensitivity) waits for Chaos Theory's own.
