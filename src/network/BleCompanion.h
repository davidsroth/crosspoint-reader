#pragma once

#include <cstdint>
#include <string>

// Phone companion link: a NimBLE GATT peripheral speaking the Picco BLE Companion Protocol v1
// (picco-hacking/docs/ble-companion-protocol.md). Built only with FREEINK_PICCO_BLE_COMPANION;
// every other build, the simulator included, gets the no-op stubs at the end of this file.
//
// Threads: every call runs on the main loop, except yieldRadio(), which any task may call.
// NimBLE callbacks only reassemble chunks; poll() does the rest.
//
// The link is neither paired nor encrypted (protocol v1 defines no security).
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
  std::string text;
  bool submit = false;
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
  // A phone is connected and subscribed to notifications.
  bool isConnected() const;

  void setCurrentBook(const std::string& title, const std::string& author, float progress);

  std::string nextRequestId(char prefix);
  bool sendAsk(const std::string& id, const std::string& payloadJson);
  bool sendAskCancel(const std::string& id);
  bool sendVoiceStart(const std::string& id, const std::string& payloadJson);
  bool sendVoiceStop(const std::string& id);
  bool sendVoiceCancel(const std::string& id);

  bool popAskEvent(BleAskEvent& out);
  void clearAskEvents();
  bool popKeyboardEvent(BleKeyboardEvent& out);
  void clearKeyboardEvents();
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
inline void BleCompanion::setCurrentBook(const std::string&, const std::string&, float) {}
inline std::string BleCompanion::nextRequestId(char) { return {}; }
inline bool BleCompanion::sendAsk(const std::string&, const std::string&) { return false; }
inline bool BleCompanion::sendAskCancel(const std::string&) { return false; }
inline bool BleCompanion::sendVoiceStart(const std::string&, const std::string&) { return false; }
inline bool BleCompanion::sendVoiceStop(const std::string&) { return false; }
inline bool BleCompanion::sendVoiceCancel(const std::string&) { return false; }
inline bool BleCompanion::popAskEvent(BleAskEvent&) { return false; }
inline void BleCompanion::clearAskEvents() {}
inline bool BleCompanion::popKeyboardEvent(BleKeyboardEvent&) { return false; }
inline void BleCompanion::clearKeyboardEvents() {}
inline bool BleCompanion::takeWeatherUpdate() { return false; }
#endif
