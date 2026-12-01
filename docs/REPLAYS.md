# Replays (plan, 2026-11-30)

The user's design: every match (online and offline) recorded automatically; Options > Replays lists them (date,
version, arena, game type, players), watch, rename, delete; renamed ones are kept, the others overwritten oldest first
past the "Replays kept" setting (and "Always record" on/off). Watching is photo mode on the replay: pause, rewind, speed,
every camera and the free camera; each battle plays to its end with the final kill cam (if it was on), the winner banner
and the results; a Versus Tournament or a playlist is one file, battle after battle. A replay needs the mods it was
made with. Another version plays it when the game's memory layout is the same (the header's `layout`, below): the menu
warns it may play differently and names the version for the exact match. A different layout can't take its keyframe
(functions, tables and pointers elsewhere: it would crash, not just differ), so Watch is off and the menu names the
version to get.

## Why it is small

The game is deterministic (the kill cam and rollback depend on it): the same state and the same inputs play the same
frames. A replay is the state at a battle's start (a keyframe) and every human's input of every frame after it. Photo
mode's rewind keeps a whole machine every 2 seconds instead (hundreds of MB): for jumping anywhere at once, not for
keeping.

## The file (replays/<date>_<time>.tm2r, or the name it was given)

- Header: magic, format, the game's version, its layout (`layout = <id>-<state>`: the recompiler's `rc_layout_id`, a
  hash of where every function, moved table, port section and port array is, then killcam_state_layout's hash of the
  port's kept blocks; v1.1.4 files have none, replay.c's known_layouts gives theirs), the date, the arena, game type, mode, the players' names and cars, the mods
  (uid and fingerprint), online or not, the Vanilla Plus values the match ran with, the result line.
- Keyframes ('K', frame number): the whole machine as the network sends it to a joining PC (killcam_state_save +
  the devices: VRAM, its banks, SPU RAM), zero runs packed then deflated (net/game_tm2.c's 'Z' state: about 3 MB). One
  at each battle's start (offline: frame 0; online: the host's state once in place, the start every machine shares), and
  one after each event the inputs do not carry (a resync's state; a player leaving, coming back or dropping in: the
  rollback state of the first step that is final after it, rb_state.c, laid over the battle's keyframe).
- Frames ('F', blocks of 600): per frame, per human of the match, the four input words the kill cam records
  (killcam_input: pad, steering, easy buttons, throttle) and which were read; deflated. Written 4 seconds behind the live
  frame, so a rolled-back frame is written as it was finally run.
- Battle end ('E'): the winner and results, as shown.

## Playback

The battle loaded as the match was (its arena and cars, offline, the header's settings), then the keyframe put in place
(as a joining PC takes the host's state) and the frames given back through killcam_input (as the kill cam replays).
The port's rules that read "online" read the replay's flag instead while one plays (vp_on's values from the header too).
Checked against the recorded cars' hash every second (the kill cam's check): a replay that parts shows a note and stops
there rather than playing a different match.

## Order

1. The recorder (no effect on play), the file, the two settings.
2. Playback of an offline battle, then of an online one (its keyframes, the "online" flag).
3. Options > Replays (watch, rename, delete).
4. The viewer: photo mode on it (pause, rewind from the snapshots it keeps while playing, speed, cameras), the ending.
