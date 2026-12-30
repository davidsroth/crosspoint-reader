#include "PairPhoneActivity.h"

#if BLE_COMPANION_ENABLED

#include <Arduino.h>
#include <I18n.h>

#include <cstdio>

namespace fui = freeink::ui;

namespace {
constexpr uint32_t kAwakeMs = 5 * 60 * 1000;  // after the last change on screen
}

void PairPhoneActivity::onEnter() {
  UiListActivity::onEnter();
  bleCompanion.startPairing();
  refresh();
  requestUpdate();
}

void PairPhoneActivity::onExit() {
  bleCompanion.stopPairing();
  UiListActivity::onExit();
}

void PairPhoneActivity::loop() {
  UiListActivity::loop();
  const BlePairStatus status = bleCompanion.pairStatus();
  if (status.state == shown.state && status.passkey == shown.passkey) return;
  refresh();
  requestUpdate();
}

const char* PairPhoneActivity::headerTitle() const { return tr(STR_PAIR_IPHONE); }

void PairPhoneActivity::showCode(fui::ListItem& row, const uint32_t value) {
  snprintf(code, sizeof(code), "%03lu %03lu", static_cast<unsigned long>(value / 1000),
           static_cast<unsigned long>(value % 1000));
  row.label = code;
}

bool PairPhoneActivity::preventAutoSleep() {
  // Stays awake for the window and for a while afterwards, so the code can be compared.
  return millis() - changedMs < kAwakeMs;
}

void PairPhoneActivity::refresh() {
  RenderLock lock(*this);
  shown = bleCompanion.pairStatus();
  changedMs = millis();
  hasPhone = bleCompanion.hasPairedPhone();

  fui::ListItem status;
  status.actionValue = static_cast<int16_t>(Row::Status);
  status.enabled = false;
  switch (shown.state) {
    case BlePairStatus::State::Off:
    case BlePairStatus::State::Starting:
      status.label = tr(STR_CONNECTING);
      break;
    case BlePairStatus::State::PageTurner:
      status.label = tr(STR_PAIR_PAGE_TURNER_ON);
      break;
    case BlePairStatus::State::Waiting:
      status.label = tr(STR_PAIR_WAITING);
      if (hasPhone) status.subtitle = tr(STR_PAIR_PHONE_SAVED);
      break;
    case BlePairStatus::State::Passkey:
      showCode(status, shown.passkey);
      status.subtitle = tr(STR_PAIR_ENTER_CODE);
      break;
    case BlePairStatus::State::Securing:
      showCode(status, shown.code);
      status.subtitle = tr(STR_PAIR_COMPARE_CODE);
      break;
    case BlePairStatus::State::Paired:
      showCode(status, shown.code);
      status.subtitle = tr(STR_PAIR_DONE);
      break;
    case BlePairStatus::State::Expired:
      status.label = tr(STR_PAIR_EXPIRED);
      break;
  }
  rows[0] = status;
  rowCount = 1;

  // One action: forget the phone, or reopen an expired window when there is none.
  if (hasPhone || shown.state == BlePairStatus::State::Expired) {
    fui::ListItem action;
    action.actionValue = static_cast<int16_t>(Row::Action);
    action.label = hasPhone ? tr(STR_PAIR_FORGET_PHONE) : tr(STR_RETRY);
    rows[rowCount++] = action;
  }
  // "Forget phone" is one press away but not preselected while the code is being compared.
  nav.selected = shown.state == BlePairStatus::State::Paired ? 0 : rowCount - 1;
}

void PairPhoneActivity::activateIndex(const int index) {
  if (index != static_cast<int>(Row::Action) || index >= rowCount) return;
  app.clearTapFlash();
  if (hasPhone) bleCompanion.forgetPhone();
  bleCompanion.startPairing();
  refresh();
  requestUpdate();
}

void PairPhoneActivity::buildScreen(UiScreen& screen) {
  screen.setContentMarginFromScreen(fullWidthContentMargin());

  fui::ListProps props = makeListProps();
  props.rowProvider = [](void* ctx, const uint16_t index, fui::ListItem& item) {
    item = static_cast<PairPhoneActivity*>(ctx)->rows[index];
    item.actionValue = static_cast<int16_t>(index);
  };
  props.rowProviderCtx = this;
  props.count = static_cast<uint16_t>(rowCount);
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  syncListViewport(screen, props);
  screen.list(props);
}

#endif  // BLE_COMPANION_ENABLED
