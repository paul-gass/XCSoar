// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#include "PlanImport.hpp"

#include <boost/json.hpp>
#include <cmath>
#include <stdexcept>

namespace OpenGlide {

namespace json = boost::json;

bool
ValidOrigin(std::string_view url) noexcept
{
  if (!url.starts_with("https://") || url.size() > 150)
    return false;
  const auto authority = url.substr(8);
  const auto colon = authority.find(':');
  const auto host = authority.substr(0, colon);
  if (host.empty() || host.starts_with('.') || host.ends_with('.') ||
      host.find("..") != host.npos ||
      host.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                             "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                             "0123456789.-") != host.npos)
    return false;
  if (colon == authority.npos)
    return true;
  const auto port = authority.substr(colon + 1);
  return port.size() > 0 && port.size() <= 5 &&
    port.find_first_not_of("0123456789") == port.npos &&
    !port.starts_with('0') && (port.size() < 5 || port <= "65535");
}

bool
ValidToken(std::string_view token) noexcept
{
  return token.size() == 43 &&
    token.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                            "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                            "0123456789-_") == token.npos;
}

static void
Require(bool condition)
{
  if (!condition)
    throw std::invalid_argument("Invalid OpenGlide response");
}

static GeoPoint
Point(double lon, double lat)
{
  Require(std::abs(lon) <= 180 && std::abs(lat) <= 80);
  return {Angle::Degrees(lon), Angle::Degrees(lat)};
}

static Line
ReadLine(const json::value &value, unsigned limit)
{
  const auto &a = value.as_array();
  Require(a.size() >= 2 && a.size() <= limit);
  Line line;
  line.reserve(a.size());
  for (const auto &p : a) {
    const auto &pair = p.as_array();
    Require(pair.size() == 2);
    line.push_back(Point(pair[0].to_number<double>(),
                         pair[1].to_number<double>()));
  }
  return line;
}

bool
ClimbZone::Contains(GeoPoint point) const noexcept
{
  if (point.Distance(centre) > 30000)
    return false;
  bool inside = false;
  for (size_t i = 1; i < outline.size(); ++i) {
    const auto a = outline[i - 1] - point, b = outline[i] - point;
    const double ay = a.latitude.Radians(), by = b.latitude.Radians();
    if ((ay > 0) != (by > 0)) {
      const double x = a.longitude.Radians(), xx = b.longitude.Radians();
      if (x + (xx - x) * (-ay / (by - ay)) > 0)
        inside = !inside;
    }
  }
  return inside;
}

static double
Number(const json::value &value, double minimum, double maximum)
{
  const double n = value.to_number<double>();
  Require(minimum <= n && n <= maximum);
  return n;
}

static ClimbZones
ReadClimbs(const json::object &object)
{
  ClimbZones result;
  const auto *value = object.if_contains("climbs");
  if (value == nullptr)
    return result;
  const auto &zones = value->as_array();
  Require(zones.size() <= 48);
  for (const auto &entry : zones) {
    const auto &zone = entry.as_object();
    const auto &centre = zone.at("centre").as_array();
    Require(centre.size() == 2);
    ClimbZone z{};
    z.centre = Point(centre[0].to_number<double>(), centre[1].to_number<double>());
    z.outline = ReadLine(zone.at("outline"), 64);
    Require(z.outline.size() >= 4 && z.outline.front() == z.outline.back());
    z.index = zone.at("index").to_number<unsigned>();
    Require(z.index <= 12);
    z.climb = Number(zone.at("climb_ms"), 0, 30);
    z.accept = Number(zone.at("min_climb_ms"), 0, 30);
    z.exit_height = int(Number(zone.at("exit_m"), -500, 12000));
    z.forced = zone.at("forced").as_bool();
    if (const auto *height = zone.if_contains("transfer_m"))
      z.transfer_height = int(Number(*height, -500, 12000));
    result.push_back(std::move(z));
  }
  return result;
}

static Aircraft
ReadAircraft(const json::value &p, double ballast)
{
  Aircraft aircraft{};
  aircraft.crew = Number(p.at("cockpit_kg"), 50, 250);
  aircraft.empty_mass = Number(p.at("empty_mass_kg"), 40, 2000);
  aircraft.max_ballast = Number(p.at("max_ballast_l"), ballast, 1000);
  aircraft.wing_area = Number(p.at("wing_area_m2"), 0, 100);
  aircraft.polar.reference_mass =
    Number(p.at("reference_mass_kg"), 100, 2500);
  const auto &points = p.at("points_ms").as_array();
  Require(points.size() == 3);
  for (unsigned i = 0; i < points.size(); ++i) {
    const auto &pair = points[i].as_array();
    Require(pair.size() == 2);
    aircraft.polar[i] = {Number(pair[0], 5, 120), Number(pair[1], -20, -0.05)};
    Require(i == 0 || aircraft.polar[i - 1].v < aircraft.polar[i].v);
  }
  return aircraft;
}

static std::string
ReadProvider(const json::object &obj, const char *key)
{
  const auto *value = obj.if_contains(key);
  if (value && value->is_string()) {
    const auto &name = value->as_string();
    if (name == "DWD" || name == "Open-Meteo")
      return name.c_str();
  }
  return {};
}

static ForecastSummary
ReadForecast(const json::object &data)
{
  ForecastSummary forecast;
  forecast.provider = ReadProvider(data, "provider");
  forecast.fine_provider = ReadProvider(data, "fine_provider");
  if (const auto *wind = data.if_contains("wind_kmh"))
    forecast.wind_kmh = Number(*wind, 0, 500);
  if (const auto *bearing = data.if_contains("wind_from"))
    forecast.wind_from = Number(*bearing, 0, 360);
  if (const auto *climb = data.if_contains("peak_climb_ms"))
    forecast.peak_climb = Number(*climb, 0, 30);
  if (const auto *peak = data.if_contains("peak_time");
      peak && peak->is_string()) {
    const auto &time = peak->as_string();
    if (time.size() == 5 && time[2] == ':' &&
        time.find_first_not_of("0123456789:") == time.npos)
      forecast.peak_time = time.c_str();
  }
  return forecast;
}

std::optional<Plan>
ParseInbox(std::string_view body)
{
  const auto root = json::parse(body);
  Require(root.at("ok").as_bool());
  const auto &p = root.at("plan");
  if (p.is_null())
    return std::nullopt;

  Plan plan;
  plan.id = p.at("id").as_string().c_str();
  plan.date = p.at("date").as_string().c_str();
  plan.start = p.at("start_utc").as_int64();
  plan.end = p.at("end_utc").as_int64();
  Require(plan.start > 0 && plan.end > plan.start &&
          plan.end - plan.start >= 23 * 3600 &&
          plan.end - plan.start <= 25 * 3600);
  plan.title = p.at("title").as_string().c_str();
  plan.glider = p.at("glider").as_string().c_str();
  plan.xml = p.at("tsk").as_string().c_str();
  plan.km = p.at("distance_km").to_number<double>();
  plan.ballast = Number(p.at("ballast_l"), 0, 1000);
  plan.line = ReadLine(p.at("line"), 2048);
  plan.climbs = ReadClimbs(p.as_object());
  if (const auto *turns = p.as_object().if_contains("turnpoints"))
    plan.turnpoints = ReadLine(*turns, 13);
  if (const auto *aircraft = p.as_object().if_contains("aircraft");
      aircraft && !aircraft->is_null())
    plan.aircraft = ReadAircraft(*aircraft, plan.ballast);
  if (const auto *forecast = p.as_object().if_contains("forecast");
      forecast && forecast->is_object())
    plan.forecast = ReadForecast(forecast->as_object());
  if (const auto *type = p.as_object().if_contains("task_type"))
    plan.aat = type->as_string() == "aat";
  Require(plan.id.size() == 36 && plan.date.size() == 10 &&
          plan.id.find_first_not_of("0123456789abcdefABCDEF-") ==
            std::string::npos &&
          !plan.xml.empty() && plan.xml.size() <= 32768 &&
          plan.km > 0 && plan.km <= 1500);
  return plan;
}

Update
ParseUpdate(std::string_view body, std::string_view id, unsigned index,
            int64_t now)
{
  const auto root = json::parse(body);
  Require(root.at("ok").as_bool() && root.at("plan_id").as_string() == id &&
          root.at("active_index").to_number<unsigned>() == index);
  Update u;
  u.generated = root.at("generated_at").as_int64();
  u.expires = root.at("valid_until").as_int64();
  Require(u.generated <= now + 30 && u.generated < u.expires &&
          now < u.expires &&
          u.expires <= now + 150 && u.generated >= u.expires - 120);

  const auto &markers = root.at("thermals").as_array();
  Require(markers.size() <= 32);
  for (const auto &m : markers) {
    const auto age = m.at("age_s").to_number<int>();
    const auto climb = m.at("climb_ms").to_number<double>();
    if (age >= 0 && age < 120 && climb > 0 && climb < 30)
      u.thermals.push_back({Point(m.at("lon").to_number<double>(),
                                  m.at("lat").to_number<double>()),
                            climb, age});
  }

  if (root.at("data_age_s").is_null())
    return u;
  u.weather_age = root.at("data_age_s").to_number<int>();
  u.weather_provider = ReadProvider(root.as_object(), "weather_provider");
  Require(u.weather_age >= 0 && u.weather_age <= 10800);
  const auto &polygons = root.at("weather_polygons").as_array();
  Require(polygons.size() <= 80);
  for (const auto &poly : polygons)
    if (poly.at("geometry").at("type").as_string() == "Polygon")
      u.rain.push_back(ReadLine(poly.at("geometry").at("coordinates")
                                 .as_array().at(0), 16));

  const auto &s = root.at("suggestion");
  if (!s.is_null()) {
    const auto &kind = s.at("kind").as_string();
    const int64_t expires = s.at("valid_until").as_int64();
    const int gain = s.at("gain_s").to_number<int>();
    Require((kind == "aat_target" || kind == "reroute") && index > 0 &&
            s.at("sector_index").to_number<unsigned>() == index &&
            expires <= u.expires && gain >= 30);
    if (expires > now)
      u.suggestion = Suggestion{kind == "aat_target", index, gain, expires,
                                ReadLine(s.at("line"), 256)};
  }
  return u;
}

static RestForecast
ReadRestForecast(const json::value &value)
{
  const auto &expected = value.at("expected");
  RestForecast result{};
  result.distance_km = Number(expected.at("distance_km"), 0, 2000);
  result.weak_completed = value.at("weak").at("completed").as_bool();
  if (expected.at("completed").as_bool()) {
    result.duration = int(Number(expected.at("duration_s"), 0, 86400));
    result.arrival = int(Number(expected.at("arrival_m"), -500, 15000));
  }
  result.climbs = ReadClimbs(value.as_object());
  return result;
}

RestFlight
ParseRestFlight(std::string_view body, std::string_view id, unsigned index,
                int64_t now)
{
  const auto root = json::parse(body);
  Require(root.at("ok").as_bool() && root.at("plan_id").as_string() == id &&
          root.at("active_index").to_number<unsigned>() == index);
  const auto &data = root.at("rest_flight");
  const auto &status = data.at("status").as_string();
  constexpr std::pair<std::string_view, RestStatus> statuses[] = {
    {"working", RestStatus::WORKING}, {"busy", RestStatus::BUSY},
    {"inactive", RestStatus::INACTIVE}, {"weather", RestStatus::WEATHER},
    {"coverage", RestStatus::COVERAGE}, {"timeout", RestStatus::TIMEOUT},
    {"unavailable", RestStatus::UNAVAILABLE}, {"ready", RestStatus::READY},
  };
  RestFlight result{};
  result.status = RestStatus::UNAVAILABLE;
  for (const auto &[name, code] : statuses)
    if (status == name) {
      result.status = code;
      break;
    }
  if (result.status != RestStatus::READY)
    return result;
  result.fix_time = data.at("fix_time").as_int64();
  result.expires = data.at("valid_until").as_int64();
  result.fetched_at = data.at("fetched_at").as_int64();
  result.provider = ReadProvider(data.as_object(), "provider");
  result.fresh = data.at("fresh").as_bool();
  Require(index > 0 && result.fix_time <= now + 60 && result.expires > now &&
          result.expires == result.fix_time + 300 &&
          result.fetched_at <= now + 60 && result.fetched_at > 0 &&
          !result.provider.empty());
  const auto &run = data.at("weather_run").as_string();
  if (run.size() == 17 && run.ends_with(" UTC") &&
      run.find_first_not_of("0123456789- UTC") == run.npos)
    result.run = run.c_str();
  if (const auto *value = data.as_object().if_contains("climb_calibration")) {
    const unsigned samples = value->at("samples").to_number<unsigned>();
    Require(samples >= 3 && samples <= 12);
    result.calibration = ClimbCalibration{
      samples, Number(value->at("measured_ms"), 0, 15),
      Number(value->at("forecast_ms"), 0.5, 40), Number(value->at("factor"), 0.35, 1),
    };
  }
  const auto &current = data.at("current");
  if (!current.is_null())
    result.current = ReadRestForecast(current);
  const auto &proposal = data.at("proposal");
  if (!proposal.is_null()) {
    const auto &kind = proposal.at("kind").as_string();
    Require(kind == "aat_target" || kind == "reroute");
    result.proposed = ReadRestForecast(proposal.at("forecast"));
    Require(result.proposed->duration.has_value());
    const int gain = result.current && result.current->duration
      ? *result.current->duration - *result.proposed->duration : 0;
    result.suggestion = Suggestion{kind == "aat_target", index, gain,
                                  result.expires,
                                  ReadLine(proposal.at("line"), 2048)};
  }
  return result;
}

} // namespace OpenGlide
