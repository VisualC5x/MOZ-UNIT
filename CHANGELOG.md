# MOZ Unit changelog

## Latest

### 2-player recording
- Recording one player replays the other one for the whole level, also after the dual portal, with Frame Fix
- Record and Play no longer start from a StartPos
- Frame Fix never moves a player far (camera stays with the players)
- Icons are no longer hidden (fixes broken trails and particles)
- Stop, or switching players, keeps the longest attempt
- A button held while respawning is recorded
- A run with both players is saved as one Full macro

## Older

### Input fix
- Frame counting, practice recording and Frame Advance are back to how v1.8.1 did them
- Only the run being recorded is saved and played; an older longer attempt is no longer used
- Frame Fix can no longer pull the player to another part of the level
- REC / PLAY / STOP is shown at the top of the screen

### Recording
- Practice mode no longer loses the inputs from the start of the level
- Player speed and ground state are restored at checkpoints
- The menu shows the input count of the run being recorded

### Playback
- Record and Play always begin at the start of the level
- Playback no longer places checkpoints, including Auto Checkpoint
- Frame Advance pauses the music
- The song is re-synced while recording or playing (not in Practice, StartPos, platformer or levels with song / time warp triggers)

### Updates
- The popup only says which version arrived
- Checked on the main menu at start and every 3 minutes
- Uses version.txt first, so the GitHub API limit matters less; errors show a code
- Tells you if you already have or already installed the version
- Every build has its own version tag

### Android
- Video render is turned off, and the FFmpeg API mod is no longer needed

### Look
- Brighter banana yellow theme
- Fixed menu buttons changing size and jumping

---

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
