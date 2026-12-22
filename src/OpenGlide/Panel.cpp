// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The XCSoar Project

#include "OpenGlide.hpp"
#include "Session.hpp"
#include "PlanImport.hpp"
#include "Dialogs/Message.hpp"
#include "Dialogs/WidgetDialog.hpp"
#include "Form/Button.hpp"
#include "Language/Language.hpp"
#include "UIGlobals.hpp"
#include "Widget/RichTextWidget.hpp"
#include "Widget/RowFormWidget.hpp"
#include "system/OpenLink.hpp"

#ifdef HAVE_ZXING
#include "QR/QRCode.hpp"
#include "Renderer/QRCodeRenderer.hpp"
#include "Screen/Layout.hpp"
#include "Widget/DrawWidget.hpp"
#include "Widget/TwoWidgets.hpp"
#include "ui/canvas/Canvas.hpp"
#endif

#include <boost/json.hpp>
#include <stdexcept>

namespace OpenGlide {

namespace json = boost::json;

#ifdef HAVE_ZXING
class CodeWidget final : public DrawWidget {
public:
  using DrawWidget::DrawWidget;

  PixelSize GetMinimumSize() const noexcept override {
    const unsigned side = Layout::GetMinimumControlHeight() * 4;
    return {side, side};
  }
};
#endif

static bool
ShowCode(const std::string &server, const std::string &code)
{
  const auto url = server + "/map/?settings#nav=" + code;
  const auto &look = UIGlobals::GetDialogLook();
  const auto text = "# " + code + "\n\n" +
    _("Approve this code on the OpenGlide map under Settings / Connections "
      "within five minutes. Then press Done.") + "\n\n" + server;
  std::unique_ptr<Widget> body =
    std::make_unique<RichTextWidget>(look, text.c_str());

#ifdef HAVE_ZXING
  QRSymbol symbol;
  try {
    symbol = EncodeQRCode(url);
  } catch (...) {
    symbol = {};
  }
  if (symbol.IsValid()) {
    auto qr = std::make_unique<CodeWidget>(
      [&symbol](Canvas &c, const PixelRect &rc) {
        c.Clear(COLOR_WHITE);
        DrawQRSymbol(c, rc, symbol);
      });
    body = std::make_unique<TwoWidgets>(std::move(qr), std::move(body));
  }
#endif

  WidgetDialog dialog(WidgetDialog::Full{}, UIGlobals::GetMainWindow(),
                      look, "OpenGlide", body.release());
  dialog.AddButton(_("Open"), [&url]() { OpenLink(url.c_str()); });
  dialog.AddButton(_("Done"), mrOK);
  dialog.AddButton(_("Cancel"), mrCancel);
  return dialog.ShowModal() == mrOK;
}

static void
Pair(std::string server)
{
  if (server.ends_with('/'))
    server.pop_back();
  if (!ValidOrigin(server)) {
    ShowMessageBox(_("Enter the HTTPS address of your OpenGlide server."),
                   "OpenGlide", MB_OK);
    return;
  }

  const auto start = Request(server, "/api/nav/start");
  if (!start)
    return;
  if (start->status != 200)
    throw std::runtime_error("Cannot start pairing");
  const auto data = json::parse(start->body);
  const std::string code = data.at("code").as_string().c_str();
  const std::string secret = data.at("secret").as_string().c_str();
  if (code.size() != 6 || code.find_first_not_of("0123456789") != code.npos ||
      !ValidToken(secret))
    throw std::invalid_argument("Invalid device code");

  while (ShowCode(server, code)) {
    // ValidToken restricts the secret to the base64url alphabet.
    const auto reply = Request(server, "/api/nav/collect",
                               R"({"secret":")" + secret + R"("})");
    if (!reply)
      return;
    if (reply->status == 202) {
      ShowMessageBox(_("Waiting for approval"), "OpenGlide", MB_OK);
      continue;
    }
    if (reply->status != 200)
      throw std::runtime_error("Cannot collect credentials");
    Connect(server, json::parse(reply->body).at("token").as_string().c_str());
    ShowMessageBox(_("Connected. Load your task in Nav / OpenGlide."),
                   "OpenGlide", MB_OK);
    return;
  }
}

static void
Unpair()
{
  if (ShowMessageBox(_("Disconnect OpenGlide and remove saved access?"),
                     "OpenGlide", MB_YESNO) != IDYES)
    return;
  bool revoked = false;
  try {
    auto reply = Request(GetSettings().origin, "/api/nav/disconnect",
                         "{}", true);
    revoked = !IsConnected() || (reply && reply->status == 200);
  } catch (...) {
  }
  Disconnect();
  if (!revoked)
    ShowMessageBox(_("Revoke this device on the OpenGlide map too."),
                   "OpenGlide", MB_OK);
}

class Panel final : public RowFormWidget {
  enum Controls { SERVER, ACCOUNT, LIVE, RAIN, THERMALS, SUGGESTIONS };
  Button *account;

  void Update() noexcept {
    const bool connected = IsConnected();
    account->SetCaption(connected ? C_("Button", "Disconnect")
                                  : C_("Button", "Connect"));
    SetRowEnabled(SERVER, !connected);
    if (connected)
      LoadValue(SERVER, GetSettings().origin.c_str());
    LoadValue(LIVE, GetSettings().enabled);
    for (unsigned i = LIVE; i <= SUGGESTIONS; ++i)
      SetRowEnabled(i, connected);
  }

  void Toggle() noexcept {
    try {
      if (IsConnected())
        Unpair();
      else
        Pair(GetValueString(SERVER));
    } catch (...) {
      ShowMessageBox(_("Check server, connection and pairing code."),
                     "OpenGlide", MB_OK);
    }
    Update();
  }

public:
  Panel() noexcept :RowFormWidget(UIGlobals::GetDialogLook()) {}

  void Prepare(ContainerWindow &parent, const PixelRect &rc) noexcept override {
    RowFormWidget::Prepare(parent, rc);
    const auto &s = GetSettings();
    AddText(_("Server"), _("HTTPS address without path"), s.origin.c_str());
    account = AddButton(_("Connect"), [this]() { Toggle(); });
    AddBoolean(_("Share position in flight"),
               _("Every 90 seconds, send GPS position, altitude, speed, "
                 "track, wind, MacCready and task progress to OpenGlide."),
               s.enabled);
    AddBoolean(_("Precipitation"), _("Show forecast precipitation outlines."),
               s.rain);
    AddBoolean(_("OGN thermals"), _("Recent climbs © Open Glider Network (ODbL 1.0)."),
               s.thermals);
    AddBoolean(_("Route suggestions"),
               _("Preview route changes. Recent climbs help adjust the forecast."),
               s.suggestions);
    Update();
  }

  bool Save(bool &) noexcept override {
    if (!IsConnected())
      return true;
    try {
      auto s = GetSettings();
      s.enabled = GetValueBoolean(LIVE);
      s.rain = GetValueBoolean(RAIN);
      s.thermals = GetValueBoolean(THERMALS);
      s.suggestions = GetValueBoolean(SUGGESTIONS);
      Configure(std::move(s));
      return true;
    } catch (...) {
      ShowMessageBox(_("Cannot save OpenGlide settings."), "OpenGlide", MB_OK);
      return false;
    }
  }
};

std::unique_ptr<Widget>
CreatePanel()
{
  return std::make_unique<Panel>();
}

} // namespace OpenGlide
