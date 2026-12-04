#include "g_flyingrespawn.h"
#include "bg_public.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static qboolean FR_CaptureAutomaticStart(flyingRespawnState_t *, int, const flyingRespawnMovement_t *, int, int);
static int FR_ShiftTime(int time, int offset);

/* Wrap a ring-buffer index safely around capacity without signed overflow. */
static int FR_Index(int head, int offset, int capacity)
{
	return (int)(((size_t)head + offset) % capacity);
}

/* Release a frozen capture's command array and zero all capture metadata. */
static void FR_ClearCapture(flyingRespawnCapture_t *capture)
{
	free(capture->commands);
	memset(capture, 0, sizeof(*capture));
}

/* Append one command to a frozen capture, doubling its heap buffer on demand. */
static qboolean FR_AppendCapture(flyingRespawnCapture_t *capture, const flyingRespawnCmd_t *cmd)
{
	if (capture->commandCount == capture->commandCapacity) {
		// buffer full — grow geometrically with overflow guards
		int capacity;
		flyingRespawnCmd_t *commands;
		if (capture->commandCapacity > INT_MAX / 2) return qfalse;
		capacity = capture->commandCapacity ? capture->commandCapacity * 2 : 32;
		if ((size_t)capacity > SIZE_MAX / sizeof(*commands)) return qfalse;
		commands = (flyingRespawnCmd_t *)realloc(capture->commands, (size_t)capacity * sizeof(*commands));
		if (!commands) return qfalse;
		capture->commands = commands;
		capture->commandCapacity = capacity;
	}
	capture->commands[capture->commandCount++] = *cmd;
	return qtrue;
}

/* Zero a new client's controller and initialize ring drop/continuity sentinels to INT_MIN. */
void G_FlyingRespawn_InitClient(flyingRespawnState_t *state)
{
	memset(state, 0, sizeof(*state));
	state->stateDroppedThrough = INT_MIN;
	state->executionDroppedThrough = INT_MIN;
	state->historyContinuousSince = INT_MIN;
	state->historyBoundaryBeforeMovement = qfalse;
}

/* Discard rolling ring contents and bump generation without freeing allocated ring memory. */
static void FR_ResetRollingHistory(flyingRespawnState_t *state)
{
	state->stateHead = state->stateCount = 0;
	state->executionHead = state->executionCount = 0;
	state->stateDroppedThrough = INT_MIN;
	state->executionDroppedThrough = INT_MIN;
	state->historyContinuousSince = INT_MIN;
	state->historyBoundaryBeforeMovement = qfalse;
	state->historyGeneration++;
}

/* Free rolling ring buffers, reset ring indices, and clear any active replay state. */
static void FR_FreeHistory(flyingRespawnState_t *state)
{
	free(state->executionCommands);
	free(state->movementStates);
	state->executionCommands = NULL;
	state->movementStates = NULL;
	state->historyCapacity = 0;
	FR_ResetRollingHistory(state);
	memset(&state->replay, 0, sizeof(state->replay));
}

/* Free all heap allocations owned by a client (rolling rings plus manual and automatic captures). */
void G_FlyingRespawn_FreeClient(flyingRespawnState_t *state)
{
	FR_FreeHistory(state);
	FR_ClearCapture(&state->manualSave);
	FR_ClearCapture(&state->automaticCheckpoint);
}

/* Free rolling history buffers while preserving frozen captures (no-op during active replay). */
void G_FlyingRespawn_ReleaseHistory(flyingRespawnState_t *state)
{
	if (!state || state->replay.active || (!state->historyCapacity && !state->historyNoclip)) return;
	FR_FreeHistory(state);
	state->historyNoclip = qfalse;
}

/* Size and allocate rolling history rings to cover rewindMs, mapRewindMs, and test mode. */
static qboolean FR_Configure(flyingRespawnState_t *state, int rewindMs, int releaseOffsetMs, int testMode, int mapRewindMs)
{
	int retention, capacity;
	flyingRespawnCmd_t *executions;
	flyingRespawnSnapshot_t *snapshots;
	if (rewindMs < 0 || releaseOffsetMs < 0 || rewindMs > INT_MAX - FLYING_RESPAWN_SAMPLE_MARGIN_MS - 2)
		return qfalse;
	retention = mapRewindMs > rewindMs ? mapRewindMs : rewindMs;
	if (retention > INT_MAX - FLYING_RESPAWN_SAMPLE_MARGIN_MS - 2) return qfalse;
	if (testMode == 1 && retention < FLYING_RESPAWN_MAX_TEST_MS) retention = FLYING_RESPAWN_MAX_TEST_MS;
	capacity = retention + FLYING_RESPAWN_SAMPLE_MARGIN_MS + 2; /* At most one distinct effective movement command per millisecond. */
	if (state->historyCapacity == capacity && state->rewindMs == rewindMs && state->testMode == (testMode == 1)) {
		// ring dimensions unchanged — keep existing history and only refresh releaseOffsetMs
		state->releaseOffsetMs = releaseOffsetMs;
		return qtrue;
	}
	if ((size_t)capacity > SIZE_MAX / sizeof(*executions) || (size_t)capacity > SIZE_MAX / sizeof(*snapshots))
		return qfalse;
	executions = (flyingRespawnCmd_t *)malloc((size_t)capacity * sizeof(*executions));
	snapshots = (flyingRespawnSnapshot_t *)malloc((size_t)capacity * sizeof(*snapshots));
	if (!executions || !snapshots) {
		// allocation failed — leave prior controller state untouched
		free(executions);
		free(snapshots);
		return qfalse;
	}
	FR_FreeHistory(state);
	state->executionCommands = executions;
	state->movementStates = snapshots;
	state->historyCapacity = capacity;
	state->rewindMs = rewindMs;
	state->releaseOffsetMs = releaseOffsetMs;
	state->retentionMs = retention;
	state->testMode = testMode == 1 ? qtrue : qfalse;
	return qtrue;
}

/* Configure rolling history using only the server defaults (no map-wide checkpoint override). */
qboolean G_FlyingRespawn_Configure(flyingRespawnState_t *state, int rewindMs, int releaseOffsetMs, int testMode)
{
	return FR_Configure(state, rewindMs, releaseOffsetMs, testMode, rewindMs);
}

/* Restart the secondary (no-respawn) run timer from baseMs anchored at serverTime. */
void G_FlyingRespawn_ResetSecondarySegment(flyingRespawnState_t *state, int serverTime, int baseMs)
{
	state->secondaryBaseMs = baseMs < 0 ? 0 : baseMs;
	state->secondarySegmentStart = serverTime;
	state->secondaryRunning = qtrue;
}

/* Compute total elapsed milliseconds on the secondary (no-respawn) clock up to serverTime. */
int G_FlyingRespawn_GetSecondaryElapsed(const flyingRespawnState_t *state, int serverTime)
{
	int64_t elapsed = state->secondaryBaseMs;
	if (state->secondaryRunning && serverTime > state->secondarySegmentStart)
		elapsed += (int64_t)serverTime - state->secondarySegmentStart;
	return elapsed > INT_MAX ? INT_MAX : (int)elapsed;
}

