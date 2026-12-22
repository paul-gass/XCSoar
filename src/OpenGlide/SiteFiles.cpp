// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#include "SiteFiles.hpp"
#include "PlanImport.hpp"
#include "Components.hpp"
#include "DataComponents.hpp"
#include "Dialogs/DownloadFileModal.hpp"
#include "Interface.hpp"
#include "Language/Language.hpp"
#include "LocalPath.hpp"
#include "Message.hpp"
#include "Profile/Keys.hpp"
#include "Profile/Profile.hpp"
#include "Repository/FileRepository.hpp"
#include "Repository/Glue.hpp"
#include "Terrain/RasterTerrain.hpp"
#include "UtilsSettings.hpp"
#include "net/http/DownloadManager.hpp"
#include "system/FileUtil.hpp"

#include <algorithm>
#include <windef.h>

namespace OpenGlide {

GeoBounds
GetPlanBounds(const Plan &plan) noexcept
{
  GeoBounds bounds(plan.line.front());
  for (const auto &point : plan.line)
    bounds.Extend(point);
  for (const auto &point : plan.turnpoints)
    bounds.Extend(point);
  return bounds;
}

#ifdef HAVE_DOWNLOAD_MANAGER
static std::string
SiteFileURL(const AvailableFile &file)
{
  constexpr std::string_view map_host = "download.xcsoar.org/source/map/";
  if (file.type == FileType::MAP && file.name.ends_with(".xcm")) {
    if (std::string_view(file.uri).starts_with("https://") &&
        std::string_view(file.uri).substr(8).starts_with(map_host))
      return file.uri;
    if (std::string_view(file.uri).starts_with("http://") &&
        std::string_view(file.uri).substr(7).starts_with(map_host))
      return "https://" + file.uri.substr(7);
  }
  if (file.type == FileType::AIRSPACE &&
      file.name.ends_with("-ASP-National-OpenAIP.txt") &&
      file.uri.starts_with("https://storage.openaip.net/openaip-system-exports/"))
    return file.uri;
  return {};
}

static std::string
EnsureSiteFile(const AvailableFile &file)
{
  const auto relative = GetFileDownloadRelativePath(file);
  if (relative == nullptr)
    return {};
  const auto path = LocalPath(relative);
  if (!IsRemoteFileOutOfDate(file) && File::GetSize(path) > 0)
    return relative.c_str();
  if (const auto parent = path.GetParent(); parent != nullptr)
    Directory::CreateRecursive(parent);
  if (DownloadFileModal(_("Download"), SiteFileURL(file).c_str(),
                        relative.c_str()) == nullptr)
    return {};
  return relative.c_str();
}

static bool
TerrainCovers(const GeoBounds &bounds) noexcept
{
  if (!data_components || !data_components->terrain)
    return false;
  const RasterTerrain::Lease terrain(*data_components->terrain);
  return terrain->GetBounds().IsInside(bounds);
}

static bool
PreferMap(const AvailableFile &file, const AvailableFile *current) noexcept
{
  if (!current)
    return true;
  const auto area = [](const GeoBounds &b) {
    return b.GetGeoWidth() * b.GetGeoHeight();
  };
  const auto candidate_area = area(file.bounds);
  const auto current_area = area(current->bounds);
  return candidate_area < current_area ||
    (candidate_area == current_area && file.name < current->name);
}
#endif

void
PrepareSiteFiles([[maybe_unused]] const Plan &plan)
{
#ifdef HAVE_DOWNLOAD_MANAGER
  if (!Net::DownloadManager::IsAvailable())
    return;
  FileRepository repository;
  LoadAllRepositories(repository);
  if (repository.files.empty()) {
    DownloadRepositoriesModal(true, false);
    LoadAllRepositories(repository);
  }
  const auto bounds = GetPlanBounds(plan);
  const auto area = bounds.Scale(1.2);
  const AvailableFile *map = nullptr;
  std::vector<const AvailableFile *> airspaces;
  for (const auto &file : repository) {
    if (!file.bounds.IsValid() || SiteFileURL(file).empty())
      continue;
    if (file.type == FileType::MAP && file.bounds.IsInside(bounds) &&
        PreferMap(file, map))
      map = &file;
    // A longitude range spanning half the globe cannot identify a country
    // near a route (for example where overseas territories are included).
    if (file.type == FileType::AIRSPACE && file.bounds.Overlaps(area) &&
        file.bounds.GetEast().Degrees() - file.bounds.GetWest().Degrees() < 180)
      airspaces.push_back(&file);
  }

  std::vector<std::string> ready;
  std::string map_path;
  if (!TerrainCovers(bounds) && map)
    map_path = EnsureSiteFile(*map);
  if (!TerrainCovers(bounds) && map_path.empty())
    Message::AddMessage(_("No offline map for the full OpenGlide route"));

  auto paths = Profile::GetMultiplePaths(ProfileKeys::AirspaceFileList,
    GetFileTypePatterns(FileType::AIRSPACE));
  bool complete = !airspaces.empty() && airspaces.size() <= 12;
  if (complete) {
    for (const auto *file : airspaces) {
      const auto relative = EnsureSiteFile(*file);
      if (relative.empty()) {
        complete = false;
        break;
      }
      auto local = LocalPath(relative.c_str());
      const auto same = [&](const AllocatedPath &p) { return p == local; };
      if (std::none_of(paths.begin(), paths.end(), same))
        paths.push_back(std::move(local));
      ready.push_back(relative);
    }
  }

  if (CommonInterface::Calculated().flight.flying)
    return;
  if (complete) {
    std::string list;
    for (const auto &path : paths) {
      const auto short_path = ContractLocalPath(path);
      if (!list.empty())
        list += '|';
      list += short_path != nullptr ? short_path.c_str() : path.c_str();
    }
    if (list.size() < MAX_PATH)
      Profile::Set(ProfileKeys::AirspaceFileList, list.c_str());
    else
      complete = false;
  }
  if (!complete) {
    ready.clear();
    Message::AddMessage(_("OpenGlide airspace files unavailable"));
  }
  if (!map_path.empty()) {
    Profile::SetPath(ProfileKeys::MapFile, LocalPath(map_path.c_str()));
    ready.push_back(std::move(map_path));
  }
  if (!ready.empty()) {
    Profile::Save();
    ApplyConfiguredDataFiles(ready);
  }
#endif
}

} // namespace OpenGlide
