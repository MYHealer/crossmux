#pragma once

#include <BoardConfig.h>

#include "activities/Activity.h"
#include "services/fanqie/FanqieLogin.h"

// Device-side QR login for fanqienovel.com: renders the passport QR code,
// polls the confirmation endpoint every ~2 s, and persists the session cookie
// to /.crosspoint/fanqie/cookie.txt. Expired codes regenerate automatically
// (a few times) so the user can take their time.
class FanqieLoginActivity final : public Activity {
 public:
  FanqieLoginActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("FanqieLogin", renderer, mappedInput) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return true; }

 private:
  enum class Phase : uint8_t {
    GettingQr,     // beginLogin() pending
    ShowingQr,     // waiting for the user to scan (status "new")
    Scanned,       // scanned / confirming on the phone
    RefreshingQr,  // code expired, fetching a new one
    Done,          // session persisted; brief pause then finish
    Failed,        // terminal error; Back to leave
  };

  void startGetQr();
  void poll();

  Phase phase_ = Phase::GettingQr;
  fanqie::login::QrState qr_{};
  unsigned long phaseUntilMs_ = 0;
  unsigned long nextPollAtMs_ = 0;
  int refreshesLeft_ = 4;
  std::string errorText_;
};
