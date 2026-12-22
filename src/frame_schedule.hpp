#pragma once
#include "pet_animation.hpp"
#include <algorithm>

namespace crt {
constexpr int frameMs = 40;
constexpr int breathStep = 380 * 100; // milliseconds scaled by speed in percent

constexpr int breathPhase(qint64 now, int speed) {
    return int(now * speed / breathStep % 6);
}

constexpr qint64 nextBreathMs(qint64 now, int speed) {
    // Phases 0→1 and 3→4 have no visible movement. Use absolute deadlines
    // and round up so a fractional step never wakes in the previous phase.
    const qint64 step = now * speed / breathStep;
    const auto next = step + (step % 3 == 0 ? 2 : 1);
    return (next * breathStep + speed - 1) / speed;
}

// Active stories keep their original tick, including previews and gestures.
// Only the gap between stories can sleep through unchanged frames.
inline qint64 nextTickMs(const pet::Animator &animator, qint64 now, qint64 wallMs,
                         bool liveEffects, qint64 workspaceDue,
                         qint64 flickerDue, qint64 rippleDue) {
    if (!animator.idleResting() || liveEffects) return now + frameMs;
    qint64 due = std::min({now + 1000, now + 60000 - wallMs % 60000,
                           nextBreathMs(now, animator.autonomousSpeed()),
                           animator.nextIdleStoryMs(), workspaceDue});
    if (flickerDue > 0) due = std::min(due, flickerDue);
    if (rippleDue > 0) due = std::min(due, rippleDue);
    return due;
}
} // namespace crt