/* Clear per-run state on timer start (automatic checkpoint, replay, respawn count, and rolling ring). */
static void FR_ResetRun(flyingRespawnState_t *state, int serverTime)
{
	FR_ClearCapture(&state->automaticCheckpoint);
	memset(&state->replay, 0, sizeof(state->replay));
	state->respawnCount = 0;
	memset(state->checkpointContactSeen, 0, sizeof(state->checkpointContactSeen));
	state->runInvalid = state->mismatch = state->testReplayUsed = qfalse;
	FR_ResetRollingHistory(state);
	G_FlyingRespawn_ResetSecondarySegment(state, serverTime, 0);
}

/* Parse an exact base-10 integer within int range; rejects empty strings and trailing junk. */
static qboolean FR_ParseMilliseconds(const char *text, int *value)
{
	char *end;
	long parsed;
	if (!text || !*text) return qfalse;
	errno = 0;
	parsed = strtol(text, &end, 10);
	if (errno == ERANGE || end == text || *end || parsed < INT_MIN || parsed > INT_MAX) return qfalse;
	*value = (int)parsed;
	return qtrue;
}

/* Parse optional mapper checkpoint spawn keys; malformed values inherit server defaults. */
void G_FlyingRespawn_ParseCheckpointConfig(flyingRespawnCheckpointConfig_t *config, const char *disabled, const char *rewind, const char *release)
{
	int value;
	memset(config, 0, sizeof(*config));
	config->disabled = FR_ParseMilliseconds(disabled, &value) && value == 1 ? qtrue : qfalse;
	if (FR_ParseMilliseconds(rewind, &value) && value >= 0 && value <= INT_MAX - FLYING_RESPAWN_SAMPLE_MARGIN_MS - 2) {
		// valid non-negative mapper rewind override
		config->hasRewind = qtrue;
		config->rewindMs = value;
	}
	if (FR_ParseMilliseconds(release, &value)) {
		// valid mapper release offset — clamp negative overrides to zero
		config->hasRelease = qtrue;
		config->releaseMs = value < 0 ? 0 : value;
	}
}

/* Configure retention for a new run and reset prior-run state (preserving manualSave). */
qboolean G_FlyingRespawn_OnTimerStart(flyingRespawnState_t *state, int time, int rewindMs, int releaseMs, int testMode, int mapRewindMs)
{
	qboolean configured = FR_Configure(state, rewindMs, releaseMs, testMode, mapRewindMs);
	/* A failed configuration must not expose the preceding run's checkpoint. */
	FR_ResetRun(state, time);
	if (!configured) FR_FreeHistory(state);
	return configured;
}

/* Handle a checkpoint brush touch: deduplicate sustained contact, discard prior owner, and start capture. */
qboolean G_FlyingRespawn_CaptureCheckpointOnTouch(flyingRespawnState_t *state, int time, int entityNum, const flyingRespawnCheckpointConfig_t *config, const flyingRespawnMovement_t *movement)
{
	int rewindMs, releaseMs;
	if (entityNum < 0 || entityNum >= MAX_GENTITIES) return qfalse;
	if (state->replay.active) {
		/* Keep every overlapping contact continuous across the replay-to-live handoff. */
		state->checkpointContactSeen[entityNum] = 1;
		state->checkpointTouchTimes[entityNum] = time;
		return qfalse;
	}
	/* Engine touches repeat while inside a brush. A gap permits a new crossing. */
	if (state->checkpointContactSeen[entityNum] && time >= state->checkpointTouchTimes[entityNum] &&
		(int64_t)time - state->checkpointTouchTimes[entityNum] <= 250) {
		state->checkpointTouchTimes[entityNum] = time;
		return qfalse;
	}
	state->checkpointContactSeen[entityNum] = 1;
	state->checkpointTouchTimes[entityNum] = time;
	// new crossing replaces any prior automatic checkpoint even if this brush is disabled or lacks history
	FR_ClearCapture(&state->automaticCheckpoint);
	if (!state->secondaryRunning || !config || config->disabled) return qfalse;
	rewindMs = config->hasRewind ? config->rewindMs : state->rewindMs;
	releaseMs = config->hasRelease ? config->releaseMs : state->releaseOffsetMs;
	if (!FR_CaptureAutomaticStart(state, time, movement, rewindMs, releaseMs)) return qfalse;
	state->automaticCheckpoint.checkpointEntityNum = entityNum;
	return qtrue;
}

/* Return true when an active checkpoint replay touches the exact entity it was captured on. */
qboolean G_FlyingRespawn_IsExpectedCheckpointTouch(const flyingRespawnState_t *state, int entityNum)
{
	return state->replay.active && !state->replay.manualReplay && !state->replay.testReplay &&
		state->automaticCheckpoint.valid && state->automaticCheckpoint.checkpointEntityNum == entityNum;
}

/* Restore recorded checkpoint bitmask/courseID onto movement and mark contact observed during replay. */
qboolean G_FlyingRespawn_ApplyExpectedCheckpointProgress(flyingRespawnState_t *state, flyingRespawnMovement_t *movement)
{
	if (!movement || !state->automaticCheckpoint.valid) return qfalse;
	movement->checkpoints = state->automaticCheckpoint.snapshot.movement.checkpoints;
	movement->courseID = state->automaticCheckpoint.snapshot.movement.courseID;
	if (state->replay.active && !state->replay.manualReplay && !state->replay.testReplay)
		state->replay.checkpointTouched = qtrue;
	return qtrue;
}

/* Record one executed live usercmd in the rolling ring and mirror it into any pending delayed capture. */
void G_FlyingRespawn_RecordExecutionCmd(flyingRespawnState_t *state, int serverTime, const usercmd_t *cmd)
{
	int slot;
	int64_t cutoff = (int64_t)serverTime - state->retentionMs - FLYING_RESPAWN_SAMPLE_MARGIN_MS;
	if (!state->historyCapacity || !cmd || state->replay.active) return;
	// ignore out-of-order timestamps to keep the ring monotonic
	if (state->executionCount && serverTime < state->executionCommands[FR_Index(state->executionHead, state->executionCount - 1, state->historyCapacity)].serverTime) return;
	// evict entries older than retention + sample margin while retaining one predecessor at/before cutoff
	while (state->executionCount > 1 && state->executionCommands[FR_Index(state->executionHead, 1, state->historyCapacity)].serverTime <= cutoff) {
		state->executionDroppedThrough = state->executionCommands[state->executionHead].serverTime;
		state->executionHead = FR_Index(state->executionHead, 1, state->historyCapacity);
		state->executionCount--;
	}
	if (state->executionCount == state->historyCapacity) {
		// ring hit hard capacity — drop oldest entry and record the drop watermark
		state->executionDroppedThrough = state->executionCommands[state->executionHead].serverTime;
		state->executionHead = FR_Index(state->executionHead, 1, state->historyCapacity);
		state->executionCount--;
	}
	slot = FR_Index(state->executionHead, state->executionCount++, state->historyCapacity);
	state->executionCommands[slot].serverTime = serverTime;
	state->executionCommands[slot].cmd = *cmd;
	// while a checkpoint awaits its release offset, also capture post-contact commands into it
	if (state->automaticCheckpoint.pending && !FR_AppendCapture(&state->automaticCheckpoint, &state->executionCommands[slot]))
		FR_ClearCapture(&state->automaticCheckpoint);
	state->historyGeneration++;
}

