// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#include "LiveClient.hpp"
#include "io/OutputStream.hxx"
#include "lib/curl/CoStreamRequest.hxx"
#include "lib/curl/Easy.hxx"
#include "lib/curl/Global.hxx"
#include "lib/curl/Setup.hxx"
#include "lib/curl/Slist.hxx"
#include "util/SpanCast.hxx"

#include <stdexcept>
#include <utility>

namespace OpenGlide {

class ResponseBuffer final : public OutputStream {
public:
  std::string value;

  void Write(std::span<const std::byte> data) override {
    if (data.size() > 256 * 1024 - value.size())
      throw std::length_error("OpenGlide response too large");
    value.append(ToStringView(data));
  }
};

Co::Task<Reply>
Post(CurlGlobal &curl, std::string url, std::string token, std::string body)
{
  if (!url.starts_with("https://"))
    throw std::invalid_argument("HTTPS required");

  CurlSlist headers;
  headers.Append("Content-Type: application/json");
  if (!token.empty())
    headers.Append(("Authorization: Bearer " + token).c_str());

  CurlEasy easy{url.c_str()};
  Curl::Setup(easy);
  easy.SetVerifyPeer(true);
  easy.SetVerifyHost(true);
  // Some builds, including Android, disable .netrc in libcurl.
  const auto netrc = easy.TrySetOption(CURLOPT_NETRC,
                                       long(CURL_NETRC_IGNORED));
  if (netrc != CURLE_OK && netrc != CURLE_UNKNOWN_OPTION)
    throw Curl::MakeError(netrc, "Could not disable .netrc");
  easy.SetOption(CURLOPT_FOLLOWLOCATION, 0L);
  easy.SetTimeout(18);
  easy.SetRequestHeaders(headers.Get());
  easy.SetRequestBody(body);
  ResponseBuffer buffer;
  auto result = co_await Curl::CoStreamRequest(curl, std::move(easy), buffer);
  co_return Reply{unsigned(result.status), std::move(buffer.value)};
}

LiveClient::LiveClient(CurlGlobal &curl_) noexcept
  :curl(curl_), task(curl.GetEventLoop()) {}

void
LiveClient::BeginShutdown() noexcept
{
  task.BeginShutdown();
}

void
LiveClient::Cancel() noexcept
{
  task.Cancel();
  Take();
}

bool
LiveClient::IsBusy() const noexcept
{
  return task.IsRunning() || task.IsShuttingDown();
}

void
LiveClient::Start(std::string url, std::string token, std::string body)
{
  task.Start(Run(std::move(url), std::move(token), std::move(body)),
             BIND_THIS_METHOD(OnCompletion));
}

Co::InvokeTask
LiveClient::Run(std::string url, std::string token, std::string body)
{
  auto result = co_await Post(curl, std::move(url), std::move(token),
                              std::move(body));
  const std::lock_guard lock{mutex};
  response = std::move(result);
}

void
LiveClient::OnCompletion(std::exception_ptr error) noexcept
{
  if (error) {
    const std::lock_guard lock{mutex};
    response = Reply{};
  }
}

std::optional<Reply>
LiveClient::Take() noexcept
{
  const std::lock_guard lock{mutex};
  return std::exchange(response, std::nullopt);
}

} // namespace OpenGlide
