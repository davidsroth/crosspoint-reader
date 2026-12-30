#pragma once

#include <Arduino.h>
#include <Imu.h>

// TODO: Move enums into new header and share with CrossPointSettings.h
namespace CrossPointOrientation {
enum Value : uint8_t { PORTRAIT = 0, LANDSCAPE_CW = 1, INVERTED = 2, LANDSCAPE_CCW = 3 };
}

namespace CrossPointTiltPageTurn {
enum Value : uint8_t { TILT_OFF = 0, TILT_NORMAL = 1, TILT_INVERTED = 2 };
}

class HalTiltSensor;
extern HalTiltSensor halTiltSensor;  // Singleton

class HalTiltSensor {
  bool _available = false;
  mutable Imu _sdkImu;

  // Tilt gesture state machine
  bool _tiltForwardEvent = false;  // Consumed by wasTiltedForward()
  bool _tiltBackEvent = false;     // Consumed by wasTiltedBack()
  bool _hadActivity = false;       // Non-consuming flag for sleep timer
  bool _inTilt = false;            // Currently tilted past threshold
  bool _isAwake = false;           // Tracks power state
  bool _gyroAwake = false;         // True when gyro is powered (vs accel-only)
  unsigned long _initMs = 0;       // Timestamp of sensor init
  unsigned long _lastTiltMs = 0;   // Debounce / cooldown
  unsigned long _wakeMs = 0;       // Timestamp of last wake() for stabilization

  // Auto-rotate state machine (accelerometer-driven, hysteresis-debounced)
  bool _autoRotateEnabled = false;
  bool _autoRotatePending = false;
  uint8_t _autoRotateOrientation = CrossPointOrientation::PORTRAIT;
  uint8_t _candidateOrientation = 0xFF;
  unsigned long _candidateSinceMs = 0;
  unsigned long _unsteadySinceMs = 0;
  unsigned long _lastAutoRotatePollMs = 0;
  unsigned long _lastAccelLogMs = 0;
  bool _gravityFilterInit = false;
  float _filtAx = 0.0f;
  float _filtAy = 0.0f;
  float _filtAz = -1.0f;

  // Tuning constants
  static constexpr float RATE_THRESHOLD_DPS = 270.0f;            // Deg/sec speed to trigger flick
  static constexpr float NEUTRAL_RATE_DPS = 50.0f;               // Must stop moving below this rate before next trigger
  static constexpr unsigned long COOLDOWN_MS = 600;              // Minimum ms between triggers
  static constexpr unsigned long POLL_INTERVAL_MS = 50;          // 20 Hz gyro polling
  static constexpr unsigned long AUTO_ROTATE_POLL_MS = 160;      // ~6 Hz idle gravity polling (low I2C/IMU power)
  static constexpr unsigned long AUTO_ROTATE_FAST_POLL_MS = 50;  // 20 Hz confirmation polling while rotating
  static constexpr unsigned long AUTO_ROTATE_HOLD_MS = 220;      // Must hold new steady orientation before rotating
  static constexpr unsigned long UNSTEADY_RESET_MS = 250;        // Ignore brief wrist-turn acceleration spikes
  static constexpr unsigned long WAKE_STABILIZE_MS = 120;        // Ignore readings after wake

  mutable unsigned long _lastPollMs = 0;

  bool readSample(Imu::Sample& sample) const;
  bool readGyro(float& gx, float& gy, float& gz) const;

 public:
  // Call after BoardConfig has selected the active device.
  void begin();

  // Enables tilt polling state (gyro + accel) or accel-only when gyro isn't needed
  bool wake(bool needGyro = true);

  // Puts tilt polling state to sleep
  bool deepSleep();

  // True if an IMU is present on this device
  bool isAvailable() const { return _available; }

  // Enable/disable accelerometer-driven reader auto-rotate.
  void setAutoRotateEnabled(const bool enabled) { _autoRotateEnabled = enabled; }
  bool isAutoRotateEnabled() const { return _autoRotateEnabled; }

  // True while a candidate orientation is actively being confirmed (skip deep/light idle sleep).
  bool isAutoRotateTransitioning() const {
    return _available && _isAwake && _autoRotateEnabled && _candidateOrientation != 0xFF;
  }

  // Returns true once when a new stable orientation is detected.
  bool consumeAutoRotateOrientation(uint8_t& outOrientation);

  // Poll the accelerometer and update tilt gesture state. followRotation watches for turns outside the reader.
  void update(const uint8_t mode, const uint8_t orientation, const bool inReader, const bool followRotation = false);

  // Returns true once per tilt-forward gesture (next page direction).
  // Consumed on read — subsequent calls return false until next gesture.
  bool wasTiltedForward();

  // Returns true once per tilt-back gesture (previous page direction).
  // Consumed on read.
  bool wasTiltedBack();

  // Non-consuming: true if any tilt activity occurred since last call.
  // Used to reset the auto-sleep inactivity timer.
  bool hadActivity();

  // Discard any pending tilt events (call when leaving reader or disabling tilt).
  void clearPendingEvents();
};