/* Record the post-movement state snapshot at serverTime, coalescing same-tick updates unless pinned. */
void G_FlyingRespawn_RecordState(flyingRespawnState_t *state, int serverTime, const flyingRespawnMovement_t *movement)
{
	int slot;
	int64_t cutoff = (int64_t)serverTime - state->retentionMs;
	if (!state->historyCapacity || !movement || state->replay.active) return;
	if (state->stateCount) {
		slot = FR_Index(state->stateHead, state->stateCount - 1, state->historyCapacity);
		if (serverTime < state->movementStates[slot].serverTime) return;
		if (serverTime == state->movementStates[slot].serverTime) {
			/* Keep a pre-movement discontinuity snapshot and its same-tick commands. */
			if (serverTime == state->historyContinuousSince && state->historyBoundaryBeforeMovement) return;
			// normal same-tick movement step — overwrite with the latest post-movement pose
			state->movementStates[slot].movement = *movement;
			state->historyGeneration++;
			return;
		}
	}
	// evict snapshots older than retention while retaining one predecessor at/before cutoff
	while (state->stateCount > 1 && state->movementStates[FR_Index(state->stateHead, 1, state->historyCapacity)].serverTime <= cutoff) {
		state->stateDroppedThrough = state->movementStates[state->stateHead].serverTime;
		state->stateHead = FR_Index(state->stateHead, 1, state->historyCapacity);
		state->stateCount--;
	}
	if (state->stateCount == state->historyCapacity) {
		// ring hit hard capacity — drop oldest snapshot and update drop watermark
		state->stateDroppedThrough = state->movementStates[state->stateHead].serverTime;
		state->stateHead = FR_Index(state->stateHead, 1, state->historyCapacity);
		state->stateCount--;
	}
	slot = FR_Index(state->stateHead, state->stateCount++, state->historyCapacity);
	state->movementStates[slot].serverTime = serverTime;
	state->movementStates[slot].movement = *movement;
	state->historyGeneration++;
}

/* Select the latest snapshot at or before targetServerTime and all subsequent commands through endServerTime. */
static qboolean FR_SelectHistory(const flyingRespawnState_t *state, int targetServerTime, int endServerTime, flyingRespawnSelection_t *selection)
{
	const flyingRespawnCmd_t *commands = state->executionCommands;
	int head = state->executionHead;
	int count = state->executionCount;
	int dropped = state->executionDroppedThrough;
	int i, snapshot = -1;
	flyingRespawnSelection_t result;
	if (!selection || targetServerTime > endServerTime || !state->historyCapacity) return qfalse;
	if (endServerTime < state->historyContinuousSince) return qfalse;
	// never rewind across a discontinuity boundary (run start, replay handoff, /launch, noclip exit)
	if (targetServerTime < state->historyContinuousSince) targetServerTime = state->historyContinuousSince;
	memset(&result, 0, sizeof(result));
	for (i = 0; i < state->stateCount; i++) {
		int slot = FR_Index(state->stateHead, i, state->historyCapacity);
		if (state->movementStates[slot].serverTime > targetServerTime) break;
		snapshot = slot;
	}
	if (snapshot < 0) return qfalse;
	result.snapshot = state->movementStates[snapshot];
	// abort if execution commands between snapshot and now were already evicted from the ring
	if (result.snapshot.serverTime < dropped) return qfalse;
	result.endServerTime = endServerTime;
	result.historyGeneration = state->historyGeneration;
	for (i = 0; i < count; i++) {
		int time = commands[FR_Index(head, i, state->historyCapacity)].serverTime;
		// skip commands already reflected in the snapshot; include same-tick cmds only for pre-movement boundaries
		if (time < result.snapshot.serverTime || (time == result.snapshot.serverTime &&
			!(state->historyBoundaryBeforeMovement && time == state->historyContinuousSince))) continue;
		if (time > endServerTime) break;
		if (!result.commandCount) result.firstCommand = i;
		result.commandCount++;
	}
	*selection = result;
	return qtrue;
}

/* Read the index-th command from a rolling-history selection if the ring generation is still current. */
static qboolean FR_GetSelectedCmd(const flyingRespawnState_t *state, const flyingRespawnSelection_t *selection, int index, flyingRespawnCmd_t *cmd)
{
	if (!selection || !cmd || selection->historyGeneration != state->historyGeneration || index < 0 || index >= selection->commandCount) return qfalse;
	*cmd = state->executionCommands[FR_Index(state->executionHead, selection->firstCommand + index, state->historyCapacity)];
	return qtrue;
}

/* Shift a finite powerup expiry timestamp while preserving inactive (<=0) and permanent (INT_MAX) sentinels. */
static int FR_ShiftPowerupDeadline(int deadline, int offset)
{
	if (deadline <= 0 || deadline == INT_MAX) return deadline;
	return G_FlyingRespawn_ShiftDeadline(deadline, offset);
}

/* Shift every Force, powerup, ground, and jetpack deadline by offset so timers survive replay/hold rebasing. */
static void FR_ShiftPausableDeadlines(flyingRespawnMovement_t *movement, int offset)
{
    int i;
    for (i = 0; i < NUM_FORCE_POWERS; ++i) {
        movement->forcePowerDebounce[i] = G_FlyingRespawn_ShiftDeadline(movement->forcePowerDebounce[i], offset);
        movement->forcePowerDuration[i] = G_FlyingRespawn_ShiftDeadline(movement->forcePowerDuration[i], offset);
    }
    movement->forcePowerRegenDebounceTime = G_FlyingRespawn_ShiftDeadline(movement->forcePowerRegenDebounceTime, offset);
    movement->forceJumpAddTime = G_FlyingRespawn_ShiftDeadline(movement->forceJumpAddTime, offset);
    movement->forceRageRecoveryTime = G_FlyingRespawn_ShiftDeadline(movement->forceRageRecoveryTime, offset);
    movement->groundTime = G_FlyingRespawn_ShiftDeadline(movement->groundTime, offset);
    movement->ysalamiriPowerup = FR_ShiftPowerupDeadline(movement->ysalamiriPowerup, offset);
    movement->forceBoonPowerup = FR_ShiftPowerupDeadline(movement->forceBoonPowerup, offset);
    movement->jetPackDebReduce = G_FlyingRespawn_ShiftDeadline(movement->jetPackDebReduce, offset);
    movement->jetPackDebRecharge = G_FlyingRespawn_ShiftDeadline(movement->jetPackDebRecharge, offset);
    movement->overheatRechargeDebReduce = G_FlyingRespawn_ShiftDeadline(movement->overheatRechargeDebReduce, offset);
}

