#include "Rewind.h"

#include <algorithm>
#include <array>

#include <imgui.h>

#include "sm64.h"
#include "port/hooks/Events.h"

extern "C" {
#include "game/camera.h"
}

namespace {

constexpr int BUFFER_SIZE = 300;  // ~5 seconds at 60 fps (~10 at 30 fps)

struct MarioSnapshot {
    // Position / motion
    f32 pos[3];
    f32 vel[3];
    f32 forwardVel;
    s16 faceAngle[3];
    s16 angleVel[3];

    // Action + counters
    u32 action;
    u32 actionArg;
    u16 actionState;
    u16 actionTimer;
    u32 prevAction;
    s16 health;
    s8 hurtCounter;
    u8 healCounter;
    f32 peakHeight;
    u32 flags;
    u32 particleFlags;
    s16 numCoins;
    s8 numLives;
    u16 input;

    // Animation (full AnimInfo minus the prev-frame interpolation timestamps —
    // we let those self-correct on the next non-rewind frame).
    struct Animation* curAnim;
    s16 animID;
    s16 animYTrans;
    s16 animFrame;
    u16 animTimer;
    s32 animFrameAccelAssist;
    s32 animAccel;

    // Body state (head/torso lean, hand pose, cap/eye/model, etc.)
    s8 capState;
    s8 eyeState;
    s8 handState;
    s8 wingFlutter;
    s16 modelState;
    s8 grabPos;
    u8 punchState;
    s16 torsoAngle[3];
    s16 headAngle[3];

    // Camera. LakituState is POD, ~192 bytes; safe to copy wholesale.
    struct LakituState lakitu;
};

std::array<MarioSnapshot, BUFFER_SIZE> sBuffer;
int sFrameIndex = 0;        // next write position; advances only when not rewinding
int sRewindOffset = 0;      // how many frames back we're restoring; clamped to BUFFER_SIZE-1
bool sRewindActive = false;
s32 sDamageAccumulator = 0; // total negative health deltas blocked during current rewind

void CaptureSnapshot(MarioSnapshot& s, const MarioState* m) {
    s.pos[0] = m->pos[0]; s.pos[1] = m->pos[1]; s.pos[2] = m->pos[2];
    s.vel[0] = m->vel[0]; s.vel[1] = m->vel[1]; s.vel[2] = m->vel[2];
    s.forwardVel = m->forwardVel;
    s.faceAngle[0] = m->faceAngle[0]; s.faceAngle[1] = m->faceAngle[1]; s.faceAngle[2] = m->faceAngle[2];
    s.angleVel[0] = m->angleVel[0]; s.angleVel[1] = m->angleVel[1]; s.angleVel[2] = m->angleVel[2];
    s.action = m->action;
    s.actionArg = m->actionArg;
    s.actionState = m->actionState;
    s.actionTimer = m->actionTimer;
    s.prevAction = m->prevAction;
    s.health = m->health;
    s.hurtCounter = m->hurtCounter;
    s.healCounter = m->healCounter;
    s.peakHeight = m->peakHeight;
    s.flags = m->flags;
    s.particleFlags = m->particleFlags;
    s.numCoins = m->numCoins;
    s.numLives = m->numLives;
    s.input = m->input;

    const struct AnimInfo* ai = &m->marioObj->header.gfx.animInfo;
    s.curAnim = ai->curAnim;
    s.animID = ai->animID;
    s.animYTrans = ai->animYTrans;
    s.animFrame = ai->animFrame;
    s.animTimer = ai->animTimer;
    s.animFrameAccelAssist = ai->animFrameAccelAssist;
    s.animAccel = ai->animAccel;

    const struct MarioBodyState* bs = m->marioBodyState;
    s.capState = bs->capState;
    s.eyeState = bs->eyeState;
    s.handState = bs->handState;
    s.wingFlutter = bs->wingFlutter;
    s.modelState = bs->modelState;
    s.grabPos = bs->grabPos;
    s.punchState = bs->punchState;
    s.torsoAngle[0] = bs->torsoAngle[0]; s.torsoAngle[1] = bs->torsoAngle[1]; s.torsoAngle[2] = bs->torsoAngle[2];
    s.headAngle[0] = bs->headAngle[0];   s.headAngle[1] = bs->headAngle[1];   s.headAngle[2] = bs->headAngle[2];

    s.lakitu = gLakituState;
}

void ApplySnapshot(const MarioSnapshot& s, MarioState* m) {
    m->pos[0] = s.pos[0]; m->pos[1] = s.pos[1]; m->pos[2] = s.pos[2];
    m->vel[0] = s.vel[0]; m->vel[1] = s.vel[1]; m->vel[2] = s.vel[2];
    m->forwardVel = s.forwardVel;
    m->faceAngle[0] = s.faceAngle[0]; m->faceAngle[1] = s.faceAngle[1]; m->faceAngle[2] = s.faceAngle[2];
    m->angleVel[0] = s.angleVel[0]; m->angleVel[1] = s.angleVel[1]; m->angleVel[2] = s.angleVel[2];
    m->action = s.action;
    m->actionArg = s.actionArg;
    m->actionState = s.actionState;
    m->actionTimer = s.actionTimer;
    m->prevAction = s.prevAction;
    m->health = s.health;
    m->hurtCounter = s.hurtCounter;
    m->healCounter = s.healCounter;
    m->peakHeight = s.peakHeight;
    m->flags = s.flags;
    m->particleFlags = s.particleFlags;
    m->numCoins = s.numCoins;
    m->numLives = s.numLives;
    m->input = s.input;

    // Sync the restored state through to the rendered Object — the qstep normally does this,
    // but we cancelled the action dispatch. Without these copies, Mario's visible position,
    // facing, and animation pose all freeze at the moment rewind started.
    struct Object* obj = m->marioObj;
    obj->oPosX = s.pos[0];
    obj->oPosY = s.pos[1];
    obj->oPosZ = s.pos[2];
    obj->oMoveAnglePitch = s.faceAngle[0];
    obj->oMoveAngleYaw   = s.faceAngle[1];
    obj->oMoveAngleRoll  = s.faceAngle[2];
    obj->header.gfx.pos[0] = s.pos[0];
    obj->header.gfx.pos[1] = s.pos[1];
    obj->header.gfx.pos[2] = s.pos[2];
    obj->header.gfx.angle[0] = 0;
    obj->header.gfx.angle[1] = s.faceAngle[1];
    obj->header.gfx.angle[2] = 0;

    struct AnimInfo* ai = &obj->header.gfx.animInfo;
    ai->curAnim = s.curAnim;
    ai->animID = s.animID;
    ai->animYTrans = s.animYTrans;
    ai->animFrame = s.animFrame;
    ai->animTimer = s.animTimer;
    ai->animFrameAccelAssist = s.animFrameAccelAssist;
    ai->animAccel = s.animAccel;

    struct MarioBodyState* bs = m->marioBodyState;
    bs->capState = s.capState;
    bs->eyeState = s.eyeState;
    bs->handState = s.handState;
    bs->wingFlutter = s.wingFlutter;
    bs->modelState = s.modelState;
    bs->grabPos = s.grabPos;
    bs->punchState = s.punchState;
    bs->torsoAngle[0] = s.torsoAngle[0]; bs->torsoAngle[1] = s.torsoAngle[1]; bs->torsoAngle[2] = s.torsoAngle[2];
    bs->headAngle[0]  = s.headAngle[0];  bs->headAngle[1]  = s.headAngle[1];  bs->headAngle[2]  = s.headAngle[2];

    gLakituState = s.lakitu;
}

bool IsRewindKeyHeld() {
    // Skip when the player is interacting with the ImGui menu / console etc.,
    // otherwise typing in the dev console would rewind.
    if (ImGui::GetIO().WantCaptureKeyboard) {
        return false;
    }
    return ImGui::IsKeyDown(ImGuiKey_Backspace);
}

void ResetState() {
    sFrameIndex = 0;
    sRewindOffset = 0;
    sRewindActive = false;
    sDamageAccumulator = 0;
}

} // namespace

