#include "HalPowerManager.h"

#include <BoardConfig.h>
#include <Logging.h>
#include <PowerManager.h>
#include <WiFi.h>
#include <esp_sleep.h>
#include <soc/soc_caps.h>

#include <cassert>

#include "HalGPIO.h"

#if FREEINK_DEVICE_EEGO_A4 || FREEINK_DEVICE_PICCO || FREEINK_DEVICE_METALIO_EINK4_PLUS
#include <HalFrontlight.h>
#endif

#if FREEINK_DEVICE_PICCO
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp32s3/ulp.h>
#include <soc/rtc_cntl_reg.h>
#include <soc/rtc_io_channel.h>
#include <soc/rtc_io_reg.h>
#include <ulp_common.h>
#endif

#if FREEINK_DEVICE_PAPERMONO
#include <M5Pm1.h>
#endif

#if FREEINK_DEVICE_PAPERS3
#include <BoardPaperS3.h>
#endif

HalPowerManager powerManager;  // Singleton instance

// GPIO13 controls the X4 battery latch and the X3 SD power rail on the C3
// Xteink boards. Other boards use it for unrelated signals, including the
// X4 Pro display chip select.
static constexpr gpio_num_t XTEINK_C3_GPIO13 = GPIO_NUM_13;

void HalPowerManager::begin() {
  if (BoardConfig::ACTIVE.batteryAdc >= 0) {
    pinMode(BoardConfig::ACTIVE.batteryAdc, INPUT);
  }
  // Board charger setup (Picco SGM41562: stock charge voltage and limits); a
  // no-op on boards without a configurable charger.
  if (BatteryMonitor::configureCharger()) LOG_INF("PWR", "Charger configured");
#if FREEINK_DEVICE_PICCO
  {
    const BatteryMonitor bat;
    const auto st = bat.readStatus();
    LOG_INF("BAT", "mv=%u pct=%u%% chg=%d done=%d usb=%d stat=0x%02X", st.millivolts, st.percentage,
            st.charging ? 1 : 0, st.chargeComplete ? 1 : 0, st.externalPower ? 1 : 0, st.chargerStatus);
  }
#endif
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  // EPDiy's two line producers keep the S31 LCD stream fed only at 320 MHz.
  // Rendering holds a Lock, so every draw runs at normalFreq.
  setCpuFrequencyMhz(320);
#endif
  normalFreq = getCpuFrequencyMhz();
  modeMutex = xSemaphoreCreateMutex();
  assert(modeMutex != nullptr);
}

void HalPowerManager::setPowerSaving(bool enabled) {
  if (normalFreq <= 0) {
    return;  // invalid state
  }

  auto wifiMode = WiFi.getMode();
  if (wifiMode != WIFI_MODE_NULL) {
    // Wifi is active, force disabling power saving
    enabled = false;
  }

  // Held across the check and the switch: a Lock taken in between would find full speed, do
  // nothing, and then run at LOW_POWER_FREQ until the next key press.
  xSemaphoreTake(modeMutex, portMAX_DELAY);
  const LockMode mode = currentLockMode;

  if (mode == None && enabled && !isLowPower) {
    LOG_DBG("PWR", "Going to low-power mode");
    if (!setCpuFrequencyMhz(LOW_POWER_FREQ)) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", LOW_POWER_FREQ);
      xSemaphoreGive(modeMutex);
      return;
    }
    isLowPower = true;

  } else if ((!enabled || mode != None) && isLowPower) {
    LOG_DBG("PWR", "Restoring normal CPU frequency");
    if (!setCpuFrequencyMhz(normalFreq)) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", normalFreq);
      xSemaphoreGive(modeMutex);
      return;
    }
    isLowPower = false;
  }

  // Otherwise, no change needed
  xSemaphoreGive(modeMutex);
}

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
void HalPowerManager::sleepOnExpanderKey() const {
  // A sleep with no valid wake source could only end with a reset.
  if (esp_sleep_is_valid_wakeup_gpio(freeink::metalioplus::EXPANDER_INT_GPIO) &&
      freeink::metalioplus::prepareKeyWake()) {
    // armWakeOnPins keeps the RTC domain's pull-up on GPIO2 through the sleep
    // (the board also has an external one).
    freeink::PowerManager::armWakeOnPins(1ULL << freeink::metalioplus::EXPANDER_INT_GPIO, true);
    freeink::PowerManager::deepSleep();
  }
  setCpuFrequencyMhz(LOW_POWER_FREQ);
  freeink::metalioplus::waitForPowerKeyThenRestart();
}
#endif