/* Shift all absolute timestamps inside a movement snapshot (deadlines, commandTime, lastOnGround). */
static void FR_RebaseMovementTimestamps(flyingRespawnMovement_t *movement, int offset)
{
    FR_ShiftPausableDeadlines(movement, offset);
    movement->commandTime = FR_ShiftTime(movement->commandTime, offset);
    if (movement->lastOnGround) movement->lastOnGround = FR_ShiftTime(movement->lastOnGround, offset);
}

/* Round-trip playerState-backed fields through Write/ReadMovement to normalize bitmasks and zero struct padding. */
static void FR_CanonicalizeMovementForComparison(flyingRespawnMovement_t *movement)
{
    playerState_t ps;
    int jetPackDebReduce, jetPackDebRecharge, overheatRechargeDebReduce, savedJumpLevel;
    qboolean fjDidJump, jetPackOn, persHaste;
    // preserve gclient-only fields that WriteMovement/ReadMovement do not carry in playerState_t
    jetPackDebReduce = movement->jetPackDebReduce;
    jetPackDebRecharge = movement->jetPackDebRecharge;
    overheatRechargeDebReduce = movement->overheatRechargeDebReduce;
    savedJumpLevel = movement->savedJumpLevel;
    fjDidJump = movement->fjDidJump; jetPackOn = movement->jetPackOn; persHaste = movement->persHaste;
    memset(&ps, 0, sizeof(ps));
    G_FlyingRespawn_WriteMovement(&ps, movement, 0);
    G_FlyingRespawn_ReadMovement(movement, &ps, movement->movementStyle, movement->checkpoints, movement->courseID);
    movement->jetPackDebReduce = jetPackDebReduce;
    movement->jetPackDebRecharge = jetPackDebRecharge;
    movement->overheatRechargeDebReduce = overheatRechargeDebReduce;
    movement->savedJumpLevel = savedJumpLevel;
    movement->fjDidJump = fjDidJump; movement->jetPackOn = jetPackOn; movement->persHaste = persHaste;
}

/* Shift an active deadline by offset, leaving 0 (unset) untouched. */
int G_FlyingRespawn_ShiftDeadline(int deadline, int offset)
{
	return deadline ? FR_ShiftTime(deadline, offset) : 0;
}

/* Return the last executed usercmd at or before time (or a zeroed cmd) to seed replay frame consumers. */
static usercmd_t FR_StartCmd(const flyingRespawnState_t *state, int time)
{
	usercmd_t cmd;
	int i;
	memset(&cmd, 0, sizeof(cmd));
	for (i = 0; i < state->executionCount; ++i) {
		const flyingRespawnCmd_t *entry = &state->executionCommands[FR_Index(state->executionHead, i, state->historyCapacity)];
		if (entry->serverTime > time) break;
		cmd = entry->cmd;
	}
	return cmd;
}

/* Translate a recorded command's serverTime from the original run clock onto the active replay clock. */
static int FR_RebaseReplayCommandTime(const flyingRespawnReplay_t *replay, int sourceTime)
{
	int64_t rebased = (int64_t)sourceTime + replay->startServerTime - replay->selection.snapshot.serverTime;
	if (rebased > INT_MAX) return INT_MAX;
	return rebased < INT_MIN ? INT_MIN : (int)rebased;
}

/* Activate replay playback for selection, seeding frameCmd with the rebased pre-replay command. */
static void FR_InitializeReplay(flyingRespawnState_t *state, const flyingRespawnSelection_t *selection,
	const usercmd_t *startCmd, int serverTime, int releaseServerTime)
{
	memset(&state->replay, 0, sizeof(state->replay));
	state->replay.active = qtrue;
	state->replay.selection = *selection;
	state->replay.startServerTime = serverTime;
	state->replay.frameCmd = *startCmd;
	state->replay.frameCmd.serverTime = FR_RebaseReplayCommandTime(&state->replay, startCmd->serverTime);
	state->replay.releaseServerTime = releaseServerTime;
}

/* Store the rebased, canonical expected end pose and freeze the secondary clock for GO validation. */
static void FR_PrepareReplayValidation(flyingRespawnState_t *state,
	const flyingRespawnMovement_t *expectedMovement, int expectedSecondaryMs)
{
	state->replay.expectedMovement = *expectedMovement;
	FR_RebaseMovementTimestamps(&state->replay.expectedMovement,
		state->replay.startServerTime - state->replay.selection.snapshot.serverTime);
	FR_CanonicalizeMovementForComparison(&state->replay.expectedMovement);
	state->replay.expectedSecondaryMs = expectedSecondaryMs;
	state->secondaryBaseMs = expectedSecondaryMs;
	state->secondaryRunning = qfalse;
}

/* Start a diagnostic /replaytest from rolling history and mark the run invalid for ranking. */
qboolean G_FlyingRespawn_BeginTestReplay(flyingRespawnState_t *state, int serverTime, int durationMs)
{
	flyingRespawnSelection_t selection;
	usercmd_t startCmd;
	int i;
	const flyingRespawnSnapshot_t *end = NULL;
	if (!state->testMode || state->replay.active || durationMs < 0 || durationMs > FLYING_RESPAWN_MAX_TEST_MS || (int64_t)serverTime - durationMs < INT_MIN) return qfalse;
	/* A boundary seed intentionally precedes same-tick execution. Wait for
	 * a later post-movement state before using it as a diagnostic endpoint. */
	if (state->historyBoundaryBeforeMovement && state->historyCapacity && state->stateCount && state->executionCount &&
		state->movementStates[FR_Index(state->stateHead, state->stateCount - 1, state->historyCapacity)].serverTime == state->historyContinuousSince &&
		state->executionCommands[FR_Index(state->executionHead, state->executionCount - 1, state->historyCapacity)].serverTime >= state->historyContinuousSince) return qfalse;
	if (!FR_SelectHistory(state, serverTime - durationMs, serverTime, &selection)) return qfalse;
	if ((int64_t)serverTime - selection.snapshot.serverTime > FLYING_RESPAWN_MAX_TEST_MS) return qfalse;
	if ((int64_t)serverTime + serverTime - selection.snapshot.serverTime > INT_MAX) return qfalse;
	// locate the latest recorded state at or before serverTime to use as the validation endpoint
	for (i = 0; i < state->stateCount; ++i) {
		const flyingRespawnSnapshot_t *snapshot = &state->movementStates[FR_Index(state->stateHead, i, state->historyCapacity)];
		if (snapshot->serverTime > serverTime) break;
		end = snapshot;
	}
	if (!end) return qfalse;
	startCmd = FR_StartCmd(state, selection.snapshot.serverTime);
	FR_InitializeReplay(state, &selection, &startCmd, serverTime,
		serverTime + serverTime - selection.snapshot.serverTime);
	state->replay.testReplay = qtrue;
	state->replay.syntheticContact = *end;
	FR_PrepareReplayValidation(state, &end->movement, G_FlyingRespawn_GetSecondaryElapsed(state, serverTime));
	state->runInvalid = state->testReplayUsed = qtrue;
	return qtrue;
}

