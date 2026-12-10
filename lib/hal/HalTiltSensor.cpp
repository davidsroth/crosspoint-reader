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

bool HalTiltSensor::wake() {
  if (!_available) {
    return false;
  }

  if (!_sdkImu.wake()) {
    LOG_ERR("GYR", "IMU wake failed");
    return false;
  }

  _lastPollMs = millis();
  _lastTiltMs = millis();
  _wakeMs = millis();
  _isAwake = true;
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
  return true;
}

void HalTiltSensor::update(const uint8_t mode, const uint8_t orientation, const bool inReader) {
  if (!_available) {
    return;
  }

  const bool wantTilt = (mode != CrossPointTiltPageTurn::TILT_OFF) && inReader;
  const bool wantAutoRotate = _autoRotateEnabled && inReader;
  const bool wantAwake = wantTilt || wantAutoRotate;

  // State machine: wake up or sleep based on whether reader needs IMU
  if (wantAwake && !_isAwake) {
    _isAwake = wake();
    _candidateOrientation = 0xFF;
    _candidateSinceMs = 0;
    return;
  } else if (!wantAwake && _isAwake) {
    _isAwake = !deepSleep();
    _candidateOrientation = 0xFF;
    _candidateSinceMs = 0;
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

  const unsigned long pollInterval = wantTilt ? POLL_INTERVAL_MS : AUTO_ROTATE_POLL_MS;
  if ((now - _lastPollMs) < pollInterval) {
    return;
  }
  _lastPollMs = now;

  Imu::Sample sample;
  if (!readSample(sample)) {
    return;
  }

  if (wantAutoRotate && (now - _lastAutoRotatePollMs) >= AUTO_ROTATE_POLL_MS) {
    _lastAutoRotatePollMs = now;
    const float ax = sample.ax;
    const float ay = sample.ay;
    const float az = sample.az;
    const float absX = fabsf(ax);
    const float absY = fabsf(ay);
    const float absZ = fabsf(az);

    if ((now - _lastAccelLogMs) >= 1500) {
      _lastAccelLogMs = now;
      LOG_INF("IMU", "accel ax=%.2f ay=%.2f az=%.2f orient=%u", ax, ay, az, orientation);
    }

    // Flat-table deadzone + clear dominant gravity axis with hysteresis.
    // On Picco's QMI8658: flat face-up has az ~= -0.98g; tilting Portrait top up gives ay > 0;
    // right-hand rule puts +X along Portrait left edge (up in LANDSCAPE_CW).
    uint8_t detected = 0xFF;
    constexpr float kFlatZMax = 0.90f;
    constexpr float kAxisMin = 0.36f;
    constexpr float kAxisRatio = 1.65f;
    if (absZ < kFlatZMax) {
      if (absY >= kAxisMin && absY >= absX * kAxisRatio) {
        detected = (ay > 0.0f) ? CrossPointOrientation::PORTRAIT : CrossPointOrientation::INVERTED;
      } else if (absX >= kAxisMin && absX >= absY * kAxisRatio) {
        detected = (ax > 0.0f) ? CrossPointOrientation::LANDSCAPE_CW : CrossPointOrientation::LANDSCAPE_CCW;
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
        _hadActivity = true;
        LOG_INF("IMU", "Auto-rotate -> %u (ax=%.2f ay=%.2f az=%.2f)", detected, ax, ay, az);
      }
    } else {
      _candidateOrientation = 0xFF;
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