#if FREEINK_DEVICE_PICCO
namespace {
constexpr uint32_t ULP_VAR_PEEK = 122;  // set when the wake was a single click
}
#endif

void HalPowerManager::startDeepSleep(HalGPIO& gpio, const bool wakeOnHeldButton) const {
#if FREEINK_DEVICE_EEGO_A4 || FREEINK_DEVICE_PICCO
  // The frontlight driver and touch share I2C; turn the light off before touch
  // releases the bus. On Picco this also puts the TMA525C to sleep.
  Frontlight.setOn(false);
#endif
#if FREEINK_DEVICE_EEGO_A4 || FREEINK_DEVICE_PICCO || FREEINK_DEVICE_METALIO_EINK4 || FREEINK_DEVICE_METALIO_EINK4_PLUS
  gpio.prepareForDeepSleep();
#endif
#ifdef ENABLE_SERIAL_LOG
  // Tear down HWCDC so the host sees a clean disconnect and the peripheral
  // doesn't hold power domains that interfere with USB-powered GPIO wake.
  // logSerial is the raw HWCDC reference; Serial is the MySerialImpl proxy
  // (which doesn't expose end()).
  logSerial.end();
#endif

#if !SOC_PM_SUPPORT_EXT1_WAKEUP
  if (gpio.isXteinkDevice()) {
    // GPIO13 gates the battery MOSFET on both Xteink C3 boards; driving it low
    // is the battery power-off (the SDK wake source still handles USB power).
    // Release any surviving pad hold first: hold_en survives deep sleep via
    // the SDK's deepSleep() (esp_sleep_config_gpio_isolate +
    // gpio_deep_sleep_hold_en), and a held pad silently ignores the drive.
    gpio_hold_dis(XTEINK_C3_GPIO13);
    gpio_set_direction(XTEINK_C3_GPIO13, GPIO_MODE_OUTPUT);
    gpio_set_level(XTEINK_C3_GPIO13, 0);
    gpio_hold_en(XTEINK_C3_GPIO13);
  }
#endif

  // Hold every configured power-latch pin HIGH through deep sleep. These are
  // keep-alive enables (the X4 Pro's master peripheral rail on GPIO1, the
  // Sticky's PWR_HOLD/PWR_LOCK): deepSleep() isolates all pads
  // (esp_sleep_config_gpio_isolate), so a latch without an armed hold loses its
  // output driver and floats — on the X4 Pro the latch drops as soon as
  // external power leaves (serial/pogo adapter unplugged), and the next power-
  // button press cold-boots instead of fast-waking. holdPowerRails() asserted
  // the latches at boot but arms no sleep hold; arm it here instead. Skips
  // XTEINK_C3_GPIO13: it IS power.latch0 on the C3 Xteink boards, where the
  // block above drives it LOW on purpose (battery power-off).
  for (const int8_t pin : {BoardConfig::ACTIVE.power.latch0, BoardConfig::ACTIVE.power.latch1}) {
    if (pin < 0 || static_cast<gpio_num_t>(pin) == XTEINK_C3_GPIO13) continue;
    const auto g = static_cast<gpio_num_t>(pin);
    // Release any surviving pad hold first: a held pad silently ignores the
    // drive below (same trap as the GPIO13 block above).
    gpio_hold_dis(g);
    pinMode(pin, OUTPUT);
    digitalWrite(pin, HIGH);
    gpio_hold_en(g);
  }

  // Cut the gated peripheral rails (touch/SD/EPD on boards like the Sticky) and
  // hold the enables off through deep sleep — otherwise the GT911 and SD card
  // stay powered all through "off" and drain the battery. No-op on boards with
  // no switched rails (X4/X3). Trade-off: no touch-to-wake; wake is the power
  // button. Must run after display.deepSleep() so the panel controller gets its
  // deep-sleep command while its rail is still up (enterDeepSleep() in main.cpp
  // guarantees that ordering).
  freeink::PowerManager::powerDownRailsForSleep();

#if FREEINK_DEVICE_PAPERMONO
  // Its power button is behind the M5PM1 PMIC rather than an ESP GPIO, so
  // normal GPIO deep sleep would have no wake source. Ask the PMIC to shut the
  // device down; a button click then restarts it through a cold boot.
  if (freeink::m5pm1::requestShutdown()) {
    delay(1000);  // allow the PMIC firmware time to drop power
  }
#endif
#if FREEINK_DEVICE_PAPERS3
  // Its only button feeds the PMS150G power latch rather than an ESP GPIO, so
  // deep sleep would have no wake source. Release the latch; a button click
  // then cold-boots it. On USB power the rail may stay up, so fall through.
  BoardPaperS3::powerOff();
  delay(1000);  // allow the latch time to drop power
#endif
#if FREEINK_DEVICE_LILYGO
  // The PWR button feeds the charger's /QON rather than an ESP GPIO. On battery,
  // ship mode cuts power so that button cold-boots the device. Skipped on USB:
  // the rail would stay up anyway and an open BATFET stops the charge.
  if (!gpio.isUsbConnected() && BatteryMonitor::enterShipMode()) {
    delay(500);  // allow the charger time to drop power
  }
#endif
#if FREEINK_DEVICE_METALIO_EINK4
  // Deep sleep leaves the board, 4G modem and audio module powered, so cut
  // power instead; the button cold-boots it. Returns only on USB power.
  freeink::metalio::powerOff();
#endif
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  // The power-switch chip cuts power and the power key cold-boots the board;
  // it cuts power with USB connected too. Still running means it did not
  // respond: try once more, then fall back to a key-wake deep sleep. The light
  // goes off first because that fallback can end up staying awake.
  Frontlight.setOn(false);
  freeink::metalioplus::powerOff();
  freeink::metalioplus::powerOff();
  sleepOnExpanderKey();
#endif

  if (wakeOnHeldButton) {
#if FREEINK_DEVICE_PICCO
    // holdWhileUsbPowered() already verified a hold or double-click wake; use a
    // clean 10 ms timer wake so the reset always classifies as verified even if
    // the second click has already released.
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_sleep_enable_timer_wakeup(10ULL * 1000);
#else
    freeink::PowerManager::armPowerButtonWakeup();
#endif
    freeink::PowerManager::deepSleep();
  }
#if FREEINK_DEVICE_PICCO
  // Run a tiny 100 Hz ULP-FSM state machine (~30 uA) in RTC_SLOW_MEM while the
  // main ESP32-S3 is in deep sleep. Detecting Tap #1 + Tap #2 (or >=250 ms hold)
  // in the ULP coprocessor means:
  //   1. Fast double-clicks (100-220 ms) can NEVER be swallowed by the ~220 ms
  //      ESP32-S3 ROM/bootloader startup.
  //   2. Accidental single pocket bumps never wake the main CPU at all.
  {
    const auto pin = static_cast<gpio_num_t>(BoardConfig::ACTIVE.input.power);
    pinMode(pin, INPUT_PULLUP);
    unsigned long highSince = millis();
    while ((millis() - highSince) < 20) {
      if (digitalRead(pin) == LOW) highSince = millis();
      delay(2);
    }

    enum {
      L_STATE_IDLE = 1,
      L_STATE_TAP1 = 2,
      L_TAP1_REL = 3,
      L_PEEK = 4,
      L_DO_WAKE = 5,
      L_DONE = 6,
    };
    constexpr uint32_t ULP_VAR_STATE = 120;  // 0=IDLE, 1=TAP1_DOWN, 2=WAIT_TAP2
    constexpr uint32_t ULP_VAR_CNT = 121;    // 10 ms tick counter
    constexpr uint8_t PIN_BIT = RTC_GPIO_IN_NEXT_S + RTCIO_GPIO2_CHANNEL;

    const ulp_insn_t prog[] = {
        I_MOVI(R3, 0),
        I_RD_REG(RTC_GPIO_IN_REG, PIN_BIT, PIN_BIT),  // R0 = GPIO2 (0=pressed, 1=released)
        I_MOVR(R2, R0),
        I_LD(R0, R3, ULP_VAR_STATE),
        M_BE(L_STATE_IDLE, 0),
        M_BE(L_STATE_TAP1, 1),

        // STATE == 2: WAIT_TAP2 (listen up to ~400 ms at 15 ms/tick for Tap #2)
        I_MOVR(R0, R2),
        M_BE(L_DO_WAKE, 0),  // pressed -> double-click confirmed!
        I_LD(R0, R3, ULP_VAR_CNT),
        I_ADDI(R0, R0, 1),
        I_ST(R0, R3, ULP_VAR_CNT),
        M_BG(L_PEEK, 26),  // > 400 ms with no second tap -> a single click
        I_HALT(),

        // STATE == 0: IDLE
        M_LABEL(L_STATE_IDLE),
        I_MOVR(R0, R2),
        M_BG(L_DONE, 0),  // still HIGH -> halt immediately
        I_MOVI(R0, 1),
        I_ST(R0, R3, ULP_VAR_STATE),
        I_MOVI(R0, 0),
        I_ST(R0, R3, ULP_VAR_CNT),
        I_HALT(),

        // STATE == 1: TAP1_DOWN
        M_LABEL(L_STATE_TAP1),
        I_MOVR(R0, R2),
        M_BG(L_TAP1_REL, 0),  // released -> move to WAIT_TAP2
        I_LD(R0, R3, ULP_VAR_CNT),
        I_ADDI(R0, R0, 1),
        I_ST(R0, R3, ULP_VAR_CNT),
        M_BG(L_DO_WAKE, 16),  // held >= 255 ms -> deliberate hold wake!
        I_HALT(),

        // Tap #1 released -> WAIT_TAP2
        M_LABEL(L_TAP1_REL),
        I_MOVI(R0, 2),
        I_ST(R0, R3, ULP_VAR_STATE),
        I_MOVI(R0, 0),
        I_ST(R0, R3, ULP_VAR_CNT),
        I_HALT(),

        // Single click -> wake just long enough to show the time
        M_LABEL(L_PEEK),
        I_MOVI(R0, 1),
        I_ST(R0, R3, ULP_VAR_PEEK),
        M_BX(L_DO_WAKE),

        // Wake main CPU & stop ULP timer
        M_LABEL(L_DO_WAKE),
        I_MOVI(R0, 0),
        I_ST(R0, R3, ULP_VAR_STATE),
        I_ST(R0, R3, ULP_VAR_CNT),
        I_WAKE(),
        I_END(),

        M_LABEL(L_DONE),
        I_HALT(),
    };

    ulp_timer_stop();
    rtc_gpio_init(pin);
    rtc_gpio_set_direction(pin, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pulldown_dis(pin);
    rtc_gpio_pullup_en(pin);
    rtc_gpio_hold_en(pin);

    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);

    RTC_SLOW_MEM[ULP_VAR_STATE] = 0;
    RTC_SLOW_MEM[ULP_VAR_CNT] = 0;
    RTC_SLOW_MEM[ULP_VAR_PEEK] = 0;
    size_t progSize = sizeof(prog) / sizeof(ulp_insn_t);
    if (ulp_process_macros_and_load(0, prog, &progSize) == ESP_OK && ulp_set_wakeup_period(0, 15000) == ESP_OK &&
        ulp_run(0) == ESP_OK && esp_sleep_enable_ulp_wakeup() == ESP_OK) {
      freeink::PowerManager::deepSleep();
    }
    // Fallback if ULP setup ever fails
    rtc_gpio_hold_dis(pin);
    rtc_gpio_deinit(pin);
  }
#endif
  // Waits for the power button to be physically released (so holding it doesn't
  // immediately wake the device again), then arms the wake source and sleeps.
  freeink::PowerManager::deepSleepUntilPowerButton();
}

