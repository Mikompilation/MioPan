# Plan: a 60 Hz simulation step that scales to any rate

Status: **all stages are built and pass.** Written
2026-12-18 from reading the code. Paths are relative to `zero_rom/zero2np/src/`.

This revisits "Option 1" in `SKILL.md` Part 5, which was rejected because it
meant rescaling timing constants across the whole game. This design does not
rescale them: authored constants and integer timers stay in original frames.

## Goal

- Mio, ghosts, cameras, aiming and effects really simulate at 60 Hz.
- 60 is a setting, not an assumption: the same code runs at 72, 120, 144 or a
  variable rate.
- At the original rate the game behaves exactly as it does today, and that is
  checked by a test rather than by eye.

## The design

One **original frame** (OF) is the game's native tick: two fields, 1/30 s in
NTSC, 1/25 s in PAL. Each tick covers a *step* of `0 < step <= 1` OF. The host
gives the game two views of it:

| | Meaning | At 30 | At 60 | At 144 |
|---|---|---|---|---|
| `StepDelta()` | fraction of an OF this tick covers | 1 | 0.5 | ~0.208 |
| `StepFrame()` | did this tick complete a whole OF? | always 1 | every 2nd tick | about every 5th |

Every piece of per-tick code then belongs to one of three classes:

1. **Continuous** -- positions, angles, poses, camera easing. Runs every tick,
   scaled by `StepDelta()`.
2. **Discrete** -- AI opcodes, event scripts, integer timers, random rolls,
   damage, one-shot sounds. Runs only when `StepFrame()` is set, **unchanged**.
3. **Draw** -- must submit every tick, but may only advance its own counters
   when `StepFrame()` is set.

Why this shape:

- `if (timer == 20)` and `timer++` stay correct at any rate when they sit in
  discrete code. Nothing becomes a fractional counter, so durations are right
  by construction and nothing double-fires.
- Random rolls happen as often as they always did.
- The existing `GetPALMode()` adjustments stay as they are. They describe an OF
  in PAL, and the step multiplies on top.
- Nothing in it mentions 60. Going faster changes the clock, not game code.

The ROM already has this shape in one place: `SceneEffectMain()`
(`graphics/scene/scene_effect.c:582`) runs once per whole frame crossed.

### Rules

- **Step is fixed point** (units of 1/65536 OF), with the remainder carried, so
  60 Hz is exactly one half and nothing drifts over a long session.
- **`step` never exceeds 1.** If the machine cannot keep up, a tick simply
  covers more: a 60 Hz game that misses a field takes a step of 1, which is
  today's 30 Hz behaviour at the right speed. Below 30 it slows down, as now.
- **Rates are per phase.** Only phases on an allowlist run fast. Everything
  else keeps a step of 1 and two fields, exactly as today. Menus, puzzles,
  album and saving therefore cannot regress while play is being converted.
- **Phase changes commit only on a whole OF** (`GPhaseSysMain()`,
  `main/gphase.c:597`), so every init/first-update pair stays aligned.
- **Movies are native at one field** (`SetVBlankWaitNum(1)` in `PlayMovie()`),
  so step is `elapsed fields / native fields`, never "elapsed / 2".

### Helpers (new: `miopan/os/miopan_step.{h,cpp}`)

| Original | Converted |
|---|---|
| `pos += v` | `pos += v * StepDelta()` |
| `x += (to - x) * k` | `x += (to - x) * StepEase(k)` = `1 - pow(1 - k, step)` |
| `v *= k` | `v *= StepDecay(k)` = `pow(k, step)` |
| `n++`, `if (n == N)`, `GetRndSP()` | unchanged, inside `if (StepFrame())` |

With a step of 1 each helper must return the original value **exactly**, by an
early return, so the original rate stays bit-identical.

## What the code already gives us

| System | Where | State |
|---|---|---|
| Animation | `motAddFrame()` `graphics/motion/motion.c:871` | Fractional accumulator with catch-up. One multiply. |
| Animation events | `motAniTimerCodeExec()` `graphics/motion/anicode.c:95` | `<=` test, then cleared. Cannot double-fire. |
| Mio's speed | `movGetMoveval()` `graphics/motion/mdlact.c:599` | From a table indexed by whole frame, so two half steps sum to the original step. |
| Ghost movement | `EneMoveCtrl()` `ingame/enemy/enemy.c:2545` | Separate from decisions and already rate-scaled (`ani_reso / 200`). |
| Ghost decisions | `EneRule()` `ingame/enemy/enemy.c:2296` | Calls them separately, so they can be gated as they are. |
| Map cameras | `ingame/camera/map_camera.c` | Four-corner camera is a function of position. |
| Mouse and gyro aim | `MioPan_InputAimLook()` | Already distance, not rate. Must not be scaled. |

