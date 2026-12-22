// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#pragma once

#include "PlanImport.hpp"

class OrderedTask;
class TaskManager;

namespace OpenGlide {

struct Leg {
  unsigned index;
  std::optional<GeoPoint> target;
};

Line RemainingTargets(const TaskManager &manager, unsigned index);

std::optional<Leg>
CurrentLeg(const TaskManager &manager, const OrderedTask &expected) noexcept;

/** Call only while holding the task manager's exclusive lease. */
bool
AcceptTarget(TaskManager &manager, const OrderedTask &expected,
             const Suggestion &proposal, GeoPoint previous) noexcept;

} // namespace OpenGlide
