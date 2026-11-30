#pragma once

// The one task system: the lock-free backend. Architecture plan R11 (owner's answer В4, 2026-11-26): the TBB and enkiTS
// backends, kept for an A/B nobody ran, were deleted -- they were dead weight in a header 62 % of the .cpp include.
#define TASKSYSTEM_USE_LOCKFREE 1

#include "core/task/TaskSystemLockFree.h"
