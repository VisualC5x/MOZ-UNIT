### Fixed
- **Biggest fix:** dying in Practice mode no longer resets the recorded macro inputs to 0 (a major bug in many earlier versions)

### Mod page
- Downloads, Released and Updated are filled from all GitHub releases
- The changelog keeps every version and updates itself on each release

### Recording
- Finishing a level no longer wipes the recorded macro (the longest attempt was deleted before Auto Save)
- The on-screen input count no longer drops after a death in Practice
- A Practice respawn keeps every input recorded before the checkpoint

### SuperTools
- StartPos Switch no longer drops a running recording
- Hitboxes show the trail of both players in dual mode

### From xdBot
- Frames are counted from the level time, so teleports cannot shift the macro
- Practice checkpoints restore the whole player state while recording
- Frame Fix only corrects position and rotation; the path no longer blocks deaths
- Record your macros again: old ones used the previous frame clock