## Size

Pattern counts in game code with comments stripped, excluding `miopan/`,
`sdk/`, `debug/` and the IOP side. They are search hits, not a work list:

| | All | effect | plyr | enemy | camera | photo | map |
|---|---|---|---|---|---|---|---|
| Counter steps | 439 | 83 | 76 | 30 | 7 | 35 | 15 |
| Decimal steps | 217 | 134 | 18 | 23 | 11 | 9 | 5 |
| Exact/modulo frame tests | 190 | 54 | 25 | 22 | 6 | 12 | 6 |

Counters and exact tests mostly end up gated, not rewritten. The decimal steps
need a decision each, and **effects hold well over half of them**. Effects are
the largest part of this project, not Mio or the ghosts.

## Stages

Each stage lands on its own with the original rate still the default.

### 0. Safety net

- Record and replay input per OF, with a fixed random seed.
- At each whole OF, log a hash and key values: Mio, sister, ghost slots, event
  state, timers, random state.
- Compare runs at 30, 60, 144 and a randomly varying step.

**Done when** two 30 Hz replays of the same recording match exactly. If they
do not, find out why first (file loading and audio replies arrive from other
threads), because every later stage depends on this comparison.

**Built 2026-12-18.** `miopan/replay/` records and replays, `tools/replay/`
drives it:

```
python tools/replay/replay.py record fight --chapter 8 \
       --script tools/replay/scripts/wander.txt --ticks 6000 --fast
python tools/replay/replay.py check fight --fast
```

How it works, and what later stages have to keep true:

- **Only what comes from outside is recorded**, through `MioPan_ReplayValue()`:
  pad, mouse and gyro look, the IOP status block, movie end, depth-probe
  answers, the calendar. Anything new the simulation learns from a clock, a
  thread or the GPU has to go through it too.
- **Files land between ticks.** The loader thread fires game callbacks
  mid-tick, so it is held at a gate and drained by `FileLoadReplayBarrier()`.
- **A replay is silent.** The game follows the recorded IOP status, so the live
  sound threads get no commands. With them, a stream was reused before it was
  free and the IOP stopped for good.
- **Values are kept by original frame**, matched by order within a tick.
  Recordings are always made at the original rate; a faster run reads the same
  block on each of the frame's ticks, and mouse and gyro travel is split
  between them.
- The state log has readable columns plus a hash of each block in
  `save_game_data[]`.

Checked: 8 chapters of 6,278 ticks each, recorded once and replayed twice, all
244 columns equal, with doors, two fights, a death and a movie; six shorter
ones recorded at normal speed with live sound and replayed flat out. Changing
the stick in one tick of a recording was reported at that tick.

Not covered: cutscenes driven by `GID_STORY_SCENE`, puzzles, saving, Mission
Mode, and menus used with the mouse pointer, which is not recorded.

It found one port bug: `sceVu0ScaleVectorXYZ()` did not store W, which left
stack contents in `plyr_wrk.spd[3]` during animation blends (fixed).

### 1. The clock

- Add the step module; have `vfunc()` (`system/os/system.c:9775`) wait the
  phase's field count and publish the step.
- Phase allowlist (empty) and the whole-OF commit rule in `GPhaseSysMain()`.
- Split the uses of `sys_wrk.count`. It stays per tick, because nearly all of
  them pick a frame buffer. Move the time uses to an OF counter: cloth wind,
  rope wind (two) and ghost texture animation (`accessory.c:943`, `:1349`,
  `:1359`, `mdlwork.c:541`).

**Done when** the stage 0 comparison is identical to before the change.

**Built 2026-12-18.** `miopan/os/miopan_step.{h,cpp}`; its own test is
`tools/replay/step_test.cpp`. What differs from the sketch above, and what the
next stages can rely on:

- **The commit rule lives in the wait, not in `GPhaseSysMain()`.** An end
  callback runs in the tick that queues the change, so holding the change back
  would have run the old phase again after its own end. Instead, when a change
  is queued `vfunc()` waits out the rest of the frame, so the next tick is
  whole. A change queued after the wait (soft reset, end callback) completes
  the frame on the spot.
- **`GPhaseRunsFine()`** (`main/gphase.c`) holds the allowlist. It is empty:
  the game still ticks at the ROM's rate.
- **`MIOPAN_STEP=2`**, or `replay.py check --step 2`, asks for 60 Hz where the
  allowlist permits.
- **In a replay a missed field is ignored**, so a busy machine cannot change
  the result.
- The wind's and the rope's clocks and the ghost texture animation count
  original frames (`MioPan_StepFrameCount()`). `sys_wrk.count` counts ticks.

Checked: 11 recordings made with the stage 0 build, 62,058 ticks, all columns
equal. With normal play let through temporarily: 60.00 ticks a second, one
logged row an original frame, and no phase entered on part of one. Not checked:
PAL, where the same arithmetic gives 50.

### 2. Input

- Discrete code keeps reading `pad[]`. On ticks that do not complete an OF,
  `one` and `rpt` read 0 and hold counts do not advance. A press between whole
  OFs is latched for the next one, so it is neither lost nor seen twice.
- Stick, mouse and gyro values are fresh every tick.
- `PadInfoTmpSave()` (quick-turn history) is discrete.

Button presses therefore keep today's timing at first. The shutter is the one
worth a dedicated fast path later (stage 7).

**Built 2026-12-18.** `system/pad/pad.c`, `miopan/io/miopan_input.cpp`. What
code on either side of the line can count on:

| | Tick completing a frame | Tick in between |
|---|---|---|
| `one`, `rpt`, a count of exactly 1, stick repeat | as the ROM | never set |
| `now` and "count is not 0" | anything down since the last frame | down right now |
| sticks, pressure, `an_dir`, `an_rot` | now | now |
| mouse and gyro look | whatever has not been read yet | the same |

- The ROM's counting code runs only on whole frames, on its own saved state,
  so it is unchanged. Taps in two frames running read as one hold, as they
  always have.
- **Look is a distance and is spent once.** Code that asks every tick gets each
  tick's share; code that asks once a frame gets the lot. So the cameras can
  move from one to the other without touching the input layer.
- The host's own counters went the same way: wheel notches, the mouse buttons
  for the Camera Obscura and the menu mouse go by the frame; key ramps are
  scaled by the step.
- The quick-turn history and the 60-frame soft reset count frames.

It also corrected stage 1: the wait is in the middle of `after_super()`, so
its answer must not apply until the next tick. `MioPan_StepBeginTick()` does
that. **Code after the wait is still in the old tick.**

Checked: the 11 recordings at the original rate, all columns equal. With
normal play let through at two ticks a frame: what the counting code is told
equals the original rate's on every frame, no press showed on a tick in
between, 1,156 generated taps that lived in one such tick all arrived once,
and no mouse travel was lost or doubled. Not checked: real hardware, the gyro
and the wheel at 60 Hz.

### 3. Draw path safe to run every tick

Allow `GID_STORY_NORMAL` at 60 with **all** logic gated. The picture should
look like the 30 Hz game, drawn twice.

- `IngameDrawSub()` (`ingame/ingame.c:635`): gate the advancing half of
  `FadeMain()`, `CallVibrate()`, `EvDispMain()`, `MisDispTimeProc()`,
  `EneDmgMain()`, `EneHitEffectMain()` and the `Run*` / `Set*` screen effects;
  keep the drawing half per tick.
- One-frame effect requests must survive until the next whole OF, or anything
  requested by gated code flickers at 30 Hz.
- Blur and overlap blend with a saved earlier picture. Refresh that picture
  only on a whole OF, so trails keep their length at any rate.
- Gate `SndMain()`; keep the rest of `ee_iopMain()` per tick so queued commands
  still go out.
- Add a debug check that compares the draw list of a whole-OF tick with the
  next one and names anything missing. That catches flicker without playing
  every scene.

**Done when** the check is clean and discrete state matches the 30 Hz replay
exactly. This is the stage that proves the approach.

**Built 2026-12-18, and not the way the list above says.** Gating about sixty
effect functions one by one would have touched the ROM's code everywhere.
Instead a frame is **drawn again** (`miopan/os/miopan_redraw.h`):