#if FREEINK_DEVICE_PICCO
bool HalPowerManager::consumeSingleClickWake() {
  if (esp_reset_reason() != ESP_RST_DEEPSLEEP || esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_ULP) return false;
  const bool single = (RTC_SLOW_MEM[ULP_VAR_PEEK] & 0xFFFF) == 1;  // the ULP keeps its PC in the upper half
  RTC_SLOW_MEM[ULP_VAR_PEEK] = 0;
  return single;
}

bool HalPowerManager::holdWhileUsbPowered(HalGPIO& gpio, void (*onStatus)(bool charging, uint16_t percent),
                                          bool (*onSingleClick)()) const {
  if (!gpio.isUsbConnected()) return false;
  LOG_DBG("PWR", "USB power present, holding in low-clock sleep poll");
  const auto powerPin = static_cast<gpio_num_t>(BoardConfig::ACTIVE.input.power);
  pinMode(powerPin, INPUT_PULLUP);
  // Wait for the sleep-initiating click to cleanly release (>= 20 ms HIGH).
  unsigned long highSince = millis();
  while ((millis() - highSince) < 20) {
    if (digitalRead(powerPin) == LOW) highSince = millis();
    delay(2);
  }

  // Drop CPU to 80 MHz while polling on USB power instead of esp_light_sleep_start():
  // light sleep cuts digital GPIO / USB-CDC clocks and makes subsequent double-clicks
  // drop until the 30 s timer expires. Polling at 3 ms keeps double-click detection
  // 100% deterministic while drawing negligible current from the 5V USB-C rail.
  const uint32_t savedCpuMhz = getCpuFrequencyMhz();
  setCpuFrequencyMhz(80);
  const auto restoreCpu = [savedCpuMhz]() {
    if (savedCpuMhz > 80) setCpuFrequencyMhz(savedCpuMhz);
  };

  const BatteryMonitor battery;
  int lastCharging = -1;
  int lastPercent = -1;
  unsigned long lastUsbCheckMs = 0;

  constexpr unsigned long USB_POLL_INTERVAL_MS = 1000;
  constexpr unsigned long USB_WAKE_HOLD_MS = 240;
  constexpr unsigned long USB_DOUBLE_TAP_WINDOW_MS = 400;

  while (true) {
    const unsigned long now = millis();
    if (lastUsbCheckMs == 0 || (now - lastUsbCheckMs) >= USB_POLL_INTERVAL_MS) {
      lastUsbCheckMs = now;
      if (!gpio.isUsbConnected()) {
        restoreCpu();
        return false;
      }
      const bool charging = battery.isCharging();
      const uint16_t percent = getBatteryPercentage();
      if (static_cast<int>(charging) != lastCharging || percent != lastPercent) {
        lastCharging = charging;
        lastPercent = percent;
        if (onStatus) onStatus(charging, percent);
      }
    }

    // Detect Tap #1 (>= 2 consecutive LOW samples = >= 6 ms)
    if (digitalRead(powerPin) == LOW) {
      delay(3);
      if (digitalRead(powerPin) != LOW) {
        delay(3);
        continue;
      }
      // Tap #1 confirmed down: check for deliberate hold (>= 240 ms) or release
      const unsigned long holdStart = millis();
      while (digitalRead(powerPin) == LOW && (millis() - holdStart) < USB_WAKE_HOLD_MS) {
        delay(3);
      }
      if (digitalRead(powerPin) == LOW) {
        restoreCpu();
        return true;  // deliberate hold wake
      }
      // Wait for clean release (>= 2 consecutive HIGH samples = >= 6 ms)
      int highCount = 0;
      const unsigned long relStart = millis();
      while (highCount < 2 && (millis() - relStart) < 100) {
        if (digitalRead(powerPin) == HIGH) {
          ++highCount;
        } else {
          highCount = 0;
        }
        delay(3);
      }
      // Listen up to 400 ms for Tap #2 (>= 2 consecutive LOW samples = >= 6 ms)
      const unsigned long tapWindowStart = millis();
      int lowCount = 0;
      while ((millis() - tapWindowStart) < USB_DOUBLE_TAP_WINDOW_MS) {
        if (digitalRead(powerPin) == LOW) {
          if (++lowCount >= 2) {
            restoreCpu();
            return true;  // crisp double-click wake!
          }
        } else {
          lowCount = 0;
        }
        delay(3);
      }
      if (onSingleClick) {
        setCpuFrequencyMhz(savedCpuMhz);
        if (onSingleClick()) return true;  // clicked again while it showed
        if (savedCpuMhz > 80) setCpuFrequencyMhz(80);
      }
    }
    delay(3);
  }
}

