// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#include "OpenGlide.hpp"
#include "Session.hpp"
#include "SiteFiles.hpp"
#include "TaskBridge.hpp"
#include "WeatherLayer.hpp"
#include "ActionInterface.hpp"
#include "BackendComponents.hpp"
#include "Components.hpp"
#include "Interface.hpp"
#include "NetComponents.hpp"
#include "Simulator.hpp"
#include "Task/ProtectedTaskManager.hpp"
#include "Task/Ordered/OrderedTask.hpp"
#include "Task/TaskManager.hpp"
#include "Task/XCSoarTaskQR.hpp"
#include "Dialogs/CoFunctionDialog.hpp"
#include "Dialogs/Message.hpp"
#include "Language/Language.hpp"
#include "LogFile.hpp"
#include "Message.hpp"
#include "MapWindow/GlueMapWindow.hpp"
#include "Operation/PluggableOperationEnvironment.hpp"
#include "Plane/PlaneFileGlue.hpp"
#include "Plane/PlaneGlue.hpp"
#include "Profile/Profile.hpp"
#include "Profile/Current.hpp"
#include "UIGlobals.hpp"
#include "net/http/Init.hpp"
#include "LocalPath.hpp"
#include "system/FileUtil.hpp"
#include "system/Path.hpp"
#include "io/FileReader.hxx"
#include "io/FileOutputStream.hxx"
#include "io/StringOutputStream.hxx"
#include "json/Serialize.hxx"
#include "Units/Units.hpp"

#ifdef ANDROID
#include "Android/Context.hpp"
#include "Android/Main.hpp"
#include "java/Global.hxx"
#elif !defined(_WIN32)
#include <sys/stat.h>
#endif

#include <boost/json.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fmt/format.h>
#include <span>
#include <stdexcept>
#include <utility>

