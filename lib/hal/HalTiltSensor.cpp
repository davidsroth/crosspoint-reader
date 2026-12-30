#include "HalTiltSensor.h"

#include <Logging.h>

HalTiltSensor halTiltSensor;  // Singleton instance

bool HalTiltSensor::readSample(Imu::Sample& sample) const { return _sdkImu.read(sample); }

bool HalTiltSensor::readGyro(float& gx, float& gy, float& gz) const {
  Imu::Sample sample;
  if (!_sdkImu.read(sample)) return false;
  gx = sample.gx;
  gy = sample.gy;
  gz = sample.gz;
  return true;
}

bool HalTiltSensor::consumeAutoRotateOrientation(uint8_t& outOrientation) {
  if (!_autoRotatePending) return false;
  _autoRotatePending = false;
  outOrientation = _autoRotateOrientation;
  return true;
}

void HalTiltSensor::begin() {
  if (!_sdkImu.begin()) {
    LOG_ERR("GYR", "SDK IMU not found");
    return;
  }
  // begin() leaves the sensors sampling; stand them by until tilt page turn
  // actually wakes them, so a disabled IMU doesn't drain the battery.
  if (!_sdkImu.sleep()) {
    LOG_ERR("GYR", "IMU standby failed");
  }
  // Tilt detection reads the gyro; accelerometer-only parts (SC7A20H) can't drive it.
  _available = _sdkImu.hasGyroscope();
  if (!_available) {
    LOG_INF("GYR", "IMU has no gyroscope");
    return;
  }
  _initMs = millis();
  _lastPollMs = millis();
  LOG_INF("GYR", "SDK IMU initialized");
}

bool HalTiltSensor::wake(const bool needGyro) {
  if (!_available) {
    return false;
  }

  const bool ok = needGyro ? _sdkImu.wake() : _sdkImu.wakeAccelOnly();
  if (!ok) {
    LOG_ERR("GYR", "IMU wake failed");
    return false;
  }

  _lastPollMs = millis();
  _lastTiltMs = millis();
  _wakeMs = millis();
  _isAwake = true;
  _gyroAwake = needGyro;
  return true;
}

bool HalTiltSensor::deepSleep() {
  if (!_available) {
    return false;
  }

  if (!_sdkImu.sleep()) {
    LOG_ERR("GYR", "IMU sleep failed");
    return false;
  }

  clearPendingEvents();
  _inTilt = false;
  _isAwake = false;
  _gyroAwake = false;
  return true;
}

