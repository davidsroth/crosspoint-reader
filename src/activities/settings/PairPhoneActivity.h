#pragma once

#include "activities/UiListActivity.h"
#include "network/BleCompanion.h"

#if BLE_COMPANION_ENABLED

// "Pair iPhone": pairing is open only while this screen is (BleCompanion). Shows the passkey and
// the confirmation code, and forgets the paired phone.
class PairPhoneActivity final : public UiListActivity {
 public:
  explicit PairPhoneActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : UiListActivity("PairPhone", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  bool preventAutoSleep() override;

 private:
  enum class Row : uint8_t { Status, Action };

  int listCount() const override { return rowCount; }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  const char* headerTitle() const override;
  void refresh();
  void showCode(freeink::ui::ListItem& row, uint32_t value);

  // Written on the main loop under the render lock, read by buildScreen on the render task.
  freeink::ui::ListItem rows[2];
  int rowCount = 0;
  char code[8]{};
  BlePairStatus shown;
  bool hasPhone = false;
  uint32_t changedMs = 0;
};

#endif  // BLE_COMPANION_ENABLED