/* Start playback from a frozen capture (manual or automatic) running from capture->start to end. */
static qboolean FR_BeginCapturedReplay(flyingRespawnState_t *state,
    const flyingRespawnCapture_t *capture, const flyingRespawnSnapshot_t *end, int serverTime)
{
    flyingRespawnSelection_t selection;
    int64_t duration = (int64_t)end->serverTime - capture->start.serverTime;
    if (duration < 0 || (int64_t)serverTime + duration > INT_MAX) return qfalse;
    memset(&selection, 0, sizeof(selection));
    selection.snapshot = capture->start;
    selection.endServerTime = end->serverTime;
    selection.commandCount = capture->commandCount;
    FR_InitializeReplay(state, &selection, &capture->startCmd, serverTime, serverTime + (int)duration);
    return qtrue;
}

/* Fetch the index-th recorded command from either rolling history (testReplay) or the frozen capture. */
static qboolean FR_ReplayCommandAt(const flyingRespawnState_t *state, int index, flyingRespawnCmd_t *cmd)
{
    const flyingRespawnReplay_t *replay = &state->replay;
    const flyingRespawnCapture_t *capture;
    if (!cmd || index < 0 || index >= replay->selection.commandCount) return qfalse;
    // diagnostic test replays read directly from the rolling ring rather than a frozen capture
    if (replay->testReplay) return FR_GetSelectedCmd(state, &replay->selection, index, cmd);
    capture = replay->manualReplay ? &state->manualSave : &state->automaticCheckpoint;
    if (index >= capture->commandCount) return qfalse;
    *cmd = capture->commands[index];
    return qtrue;
}

/* True once replay elapsed time has reached or passed cmd's offset from the replay start snapshot. */
static qboolean FR_ReplayCommandDue(const flyingRespawnReplay_t *replay, const flyingRespawnCmd_t *cmd, int serverTime)
{
    return (int64_t)serverTime - replay->startServerTime >= (int64_t)cmd->serverTime - replay->selection.snapshot.serverTime;
}

/* Begin automatic checkpoint replay from capture->start through capture->handoff and bump respawnCount. */
qboolean G_FlyingRespawn_BeginCheckpointReplay(flyingRespawnState_t *state, int time, qboolean enabled)
{
	flyingRespawnCapture_t *capture = &state->automaticCheckpoint;
	if (!enabled || state->replay.active || !capture->valid || capture->pending ||
        !FR_BeginCapturedReplay(state, capture, &capture->handoff, time)) return qfalse;
	FR_PrepareReplayValidation(state, &capture->handoff.movement, capture->secondaryElapsedMs);
	if (state->respawnCount < INT_MAX) state->respawnCount++;
	/* A zero-duration capture starts at the post-contact state already. */
	state->replay.checkpointTouched = capture->start.serverTime >= capture->snapshot.serverTime;
	return qtrue;
}

/* Save the client's most recent live usercmd during replay without feeding it into movement. */
void G_FlyingRespawn_BufferLiveCmd(flyingRespawnState_t *state, const usercmd_t *cmd)
{
	if (!state->replay.active || !cmd) return;
	state->replay.liveCmd = *cmd;
	state->replay.hasLiveCmd = qtrue;
}

/* Keep ps->commandTime advancing with buffered live input during static checkpoint holds. */
void G_FlyingRespawn_AcknowledgeStaticInput(const flyingRespawnState_t *state, int serverTime, playerState_t *ps)
{
	int acknowledged;
	if (!state || !ps || !state->replay.active || !state->replay.staticReplay ||
		state->replay.manualReplay || !state->replay.hasLiveCmd) return;
	acknowledged = state->replay.liveCmd.serverTime;
	if (acknowledged > serverTime) acknowledged = serverTime;
	if (ps->commandTime < acknowledged) ps->commandTime = acknowledged;
}

/* Quantize commandTime on the original clock during replay so fixed-pmove step sizes match live play. */
int G_FlyingRespawn_QuantizeCmdTime(const flyingRespawnState_t *state, int time, int quantum)
{
	int64_t offset = state->replay.active ?
		(int64_t)state->replay.startServerTime - state->replay.selection.snapshot.serverTime : 0;
	int64_t rounded;
	if (quantum < 1) return time;
	/* Quantize on the source clock, then relocate. Otherwise an offset changes
	 * fixed-pmove step sizes even though the execution stream is identical. */
	rounded = (((int64_t)time - offset + quantum - 1) / quantum) * quantum + offset;
	if (rounded > INT_MAX) return INT_MAX;
	return rounded < INT_MIN ? INT_MIN : (int)rounded;
}

/* End an active replay early and restore the buffered live command (or a zeroed fallback) at time. */
qboolean G_FlyingRespawn_CancelReplay(flyingRespawnState_t *state, int time, usercmd_t *cmd)
{
	if (!state->replay.active || !cmd) return qfalse;
	if (state->replay.hasLiveCmd) *cmd = state->replay.liveCmd;
	else memset(cmd, 0, sizeof(*cmd));
	cmd->serverTime = time;
	state->replay.active = qfalse;
	return qtrue;
}

/* Pop and rebase the next due recorded usercmd for movement execution; returns false when none is due. */
qboolean G_FlyingRespawn_OverrideCmd(flyingRespawnState_t *state, int time, usercmd_t *cmd)
{
	flyingRespawnReplay_t *replay = &state->replay;
	flyingRespawnCmd_t next;
	if (!cmd || !replay->active || replay->staticReplay || replay->commandCursor >= replay->selection.commandCount) return qfalse;
	if (!FR_ReplayCommandAt(state, replay->commandCursor, &next) || !FR_ReplayCommandDue(replay, &next, time)) return qfalse;
	replay->commandCursor++;
	*cmd = next.cmd;
	cmd->serverTime = FR_RebaseReplayCommandTime(replay, cmd->serverTime);
	replay->frameCmd = *cmd;
	return qtrue;
}

/* Provide the latest due rebased replay command without consuming it; returns false while statically held. */
qboolean G_FlyingRespawn_FrameCmd(flyingRespawnState_t *state, int time, usercmd_t *cmd)
{
	flyingRespawnReplay_t *replay = &state->replay;
	int i;
	if (!cmd || !replay->active) return qtrue;
	if (replay->staticReplay) {
		// static hold freezes Force/frame actions while keeping serverTime current for liveness checks
		memset(cmd, 0, sizeof(*cmd));
		/* Frame consumers still use this timestamp for liveness/timeout checks. */
		cmd->serverTime = time;
		return qfalse;
	}
	*cmd = replay->frameCmd;
	/* Synchronous frame consumers run before movement. Inspect due source input
	 * without consuming any step or ever consulting the buffered live command. */
	for (i = replay->commandCursor; i < replay->selection.commandCount; ++i) {
		flyingRespawnCmd_t next;
		if (!FR_ReplayCommandAt(state, i, &next) || !FR_ReplayCommandDue(replay, &next, time)) break;
		*cmd = next.cmd;
		cmd->serverTime = FR_RebaseReplayCommandTime(replay, cmd->serverTime);
	}
	return qtrue;
}

