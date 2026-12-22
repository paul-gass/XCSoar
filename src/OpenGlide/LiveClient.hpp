// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#pragma once

#include "net/AsyncTask.hpp"
#include "co/Task.hxx"

#include <mutex>
#include <optional>
#include <string>

class CurlGlobal;

namespace OpenGlide {

struct Reply {
  unsigned status;
  std::string body;
};

Co::Task<Reply>
Post(CurlGlobal &curl, std::string url, std::string token, std::string body);

/** One poll in flight. Only the UI timer consumes the completed response. */
class LiveClient {
  CurlGlobal &curl;
  std::mutex mutex;
  std::optional<Reply> response;
  Net::AsyncTask task;

public:
  explicit LiveClient(CurlGlobal &curl_) noexcept;
  void BeginShutdown() noexcept;
  void Cancel() noexcept;
  bool IsBusy() const noexcept;
  void Start(std::string url, std::string token, std::string body);
  std::optional<Reply> Take() noexcept;

private:
  Co::InvokeTask Run(std::string url, std::string token, std::string body);
  void OnCompletion(std::exception_ptr error) noexcept;
};

} // namespace OpenGlide
