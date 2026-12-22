// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#include "WeatherLayer.hpp"
#include "Geo/GeoClip.hpp"
#include "Look/MapLook.hpp"
#include "Projection/WindowProjection.hpp"
#include "Renderer/TextInBox.hpp"
#include "Screen/Layout.hpp"
#include "Units/Units.hpp"
#include "ui/canvas/Canvas.hpp"
#include "ui/dim/BulkPoint.hpp"
#ifdef ENABLE_OPENGL
#include "ui/canvas/opengl/Scope.hpp"
#endif

#include <algorithm>
#include <ctime>
#include <fmt/format.h>
#include <mutex>

namespace OpenGlide {

static std::mutex mutex;
static Layers visible;

void
Publish(Layers layers) noexcept
{
  const std::lock_guard lock{mutex};
  visible = std::move(layers);
}

static void
DrawClimbAreas(Canvas &canvas, const WindowProjection &projection,
               const GeoClip &clip, const MapLook &look, const Layers &view,
               int64_t now)
{
  constexpr Color outline{0x00, 0x69, 0x65};
  const bool label = projection.DistanceMetersToPixels(3000) >= Layout::Scale(12);
  const auto &zones = view.Climbs(now);
  for (const auto &zone : zones) {
    if (view.flying && zone.index && zone.index < view.active_index)
      continue;
    std::array<GeoPoint, 64 * 3> clipped;
    const auto count = clip.ClipPolygon(clipped.data(), zone.outline.data(),
                                        unsigned(zone.outline.size() - 1));
    if (count < 3)
      continue;
    std::array<BulkPixelPoint, 64 * 3> points;
    for (unsigned i = 0; i < count; ++i)
      points[i] = projection.GeoToScreen(clipped[i]);
    canvas.Select(Pen(Layout::Scale(2), outline));
#ifdef ENABLE_OPENGL
    const ScopeAlphaBlend blend;
    canvas.Select(Brush(ColorWithAlpha(Color{0x00, 0xb8, 0xae}, 105)));
#else
    canvas.SelectHollowBrush();
#endif
    canvas.DrawPolygon(points.data(), count);
  }

  if (!label)
    return;
  canvas.Select(*look.overlay.overlay_font);
  for (const auto &zone : zones) {
    if (view.flying && zone.index && zone.index < view.active_index)
      continue;
    if (auto p = projection.GeoToScreenIfVisible(zone.centre)) {
      const auto text = fmt::format("{:.1f} {} · {:.0f} {} MSL",
                                     Units::ToUserVSpeed(zone.climb), Units::GetVerticalSpeedName(),
                                     Units::ToUserAltitude(zone.exit_height), Units::GetAltitudeName());
      p->y += Layout::Scale(10);
      TextInBox(canvas, text.c_str(), *p,
                {.shape = LabelShape::ROUNDED, .align = TextInBoxMode::CENTER},
                projection.GetScreenRect());
    }
  }
}

void
DrawClimbStatus(Canvas &canvas, const PixelRect &hud, const MapLook &look) noexcept
{
  const std::lock_guard lock{mutex};
  if (visible.climb_status[0].empty())
    return;
  canvas.Select(*look.overlay.overlay_font);
  const int pad = Layout::Scale(6);
  int width = 0, height = 0;
  for (const auto &text : visible.climb_status) {
    if (text.empty())
      continue;
    const auto size = canvas.CalcTextSize(text.c_str());
    width = std::max(width, int(size.width));
    height += int(size.height) + Layout::Scale(1);
  }
  const int x = hud.left + Layout::Scale(9), y = hud.top + Layout::Scale(42);
  if (x + width + 2 * pad >= hud.right || y + height + 2 * pad >= hud.bottom)
    return;
  DrawRoundedLabel(canvas, {x, y, x + width + 2 * pad, y + height + 2 * pad});
  canvas.Select(*look.overlay.overlay_font);
  canvas.SetBackgroundTransparent();
  canvas.SetTextColor(COLOR_BLACK);
  int cursor = y + pad;
  for (const auto &text : visible.climb_status) {
    if (text.empty())
      continue;
    canvas.DrawText({x + pad, cursor}, text.c_str());
    cursor += int(canvas.CalcTextSize(text.c_str()).height) + Layout::Scale(1);
  }
  canvas.SetBackgroundOpaque();
}

bool
DrawOverlays(Canvas &canvas, const WindowProjection &projection,
             const MapLook &look) noexcept
{
  Layers view;
  {
    const std::lock_guard lock{mutex};
    view = visible;
  }
  if (!view.plan)
    return false;

  const GeoClip clip(projection.GetScreenBounds().Scale(1.1));
  const auto draw = [&](const Line &line, const Pen &pen) {
    canvas.Select(pen);
    canvas.SetBackgroundTransparent();
    for (size_t i = 1; i < line.size(); ++i) {
      auto a = line[i-1], b = line[i];
      if (clip.ClipLine(a, b))
        canvas.DrawLine(projection.GeoToScreen(a), projection.GeoToScreen(b));
    }
    canvas.SetBackgroundOpaque();
  };
  const auto now = std::time(nullptr);
  DrawClimbAreas(canvas, projection, clip, look, view, now);
  const bool replace_legs = view.task_loaded && !view.plan->aat;
  const auto &line = view.rest_accepted ? *view.rest_accepted : view.plan->line;
  draw(line, view.plan->aat ? look.task.leg_inactive_pen
                           : look.task.arrow_active_pen);
  if (view.rest_preview && now < view.rest_preview_until)
    draw(*view.rest_preview, look.task.isoline_pen);
  if (!view.live || now >= view.live->expires)
    return replace_legs;

  const auto &update = *view.live;
  if (view.accepted && update.suggestion && now < update.suggestion->expires)
    draw(*view.accepted, look.task.bearing_pen);
  if (view.rain)
    for (const auto &ring : update.rain)
      draw(ring, look.wave.pen);

  if (view.thermals) {
    canvas.SelectHollowBrush();
    canvas.Select(look.wave.pen);
    bool visible_marker = false;
    for (const auto &m : update.thermals)
      if (now - update.generated + m.age < 120)
        if (const auto p = projection.GeoToScreenIfVisible(m.point)) {
          visible_marker = true;
          const auto radius = std::clamp(int(m.climb * 3), 4, 14);
          canvas.DrawCircle(*p, Layout::Scale(radius));
          canvas.DrawLine({p->x - Layout::Scale(2), p->y},
                          {p->x + Layout::Scale(2), p->y});
        }
    if (visible_marker) {
      constexpr auto attribution = "© Open Glider Network · ODbL";
      canvas.Select(*look.overlay.overlay_font);
      canvas.SetBackgroundOpaque();
      canvas.SetBackgroundColor(COLOR_WHITE);
      canvas.SetTextColor(COLOR_BLACK);
      const auto rc = projection.GetScreenRect();
      const auto size = canvas.CalcTextSize(attribution);
      const auto x = rc.left + (int(rc.GetWidth()) - int(size.width)) / 2;
      canvas.DrawText({x, rc.top + Layout::Scale(2)}, attribution);
    }
  }

  if (view.preview && update.suggestion &&
      now < update.suggestion->expires)
    draw(update.suggestion->line, look.task.isoline_pen);
  return replace_legs;
}

} // namespace OpenGlide