/* Refresh the automatic checkpoint's contact timestamp so leaving a static hold does not re-capture it. */
static void FR_MarkStaticContact(flyingRespawnState_t *state, int time)
{
	int entity = state->automaticCheckpoint.checkpointEntityNum;
	if (state->replay.testReplay) return;
	if (entity >= 0 && entity < MAX_GENTITIES) {
		state->checkpointContactSeen[entity] = 1;
		state->checkpointTouchTimes[entity] = time;
	}
}

/* True when replay has reached its release deadline and executed every recorded command. */
static qboolean FR_ReplayReadyToFinish(const flyingRespawnReplay_t *replay, int time, int commandCount)
{
	return replay->active && time >= replay->releaseServerTime && replay->commandCursor >= commandCount;
}

/* Compensate static-hold deadlines if the actual GO server tick landed after releaseServerTime. */
void G_FlyingRespawn_ReleaseStaticDeadlines(const flyingRespawnState_t *state, int time, flyingRespawnMovement_t *movement)
{
    int late = time - state->replay.releaseServerTime;
    if (!movement || state->replay.active || !state->replay.staticReplay || late <= 0) return;
    FR_ShiftPausableDeadlines(movement, late);
}

/* Convert an active checkpoint/test replay into a zero-velocity static hold until its original GO deadline. */
qboolean G_FlyingRespawn_HandleStandstillRespawn(flyingRespawnState_t *state, int time, flyingRespawnSnapshot_t *contact)
{
	flyingRespawnReplay_t *replay = &state->replay;
	int remaining;
	if (!contact || !replay->active || replay->manualReplay || replay->staticReplay) return qfalse;
	*contact = replay->testReplay ? replay->syntheticContact : state->automaticCheckpoint.snapshot;
	FR_RebaseMovementTimestamps(&contact->movement, time - contact->serverTime);
	FR_CanonicalizeMovementForComparison(&contact->movement);
	/* Force cannot run while held. Keep each source timer's remaining interval
	 * relative to GO, rather than letting the static waiting period expire it. */
	remaining = replay->releaseServerTime > time ? replay->releaseServerTime - time : 0;
	FR_ShiftPausableDeadlines(&contact->movement, remaining);
	contact->serverTime = time;
	memset(contact->movement.velocity, 0, sizeof(contact->movement.velocity));
	// apply recorded checkpoint progress immediately since the static hold skips re-touching the brush
	if (!replay->testReplay) G_FlyingRespawn_ApplyExpectedCheckpointProgress(state, &contact->movement);
	replay->staticReplay = qtrue;
	replay->expectedMovement = contact->movement;
	replay->commandCursor = replay->selection.commandCount;
	FR_MarkStaticContact(state, time);
	return qtrue;
}

/* Compare actual post-replay movement against expectedMovement (tolerances on pos/vel/angles, exact elsewhere). */
static qboolean FR_MovementMatches(flyingRespawnReplay_t *replay, const flyingRespawnMovement_t *actual)
{
	flyingRespawnMovement_t a = *actual, expected = replay->expectedMovement;
	int i;
	float originError = 0, velocityError = 0;
	// static holds advance ps->commandTime to ack live packets, so ignore commandTime drift
	if (replay->staticReplay) a.commandTime = expected.commandTime;
	qboolean matches = qtrue;
	for (i = 0; i < 3; ++i) {
		float origin = actual->origin[i] - expected.origin[i];
		float velocity = actual->velocity[i] - expected.velocity[i];
		float angle = remainderf(actual->viewangles[i] - expected.viewangles[i], 360.0f);
		originError += origin * origin;
		velocityError += velocity * velocity;
		if (!isfinite(angle) || fabsf(angle) > 0.1f) matches = qfalse;
		/* These use tolerances; the remaining discrete/Force/movement/progress fields are exact. */
		a.origin[i] = expected.origin[i] = 0;
		a.velocity[i] = expected.velocity[i] = 0;
		a.viewangles[i] = expected.viewangles[i] = 0;
	}
	originError = sqrtf(originError);
	velocityError = sqrtf(velocityError);
	if (originError > replay->maxOriginError) replay->maxOriginError = originError;
	if (velocityError > replay->maxVelocityError) replay->maxVelocityError = velocityError;
	if (!isfinite(originError) || !isfinite(velocityError) || originError > 0.125f || velocityError > 0.125f) matches = qfalse;
	/* ReadMovement zeroes padding. Compare named groups through canonical player state
	 * serialization so callers' struct padding cannot affect validation. */
	FR_CanonicalizeMovementForComparison(&a);
	FR_CanonicalizeMovementForComparison(&expected);
	return matches && memcmp(&a, &expected, sizeof(a)) == 0;
}

/* Reset rolling history and anchor a new continuity boundary at time, optionally seeding movement. */
static void FR_BeginHistorySegment(flyingRespawnState_t *state, int time, const flyingRespawnMovement_t *movement, qboolean beforeMovement)
{
	/* Replay handoff, start seeding, and external setup break continuity with older poses. */
	FR_ResetRollingHistory(state);
	state->historyContinuousSince = time;
	if (movement) G_FlyingRespawn_RecordState(state, time, movement);
	state->historyBoundaryBeforeMovement = beforeMovement;
}

/* Seed a run-start continuity boundary after OnTimerStart so early checkpoints shorten cleanly. */
void G_FlyingRespawn_SeedStartBoundary(flyingRespawnState_t *state, int serverTime, const flyingRespawnMovement_t *movement, qboolean beforeMovement)
{
	if (!state || !movement || !state->historyCapacity || state->replay.active) return;
	FR_BeginHistorySegment(state, serverTime, movement, beforeMovement);
}

/* Start a fresh pre-movement history segment after a discontinuity (replay release, /launch, noclip exit). */
void G_FlyingRespawn_StartHistorySegment(flyingRespawnState_t *state, int time, const flyingRespawnMovement_t *movement)
{
	FR_BeginHistorySegment(state, time, movement, qtrue);
}

/* Finish a checkpoint or test replay at GO: validate movement/progress/clock and hand off live input. */
qboolean G_FlyingRespawn_TryCompleteValidatedReplay(flyingRespawnState_t *state, int time, const flyingRespawnMovement_t *actual, usercmd_t *cmd)
{
	flyingRespawnReplay_t *replay = &state->replay;
	if (!actual || !cmd || replay->manualReplay || !FR_ReplayReadyToFinish(replay, time, replay->selection.commandCount)) return qfalse;
	if (!FR_MovementMatches(replay, actual) || G_FlyingRespawn_GetSecondaryElapsed(state, time) != replay->expectedSecondaryMs ||
		(!replay->testReplay && !replay->checkpointTouched)) {
		// replay diverged from recorded pose, clock, or checkpoint contact — invalidate run at finish
		replay->mismatchCount++;
		state->mismatch = state->runInvalid = qtrue;
	}
	if (replay->hasLiveCmd) *cmd = replay->liveCmd;
	else memset(cmd, 0, sizeof(*cmd));
	// ensure the first live commandTime strictly advances past the replay's final commandTime
	cmd->serverTime = time > actual->commandTime ? time : actual->commandTime + 1;
	G_FlyingRespawn_ResetSecondarySegment(state, time, replay->expectedSecondaryMs);
	if (replay->staticReplay) FR_MarkStaticContact(state, time);
	replay->active = qfalse;
	return qtrue;
}

