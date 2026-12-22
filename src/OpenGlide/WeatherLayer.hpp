// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#pragma once

#include "PlanImport.hpp"
#include <array>
#include <memory>

class Canvas;
class WindowProjection;
struct PixelRect;
struct MapLook;

namespace OpenGlide {

struct Layers {
  std::shared_ptr<const Plan> plan;
  std::shared_ptr<const Update> live;
  std::shared_ptr<const Line> accepted;
  std::shared_ptr<const Line> rest_preview;
  std::shared_ptr<const Line> rest_accepted;
  std::shared_ptr<const ClimbZones> rest_climbs;
  std::array<std::string, 3> climb_status;
  int64_t rest_preview_until = 0;
  int64_t rest_climbs_until = 0;
  unsigned active_index = 0;
  bool flying = false;
  bool rain = true, thermals = true, preview = false;
  bool task_loaded = false;

  const ClimbZones &Climbs(int64_t now) const noexcept {
    return rest_climbs && now < rest_climbs_until ? *rest_climbs : plan->climbs;
  }
};

void Publish(Layers layers) noexcept;
/** Returns whether the planned line replaces the straight racing legs. */
bool DrawOverlays(Canvas &canvas, const WindowProjection &projection,
                  const MapLook &look) noexcept;
void DrawClimbStatus(Canvas &canvas, const PixelRect &bounds,
                     const MapLook &look) noexcept;

} // namespace OpenGlide
