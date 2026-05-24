# Braid-Style Rewind

**Status:** complete
**Started:** 2026-05-24
**Completed:** 2026-05-24

## Goal

Record a ring buffer of `gMarioState` snapshots every frame; while the player holds a bound key, restore Mario's state from progressively-older snapshots so Mario rewinds his motion like the early-game mechanic in Braid. **The world (enemies, objects, timers, music) keeps running forward** — only Mario rewinds. **Collisions still fire** while rewinding: enemies notice Mario at his rewound position, coins get touched, lava sizzles. Mario's *position* is scripted backward by the buffer, but he's still a "live" object in the world. Releasing the key resumes normal play from the rewound position, with damage Mario absorbed during the rewind applied to his health.

## Decisions

| Question | Choice |
|---|---|
| Rewind input model | **Hold to rewind** (Braid). One game-frame back per real frame held. |
| Snapshot scope | **Comprehensive** — pos, vel, action+state+timer, faceAngle, health, hurtCounter, peakHeight, numCoins, particleFlags, flags, input, animation index. Enables death-rewind, coin-count revert. |
| Damage during rewind | **Sticks to release.** Snapshot restores Mario's health each frame *during* rewind (so death-rewind works and the player can see Mario "rewound"), but a side accumulator tracks any negative health deltas the world applied; that accumulated damage gets applied to Mario the moment the key is released. |
| Moving floor moved away | **Mario floats in mid-air** at his recorded position. Falls naturally when rewind ends. Snapshot position is restored verbatim regardless of current geometry. |

## Implementation plan

Frame-loop semantics during rewind:

1. **Geometry / interactions still run.** `update_mario_inputs`, `mario_handle_special_floors`, `mario_process_interactions` (steps 1–3 of `execute_mario_action`) fire on Mario at his restored position — Goombas see him, coins touch, lava can hurt him.
2. **Action dispatch is skipped.** The `while (inLoop) switch (...)` block (step 4) is cancelled by a listener — Mario doesn't compute forward motion or run a qstep.
3. **Snapshot restore replaces step 4.** Mario's tracked fields are overwritten from the snapshot at `(frameIndex - rewindOffset) % BUFFER_SIZE`. `rewindOffset++` per frame held, clamped to `BUFFER_SIZE - 1`.
4. **Damage accumulator.** Before each frame's restoration runs, capture how much damage Mario's pre-restore state took this frame (via the existing `PlayerHealthChange` event). Add the magnitude to a static accumulator. On rewind key release, apply accumulated damage to current health and reset the accumulator.
5. **Post-update steps still run** (hitbox, squish, etc.) so animations track Mario's restored pose.

Concrete event work:

- [ ] **Add a new cancellable event** `MarioActionDispatch` in `src/port/hooks/list/PlayerEvent.h`, fired in `execute_mario_action` (`src/game/mario.c:1734`) wrapping the `while (inLoop)` switch. Listener cancels it during rewind.
- [ ] **Add a per-frame snapshot event** `MarioPostFrame` in `PlayerEvent.h`, fired at the end of `execute_mario_action` after the post-update steps (around `mario.c:1789+`). Listener writes a `MarioSnapshot` into the ring buffer; if rewind active, this event also performs the restore for *next* frame's reference.
- [ ] **Register both events** in `PortEnhancements_Register()` and add `CALL_EVENT` / `CALL_CANCELLABLE_EVENT` at the decomp sites.
- [ ] **Implement the rewind module** as a new file under `src/port/mods/` (probably `src/port/mods/Rewind.cpp`) or a self-contained block in `PortEnhancements.cpp`:
  - Ring buffer of `MarioSnapshot` structs, sized 300 (≈ 5 seconds at 60 fps).
  - Static `frameIndex`, `rewindOffset`, `damageAccumulator`, `rewindActive`.
  - Listener on `MarioPostFrame`: if `!rewindActive`, write snapshot to `buffer[frameIndex++ % SIZE]`. If `rewindActive`, apply snapshot at `(frameIndex - rewindOffset) % SIZE` to `gMarioState`, increment `rewindOffset` (clamped).
  - Listener on `MarioActionDispatch`: if `rewindActive`, `event->cancelled = true`.
  - Listener on `PlayerHealthChange`: if `rewindActive` and `ev->health < gMarioState->health`, add `(gMarioState->health - ev->health)` to `damageAccumulator` and cancel (so health doesn't drop during rewind).
  - On key release: if `damageAccumulator > 0`, subtract it from `gMarioState->health` (with normal death-trigger logic if it goes to 0), reset accumulator.
- [ ] **Hook the rewind key.** Investigate libultraship's input system — looks like CVars hold key codes and the port checks them per frame (see `src/port/Engine.cpp` for the Tab-key alt-asset toggle). Add a CVar `gCheats.RewindKey` defaulting to some sensible key (right-mouse or backslash), poll it in the per-frame snapshot listener: pressed → `rewindActive = true`, released → `rewindActive = false; apply accumulator`.
- [ ] **Area transitions clear the buffer.** Listen on `ChangeLevel` / `LevelScriptBeginArea`, reset `frameIndex = 0`, `rewindOffset = 0`, accumulator = 0. Stale `m->floor`/`m->area` pointers from previous area would otherwise be a footgun.
- [ ] **CVar + menu.** `gCheats.Rewind` toggle in the Cheats section. Key-bind exposed somehow (combobox of keys? text entry?).

## Notes / decisions

- **Pointer fields aren't snapshotted.** `m->floor`, `m->wall`, `m->ceil`, `m->area`, `m->marioObj`, `m->controller`, `m->statusForCamera` are all live pointers. Restoring them across area changes would dereference freed memory; restoring them within the same area would just be a frame stale, since `update_mario_geometry_inputs` re-derives `m->floor` etc. from current geometry on every frame anyway. So the snapshot subset *omits* pointer fields, and the geometry-input phase that runs before the cancelled action dispatch re-resolves them naturally.
- **Mario's Object syncs from MarioState automatically.** `gMarioObject->oPosX/Y/Z` is copied from `gMarioState->pos` each frame elsewhere in the pipeline, so we don't need to touch the Object directly.
- **Coin/star pickups don't un-collect.** The coin OBJECT was destroyed when grabbed; only the counter rewinds. Mario's count drops below where he was before — quirky but expected for a single-Mario-snapshot scheme.
- **Animation continuity** is the most likely visual artifact. Restoring `action` + `actionTimer` + animation index should give close to right-looking poses; mid-frame jitter is acceptable for v1.

## Open questions

- **Where exactly does libultraship's input system expose bindable keys?** Need to look at `src/port/Engine.cpp` and similar to find the pattern for "this CVar holds a key code, and we poll it for this hotkey." Default fallback: hardcode a key like Backspace for prototyping, expose a CVar selector later.
- **Should the rewind work during cutscenes / paused / dialog?** Easiest answer: only when Mario's `action` is a normal gameplay action — i.e., reject rewind input when `m->action & ACT_GROUP_CUTSCENE`.
- **Inverted-gravity + rewind interaction:** the existing Gravity Scale cheat scales Mario's per-frame velocity change. Rewind overrides position from snapshot, so gravity scaling effectively doesn't run during rewind (action handler cancelled). Should be neutral.
- **Snapshot during paused state** — `execute_mario_action` doesn't run during pause, so the buffer stops filling. Good (no spurious snapshots), but means you can't rewind across a pause without weirdness.
- **What if the player holds rewind while Mario is in a level-completion cutscene?** Snapshot restoration would conflict with the cutscene script. Probably the same gate as cutscene rewind in general — disable rewind during cutscene actions.
