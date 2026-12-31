#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "activities/Activity.h"

/**
 * Firmware update for a board with one app slot, which cannot overwrite itself (Picco).
 *
 * Downloads the build the Librarian server offers to /update/firmware.bin, checks it, then starts the stock
 * recovery partition, which installs that file into the app slot and boots it. It is installed only when signed
 * with the key whose public half is built in, so neither the server nor the network can substitute another.
 */
class RecoveryUpdateActivity final : public Activity {
 public:
  RecoveryUpdateActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("RecoveryUpdate", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return state != State::Failed; }

 private:
  enum class State { Connecting, Checking, Confirming, Downloading, Validating, Restarting, Failed };

  State state = State::Connecting;
  size_t total = 0;
  size_t received = 0;
  int shownPercent = 0;
  std::string url;
  std::string token;
  std::string builtAt;
  std::string error;
  std::vector<uint8_t> signature;
  bool wifiWasOffOnEntry = false;

  void show(State next);
  void fail(const char* why);
  void check();
  void confirm();
  bool download();
  void install();
};
