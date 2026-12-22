// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#include "OpenGlide/PlanImport.hpp"
#include "TestUtil.hpp"

using namespace OpenGlide;

static constexpr char reply[] = R"({
  "ok":true,"plan_id":"task","active_index":2,
  "generated_at":100,"valid_until":220,"data_age_s":600,
  "weather_provider":"DWD",
  "thermals":[{"age_s":30,"climb_ms":2.5,"lon":10,"lat":47},
              {"age_s":121,"climb_ms":2.7,"lon":11,"lat":48}],
  "weather_polygons":[],
  "suggestion":{"sector_index":2,"kind":"aat_target","valid_until":210,
                "line":[[10,47],[11,48]],"gain_s":35}
})";

static bool
Rejected(std::string_view body, std::string_view id, unsigned index,
         int64_t now) noexcept
{
  try {
    ParseUpdate(body, id, index, now);
    return false;
  } catch (...) {
    return true;
  }
}

static constexpr char rest_reply[] = R"({
  "ok":true,"plan_id":"task","active_index":2,
  "rest_flight":{"status":"ready","fix_time":100,"valid_until":400,
    "provider":"DWD","fetched_at":110,"weather_run":"2026-12-22 12 UTC","fresh":false,
    "climb_calibration":{"samples":3,"measured_ms":1,"forecast_ms":3,"factor":0.35},
    "current":{"expected":{"completed":false,"distance_km":10},
               "weak":{"completed":false}},
    "proposal":{"kind":"reroute","line":[[10,47],[10.5,47.5],[11,48]],
      "forecast":{"expected":{"completed":true,"distance_km":50,
                              "duration_s":1700,"arrival_m":1080},
                  "weak":{"completed":true},
                  "climbs":[{"centre":[10.5,47.5],"index":2,"climb_ms":1.2,"min_climb_ms":0.9,
                    "exit_m":1800,"transfer_m":1740,"forced":false,
                    "outline":[[10.4,47.4],[10.6,47.4],[10.6,47.6],[10.4,47.6],[10.4,47.4]]}]}}
  }
})";

static bool
RestRejected(unsigned index, int64_t now) noexcept
{
  try {
    ParseRestFlight(rest_reply, "task", index, now);
    return false;
  } catch (...) {
    return true;
  }
}