void HalPowerManager::lightSleepIdle(HalGPIO& gpio, const uint32_t maxMs) const {
  if (gpio.isUsbConnected() || WiFi.getMode() != WIFI_MODE_NULL) return;
  if (gpio.rawInputActive()) return;

  // Arm GPIO wakeup on every Picco active-low user input (touch INT, side keys,
  // power button) plus the opposite level of the slide switch so ANY interaction
  // wakes the ESP32-S3 from ~1-2 mA light sleep in <1 ms!
  const int8_t activeLowPins[] = {
      BoardConfig::ACTIVE.touch.irq,
      BoardConfig::ACTIVE.input.up,
      BoardConfig::ACTIVE.input.down,
      BoardConfig::ACTIVE.input.power,
  };
  for (const int8_t p : activeLowPins) {
    if (p < 0) continue;
    if (digitalRead(p) == LOW) return;  // already asserted — don't sleep
  }
  // HalGPIO has an edge interrupt on the touch pin. Mask it while the pin is a
  // level wake source, or a touch would fire it continuously.
  const int8_t touchIrq = BoardConfig::ACTIVE.touch.irq;
  if (touchIrq >= 0) gpio_intr_disable(static_cast<gpio_num_t>(touchIrq));
  for (const int8_t p : activeLowPins) {
    if (p >= 0) gpio_wakeup_enable(static_cast<gpio_num_t>(p), GPIO_INTR_LOW_LEVEL);
  }
  const int8_t sw = BoardConfig::ACTIVE.input.toggleSwitch;
  if (sw >= 0) {
    const bool swLow = digitalRead(sw) == LOW;
    gpio_wakeup_enable(static_cast<gpio_num_t>(sw), swLow ? GPIO_INTR_HIGH_LEVEL : GPIO_INTR_LOW_LEVEL);
  }

  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  esp_sleep_enable_gpio_wakeup();
  esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(maxMs) * 1000ULL);
  esp_light_sleep_start();

  // Cleanly disarm level wakeup interrupts so pinMode()/digitalRead() never storms.
  for (const int8_t p : activeLowPins) {
    if (p >= 0) {
      gpio_wakeup_disable(static_cast<gpio_num_t>(p));
      gpio_set_intr_type(static_cast<gpio_num_t>(p), GPIO_INTR_DISABLE);
    }
  }
  if (touchIrq >= 0) {
    gpio_set_intr_type(static_cast<gpio_num_t>(touchIrq), GPIO_INTR_ANYEDGE);
    gpio_intr_enable(static_cast<gpio_num_t>(touchIrq));
  }
  if (sw >= 0) {
    gpio_wakeup_disable(static_cast<gpio_num_t>(sw));
    gpio_set_intr_type(static_cast<gpio_num_t>(sw), GPIO_INTR_DISABLE);
  }
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
}
#endif

