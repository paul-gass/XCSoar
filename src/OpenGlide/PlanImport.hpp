// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#pragma once

#include "Geo/GeoPoint.hpp"
#include "Polar/Shape.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace OpenGlide {

using Line = std::vector<GeoPoint>;

struct ClimbZone {
  GeoPoint centre;
  Line outline;
  unsigned index;
  double climb, accept;
  int exit_height;
  std::optional<int> transfer_height;
  bool forced;

  bool Contains(GeoPoint point) const noexcept;
};

using ClimbZones = std::vector<ClimbZone>;

struct Aircraft {
  PolarShape polar;
  double crew, empty_mass, max_ballast, wing_area;
};

struct ForecastSummary {
  std::string provider, fine_provider, peak_time;
  std::optional<double> wind_kmh, wind_from, peak_climb;
};

struct Plan {
  std::string id, date, title, glider, xml;
  double km, ballast;
  int64_t start, end;
  bool OnTaskDay(int64_t now) const noexcept {
    return start <= now && now < end;
  }
  Line line, turnpoints;
  ClimbZones climbs;
  std::optional<Aircraft> aircraft;
  std::optional<ForecastSummary> forecast;
  bool aat = false;
};

struct Thermal {
  GeoPoint point;
  double climb;
  int age;
};

struct Suggestion {
  bool aat;
  unsigned index;
  int gain;
  int64_t expires;
  Line line;
};

struct Update {
  int64_t generated, expires;
  int weather_age = -1;
  std::string weather_provider;
  std::vector<Line> rain;
  std::vector<Thermal> thermals;
  std::optional<Suggestion> suggestion;
};

enum class RestStatus : uint8_t {
  WORKING, READY, BUSY, INACTIVE, WEATHER, COVERAGE, TIMEOUT, UNAVAILABLE,
};

struct RestForecast {
  double distance_km;
  bool weak_completed;
  std::optional<int> duration, arrival;
  ClimbZones climbs;
};

struct ClimbCalibration {
  unsigned samples;
  double measured, forecast, factor;
};

struct RestFlight {
  RestStatus status;
  int64_t fix_time = 0, expires = 0, fetched_at = 0;
  std::string provider, run;
  bool fresh = false;
  std::optional<RestForecast> current, proposed;
  std::optional<Suggestion> suggestion;
  std::optional<ClimbCalibration> calibration;
};

bool ValidOrigin(std::string_view origin) noexcept;
bool ValidToken(std::string_view token) noexcept;
std::optional<Plan> ParseInbox(std::string_view json);
Update ParseUpdate(std::string_view json, std::string_view id,
                   unsigned index, int64_t now);
RestFlight ParseRestFlight(std::string_view json, std::string_view id,
                           unsigned index, int64_t now);

} // namespace OpenGlide
