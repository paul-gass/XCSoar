// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#pragma once

#include "LiveClient.hpp"

namespace OpenGlide {

struct Settings {
  std::string origin = "https://openglide.ai";
  bool enabled = false, rain = true, thermals = true, suggestions = true;
};

const Settings &GetSettings() noexcept;
bool IsConnected() noexcept;
void Connect(std::string server, std::string token);
void Disconnect();
void Configure(Settings settings);

std::optional<Reply>
Request(const std::string &server, const char *path,
        const std::string &body = "{}", bool authenticated = false);

} // namespace OpenGlide