namespace OpenGlide {

namespace json = boost::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// UI thread only. The renderer receives immutable snapshots.
static Settings settings;
static std::string token, inbox, announced;
static std::unique_ptr<OrderedTask> expected;
static std::shared_ptr<const Plan> incoming;
static Layers layers;
static std::optional<Leg> sent;
static std::optional<unsigned> active;
static Clock::time_point next;
static Clock::time_point next_rest, next_rest_status;
static std::optional<Leg> rest_leg;
static std::optional<RestFlight> rest_result;
static unsigned accepted_index;
static bool rest_requested, rest_waiting, sent_rest;
static Line rest_targets;
static bool modal, was_flying;
static int64_t last_success;
struct ObservedClimb {
  GeoPoint point;
  int64_t time;
  double climb, duration;
};
static std::vector<ObservedClimb> climb_history;

const Settings &
GetSettings() noexcept
{
  return settings;
}

bool
IsConnected() noexcept
{
  return !token.empty();
}

static AllocatedPath
CachePath()
{
#ifdef ANDROID
  const auto path = context->GetNoBackupFilesDir(Java::GetEnv());
  if (path == nullptr || path.empty())
    throw std::runtime_error("No private storage");
  return AllocatedPath::Build(path, "openglide-nav.json");
#elif defined(_WIN32)
  return LocalPath("openglide-nav.json");
#else
  const auto dir = LocalPath(".openglide-nav");
  struct stat st;
  if (lstat(dir.c_str(), &st) != 0) {
    if (mkdir(dir.c_str(), 0700) != 0)
      throw std::runtime_error("Cannot create private device directory");
  } else if (!S_ISDIR(st.st_mode) || (st.st_mode & 0077) != 0) {
    throw std::runtime_error("Invalid device directory permissions");
  }
  return AllocatedPath::Build(dir, "device.json");
#endif
}

static void
Save(const Settings &s, const std::string &key, const std::string &plan)
{
  const auto path = CachePath();
  FileOutputStream file(path);
  Json::Serialize(file, json::object{
    {"server", s.origin}, {"token", key}, {"inbox", plan},
    {"enabled", s.enabled}, {"rain", s.rain}, {"thermals", s.thermals},
    {"suggestions", s.suggestions},
  });
  file.Commit();
#if !defined(ANDROID) && !defined(_WIN32)
  if (chmod(path.c_str(), 0600) != 0) {
    File::Delete(path);
    throw std::runtime_error("Cannot protect device credentials");
  }
#endif
}

static void
MigrateAircraftProfile(const Plan &plan) noexcept
try {
  if (!plan.aircraft)
    return;

  // WLAN 6 and earlier put the profile next to the private device cache.
  const auto filename = fmt::format("OpenGlide-{}.xcp", plan.id);
  const auto old_path = AllocatedPath::Build(CachePath().GetParent(),
                                            filename.c_str());
  if (!Profile::GetPathIsEqual("PlanePath", old_path))
    return;

  const auto &plane = CommonInterface::GetComputerSettings().plane;
  if (!plane.plane_profile_active || !plane.type.equals(plan.glider.c_str()))
    return;
  const auto path = PlaneGlue::ImportedProfilePath(plane.type.c_str());
  if (File::ExistsAny(path))
    return;

  PlaneGlue::WriteFile(plane, path);
  Profile::SetPath("PlanePath", path);
  Profile::Save();
} catch (...) {
  LogError(std::current_exception(), "OpenGlide aircraft profile migration failed");
}

static std::unique_ptr<OrderedTask>
Decode(const Plan &plan)
{
  const auto &behaviour = CommonInterface::GetComputerSettings().task;
  auto task = DecodeXCSoarTaskQRText(plan.xml, behaviour);
  task->UpdateGeometry();
  if (IsError(task->CheckTask()))
    throw std::invalid_argument("Invalid task");
  return task;
}

void
Initialise()
{
  const auto path = CachePath();
  if (!File::Exists(path))
    return;
  FileReader file(path);
  if (file.GetSize() > 1024 * 1024)
    return;
  std::string data(file.GetSize(), '\0');
  file.ReadFull(std::as_writable_bytes(std::span{data}));
  const auto saved = json::parse(data);
  Settings s;
  s.origin = saved.at("server").as_string().c_str();
  s.enabled = saved.at("enabled").as_bool();
  s.rain = saved.at("rain").as_bool();
  s.thermals = saved.at("thermals").as_bool();
  s.suggestions = saved.at("suggestions").as_bool();
  std::string key = saved.at("token").as_string().c_str();
  if (!ValidOrigin(s.origin) || !ValidToken(key))
    return;
  token = std::move(key);
  settings = std::move(s);
  inbox = saved.at("inbox").as_string().c_str();
  if (!inbox.empty())
    if (auto plan = ParseInbox(inbox)) {
      // Never overwrite a task edited locally between sessions.
      expected = Decode(*plan);
      MigrateAircraftProfile(*plan);
      layers.plan = std::make_shared<Plan>(std::move(*plan));
    }
}

void
Deinitialise() noexcept
{
  Publish({});
  expected.reset();
  incoming.reset();
  layers = {};
  token.clear();
  inbox.clear();
  settings = {};
  active.reset();
  sent.reset();
  announced.clear();
  last_success = 0;
  next = {};
  next_rest = next_rest_status = {};
  rest_leg.reset();
  rest_result.reset();
  rest_targets.clear();
  climb_history.clear();
  accepted_index = 0;
  rest_requested = rest_waiting = sent_rest = false;
}

void
Connect(std::string server, std::string key)
{
  if (!ValidOrigin(server) || !ValidToken(key))
    throw std::invalid_argument("Invalid device credentials");
  Settings s;
  s.origin = std::move(server);
  Save(s, key, {});
  settings = std::move(s);
  token = std::move(key);
  next = {};
}

void
Disconnect()
{
  if (net_components)
    net_components->nav->Cancel();
  Deinitialise();
  const auto path = CachePath();
  if (File::Exists(path) && !File::Delete(path))
    throw std::runtime_error("Cannot clear device credentials");
}

void
Configure(Settings s)
{
  if (!IsConnected() || s.origin != settings.origin)
    return;
  Save(s, token, inbox);
  if (!s.enabled && net_components) {
    net_components->nav->Cancel();
    layers.live.reset();
    layers.rest_climbs.reset();
    layers.preview = false;
    climb_history.clear();
    sent.reset();
    rest_waiting = rest_requested = sent_rest = false;
  }
  if (!s.suggestions || !s.enabled) {
    layers.preview = false;
    layers.rest_preview.reset();
    rest_result.reset();
    rest_leg.reset();
    next_rest = {};
  }
  settings = std::move(s);
  next = {};
}

static ProtectedTaskManager *
Manager() noexcept
{
  return backend_components
    ? backend_components->protected_task_manager.get() : nullptr;
}

static std::optional<Leg>
GetLeg() noexcept
{
  if (!expected || !Manager())
    return std::nullopt;
  ProtectedTaskManager::Lease lease(*Manager());
  return CurrentLeg(lease, *expected);
}

static bool
SetTarget(const Suggestion &s, GeoPoint previous) noexcept
{
  ProtectedTaskManager::ExclusiveLease lease(*Manager());
  return AcceptTarget(lease, *expected, s, previous);
}

static bool
SameLeg(const Leg &a, const Leg &b) noexcept
{
  return a.index == b.index && a.target.has_value() == b.target.has_value() &&
    (!a.target || a.target->Distance(*b.target) <= 10);
}

static Line
Targets(const Leg &leg)
{
  ProtectedTaskManager::Lease lease(*Manager());
  return RemainingTargets(lease, leg.index);
}

static bool
TargetsMatch(const Line &a, const Line &b) noexcept
{
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
    [](const auto &p, const auto &q) { return p.Distance(q) <= 10; });
}

