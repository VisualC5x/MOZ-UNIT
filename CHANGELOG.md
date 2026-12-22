# Playback and music
- Record and Play always start from the beginning of the level
- Frame Advance steps exactly one frame and pauses the music
- The song is kept in sync while the bot records or plays

# Latest fixes
- Recorded inputs are copied at every checkpoint, so none get lost
- No more extra release/press pairs after a respawn
- Shorter update popup, checked automatically on the main menu
- Each build has its own version tag

# v1.8.1
- Fixed practice mode recording losing the start of the level
- Exact player state is restored on checkpoint respawn
- Fixed menu icons changing size and jumping
- Brighter banana yellow theme

## What's New in v1.8

### Changed
- FRAME and STEP buttons in the level for Frame Advance, on PC too
- The menu opens again on the tab you left
- StartPos Switch: Q and E keys on PC
- The HUD shows playback progress (PLAY sent/total)
- Menu background: a soft gradient in the theme color over a solid background (the see-through blur is gone)

### Fixed
- Frame Fix follows the exact recorded path (position and rotation) with no distance limit, also on other levels
- Macros with a path but no clicks can be saved and played
- Simple Macro keeps both players from the same attempt after a death
- Auto Save also saves when you leave a level mid-recording
- Clicks queued by other mods for a bot-controlled player are removed before the game sees them
- Windows build error on all three versions
- Swift Click together with Scarlet Utils Maintain Gravity no longer spams clicks
- Inputs sent by other mods to a bot-controlled player are ignored completely
- Auto Clicker and Auto Swift no longer fire twice on one frame
- Turning Auto Clicker off no longer leaves the button held
- Swift Click only affects jumps, not platformer movement
- Starting, loading or swapping a bot releases buttons the old one was holding
- Loading a macro inside a level no longer renames that level
- Leaving a level before a render starts now closes FFmpeg
- Frame Advance no longer freezes a render or the Frame Counter
- Practice checkpoints: no stuck button on the P1 part of a P2 recording
- A key can only be bound to one action
- The same notification is not repeated

## Earlier

### Added
- Simple Macro: record and play without choosing a player
- Hold / Toggle type for keybinds
- Frame Advance, Simple Record and Simple Play keybinds

### Changed
- Larger blurred glass menu with gradients
- Smaller STEP button at the bottom left (hidden on PC)

### Fixed
- A recording is no longer lost when you die, Save keeps the longest attempt
- 2-player input lock and repeated inputs when other mods send clicks
- Recorded frames use the same clock as playback
- Keybinds work while windows are open
- Works with Scarlet Utils Maintain Gravity while recording 2-player levels
- Fixed a player teleporting to the other one (also with Flip 2-Player Controls)
- Frame Fix: player positions are recorded and corrected on every tick
- Theme colors
- Stopping the bot releases held buttons
