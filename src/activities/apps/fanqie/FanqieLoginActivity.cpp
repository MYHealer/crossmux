#include "FanqieLoginActivity.h"

#include <Arduino.h>
#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>

#include <cstdio>

#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "services/FanqieApi.h"
#include "util/QrUtils.h"

namespace {

constexpr unsigned long kPollIntervalMs = 2000;
constexpr unsigned long kDonePauseMs = 1200;
constexpr unsigned long kErrorPauseMs = 4000;

}  // namespace

void FanqieLoginActivity::onEnter() {
  Activity::onEnter();
  startGetQr();
  requestUpdate();
}

void FanqieLoginActivity::startGetQr() {
  phase_ = Phase::GettingQr;
  // Render the "fetching" screen first, then hit the network on the next loop.
  phaseUntilMs_ = millis() + 50;
  requestUpdate();
}

void FanqieLoginActivity::poll() {
  const Phase before = phase_;
  fanqie::login::PollResult result;
  const fanqie::Error err = fanqie::login::pollLogin(qr_, result);
  if (err != fanqie::Error::Ok) {
    LOG_INF("FANQIE", "login poll failed: %s", fanqie::errorText(err));
    if (err != fanqie::Error::Network) {
      errorText_ = fanqie::errorText(err);
      phase_ = Phase::Failed;
      requestUpdate();
      return;
    }
    // Transient network trouble: keep polling.
    nextPollAtMs_ = millis() + kPollIntervalMs;
    return;
  }
  switch (result) {
    case fanqie::login::PollResult::Done:
      phase_ = Phase::Done;
      phaseUntilMs_ = millis() + kDonePauseMs;
      break;
    case fanqie::login::PollResult::Expired:
      if (refreshesLeft_ > 0) {
        --refreshesLeft_;
        startGetQr();
        return;
      }
      errorText_ = tr(STR_TOMATO_QR_EXPIRED);
      phase_ = Phase::Failed;
      break;
    case fanqie::login::PollResult::Scanned:
      phase_ = Phase::Scanned;
      break;
    case fanqie::login::PollResult::Waiting:
    default:
      break;
  }
  // E-ink: only push a refresh when the visible state actually changed.
  if (phase_ != before) requestUpdate();
}

void FanqieLoginActivity::loop() {
  int x = 0;
  int y = 0;
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) || mappedInput.wasScreenTapped(x, y)) {
    finish();
    return;
  }

  switch (phase_) {
    case Phase::GettingQr:
    case Phase::RefreshingQr:
      if (static_cast<long>(millis() - phaseUntilMs_) >= 0) {
        const fanqie::Error err = fanqie::login::beginLogin(qr_);
        if (err == fanqie::Error::Ok) {
          phase_ = Phase::ShowingQr;
          nextPollAtMs_ = millis() + kPollIntervalMs;
        } else {
          errorText_ = fanqie::errorText(err);
          phase_ = Phase::Failed;
        }
        requestUpdate();
      }
      break;
    case Phase::ShowingQr:
    case Phase::Scanned:
      if (static_cast<long>(millis() - nextPollAtMs_) >= 0) poll();
      break;
    case Phase::Done:
      if (static_cast<long>(millis() - phaseUntilMs_) >= 0) finish();
      break;
    case Phase::Failed:
      break;
  }
}

void FanqieLoginActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_TOMATO_QR_TITLE),
                 nullptr);

  const int statusY = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const char* status = nullptr;
  switch (phase_) {
    case Phase::GettingQr:
    case Phase::RefreshingQr:
      status = tr(STR_TOMATO_QR_FETCHING);
      break;
    case Phase::ShowingQr:
      status = tr(STR_TOMATO_QR_WAITING);
      break;
    case Phase::Scanned:
      status = tr(STR_TOMATO_QR_SCANNED);
      break;
    case Phase::Done:
      status = tr(STR_TOMATO_QR_SUCCESS);
      break;
    case Phase::Failed:
      status = errorText_.c_str();
      break;
  }
  UITheme::drawCenteredWrappedText(renderer, Rect{20, statusY, static_cast<int>(pageWidth) - 40, 48}, UI_12_FONT_ID,
                                   status, 2);

  if (phase_ == Phase::ShowingQr || phase_ == Phase::Scanned) {
    const int qrSize = static_cast<int>(pageWidth < pageHeight ? pageWidth : pageHeight) - 80;
    const int qrY = statusY + 56;
    const Rect qrBounds(40, qrY, qrSize, qrSize);
    QrUtils::drawQrCode(renderer, qrBounds, qr_.qrcodeUrl);
  }

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}
