// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#pragma once

#include <memory>

class Widget;

namespace OpenGlide {

void Initialise();
void Deinitialise() noexcept;
void OnTimer() noexcept;
void ShowStatus() noexcept;
std::unique_ptr<Widget> CreatePanel();

} // namespace OpenGlide