bool HalPowerManager::readBatteryPercentage(uint16_t& percent) const {
  static const BatteryMonitor battery;
  return battery.readPercentageChecked(percent);
}

uint16_t HalPowerManager::getBatteryPercentage() const {
  static const BatteryMonitor battery;
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    const unsigned long now = millis();
    if (_batteryLastPollMs != 0 && (now - _batteryLastPollMs) < BATTERY_POLL_MS) {
      return _batteryCachedPercent;
    }

    _batteryLastPollMs = now;
    uint16_t percent = 0;
    if (!battery.readPercentageChecked(percent)) {
      return _batteryCachedPercent;
    }
    _batteryCachedPercent = percent;
    return _batteryCachedPercent;
  }

  // Charge current lifts the terminal voltage, so readings taken while
  // charging and on battery must not be averaged together.
  const bool charging = battery.isCharging();
  if (charging != _batteryWasCharging) {
    _batteryWasCharging = charging;
    _batteryCachedPercent = 0;
  }

#if FREEINK_DEVICE_PAPERS3
  // Bench readings while charging sat 110 to 200 mV above the rest voltage.
  constexpr uint16_t CHARGE_LIFT_MV = 120;
  const uint16_t millivolts = battery.readMillivolts();
  const uint16_t sample = BatteryMonitor::percentageFromMillivolts(
      charging && millivolts > CHARGE_LIFT_MV ? millivolts - CHARGE_LIFT_MV : millivolts);
#else
  const uint16_t sample = battery.readPercentage();
#endif

  // smooth the battery %.
  // +5 rounds so 100% never sticks at 99%.
  if (_batteryCachedPercent == 0 || sample >= 100) {
    _batteryCachedPercent = 10 * sample;
  } else {
    _batteryCachedPercent = (_batteryCachedPercent * 9 + sample * 10 + 5) / 10;
  }
  return static_cast<uint16_t>(std::min(100, _batteryCachedPercent / 10));
}

HalPowerManager::Lock::Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  // Current limitation: only one lock at a time
  if (powerManager.currentLockMode != None) {
    LOG_ERR("PWR", "Lock already held, ignore");
    valid = false;
  } else {
    powerManager.currentLockMode = NormalSpeed;
    valid = true;
  }
  xSemaphoreGive(powerManager.modeMutex);
  if (valid) {
    // Immediately restore normal CPU frequency if currently in low-power mode
    powerManager.setPowerSaving(false);
  }
}

HalPowerManager::Lock::~Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  if (valid) {
    powerManager.currentLockMode = None;
  }
  xSemaphoreGive(powerManager.modeMutex);
}