/* Snapshot only movement/progress: official timer fields deliberately have no path here. */
void G_FlyingRespawn_ReadMovement(flyingRespawnMovement_t *m, const playerState_t *ps, int style, int checkpoints, int courseID)
{
	memset(m, 0, sizeof(*m));
	memcpy(m->origin, ps->origin, sizeof(m->origin));
	memcpy(m->velocity, ps->velocity, sizeof(m->velocity));
	memcpy(m->viewangles, ps->viewangles, sizeof(m->viewangles));
	memcpy(m->deltaAngles, ps->delta_angles, sizeof(m->deltaAngles));
	memcpy(m->moveDir, ps->moveDir, sizeof(m->moveDir));
	memcpy(m->ammo, ps->ammo, sizeof(m->ammo));
	m->commandTime = ps->commandTime;
	m->pmFlags = ps->pm_flags;
	m->pmTime = ps->pm_time;
	m->pmType = ps->pm_type;
	m->groundEntityNum = ps->groundEntityNum;
	m->movementStyle = style;
	m->checkpoints = checkpoints;
	m->courseID = courseID;
	m->forcePower = ps->fd.forcePower;
	m->forceJumpLevel = ps->fd.forcePowerLevel[FP_LEVITATION];
	m->forcePowersActive = ps->fd.forcePowersActive;
	m->forcePowerSelected = ps->fd.forcePowerSelected;
	m->forceButtonNeedRelease = ps->fd.forceButtonNeedRelease;
	memcpy(m->forcePowerDebounce, ps->fd.forcePowerDebounce, sizeof(m->forcePowerDebounce));
	memcpy(m->forcePowerDuration, ps->fd.forcePowerDuration, sizeof(m->forcePowerDuration));
	m->forcePowerRegenDebounceTime = ps->fd.forcePowerRegenDebounceTime;
	m->forceJumpZStart = ps->fd.forceJumpZStart;
	m->forceJumpCharge = ps->fd.forceJumpCharge;
	m->forceJumpAddTime = ps->fd.forceJumpAddTime;
	m->forceRageRecoveryTime = ps->fd.forceRageRecoveryTime;
	m->groundTime = ps->groundTime;
	m->dashTime = ps->stats[STAT_DASHTIME];
	m->wallJumpTime = ps->stats[STAT_WJTIME];
	m->jumpTime = ps->stats[STAT_JUMPTIME];
	m->jetpackFuel = ps->jetpackFuel;
	m->jetpackFlags = ps->eFlags & (EF_JETPACK | EF_JETPACK_ACTIVE | EF_JETPACK_FLAMING);
	m->jetpackItem = (ps->stats[STAT_HOLDABLE_ITEMS] & (1 << HI_JETPACK)) ? qtrue : qfalse;
	m->restrictions = ps->stats[STAT_RESTRICTIONS];
	m->ysalamiriPowerup = ps->powerups[PW_YSALAMIRI];
	m->forceBoonPowerup = ps->powerups[PW_FORCE_BOON];
	m->legsAnim = ps->legsAnim;
	m->legsTimer = ps->legsTimer;
	m->torsoAnim = ps->torsoAnim;
	m->torsoTimer = ps->torsoTimer;
	m->weapon = ps->weapon;
	m->weaponstate = ps->weaponstate;
	m->weaponTime = ps->weaponTime;
	m->saberMove = ps->saberMove;
	m->saberAnimLevel = ps->fd.saberAnimLevel;
	m->saberDrawAnimLevel = ps->fd.saberDrawAnimLevel;
	m->saberAnimLevelBase = ps->fd.saberAnimLevelBase;
	m->saberHolstered = ps->saberHolstered;
	m->bobCycle = ps->bobCycle;
	m->movementDir = ps->movementDir;
	m->lastOnGround = ps->lastOnGround;
	m->gravity = ps->gravity;
	m->speed = ps->speed;
	m->basespeed = ps->basespeed;
}

/* Add offset to a 32-bit server timestamp with saturating clamping to [INT_MIN, INT_MAX]. */
static int FR_ShiftTime(int time, int offset)
{
	int64_t result = (int64_t)time + offset;
	if (result > INT_MAX) return INT_MAX;
	return result < INT_MIN ? INT_MIN : (int)result;
}

/* Write a movement snapshot onto playerState_t, shifting all absolute timestamps by offset. */
void G_FlyingRespawn_WriteMovement(playerState_t *ps, const flyingRespawnMovement_t *m, int offset)
{
    flyingRespawnMovement_t shifted = *m;
    FR_ShiftPausableDeadlines(&shifted, offset);
    m = &shifted;
	memcpy(ps->origin, m->origin, sizeof(m->origin));
	memcpy(ps->velocity, m->velocity, sizeof(m->velocity));
	memcpy(ps->viewangles, m->viewangles, sizeof(m->viewangles));
	memcpy(ps->delta_angles, m->deltaAngles, sizeof(m->deltaAngles));
	memcpy(ps->moveDir, m->moveDir, sizeof(m->moveDir));
	memcpy(ps->ammo, m->ammo, sizeof(m->ammo));
	ps->commandTime = FR_ShiftTime(m->commandTime, offset);
	ps->pm_flags = m->pmFlags;
	ps->pm_time = m->pmTime;
	ps->pm_type = m->pmType;
	ps->groundEntityNum = m->groundEntityNum;
	ps->fd.forcePower = m->forcePower;
	ps->fd.forcePowerLevel[FP_LEVITATION] = m->forceJumpLevel;
	ps->fd.forcePowersActive = m->forcePowersActive;
	ps->fd.forcePowerSelected = m->forcePowerSelected;
	ps->fd.forceButtonNeedRelease = m->forceButtonNeedRelease;
	memcpy(ps->fd.forcePowerDebounce, m->forcePowerDebounce, sizeof(m->forcePowerDebounce));
	memcpy(ps->fd.forcePowerDuration, m->forcePowerDuration, sizeof(m->forcePowerDuration));
	ps->fd.forcePowerRegenDebounceTime = m->forcePowerRegenDebounceTime;
	ps->fd.forceJumpAddTime = m->forceJumpAddTime;
	ps->fd.forceJumpZStart = m->forceJumpZStart;
	ps->fd.forceJumpCharge = m->forceJumpCharge;
	ps->fd.forceRageRecoveryTime = m->forceRageRecoveryTime;
	ps->groundTime = m->groundTime;
	ps->stats[STAT_DASHTIME] = m->dashTime;
	ps->stats[STAT_WJTIME] = m->wallJumpTime;
	ps->stats[STAT_JUMPTIME] = m->jumpTime;
	ps->jetpackFuel = m->jetpackFuel;
	ps->eFlags = (ps->eFlags & ~(EF_JETPACK | EF_JETPACK_ACTIVE | EF_JETPACK_FLAMING)) | m->jetpackFlags;
	if (m->jetpackItem) ps->stats[STAT_HOLDABLE_ITEMS] |= (1 << HI_JETPACK);
	else ps->stats[STAT_HOLDABLE_ITEMS] &= ~(1 << HI_JETPACK);
	ps->stats[STAT_RESTRICTIONS] = m->restrictions;
	ps->powerups[PW_YSALAMIRI] = m->ysalamiriPowerup;
	ps->powerups[PW_FORCE_BOON] = m->forceBoonPowerup;
	ps->legsAnim = m->legsAnim;
	ps->legsTimer = m->legsTimer;
	ps->torsoAnim = m->torsoAnim;
	ps->torsoTimer = m->torsoTimer;
	ps->weapon = m->weapon;
	ps->weaponstate = m->weaponstate;
	ps->weaponTime = m->weaponTime;
	ps->saberMove = m->saberMove;
	ps->fd.saberAnimLevel = m->saberAnimLevel;
	ps->fd.saberDrawAnimLevel = m->saberDrawAnimLevel;
	ps->fd.saberAnimLevelBase = m->saberAnimLevelBase;
	ps->saberHolstered = m->saberHolstered;
	ps->bobCycle = m->bobCycle;
	ps->movementDir = m->movementDir;
	ps->lastOnGround = m->lastOnGround ? FR_ShiftTime(m->lastOnGround, offset) : 0;
	ps->gravity = m->gravity;
	ps->speed = m->speed;
	ps->basespeed = m->basespeed;
}

