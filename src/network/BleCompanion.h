#pragma once

#include <cstdint>
#include <string>

// Phone companion link: a NimBLE GATT peripheral speaking the Picco BLE Companion Protocol v2
// (picco-hacking/docs/ble-companion-protocol-v2.md). Built only with FREEINK_PICCO_BLE_COMPANION;
// every other build, the simulator included, gets the no-op stubs at the end of this file.
//
// Threads: every call runs on the main loop, except yieldRadio(), which any task may call.
// NimBLE callbacks only reassemble chunks; poll() does the rest.
//
// One bonded phone (LE Secure Connections, passkey), which must also prove it holds the key sent
// at pairing before any message is accepted. The radio runs only with a paired phone or while
// pairing.
#if defined(FREEINK_PICCO_BLE_COMPANION) && !defined(SIMULATOR)
#define BLE_COMPANION_ENABLED 1
#else
#define BLE_COMPANION_ENABLED 0
#endif

struct BleAskEvent {
  enum class Type : uint8_t { Delta, Done, Error, VoiceStatus, VoiceTranscript };
  Type type = Type::Delta;
  std::string id;
  std::string text;  // delta, answer, error message, voice state or transcript
  bool isFinal = false;
};

struct BleKeyboardEvent {
  std::string id;  // set for dictated text: the dictate_start it answers
  std::string text;
  bool submit = false;
};

struct BlePairStatus {
  enum class State : uint8_t {
    Off,         // not pairing
    Starting,    // radio not up yet
    PageTurner,  // blocked: the BLE page turner has the radio
    Waiting,     // advertising, or a phone is connecting
    Passkey,     // show `passkey`
    Securing,    // key sent, show `code`; waiting for the phone to authenticate
    Paired,      // show `code` until the screen is left: the phone asks the user to match it now
    Expired,
  };
  State state = State::Off;
  uint32_t passkey = 0;
  uint32_t code = 0;  // confirmation code, the same one the phone shows
};

class BleCompanion {
 public:
  static constexpr bool isSupported() { return BLE_COMPANION_ENABLED; }

  // Allows the radio. It starts from poll(), and only while the BLE page turner is off.
  void begin();
  // Stops the radio and keeps it off until begin().
  void stop();
  // Once per main-loop pass. suspendRadio: something else needs the card or the heap.
  void poll(bool suspendRadio = false);
  // Frees the radio for the page turner, which is about to start. Any task.
  void yieldRadio();
  // Restarts advertising after the radio stopped for idleness.
  void wake();

  // The radio is up (advertising or connected): light sleep must not run.
  bool isActive() const;
  // The paired phone is connected and authenticated.
  bool isConnected() const;

  // Pairing is possible only between these two calls, and for at most two minutes.
  void startPairing();
  void stopPairing();
  BlePairStatus pairStatus() const;
  bool hasPairedPhone() const;
  void forgetPhone();
  // keyboard_text is accepted only while a keyboard is open; it is never kept for a later one.
  void setKeyboardOpen(bool open);

  void setCurrentBook(const std::string& title, const std::string& author, float progress);

  std::string nextRequestId(char prefix);
  bool sendAsk(const std::string& id, const std::string& payloadJson);
  bool sendAskCancel(const std::string& id);
  // The phone only transcribes; the text comes back as keyboard_text with this id.
  bool sendDictateStart(const std::string& id);
  bool sendVoiceStop(const std::string& id);
  bool sendVoiceCancel(const std::string& id);

  bool popAskEvent(BleAskEvent& out);
  void clearAskEvents();
  bool popKeyboardEvent(BleKeyboardEvent& out);
  // True once after the phone pushed a new weather reading.
  bool takeWeatherUpdate();
};

// Stateless handle; the state lives in BleCompanion.cpp.
inline BleCompanion bleCompanion;

#if !BLE_COMPANION_ENABLED
inline void BleCompanion::begin() {}
inline void BleCompanion::stop() {}
inline void BleCompanion::poll(bool) {}
inline void BleCompanion::yieldRadio() {}
inline void BleCompanion::wake() {}
inline bool BleCompanion::isActive() const { return false; }
inline bool BleCompanion::isConnected() const { return false; }
inline void BleCompanion::startPairing() {}
inline void BleCompanion::stopPairing() {}
inline BlePairStatus BleCompanion::pairStatus() const { return {}; }
inline bool BleCompanion::hasPairedPhone() const { return false; }
inline void BleCompanion::forgetPhone() {}
inline void BleCompanion::setKeyboardOpen(bool) {}
inline void BleCompanion::setCurrentBook(const std::string&, const std::string&, float) {}
inline std::string BleCompanion::nextRequestId(char) { return {}; }
inline bool BleCompanion::sendAsk(const std::string&, const std::string&) { return false; }
inline bool BleCompanion::sendAskCancel(const std::string&) { return false; }
inline bool BleCompanion::sendDictateStart(const std::string&) { return false; }
inline bool BleCompanion::sendVoiceStop(const std::string&) { return false; }
inline bool BleCompanion::sendVoiceCancel(const std::string&) { return false; }
inline bool BleCompanion::popAskEvent(BleAskEvent&) { return false; }
inline void BleCompanion::clearAskEvents() {}
inline bool BleCompanion::popKeyboardEvent(BleKeyboardEvent&) { return false; }
inline bool BleCompanion::takeWeatherUpdate() { return false; }
#endif
