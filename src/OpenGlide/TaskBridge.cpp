// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#include "TaskBridge.hpp"
#include "Task/TaskManager.hpp"
#include "Task/Ordered/OrderedTask.hpp"
#include "Task/Ordered/Points/AATPoint.hpp"
#include "Task/ObservationZones/ObservationZonePoint.hpp"

#include <ctime>

namespace OpenGlide {

static bool
Matches(const TaskManager &manager, const OrderedTask &expected) noexcept
{
  const auto &task = manager.GetOrderedTask();
  if (manager.GetActiveTask() != &task ||
      expected.GetFactoryType() != task.GetFactoryType() ||
      expected.TaskSize() != task.TaskSize() ||
      expected.GetOrderedTaskSettings().aat_min_time !=
        task.GetOrderedTaskSettings().aat_min_time ||
      task.GetActiveIndex() >= task.TaskSize())
    return false;

  for (unsigned i = 0; i < task.TaskSize(); ++i) {
    const auto &a = task.GetTaskPoint(i);
    const auto &b = expected.GetTaskPoint(i);
    if (a.GetType() != b.GetType() ||
        a.GetLocation().Distance(b.GetLocation()) > 2 ||
        a.GetObservationZone().GetShape() != b.GetObservationZone().GetShape() ||
        !a.GetObservationZone().Equals(b.GetObservationZone()))
      return false;
  }
  return true;
}

std::optional<Leg>
CurrentLeg(const TaskManager &manager, const OrderedTask &expected) noexcept
{
  if (!Matches(manager, expected))
    return std::nullopt;

  const auto &task = manager.GetOrderedTask();
  Leg leg{task.GetActiveIndex(), std::nullopt};
  if (const auto *area = task.GetAATTaskPoint(leg.index))
    leg.target = area->GetTarget();
  return leg;
}

Line
RemainingTargets(const TaskManager &manager, unsigned index)
{
  const auto &task = manager.GetOrderedTask();
  Line targets;
  for (; index + 1 < task.TaskSize(); ++index)
    if (const auto *area = task.GetAATTaskPoint(index))
      targets.push_back(area->GetTarget());
  return targets;
}

bool
AcceptTarget(TaskManager &manager, const OrderedTask &expected,
             const Suggestion &proposal, GeoPoint previous) noexcept
{
  const auto &task = manager.GetOrderedTask();
  if (!proposal.aat || proposal.line.size() < 2 ||
      proposal.expires <= std::time(nullptr) ||
      proposal.index != task.GetActiveIndex() || !Matches(manager, expected))
    return false;

  auto *area = task.GetAATTaskPoint(proposal.index);
  const auto &point = proposal.line[1];
  if (!area || previous.Distance(area->GetTarget()) > 10 ||
      !area->GetObservationZone().IsInSector(point))
    return false;
  area->SetTarget(point, true);
  area->LockTarget(true);
  return true;
}

} // namespace OpenGlide