static bool
Flying() noexcept
{
  return CommonInterface::Calculated().flight.flying;
}

static bool
Ready(int64_t now) noexcept
{
  const auto &b = CommonInterface::Basic();
  return settings.enabled && layers.plan && layers.plan->OnTaskDay(now) &&
    Flying() && !is_simulator() && b.gps.real &&
    !b.gps.replay && b.location_available && b.gps_altitude_available &&
    b.time_available && b.date_time_utc.IsPlausible() &&
    std::abs(now - int64_t(std::chrono::system_clock::to_time_t(
      b.date_time_utc.ToTimePoint()))) <= 60;
}

static void
RecordClimb(int64_t now)
{
  const auto &b = CommonInterface::Basic();
  const auto &d = CommonInterface::Calculated();
  const auto &climb = d.last_thermal;
  if (d.circling || !b.time.IsDefined() || !climb.IsDefined() ||
      climb.start_time != d.climb_start_time ||
      !d.climb_start_location.Check() || !climb.end_time.IsDefined() ||
      climb.duration < 45s || climb.duration > 1h ||
      !(climb.lift_rate >= 0 && climb.lift_rate <= 15))
    return;
  const auto age = (b.time - climb.end_time).count();
  if (!(0 <= age && age <= 60))
    return;
  const int64_t timestamp = std::chrono::system_clock::to_time_t(
    b.date_time_utc.ToTimePoint()) - std::lround(age);
  std::erase_if(climb_history, [now](const auto &sample) {
    return sample.time < now - 3600;
  });
  if (!climb_history.empty() && timestamp <= climb_history.back().time + 5)
    return;
  if (climb_history.size() == 12)
    climb_history.erase(climb_history.begin());
  climb_history.push_back({d.climb_start_location, timestamp,
                           climb.lift_rate, climb.duration.count()});
}

static std::string
Fix(const Leg &leg, const char *rest_action = nullptr)
{
  const auto &b = CommonInterface::Basic();
  const auto &d = CommonInterface::Calculated();
  const auto &polar = CommonInterface::GetComputerSettings().polar.glide_polar_task;
  json::object obj{
    {"plan_id", layers.plan->id}, {"active_index", leg.index},
    {"fix_time", std::chrono::system_clock::to_time_t(
      b.date_time_utc.ToTimePoint())},
    {"lat", b.location.latitude.Degrees()},
    {"lon", b.location.longitude.Degrees()}, {"alt_m", b.gps_altitude},
    {"mc_setting", polar.GetMC()},
    {"suggestions", false},
  };
  if (rest_action) {
    obj["rest_flight"] = rest_action;
    if (std::string_view(rest_action) == "start") {
      if (!climb_history.empty()) {
        json::array history;
        for (const auto &sample : climb_history)
          history.emplace_back(json::array{sample.point.longitude.Degrees(),
                                            sample.point.latitude.Degrees(),
                                            sample.time, sample.climb, sample.duration});
        obj["climb_history"] = std::move(history);
      }
      if (polar.IsValid() && polar.GetCrewMass() >= 50 &&
          polar.GetCrewMass() <= 250) {
        obj["cockpit_kg"] = polar.GetCrewMass();
        obj["ballast_l"] = polar.GetBallastLitres();
      }
      if (layers.plan->aat) {
        json::array targets;
        for (const auto &point : rest_targets)
          targets.emplace_back(json::array{point.longitude.Degrees(),
                                           point.latitude.Degrees()});
        obj["remaining_targets"] = std::move(targets);
        const double elapsed = d.task_stats.total.time_elapsed.count();
        if (elapsed >= 0 && elapsed <= 86400)
          obj["task_elapsed_s"] = elapsed;
      } else if (layers.rest_accepted) {
        const auto degrees = [](Angle angle) noexcept {
          return std::round(angle.Degrees() * 1e6) / 1e6;
        };
        json::array path;
        for (const auto &point : *layers.rest_accepted)
          path.emplace_back(json::array{degrees(point.longitude),
                                        degrees(point.latitude)});
        obj["accepted_line"] = std::move(path);
        obj["accepted_index"] = accepted_index;
      }
    }
  }
  if (leg.target)
    obj["target"] = {leg.target->longitude.Degrees(),
                     leg.target->latitude.Degrees()};
  if (b.ground_speed_available)
    obj["groundspeed_ms"] = b.ground_speed;
  if (b.track_available)
    obj["track_deg"] = b.track.Degrees();
  if (d.wind_available) {
    obj["wind_east_ms"] = -d.wind.bearing.sin() * d.wind.norm;
    obj["wind_north_ms"] = -d.wind.bearing.cos() * d.wind.norm;
  }
  StringOutputStream out;
  Json::Serialize(out, std::move(obj));
  return std::move(out).GetValue();
}

