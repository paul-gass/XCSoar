// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#pragma once

class GeoBounds;

namespace OpenGlide {

struct Plan;

GeoBounds GetPlanBounds(const Plan &plan) noexcept;
void PrepareSiteFiles(const Plan &plan);

} // namespace OpenGlide