/* Copy the rewind window [serverTime - rewindMs, serverTime] from rolling history into a frozen capture. */
static qboolean FR_FreezeHistory(const flyingRespawnState_t *state, int serverTime, int rewindMs, flyingRespawnCapture_t *capture)
{
	flyingRespawnSelection_t selection;
	flyingRespawnCmd_t cmd;
	int i;
	if (rewindMs < 0 || (int64_t)serverTime - rewindMs < INT_MIN ||
		!FR_SelectHistory(state, serverTime - rewindMs, serverTime, &selection)) return qfalse;
	capture->start = selection.snapshot;
	capture->startCmd = FR_StartCmd(state, capture->start.serverTime);
	for (i = 0; i < selection.commandCount; ++i) {
		if (!FR_GetSelectedCmd(state, &selection, i, &cmd) || !FR_AppendCapture(capture, &cmd)) {
			// ring changed or allocation failed — discard partial frozen command list
			FR_ClearCapture(capture);
			return qfalse;
		}
	}
	return qtrue;
}

/* Freeze the player's current pose (plus rewind approach if available) into manualSave. */
qboolean G_FlyingRespawn_CaptureManual(flyingRespawnState_t *state, int time, const flyingRespawnMovement_t *movement)
{
	flyingRespawnCapture_t capture;
	if (!movement || state->replay.active) return qfalse;
	memset(&capture, 0, sizeof(capture));
	if (!state->rewindMs || !FR_FreezeHistory(state, time, state->rewindMs, &capture)) {
		/* A bookmark made before a full approach exists remains an ordinary saved pose. */
		capture.start.serverTime = time;
		capture.start.movement = *movement;
		capture.startCmd = FR_StartCmd(state, time);
	}
	capture.snapshot.serverTime = time;
	capture.snapshot.movement = *movement;
	capture.handoff = capture.snapshot;
	capture.valid = qtrue;
	FR_ClearCapture(&state->manualSave);
	state->manualSave = capture;
	return qtrue;
}

/* Discard any active or pending automatic checkpoint capture without touching manualSave. */
void G_FlyingRespawn_ClearAutomaticCheckpoint(flyingRespawnState_t *state)
{
	FR_ClearCapture(&state->automaticCheckpoint);
}

/* Begin replaying the frozen manualSave bookmark in practice mode. */
qboolean G_FlyingRespawn_BeginManualReplay(flyingRespawnState_t *state, int time, qboolean practice)
{
	flyingRespawnCapture_t *capture = &state->manualSave;
	if (!practice || state->replay.active || !capture->valid ||
        !FR_BeginCapturedReplay(state, capture, &capture->snapshot, time)) return qfalse;
	state->replay.manualReplay = qtrue;
	return qtrue;
}

/* End manual bookmark replay once its deadline and recorded commands have completed. */
qboolean G_FlyingRespawn_FinishManualReplay(flyingRespawnState_t *state, int time, qboolean practice)
{
	flyingRespawnReplay_t *replay = &state->replay;
	if (!practice || !replay->manualReplay || !FR_ReplayReadyToFinish(replay, time, state->manualSave.commandCount)) return qfalse;
	replay->active = qfalse;
	return qtrue;
}

/* Freeze the pre-contact approach for an automatic checkpoint and arm pending capture if releaseMs > 0. */
static qboolean FR_CaptureAutomaticStart(flyingRespawnState_t *state, int time, const flyingRespawnMovement_t *movement, int rewindMs, int releaseMs)
{
	flyingRespawnCapture_t capture;
	if (state->replay.active || !movement || rewindMs < 0 || releaseMs < 0 || (int64_t)time + releaseMs > INT_MAX) return qfalse;
	FR_ClearCapture(&state->automaticCheckpoint);
	memset(&capture, 0, sizeof(capture));
	if (rewindMs) {
		// non-zero rewind requires continuous history before checkpoint contact
		if (!FR_FreezeHistory(state, time, rewindMs, &capture)) return qfalse;
	} else {
		// zero rewind starts directly at the contact snapshot with no pre-contact approach
		capture.start.serverTime = time;
		capture.start.movement = *movement;
		capture.startCmd = FR_StartCmd(state, time);
	}
	capture.snapshot.serverTime = time;
	capture.snapshot.movement = *movement;
	capture.secondaryElapsedMs = G_FlyingRespawn_GetSecondaryElapsed(state, time);
	capture.releaseServerTime = time + releaseMs;
	// releaseMs > 0 keeps recording post-contact commands until FinalizeCheckpointCapture marks it valid
	capture.pending = releaseMs > 0 ? qtrue : qfalse;
	capture.valid = !capture.pending;
	capture.handoff = capture.snapshot;
	state->automaticCheckpoint = capture;
	return qtrue;
}

/* Finalize a pending automatic checkpoint once live movement reaches its post-contact release offset. */
qboolean G_FlyingRespawn_FinalizeCheckpointCapture(flyingRespawnState_t *state, int time, const flyingRespawnMovement_t *movement)
{
	flyingRespawnCapture_t *capture = &state->automaticCheckpoint;
	if (!movement || !capture->pending || state->replay.active || time < capture->releaseServerTime) return qfalse;
	capture->handoff.serverTime = time;
	capture->handoff.movement = *movement;
	capture->pending = qfalse;
	capture->valid = qtrue;
	return qtrue;
}

/* Return whether replay mismatch or /replaytest has invalidated the current run for ranking. */
qboolean G_FlyingRespawn_IsRunInvalid(const flyingRespawnState_t *state) { return state->runInvalid; }
/* Return the number of automatic checkpoint respawns used in the current run. */
int G_FlyingRespawn_GetRespawnCount(const flyingRespawnState_t *state) { return state->respawnCount; }