static void
UpdateClimbStatus(Layers &view, int64_t now)
{
  const auto &d = CommonInterface::Calculated();
  const auto &b = CommonInterface::Basic();
  if (!view.plan || !view.flying || !b.location_available ||
      !b.gps_altitude_available || !b.gps.real || b.gps.replay || is_simulator())
    return;

  const ClimbZone *nearest = nullptr;
  double nearest_distance = 30000;
  for (const auto &zone : view.Climbs(now)) {
    if (zone.index && zone.index != view.active_index)
      continue;
    const double distance = b.location.Distance(zone.centre);
    if (distance < nearest_distance && zone.Contains(b.location)) {
      nearest = &zone;
      nearest_distance = distance;
    }
  }

  auto &status = view.climb_status;
  const char *vertical = Units::GetVerticalSpeedName();
  const char *height = Units::GetAltitudeName();
  if (d.circling) {
    if (d.current_thermal.duration >= 15s && std::isfinite(d.current_thermal.lift_rate))
      status[0] = fmt::format("Ø {:.1f} {}", Units::ToUserVSpeed(d.current_thermal.lift_rate), vertical);
    else
      status[0] = _("Measuring climb…");
    if (!nearest)
      status[1] = _("Outside a planned climb area");
  }
  if (!nearest)
    return;

  if (!d.circling) {
    status[0] = _("Forecast climb area");
    status[1] = nearest->forced ? _("Limited reserve in plan") :
      fmt::format("{} ≥ {:.1f} {}", _("Plan climb"), Units::ToUserVSpeed(nearest->accept), vertical);
    status[2] = fmt::format("{} {:.0f} {} MSL", _("Planned exit"),
                            Units::ToUserAltitude(nearest->exit_height), height);
    return;
  }
  const double remaining = nearest->exit_height - b.gps_altitude;
  status[1] = remaining > 0
    ? fmt::format("{} {:.0f} {}", _("To planned exit"), Units::ToUserAltitude(remaining), height)
    : _("Planned exit height reached");
  if (nearest->forced)
    status[2] = _("Limited reserve in plan");
  else if (nearest->transfer_height && nearest_distance <= 250 &&
           view.rest_climbs && now < view.rest_climbs_until && Ready(now)) {
    const double margin = b.gps_altitude - *nearest->transfer_height;
    status[2] = fmt::format("{} {:+.0f} {}", _("Model glide reserve"),
                            Units::ToUserAltitude(margin), height);
  } else if (d.current_thermal.duration >= 15s && d.current_thermal.lift_rate < nearest->accept)
    status[2] = _("Climb below plan");
}

static void
Refresh(const std::optional<Leg> &leg)
{
  if (!leg || active != leg->index) {
    layers.accepted.reset();
    layers.live.reset();
    layers.preview = false;
    active.reset();
    if (leg)
      active = leg->index;
  }
  if (!layers.live)
    layers.accepted.reset();
  layers.rain = settings.rain;
  layers.thermals = settings.thermals;
  auto visible = leg ? layers : Layers{};
  visible.task_loaded = leg.has_value();
  visible.flying = Flying();
  visible.active_index = leg ? leg->index : 0;
  if (incoming && !Flying()) {
    visible = {};
    visible.plan = incoming;
  }
  UpdateClimbStatus(visible, std::time(nullptr));
  Publish(std::move(visible));
}

