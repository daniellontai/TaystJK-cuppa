#pragma once

#include "qcommon/q_shared.h"
#include <stdint.h>

/* Snapshot of practice timer and run statistics stored alongside a manual /savepos bookmark. */
typedef struct {
    qboolean running, coopStarted;
    int64_t commandWallOffset;
    int elapsedMs, levelElapsedMs, secondaryElapsedMs, respawnCount, startLag;
    float displacement;
    int displacementSamples;
    float topSpeed;
} practiceTimerSnapshot_t;

struct gentity_s;
/* Save the player's current pose, rewind approach, and practice timer snapshot. */
qboolean G_SavePosition(struct gentity_s *ent, qboolean announce);
/* Rewind practice run clocks by rewindMs when starting a manual bookmark replay. */
void G_PracticeBookmark_RestoreAtEntry(struct gentity_s *ent, int rewindMs);
/* Restore exact saved practice clocks and commandTime when releasing a manual bookmark replay. */
void G_PracticeBookmark_RestoreAtRelease(struct gentity_s *ent);