void Rewind::Init() {
    // Per-frame snapshot recorder + rewind restorer. Fires at end of execute_mario_action.
    REGISTER_LISTENER(MarioPostFrame, EVENT_PRIORITY_NORMAL, [](IEvent* event) {
        MarioPostFrame* ev = (MarioPostFrame*)event;
        struct MarioState* m = ev->m;

        const bool cheatOn = CVarGetInteger("gCheats.Rewind", 0) != 0;
        const bool wasRewinding = sRewindActive;
        sRewindActive = cheatOn && IsRewindKeyHeld();

        // Just released the key: apply accumulated damage to Mario.
        if (wasRewinding && !sRewindActive) {
            if (sDamageAccumulator > 0) {
                m->health -= sDamageAccumulator;
                if (m->health < 0x100) {
                    m->health = 0xFF;  // matches vanilla "health below 1 segment = dying" semantics
                }
            }
            sDamageAccumulator = 0;
            sRewindOffset = 0;
        }

        if (sRewindActive) {
            // Apply snapshot from N frames ago. Don't advance sFrameIndex.
            sRewindOffset = std::min(sRewindOffset + 1, BUFFER_SIZE - 1);
            const int readIdx = ((sFrameIndex - sRewindOffset) % BUFFER_SIZE + BUFFER_SIZE) % BUFFER_SIZE;
            ApplySnapshot(sBuffer[readIdx], m);
        } else {
            // Capture current state into the ring buffer.
            CaptureSnapshot(sBuffer[sFrameIndex % BUFFER_SIZE], m);
            sFrameIndex++;
        }
    });

    // Cancel the action dispatch (the while/switch that moves Mario forward) while rewinding.
    // Steps 1-3 (geometry/special-floors/interactions) still fire so collisions happen.
    REGISTER_LISTENER(MarioActionDispatch, EVENT_PRIORITY_NORMAL, [](IEvent* event) {
        if (sRewindActive) {
            event->cancelled = true;
        }
    });

    // Track damage taken during rewind, block it from landing, apply on release.
    REGISTER_LISTENER(PlayerHealthChange, EVENT_PRIORITY_HIGH, [](IEvent* event) {
        if (!sRewindActive) return;
        PlayerHealthChange* ev = (PlayerHealthChange*)event;
        if (ev->health < 0) {
            sDamageAccumulator += -ev->health;
        }
        event->cancelled = true;  // freeze health at snapshot value during rewind
    });

    // Clear the buffer when crossing area/level boundaries — stale pointers and out-of-bounds
    // positions otherwise.
    REGISTER_LISTENER(ChangeLevel, EVENT_PRIORITY_LOW, [](IEvent* event) {
        ResetState();
    });
    REGISTER_LISTENER(LevelScriptBeginArea, EVENT_PRIORITY_LOW, [](IEvent* event) {
        ResetState();
    });
}