static void
Poll()
{
  auto &client = *net_components->nav;
  const int64_t now = std::time(nullptr);
  const auto leg = GetLeg();
  const bool ready = leg && Ready(now);
  const bool can_replan = ready && settings.suggestions && leg->index > 0 &&
    !CommonInterface::Calculated().task_stats.task_finished;
  const auto targets = can_replan && layers.plan->aat ? Targets(*leg) : Line{};
  if (!can_replan || (rest_leg && (!SameLeg(*leg, *rest_leg) ||
                                 !TargetsMatch(targets, rest_targets)))) {
    if (!can_replan || (layers.plan->aat && rest_leg && leg->index == rest_leg->index))
      layers.rest_climbs.reset();
    rest_leg.reset();
    rest_result.reset();
    rest_waiting = rest_requested = false;
    layers.rest_preview.reset();
  }
  if (!Flying())
    next_rest = {};
  if (!Flying()) {
    layers.rest_climbs.reset();
    climb_history.clear();
  } else if (can_replan)
    RecordClimb(now);
  if (!Flying() || !leg || leg->index < accepted_index ||
      CommonInterface::Calculated().task_stats.task_finished) {
    layers.rest_accepted.reset();
    accepted_index = 0;
  }
  if (sent && (!ready || !SameLeg(*leg, *sent))) {
    client.Cancel();
    sent.reset();
    sent_rest = false;
    layers.live.reset();
    layers.preview = false;
  }
  if (!ready || (layers.live && now >= layers.live->expires)) {
    layers.live.reset();
    layers.preview = false;
  }
  Refresh(leg);
  if (auto reply = client.Take()) {
    const bool was_rest = std::exchange(sent_rest, false);
    bool recenter = false;
    if (reply->status == 401) {
      Disconnect();
      Message::AddMessage(_("OpenGlide disconnected"));
      return;
    }

    if (was_rest) {
      if (can_replan && rest_leg && SameLeg(*leg, *rest_leg)) {
        rest_result.emplace();
        rest_result->status = RestStatus::UNAVAILABLE;
        if (reply->status == 200)
          rest_result = ParseRestFlight(reply->body, layers.plan->id,
                                        leg->index, now);
        rest_waiting = rest_result->status == RestStatus::WORKING;
        if (rest_result->status == RestStatus::READY && rest_result->current) {
          layers.rest_climbs = std::make_shared<ClimbZones>(rest_result->current->climbs);
          layers.rest_climbs_until = rest_result->fix_time + 1500;
        }
        if (rest_result->status == RestStatus::BUSY || reply->status == 0)
          next_rest = Clock::now() + 20s;
        if (rest_result->suggestion &&
            rest_result->suggestion->aat == leg->target.has_value()) {
          layers.rest_preview = std::make_shared<Line>(
            rest_result->suggestion->line);
          layers.rest_preview_until = rest_result->expires;
          Message::AddMessage(_("Route suggestion in Nav / OpenGlide"));
        }
      }
    } else if (reply->status != 200) {
      layers.live.reset();
      layers.preview = false;
    } else if (!sent && !Flying()) {
      auto plan = ParseInbox(reply->body);
      if (!plan || (layers.plan && plan->id == layers.plan->id)) {
        incoming.reset();
      } else if (!incoming || plan->id != incoming->id) {
        incoming = std::make_shared<Plan>(std::move(*plan));
        if (incoming->id != announced) {
          announced = incoming->id;
          Message::AddMessage(_("New task in Nav / OpenGlide"),
                              incoming->title.c_str());
        }
        recenter = true;
      }
    } else if (sent && ready && SameLeg(*leg, *sent)) {
      auto update = ParseUpdate(reply->body, layers.plan->id, leg->index, now);
      last_success = update.generated;
      layers.accepted.reset();
      layers.live = std::make_shared<Update>(std::move(update));
      layers.preview = settings.suggestions && layers.live->suggestion &&
        layers.live->suggestion->aat == leg->target.has_value();
      if (layers.preview)
        Message::AddMessage(_("Route suggestion in Nav / OpenGlide"));
    }
    Refresh(leg);
    if (auto *map = recenter ? UIGlobals::GetMapIfActive() : nullptr) {
      const auto bounds = GetPlanBounds(*incoming);
      const auto center = bounds.GetCenter();
      auto projection = map->VisibleProjection();
      const double radius = std::max({1000.0,
                                       center.Distance(bounds.GetNorthWest()),
                                       center.Distance(bounds.GetSouthEast())});
      projection.SetScaleFromRadius(1.2 * radius);
      map->PanTo(center);
      map->SetFreeMapScale(projection.GetMapScale());
    }
  }

  if (was_flying != Flying()) {
    was_flying = Flying();
    next = {};
  }
  const auto clock = Clock::now();
  if (client.IsBusy() || (Flying() && !ready))
    return;
  if (can_replan && ((!rest_waiting &&
                     (rest_requested || clock >= next_rest)) ||
                    (rest_waiting && clock >= next_rest_status))) {
    const bool starting = !rest_waiting;
    if (starting) {
      rest_leg = leg;
      rest_targets = targets;
      rest_result.reset();
      layers.rest_preview.reset();
      next_rest = clock + 20min;
      rest_requested = false;
    }
    next_rest_status = clock + 5s;
    sent = leg;
    sent_rest = true;
    client.Start(settings.origin + "/api/live/route", token,
                 Fix(*leg, starting ? "start" : "status"));
    return;
  }
  if (clock < next)
    return;
  next = clock + (Flying() ? 90s : 8s);
  sent = ready ? leg : std::nullopt;
  if (sent) {
    layers.preview = false;
    Refresh(leg);
    client.Start(settings.origin + "/api/live/route", token, Fix(*sent));
  } else
    client.Start(settings.origin + "/api/nav/inbox", token, "{}");
}