1. Before a whole frame draws, the state its drawing changes is saved.
2. A tick in between puts that state back, gives the drawing the random numbers
   it had, and runs the same code: same counters, same particles, same one-frame
   requests, so the same picture.
3. Afterwards the state is set to how the first drawing left it, so nothing the
   second one did or was told can reach the logic.

`one_Story_Normal()` is split into logic, on whole frames, and
`StoryNormalDraw()`, on every tick. `GID_STORY_NORMAL` is on the allowlist, so
**Settings > Graphics > "Run normal play at 60 Hz (experimental)"** (`[simulation]
rate = 60hz`, or `MIOPAN_STEP=2` for one run) ticks it at 60 Hz. It can be
switched while playing: a redraw that follows a frame nobody saved draws on from
the state as it is, and goes back to it.

What later stages can rely on, and have to keep true:

- A static that drawing changes needs `MIOPAN_REDRAWN(name)`. Blocks in PS2
  memory are listed at save time (`motRedrawList()` in `motion.c`: keys being
  blended, morph channels, cloth).
- **Ghosts and butterflies are animated by their drawing**, and two of a kind
  share one model, so posing cannot simply be skipped the second time.
- `MioPan_Redrawing()` keeps out what cannot be put back: sounds, file loads,
  rumble, texture coordinates moved in a model, and pictures kept for later (the
  cross-fade's old view, the blur trail).
- The sound exchange and the events window's jumps go by the whole frame.
- Stage 4 can move the camera on a tick in between: drawing again projects the
  effects through whatever camera is current.

**The checks, and how to run them.** `MIOPAN_DRAW_CHECK=<file>` with
`tools/replay/drawcheck.py` compares all of the game's variables, the emulated
RAM and the draw list around every redraw. `MIOPAN_DRAW_CHECK_WHOLE=1` lists what
a whole frame's drawing changes instead, which is what has to be registered. Run
it when drawing code changes: a hole need not show in a given recording.

Measured on the 11 recordings (62,058 frames):

| | |
|---|---|
| State at 30 Hz and at 60 Hz against stage 0 | every column equal, both |
| Variables and RAM changed by 39,387 redraws | none |
| Draws that flicker | none |
| Draws that differ | 93: a light shaft's scroll, one frame ahead (54); an item in Mio's hand, most likely its shadow trailing a frame in the original (36); the full-screen warp, not explained (3) |
| Pacing in play | 16.67 ms a tick, with and without display smoothing |
| Work per tick, chapter 9 | about 6 ms, the same as at 30 Hz, so twice as much a second |

Not checked: textures captured from the screen are not compared, only the draws
that use them, so the blur trail was reasoned about and not measured. The item
pick-up, thunder, door-seal and screen-saver effects barely appear in these
recordings. PAL has not been run.

### 4. Mio, cameras and aiming -- built

**Not built as planned.** The plan was to move her half a step on each tick,
scaling every continuous statement. Instead the tick in between *forecasts*:
`MioPan_ForecastRun()` (`miopan/os/miopan_forecast.{h,cpp}`) runs the ROM's own
code one whole frame ahead, on this tick's stick and mouse, draws her and the
camera the share of the way there that has passed, and then puts everything
back with stage 3's saved state. The tick that completes the frame runs the
ROM's code unchanged from the frame before. So:

- The game's state at 60 Hz is **bit for bit** the state at 30, walls, triggers
  and animation events included. No tolerance is needed, and nothing had to be
  split into continuous and discrete halves.
- It is not frame interpolation: nothing is shown late, and the next picture
  after a stick or mouse moves already shows it. If the input changes inside a
  frame, the frame ends elsewhere than forecast, by half a frame's difference.
- It takes any share (`MioPan_StepProgress()`), so more ticks to a frame need
  no new code.

How the pieces are placed:

- **Pose.** `PlyrForecastPose()` runs `CalcGirlCoord()` a frame ahead, and
  `PlyrForecastPoseBlend()` turns each bone part of the way from the pose that
  was last drawn. She is drawn a frame behind her `mbox.pos`, as in the ROM.
- **The step.** `PlyrForecastMove()`: only the modes she is steered in. In the
  others (damage, doors) the pose moves every tick, but not the camera's own idea
  of where she will be.
- **The game's cameras** run a frame ahead and are blended. One that would cut
  (over 300 units, 30 degrees or 15% of zoom) stays where it is until it does.
- **Finder, first and third person** are placed, not blended: their per-frame
  rates are multiplied by `MioPan_ForecastShare()`, which is 1 outside a
  forecast. Mouse and gyro travel is looked at, not spent, so the completing
  tick still gets all of it. What chases the view (the torch) aims for where it
  will be at the end of the frame (`tp_ahead_*`).
- **Side effects** ask `MioPan_Forecasting()` and stay out: footsteps, dust,
  morph vertices, room and area changes, overlaps, the quake.
- `bpos` is set so that `pos - bpos` is still a whole frame's movement, which is
  what the candle sway reads.

New state such code changes must be named with `MIOPAN_REDRAWN()`. The draw check
found all of it: a hole shows as a variable changed by drawing.

**Checks**, all 11 recordings:

| | |
|---|---|
| State at 30 Hz against the recordings | every column equal |
| State at 60 Hz against the recordings | every column equal |
| 60 Hz and random rate switches against 30 Hz, in the game's, first-person and third-person views (3 recordings each) | equal, but for the "ghost hidden" bit of one ghost, which differs between two 30 Hz runs as well (a GPU answer, not recorded for those views) |
| Where the drawn tick sits between its neighbours: body, head, camera, aim, torch | median 0.500 (0.5 is even), 5th-95th percentile mostly within 0.498-0.502 |
| The same for the hand, and for the eye while she slides along walls | median 0.50, percentiles 0.44-0.53 |
| Pacing in normal play, chapter 6, RelWithDebInfo | no tick late; ~5 ms of work in 16.7 |

The draw check's ODD list is now long by nature, since she and the camera move,
and a kind can count as FLICKER a few times in a run without anything blinking:
the torch leaves one object before it reaches the next, so there is one shadow
fewer for a tick. Logging which objects cast one found 1 tick in about 4,500
without a shadow both its neighbours had. A kind that flickers often is a fault.

**Not checked:** playing it by hand, PAL, a real controller or gyro, battles and
damage, riding a camera that follows Mayu.


### 5. Ghosts, sister, cloth -- built

Stage 4's way carried over: pose the next frame, draw part of the way there, put
it back. State at 60 Hz is still bit for bit the state at 30. `MioPan_ForecastRun()`
now takes everybody.

- **One pair of calls does the blending** for any `ANI_CTRL`:
  `MioPan_ForecastKeepPose()` remembers the pose a model is in,
  `MioPan_ForecastBlendPose()` goes part of the way to the one it has been given
  since: bones, and the vertices posing writes (`motListVertices()`). Those are in
  the space of the bone they hang from, so they go with the body.
- **Cloth and hair.** Cloth is a simulation and stays on whole steps; two
  results are blended. The sisters' hair is not cloth but a morph driven by a
  spring (`mimSetVertex()`), handled the same way. Their default costumes have no
  cloth; most ghosts do.
- **Mayu** is posed after her step, so `SisterForecastMove()` runs her own code
  ahead: following, waiting, being pushed aside. Damage, doors and her behaviour
  script are left out and she goes on as she was. It runs before the camera
  because she can push Mio back out of her. What she looks at is taken to move on
  as it did, since the next target is not complete at that point.
- **Ghosts** are posed by the code that draws them. `EnemyForecastMove()` takes
  the rule's step (`EneMoveCtrl()`), and `EnemyDrawOne()` poses twice: as the last
  frame did, then a frame on. Scripts are never run ahead. They mostly place a
  ghost rather than move it, but can glide one (`EJobB19()`), which is read off
  what the ghost did beyond its step: the same twice running goes on.
- **Flying creatures** the same, with `FlyMove()`.
- Ghosts sharing a model are posed one after another, so the state is held around
  the step ahead (`motHoldState()`).
- Sounds and rumble are refused while forecasting.

**Checks**, on the 11 recordings and two new ones of 12,000 frames
(`tools/replay/scripts/fight.txt`, chapters 3 and 8 counted from 0), plus six
kinds of ghost put in front of her with a temporary hook, in the open and through
the viewfinder:

| | |
|---|---|
| State at 30 and 60 Hz against the recordings | every column equal |
| Random rate switches, and the first- and third-person views | equal, but for the "ghost hidden" bit (stage 4) |
| The six ghosts' fights, 30 against 60 | equal, but for the same bit |
| Where the drawn tick sits between its neighbours (0.5 is even): ghosts, weapons, flying creatures, Mayu's body, hair and cloth | median 0.500, 5th-95th percentile 0.49-0.55 |
| Mayu's head and hand while she watches Mio walk | median 0.500, 0.41-0.54 |
| Work a tick, RelWithDebInfo: with Mayu / with three ghosts | 5.2 / 5.9 ms mean, 7.3 / 10.2 ms p99, of 16.7 |

Uneven for a tick or two, by design: a scripted glide starting or stopping, and a
ghost whose script changes its animation or puts it somewhere else.

**Not checked:** playing it by hand, PAL, the costumes with skirts, and grabs seen
up close (the damage phase itself runs whole frames).

### 6. Effects, then the other phases -- built

**Effects were not converted file by file.** They move by being drawn, so a tick in
between draws twice (`StoryDraw()`, `ingame/ingame.c`): the last frame again from
its saved state, then, out of sight, the next one from the state that frame left
(`MioPan_RedrawAhead()`). `MioPan_RendererBlendAhead()` moves every sprite of the
first part of the way to what it became in the second, and drops the second. The
HUD, fades and text come along.

- **Pairing.** Sprites are told apart by looks and order. A run as long as before
  pairs member by member; one that grew or shrank pairs each with the nearest of the
  next few. Where it is not clear who became whom, the sprite stays as it was. A
  picture that slides moves; one swapped for the next of a sequence does not.
- **Models** are known by file and matrices. People, the room and shadows are not
  drawn ahead at all, which is what keeps it cheap.
- **Furniture** is moved by logic, which is not run ahead. The renderer keeps the
  last three frames' matrices, and what moved steadily goes on.
- **What logic draws** (message windows, fades) is kept from the whole frame and
  shown again (`MioPan_RendererKeepDrawn()` / `DrawKept()`).
- **Logic after the drawing.** The message phase runs events after it draws, and they
  can swap a model. So a block is only wound back if nothing changed it since it was
  drawn, and memory that is no longer listed is left alone. Getting this wrong crashed.
- A pose is named with `MIOPAN_POSED()`, what drawing changes with
  `MIOPAN_REDRAWN()`. Only the second is wound on for the drawing ahead.
- A load, a release or a sound inside drawing has to ask `MioPan_Redrawing()`: the
  chapter title let its picture go a frame early until it did.

**Phases at 60 now:** normal play, damage, doors, message windows, documents, a
ghost's death, the moments before a game over, and live cutscenes. Each passes
`MioPan_ForecastRun()` who is free to move.

**Cutscenes need no forecast.** They run on a time line that can be asked for a point
between two frames (`FodSeek()`; PAL always needed that). `SceneShow()` draws it, posing
people at both frames and blending so their clothes follow. The effect script stays on
whole frames, and nothing is blended across a cut.

**Checks:**

| | |
|---|---|
| State at 30 and 60 Hz, 13 recordings | every column equal |
| Fights, Mio's death, a ghost's death (forced) at both rates, with a temporary hook | equal, but for the "ghost hidden" bit (stage 4) |
| 34 of the 37 live cutscenes, one after another, at both rates | equal |
| Sprites in chapters 6 and 9: how far from halfway | 0-1% of their step |
| The same for chapter 1's ~1,100 particles a frame | 12%, of steps of a thousandth of the screen |
| People and cameras in doors, messages, damage and cutscenes | median 0.500 |
| Work a tick, RelWithDebInfo: chapter 1's particles / the fight | 7.5 / 5.8 ms mean, 10.3 / 9.8 ms p99, of 16.7 |

Cutscenes 3, 8 and 24 could not be tried: started out of place they stop the game, at 30
and before this change too.

**Still at 30:** menus, the map, the pause screen, puzzles, saving, the moment a
photograph is developed, loading into a cutscene, Mission Mode's own screens, the
title. And in play: curtains and other hanging cloth (`acsChodoClothCtrl()`), flowing
water, brightness that logic sets, and the sound's listener.

**Not checked:** playing it by hand, PAL, film (PSS) movies beside it, a slow machine.

### 7. Beyond 60 -- built

**The clock.** `vfunc()` still waits on the V-blank semaphore, but the V-blank thread
can divide a field into beats (`MioPan_PacingSetBeats()`) and signal each. A tick takes
one beat and `miopan_step.cpp` counts beats as it counted fields, so a late tick covers
more of them. Beats are only there while a phase runs fine. Rates are therefore
multiples of 60 (50 in PAL): a whole number of ticks to a frame keeps every in-between
where it belongs. For a display that is no multiple, 144 Hz say, the presenter fills
the gap, a tick of 8 ms late instead of 33.

**The rate** (`miopan_rate.{h,cpp}`). The setting is the most there may be. What runs is
the fastest rate that

- the display can show, and shows evenly (240 takes 60, 120 or 240, never 180), and
- the last 64 in-between and 64 whole ticks would have fitted. It drops at once and
  rises after 2 s of room to spare; a rise that did not last is tried less and less often.

**In step with the display** (`MioPan_PacingFieldTicks()`, display mode only). Where fields
and refreshes are multiples to within 0.2%, fields follow the presenter's refresh slots,
nudged by at most 1%, so that a frame is ready just ahead of a refresh. The presenter then
shows a tick's first refresh at 1/m and its last at 1 -- with one refresh to a tick, each
as it is, with no interpolation and no delay. One late hand-off must not move it: following
the worst one lost the lock for seconds, so it follows what 94% of them need.

**The shutter.** The shot is still taken when the frame completes, which is what keeps it
the same game, but the finder stops turning where the button went down
(`PadShutterShare()`); what the mouse or gyro does after is kept for the next frame.

**Testing it.** `replay.py play --ticks-fall random` makes lateness and rate up on every
tick; `live` lets them fall as in play. `rate_test.cpp` drives the rate chooser. A replay in
a view the recording was not made in used to take the mouse on the desk for an answer:
now and then a run went its own way for it.

**Checks** (RelWithDebInfo, Core Ultra 7 155H, 240 Hz display):

| | |
|---|---|
| State at 30, 60, 120, 240 Hz and with a random step, 13 recordings | every column equal |
| Third and first person at 240 Hz, 2 recordings | equal, but for the "ghost hidden" bit |
| Mio, Mayu, ghosts, camera at each eighth of a frame | where they should be to 0.001 |
| Rate reached live, setting "as the display" | chapters 4 and 6: 120 Hz for 87% of the time; a light room: 240 |
| Presents there | 240 a second, half at t = 0.5 and half at 1, in step 92-95% of the time |
| Work a tick at 120 Hz, display mode | 4.4 ms mean, 7.0 ms p99, of 8.3 |

Chapter 1's particles take 7.5 ms at p90 and go back and forth between 60 and 120. After an
hour of these tests the laptop took 2.4 times as long over the same scene; the game dropped
to 60 by itself.

**Not done:** 240 Hz in ordinary rooms. Every in-between draws the frame twice, once for
where the next one will be; drawing that once a frame and moving it to each tick's camera
would save most of half. Field mode is not locked to the display, so ticks above 60 can
slip a refresh now and then.

**Not checked:** playing it by hand, displays other than 240 Hz (144 and 165 only in
`rate_test.cpp`), VRR, PAL, the shutter's hold with a real mouse or gyro.

## Risks

| Risk | Answer |
|---|---|
| Discrete code that also draws: flicker | Draw-list check, stage 3. Few direct draw calls were found in player, enemy, camera, event and map code (about 18). |
| Half-converted objects judder: they move on one tick and stand on the next | Expected until stage 6. Keep 60 behind a debug switch until then. |
| Wall sliding changes with smaller steps. `MapHitCheck()` resolves by pushing out, up to 4 passes, then rewinds. | Settled in stage 4: steps are whole, so it does not. |
| Photo damage depends on exact timing | Judgement stays on whole frames; stage 7 holds the aim where the shutter was pressed. |
| CPU cost: game work runs twice as often | Release measured ~3.4 ms a tick in one room, so 60 is easy and 240 is marginal. Debug had rooms above 15 ms, which will fall back to 30. |
| Drift from the ROM reconstruction | Mark each change `PORT:`. A step of 1 stays bit-identical, so ROM comparisons still hold. |

## Decision points

1. **After stage 3:** if the draw path cannot be made clean at a reasonable
   cost, stop. Interpolation stays, and little is lost.
2. **After stage 4:** play it. Mio, camera and aiming are where the added
   responsiveness should be felt. If it is not worth it there, stages 5 and 6
   will not change that.