int
main()
{
  plan_tests(52);
  ok1(ValidOrigin("https://example.org"));
  ok1(!ValidOrigin("http://example.org"));
  ok1(!ValidOrigin("https://example.org@other.org"));
  ok1(!ValidOrigin("https://example.org/path"));
  ok1(!ValidToken("123456"));
  ok1(ValidToken(std::string(43, 'a')));
  ok1(!ParseInbox(R"({"ok":true,"plan":null})"));
  const auto plan = ParseInbox(R"({"ok":true,"plan":{
    "id":"12345678-1234-1234-1234-123456789012","date":"2026-12-20",
    "start_utc":100,"end_utc":86500,"title":"A → B","glider":"LS 8",
    "tsk":"<Task/>","distance_km":50,"ballast_l":0,"line":[[10,47],[11,47]]
  }})");
  ok1(plan && !plan->OnTaskDay(99));
  ok1(plan && plan->OnTaskDay(100));
  ok1(plan && plan->OnTaskDay(86499));
  ok1(plan && !plan->OnTaskDay(86500));
  ok1(plan && !plan->aircraft);
  ok1(plan && !plan->forecast);
  ok1(plan && plan->climbs.empty());
  const auto setup = ParseInbox(R"({
    "ok":true,"plan":{
      "id":"12345678-1234-1234-1234-123456789012","date":"2026-12-20",
      "start_utc":100,"end_utc":86500,"title":"A to B","glider":"LS 8",
      "tsk":"<Task/>","distance_km":50,"ballast_l":50,
      "task_type":"aat",
      "forecast":{"provider":"Open-Meteo","fine_provider":"DWD",
                  "wind_kmh":22,"peak_climb_ms":1.4,"peak_time":"14:00"},
      "line":[[10,47],[11,47]],"turnpoints":[[10,47],[11,48]],
      "climbs":[{"centre":[10.5,47.5],"index":1,"climb_ms":1.2,"min_climb_ms":0.9,
        "exit_m":1800,"forced":false,
        "outline":[[10.4,47.4],[10.6,47.4],[10.6,47.6],[10.4,47.6],[10.4,47.4]]}],
      "aircraft":{"cockpit_kg":97,"empty_mass_kg":235,"reference_mass_kg":325,
        "max_ballast_l":185,"wing_area_m2":11.4,
        "points_ms":[[22,-0.51],[26,-0.56],[48,-2.0]]}
    }
  })");
  ok1(setup && setup->aircraft);
  ok1(setup->aat);
  ok1(setup->forecast && setup->forecast->wind_kmh == 22);
  ok1(setup->forecast->fine_provider == "DWD");
  ok1(setup->forecast->peak_time == "14:00");
  ok1(setup->aircraft->crew == 97);
  ok1(setup->aircraft->polar[1].w == -0.56);
  ok1(setup->turnpoints.size() == 2);
  ok1(setup->climbs.size() == 1);
  ok1(setup->climbs.front().exit_height == 1800);
  ok1(setup->ballast + setup->aircraft->empty_mass + setup->aircraft->crew ==
      382);
  ok1(ValidOrigin("https://openglide.ai"));
  ok1(!ValidOrigin("https://:443"));
  const auto u = ParseUpdate(reply, "task", 2, 120);
  ok1(u.suggestion && u.suggestion->aat);
  ok1(u.thermals.size() == 1);
  ok1(u.weather_age == 600);
  ok1(u.weather_provider == "DWD");
  ok1(!ParseUpdate(reply, "task", 2, 210).suggestion);
  ok1(Rejected(reply, "other", 2, 120));
  ok1(Rejected(reply, "task", 1, 120));
  ok1(Rejected(reply, "task", 2, 220));
  ok1(Rejected(reply, "task", 2, 60));
  ok1(Rejected("{}", "task", 2, 120));
  std::string offline(reply);
  offline.replace(offline.find("600"), 3, "null");
  ok1(!ParseUpdate(offline, "task", 2, 120).suggestion);
  ok1(ParseUpdate(offline, "task", 2, 120).thermals.size() == 1);
  const auto rest = ParseRestFlight(rest_reply, "task", 2, 130);
  ok1(rest.status == RestStatus::READY && !rest.fresh);
  ok1(rest.run == "2026-12-22 12 UTC");
  ok1(rest.current && !rest.current->duration && rest.current->distance_km == 10);
  ok1(rest.suggestion && !rest.suggestion->aat && rest.suggestion->line.size() == 3);
  ok1(rest.proposed && rest.proposed->duration == 1700 &&
      rest.proposed->arrival == 1080 && rest.proposed->weak_completed);
  ok1(rest.calibration && rest.calibration->samples == 3 && rest.calibration->factor == 0.35);
  ok1(rest.proposed && rest.proposed->climbs.size() == 1);
  const auto &zone = rest.proposed->climbs.front();
  ok1(zone.exit_height == 1800 && zone.transfer_height == 1740);
  ok1(zone.Contains(GeoPoint{Angle::Degrees(10.5), Angle::Degrees(47.5)}));
  ok1(!zone.Contains(GeoPoint{Angle::Degrees(10.5), Angle::Degrees(47.65)}));
  ok1(RestRejected(2, 400));
  ok1(RestRejected(1, 130));
  ok1(ParseRestFlight(R"({
    "ok":true,"plan_id":"task","active_index":2,"rest_flight":{"status":"working"}
  })", "task", 2, 130).status == RestStatus::WORKING);
  return exit_status();
}