void
OnTimer() noexcept
{
  if (!IsConnected() || modal || !net_components)
    return;
  try {
    Poll();
  } catch (...) {
    layers.live.reset();
    layers.preview = false;
    if (rest_waiting || std::exchange(sent_rest, false)) {
      rest_waiting = false;
      rest_result.emplace();
      rest_result->status = RestStatus::UNAVAILABLE;
    }
    Refresh(GetLeg());
    next = Clock::now() + 90s;
  }
}

std::optional<Reply>
Request(const std::string &server, const char *path,
        const std::string &body, bool authenticated)
{
  if (!ValidOrigin(server) || !Net::curl ||
      (authenticated && (!IsConnected() || server != settings.origin)))
    throw std::invalid_argument("Invalid server");

  PluggableOperationEnvironment env;
  auto reply = ShowCoFunctionDialog(UIGlobals::GetMainWindow(),
                                    UIGlobals::GetDialogLook(),
                                    _("Connecting..."),
                                    Post(*Net::curl, server + path,
                                         authenticated ? token : "", body),
                                    &env);
  if (reply && reply->status == 401 && authenticated) {
    Disconnect();
    ShowMessageBox(_("OpenGlide disconnected"), "OpenGlide", MB_OK);
    return std::nullopt;
  }
  return reply;
}

static bool
Confirm(const std::string &text, const char *action) noexcept
{
  const MessageBoxButton buttons[] = {{action, IDYES}, {_("Cancel"), IDNO}};
  return ShowMessageBox(text.c_str(), "OpenGlide", buttons, IDNO) == IDYES;
}

static std::string
PlanWeather(const Plan &plan)
{
  if (!plan.forecast)
    return {};
  const auto &forecast = *plan.forecast;
  std::string text = _("Planning forecast");
  if (!forecast.provider.empty())
    text += " · " + forecast.provider;
  if (!forecast.fine_provider.empty() &&
      forecast.fine_provider != forecast.provider)
    text += " + " + forecast.fine_provider;
  if (forecast.wind_kmh) {
    text += fmt::format("\n{} {:.0f} {}", _("Wind"),
                        Units::ToUserWindSpeed(*forecast.wind_kmh / 3.6),
                        Units::GetWindSpeedName());
    if (forecast.wind_from && *forecast.wind_kmh > 0)
      text += fmt::format(" / {:.0f}°", *forecast.wind_from);
  }
  if (forecast.peak_climb) {
    text += fmt::format("\n{} {:.1f} {}", _("Peak forecast climb"),
                        Units::ToUserVSpeed(*forecast.peak_climb),
                        Units::GetVerticalSpeedName());
    if (!forecast.peak_time.empty())
      text += fmt::format(" · {} ({})", forecast.peak_time, _("Local time"));
  }
  return text;
}

static std::string
PlanClimbs(const Plan &plan)
{
  if (plan.climbs.empty())
    return _("No planned climb areas");
  return fmt::format("{} · {}", _("Planned climb areas"), plan.climbs.size());
}