void HalTiltSensor::update(const uint8_t mode, const uint8_t orientation, const bool inReader,
                           const bool followRotation) {
  if (!_available) {
    return;
  }

  const bool wantTilt = (mode != CrossPointTiltPageTurn::TILT_OFF) && inReader;
  const bool wantAutoRotate = _autoRotateEnabled && (inReader || followRotation);
  const bool wantAwake = wantTilt || wantAutoRotate;

  // State machine: wake up (accel-only when tilt page turn is off) or sleep outside reader
  if (wantAwake && (!_isAwake || _gyroAwake != wantTilt)) {
    _isAwake = wake(wantTilt);
    _candidateOrientation = 0xFF;
    _candidateSinceMs = 0;
    _unsteadySinceMs = 0;
    _gravityFilterInit = false;
    return;
  } else if (!wantAwake && _isAwake) {
    _isAwake = !deepSleep();
    _candidateOrientation = 0xFF;
    _candidateSinceMs = 0;
    _unsteadySinceMs = 0;
    _gravityFilterInit = false;
    return;
  }

  if (!wantAwake) {
    return;
  }

  const unsigned long now = millis();
  // Stabilization: discard readings during IMU startup transient
  if ((now - _wakeMs) < WAKE_STABILIZE_MS) {
    return;
  }

  const unsigned long autoRotatePollInterval =
      (_candidateOrientation != 0xFF) ? AUTO_ROTATE_FAST_POLL_MS : AUTO_ROTATE_POLL_MS;
  const unsigned long pollInterval = wantTilt ? POLL_INTERVAL_MS : autoRotatePollInterval;
  if ((now - _lastPollMs) < pollInterval) {
    return;
  }
  _lastPollMs = now;

  Imu::Sample sample;
  if (!readSample(sample)) {
    return;
  }

  if (wantAutoRotate && (now - _lastAutoRotatePollMs) >= autoRotatePollInterval) {
    _lastAutoRotatePollMs = now;
    const float ax = sample.ax;
    const float ay = sample.ay;
    const float az = sample.az;

    // Reject sustained shakes, but tolerate brief wrist-turn acceleration spikes
    // without wiping an in-progress rotation candidate.
    const float mag2 = ax * ax + ay * ay + az * az;
    const bool steadyGravity = (mag2 >= 0.65f && mag2 <= 1.45f);
    if (!steadyGravity) {
      if (_unsteadySinceMs == 0) {
        _unsteadySinceMs = now;
      } else if ((now - _unsteadySinceMs) >= UNSTEADY_RESET_MS) {
        _candidateOrientation = 0xFF;
        _candidateSinceMs = 0;
      }
    } else {
      _unsteadySinceMs = 0;
      if (!_gravityFilterInit) {
        _filtAx = ax;
        _filtAy = ay;
        _filtAz = az;
        _gravityFilterInit = true;
      } else {
        // Fast exponential smoothing (0.60): settles past hysteresis ratio in 1-2
        // samples (~50-100 ms) instead of lagging 1.5 s behind a clean turn.
        constexpr float kAlpha = 0.60f;
        _filtAx = kAlpha * ax + (1.0f - kAlpha) * _filtAx;
        _filtAy = kAlpha * ay + (1.0f - kAlpha) * _filtAy;
        _filtAz = kAlpha * az + (1.0f - kAlpha) * _filtAz;
      }

      const float absX = fabsf(_filtAx);
      const float absY = fabsf(_filtAy);
      const float absZ = fabsf(_filtAz);

      if ((now - _lastAccelLogMs) >= 1500) {
        _lastAccelLogMs = now;
        LOG_DBG("IMU", "accel filt=(%.2f,%.2f,%.2f) raw=(%.2f,%.2f,%.2f) orient=%u", _filtAx, _filtAy, _filtAz, ax, ay,
                az, orientation);
      }

      // Calibrated on BOOX Picco QMI8658:
      //   Flat face-up:       az ~= -1.0g (locked)
      //   Portrait (USB dn):  ax ~= -1.0g
      //   Inverted (USB up):  ax ~= +1.0g
      //   Landscape CW:       ay ~= +1.0g (Portrait left edge at top)
      //   Landscape CCW:      ay ~= -1.0g (Portrait right edge at top)
      uint8_t detected = 0xFF;
      constexpr float kFlatZMax = 0.86f;
      constexpr float kAxisMin = 0.45f;
      constexpr float kAxisRatio = 1.50f;
      if (absZ < kFlatZMax) {
        if (absX >= kAxisMin && absX >= absY * kAxisRatio) {
          detected = (_filtAx < 0.0f) ? CrossPointOrientation::PORTRAIT : CrossPointOrientation::INVERTED;
        } else if (absY >= kAxisMin && absY >= absX * kAxisRatio) {
          detected = (_filtAy > 0.0f) ? CrossPointOrientation::LANDSCAPE_CW : CrossPointOrientation::LANDSCAPE_CCW;
        }
      }

      if (detected != 0xFF && detected != orientation) {
        if (detected != _candidateOrientation) {
          _candidateOrientation = detected;
          _candidateSinceMs = now;
        } else if ((now - _candidateSinceMs) >= AUTO_ROTATE_HOLD_MS) {
          _autoRotateOrientation = detected;
          _autoRotatePending = true;
          _candidateOrientation = 0xFF;
          _candidateSinceMs = 0;
          _hadActivity = true;
          LOG_INF("IMU", "Auto-rotate -> %u (filt=%.2f,%.2f,%.2f)", detected, _filtAx, _filtAy, _filtAz);
        }
      } else {
        _candidateOrientation = 0xFF;
        _candidateSinceMs = 0;
      }
    }
  }

  if (!wantTilt) {
    return;
  }

  const float gx = sample.gx;
  const float gy = sample.gy;

  // Map the gyro axis to left/right tilt based on reader orientation.
  // On the X3 PCB: X axis = left/right in portrait, Y axis = left/right in landscape.
  float tiltAxis;
  switch (orientation) {
    case CrossPointOrientation::PORTRAIT:
      tiltAxis = mode == CrossPointTiltPageTurn::TILT_INVERTED ? -gx : gx;
      break;
    case CrossPointOrientation::INVERTED:
      tiltAxis = mode == CrossPointTiltPageTurn::TILT_INVERTED ? gx : -gx;
      break;
    case CrossPointOrientation::LANDSCAPE_CW:
      tiltAxis = mode == CrossPointTiltPageTurn::TILT_INVERTED ? gy : -gy;
      break;
    case CrossPointOrientation::LANDSCAPE_CCW:
      tiltAxis = mode == CrossPointTiltPageTurn::TILT_INVERTED ? -gy : gy;
      break;
    default:
      tiltAxis = gx;
      break;
  }

  if (_inTilt) {
    // Wait for device to return to neutral before allowing next trigger
    if (fabsf(tiltAxis) < NEUTRAL_RATE_DPS) {
      _inTilt = false;
    }
  } else {
    // Check for new tilt gesture (with cooldown)
    if ((now - _lastTiltMs) >= COOLDOWN_MS) {
      if (tiltAxis > RATE_THRESHOLD_DPS) {
        _tiltForwardEvent = true;
        _hadActivity = true;
        _inTilt = true;
        _lastTiltMs = now;
        LOG_INF("GYR", "Forward Trigger=(%.1f) dps", tiltAxis);
      } else if (tiltAxis < -RATE_THRESHOLD_DPS) {
        _tiltBackEvent = true;
        _hadActivity = true;
        _inTilt = true;
        _lastTiltMs = now;
        LOG_INF("GYR", "Backward Trigger=(%.1f) dps", tiltAxis);
      }
    }
  }
}

bool HalTiltSensor::wasTiltedForward() {
  const bool val = _tiltForwardEvent;
  _tiltForwardEvent = false;
  return val;
}

bool HalTiltSensor::wasTiltedBack() {
  const bool val = _tiltBackEvent;
  _tiltBackEvent = false;
  return val;
}

bool HalTiltSensor::hadActivity() {
  const bool val = _hadActivity;
  _hadActivity = false;
  return val;
}

void HalTiltSensor::clearPendingEvents() {
  _tiltForwardEvent = false;
  _tiltBackEvent = false;
  _hadActivity = false;
  // Intentionally preserve _inTilt so a held tilt doesn't retrigger on next poll
}