static void
Import()
{
  auto reply = Request(settings.origin, "/api/nav/inbox", "{}", true);
  if (!reply)
    return;
  if (reply->status != 200)
    throw std::runtime_error("Cannot download task");
  auto plan = ParseInbox(reply->body);
  if (!plan) {
    ShowMessageBox(_("Send a plan from the OpenGlide map first."),
                   "OpenGlide", MB_OK);
    return;
  }

  auto task = Decode(*plan);
  std::optional<ComputerSettings> setup;
  AllocatedPath plane_path;
  if (plan->aircraft) {
    const auto &aircraft = *plan->aircraft;
    setup = CommonInterface::GetComputerSettings();
    auto &plane = setup->plane;
    Plane imported_plane{};
    imported_plane.handicap = 100;
    imported_plane.type.SetUTF8(plan->glider.c_str());
    plane_path = PlaneGlue::ImportedProfilePath(imported_plane.type.c_str());
    if (File::Exists(plane_path) && !PlaneGlue::ReadFile(imported_plane, plane_path))
      throw std::runtime_error("Cannot read saved OpenGlide aircraft");
    plane = imported_plane;
    plane.polar_name.SetUTF8(plan->glider.c_str());
    plane.polar_shape = aircraft.polar;
    plane.empty_mass = aircraft.empty_mass;
    plane.max_ballast = aircraft.max_ballast;
    plane.wing_area = aircraft.wing_area;
    plane.plane_profile_active = true;
    auto &polar = setup->polar.glide_polar_task;
    polar.SetCrewMass(aircraft.crew, false);
    if (!PlaneGlue::Synchronize(plane, *setup, polar))
      throw std::invalid_argument("Invalid OpenGlide aircraft polar");
  }

  auto text = fmt::format("{}\n{}   {:.0f} km\n{}   {:.0f} L",
                          plan->title, plan->date, plan->km,
                          plan->glider, plan->ballast);
  if (const auto weather = PlanWeather(*plan); !weather.empty())
    text += "\n\n" + weather;
  text += "\n\n" + PlanClimbs(*plan);
  if (plan->aircraft)
    text += fmt::format("\n{:.0f} kg {}\n\n{}",
                        plan->aircraft->crew, _("Crew"),
                        _("Load task and aircraft settings?"));
  else
    text += fmt::format("\n\n{}", _("Replace the task? Check aircraft, ballast "
                                     "and sectors separately."));
  if (!Confirm(text, _("Load task")) || !Manager() || Flying())
    return;

  auto imported = std::make_shared<Plan>(std::move(*plan));
  if (setup)
    PlaneGlue::WriteFile(setup->plane, plane_path);
  Save(settings, token, reply->body);
  inbox = std::move(reply->body);
  layers = {};
  rest_result.reset();
  rest_leg.reset();
  rest_targets.clear();
  next_rest = {};
  accepted_index = 0;
  incoming.reset();
  layers.plan = std::move(imported);
  expected = std::move(task);
  {
    ProtectedTaskManager::ExclusiveLease lease(*Manager());
    lease->Commit(*expected);
    lease->SetActiveTaskPoint(0);
  }
  if (setup) {
    auto &current = CommonInterface::SetComputerSettings();
    current.plane = setup->plane;
    current.contest.handicap = setup->contest.handicap;
    current.polar.glide_polar_task = setup->polar.glide_polar_task;
    ActionInterface::SetBallastLitres(layers.plan->ballast, false);
    Profile::SetPath("PlanePath", plane_path);
    Profile::Save();
  }
  sent.reset();
  last_success = 0;
  Refresh(GetLeg());
  Manager()->TaskSaveDefault();
  Message::AddMessage(_("OpenGlide task loaded"));
  try {
    PrepareSiteFiles(*layers.plan);
  } catch (...) {
    LogError(std::current_exception(), "OpenGlide offline data download failed");
    Message::AddMessage(_("OpenGlide offline data download failed"));
  }
}

static void
AppendForecast(std::string &text, const char *label,
               const std::optional<RestForecast> &forecast)
{
  text += "\n";
  text += label;
  text += "\n";
  if (!forecast) {
    text += _("Route could not be evaluated");
    return;
  }
  if (!forecast->duration) {
    text += fmt::format("{} · {:.0f} {}", _("Finish not reached in simulation"),
                        Units::ToUserDistance(forecast->distance_km * 1000),
                        Units::GetDistanceName());
    return;
  }
  text += fmt::format("{} min · {} {:.0f} {}", (*forecast->duration + 59) / 60,
                      _("Arrival altitude"),
                      Units::ToUserAltitude(*forecast->arrival),
                      Units::GetAltitudeName());
  if (!forecast->weak_completed)
    text += fmt::format("\n{}", _("Finish not reached in weaker weather"));
}

static void
Review()
{
  const auto live = layers.live;
  const int64_t now = std::time(nullptr);
  const auto leg = GetLeg();
  if (!leg || !Ready(now)) {
    std::string text = !leg ? _("No matching OpenGlide task")
      : !settings.enabled ? _("Live updates disabled")
      : _("No current update. Check GPS and internet.");
    if (leg && !layers.plan->OnTaskDay(now))
      text = layers.plan->date;
    if (last_success)
      text += fmt::format("\n{} {} s", _("Time since last update:"),
                          now - last_success);
    ShowMessageBox(text.c_str(), "OpenGlide", MB_OK);
    return;
  }

  const bool can_replan = settings.suggestions && leg->index > 0 &&
    !CommonInterface::Calculated().task_stats.task_finished;
  const RestFlight *comparison = rest_result && rest_leg &&
    SameLeg(*leg, *rest_leg) &&
    (!layers.plan->aat || TargetsMatch(Targets(*leg), rest_targets))
    ? &*rest_result : nullptr;
  const auto &gps = CommonInterface::Basic();
  const Suggestion *candidate = nullptr;
  const bool computing = rest_requested || rest_waiting ||
    (sent_rest && !comparison);
  std::string text;
  if (!can_replan) {
    text = settings.suggestions ? _("Rest flight requires an active task leg")
                                : _("Route suggestions are disabled");
  } else if (computing) {
    text = _("Calculating the rest of the flight…");
  } else if (comparison && comparison->status == RestStatus::READY &&
             now < comparison->expires) {
    text = fmt::format("{} · {} {} min", comparison->provider,
                       _("Forecast download age:"),
                       std::max<int64_t>(0, now - comparison->fetched_at) / 60);
    if (!comparison->run.empty())
      text += "\n" + comparison->run;
    if (!comparison->fresh)
      text += fmt::format("\n{}", _("Using a saved forecast"));
    text += fmt::format("\n{} {} s", _("Position used:"),
                       std::max<int64_t>(0, now - comparison->fix_time));
    AppendForecast(text, _("Current route"), comparison->current);
    if (comparison->calibration) {
      const auto &c = *comparison->calibration;
      text += fmt::format("\n{} ({}): {:.1f} / {:.1f} {} · {} {:.0f}%",
                          _("Observed / forecast climb"), c.samples,
                          Units::ToUserVSpeed(c.measured), Units::ToUserVSpeed(c.forecast),
                          Units::GetVerticalSpeedName(), _("Climb assumption"), c.factor * 100);
    }
    if (comparison->suggestion && layers.rest_preview &&
        gps.location.Distance(comparison->suggestion->line.front()) <= 5000) {
      candidate = &*comparison->suggestion;
      AppendForecast(text, _("Proposed route"), comparison->proposed);
      text += fmt::format("\n\n{}",
                          _("Check terrain, airspace and weather independently."));
    } else if (comparison->suggestion) {
      text += fmt::format("\n\n{}", _("Route already accepted or expired"));
    } else {
      text += fmt::format("\n\n{}", _("No better route found"));
    }
  } else if (comparison) {
    switch (comparison->status) {
    case RestStatus::WEATHER: text = _("Weather unavailable"); break;
    case RestStatus::COVERAGE: text = _("Terrain coverage unavailable"); break;
    case RestStatus::BUSY: text = _("Server busy. Retrying shortly."); break;
    case RestStatus::READY: text = _("Suggestion expired"); break;
    default: text = _("Rest flight calculation unavailable"); break;
    }
  } else {
    text = _("No rest flight calculation yet");
  }
  if (live && now < live->expires && !live->thermals.empty())
    text += "\n© Open Glider Network (ODbL 1.0)";
  if (!can_replan || computing) {
    ShowMessageBox(text.c_str(), "OpenGlide", MB_OK);
    return;
  }
  const MessageBoxButton buttons[] = {
    {_("Accept route"), IDYES}, {_("Update now"), IDRETRY}, {_("Close"), IDNO},
  };
  const int choice = ShowMessageBox(text.c_str(), "OpenGlide",
                                    candidate ? std::span{buttons}.subspan(0)
                                              : std::span{buttons}.subspan(1),
                                    IDNO);
  if (choice == IDRETRY && !rest_waiting && !sent_rest) {
    rest_requested = true;
    Message::AddMessage(_("Calculating the rest of the flight…"));
    return;
  }
  if (choice != IDYES || !candidate)
    return;
  const auto current = GetLeg();
  const int64_t then = std::time(nullptr);
  if (!current || !SameLeg(*leg, *current) || !Ready(then) ||
      candidate->expires <= then ||
      CommonInterface::Calculated().task_stats.task_finished ||
      CommonInterface::Basic().location.Distance(candidate->line.front()) > 5000 ||
      (candidate->aat && !TargetsMatch(Targets(*current), rest_targets)) ||
      (candidate->aat && (!leg->target || !SetTarget(*candidate, *leg->target)))) {
    Message::AddMessage(_("Suggestion expired"));
    return;
  }
  layers.rest_preview.reset();
  layers.rest_climbs = std::make_shared<ClimbZones>(comparison->proposed->climbs);
  layers.rest_climbs_until = comparison->fix_time + 1500;
  if (candidate->aat) {
    rest_result.reset();
    rest_leg = GetLeg();
    if (rest_leg)
      rest_targets = Targets(*rest_leg);
  } else {
    layers.rest_accepted = std::make_shared<Line>(candidate->line);
    accepted_index = leg->index;
  }
  Refresh(GetLeg());
}

void
ShowStatus() noexcept
{
  if (modal)
    return;
  modal = true;
  try {
    if (!IsConnected())
      ShowMessageBox(_("Connect in Settings / Services / OpenGlide."),
                     "OpenGlide", MB_OK);
    else if (Flying())
      Review();
    else if (!incoming && layers.plan && GetLeg()) {
      auto text = fmt::format("{}\n{}", layers.plan->title, layers.plan->date);
      const auto weather = PlanWeather(*layers.plan);
      text += "\n\n";
      text += weather.empty() ? _("Weather unavailable") : weather;
      text += "\n\n" + PlanClimbs(*layers.plan);
      if (Confirm(text, _("Check for new task"))) {
        if (net_components)
          net_components->nav->Cancel();
        Import();
      }
    } else {
      if (net_components)
        net_components->nav->Cancel();
      Import();
    }
  } catch (...) {
    ShowMessageBox(_("Check connection, task and local storage."),
                   "OpenGlide", MB_OK);
  }
  modal = false;
}

} // namespace OpenGlide
