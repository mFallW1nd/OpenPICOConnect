// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace openpico::vr {

struct Vec3 {
  float x = 0.0F;
  float y = 0.0F;
  float z = 0.0F;

  friend constexpr bool operator==(const Vec3&, const Vec3&) noexcept = default;
};

[[nodiscard]] inline bool IsFinite(const Vec3& v) noexcept {
  return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

[[nodiscard]] constexpr Vec3 operator+(const Vec3& a, const Vec3& b) noexcept {
  return {a.x + b.x, a.y + b.y, a.z + b.z};
}

[[nodiscard]] constexpr Vec3 operator-(const Vec3& a, const Vec3& b) noexcept {
  return {a.x - b.x, a.y - b.y, a.z - b.z};
}

[[nodiscard]] constexpr Vec3 operator*(const Vec3& v, float s) noexcept {
  return {v.x * s, v.y * s, v.z * s};
}

[[nodiscard]] constexpr Vec3 operator*(float s, const Vec3& v) noexcept { return v * s; }

[[nodiscard]] constexpr float Dot(const Vec3& a, const Vec3& b) noexcept {
  return a.x * b.x + a.y * b.y + a.z * b.z;
}

[[nodiscard]] constexpr Vec3 Cross(const Vec3& a, const Vec3& b) noexcept {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

[[nodiscard]] constexpr float LengthSquared(const Vec3& v) noexcept { return Dot(v, v); }

[[nodiscard]] inline float Length(const Vec3& v) noexcept { return std::sqrt(LengthSquared(v)); }

[[nodiscard]] inline Vec3 NormalizeOr(const Vec3& v, const Vec3& fallback) noexcept {
  if (!IsFinite(v)) {
    return fallback;
  }
  const float len_sq = LengthSquared(v);
  if (len_sq <= 1.0e-12F) {
    return fallback;
  }
  const float inv_len = 1.0F / std::sqrt(len_sq);
  return {v.x * inv_len, v.y * inv_len, v.z * inv_len};
}

[[nodiscard]] constexpr Vec3 Lerp(const Vec3& a, const Vec3& b, float t) noexcept {
  const float u = 1.0F - t;
  return {a.x * u + b.x * t, a.y * u + b.y * t, a.z * u + b.z * t};
}

struct Quaternion {
  float x = 0.0F;
  float y = 0.0F;
  float z = 0.0F;
  float w = 1.0F;

  [[nodiscard]] static constexpr Quaternion Identity() noexcept {
    return {0.0F, 0.0F, 0.0F, 1.0F};
  }

  friend constexpr bool operator==(const Quaternion&, const Quaternion&) noexcept = default;
};

[[nodiscard]] inline bool IsFinite(const Quaternion& q) noexcept {
  return std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z) && std::isfinite(q.w);
}

[[nodiscard]] constexpr float Dot(const Quaternion& a, const Quaternion& b) noexcept {
  return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
}

[[nodiscard]] constexpr Quaternion Conjugate(const Quaternion& q) noexcept {
  return {-q.x, -q.y, -q.z, q.w};
}

[[nodiscard]] constexpr Quaternion Negate(const Quaternion& q) noexcept {
  return {-q.x, -q.y, -q.z, -q.w};
}

[[nodiscard]] constexpr Quaternion Multiply(const Quaternion& a, const Quaternion& b) noexcept {
  return {
      a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
      a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
      a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
      a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
  };
}

[[nodiscard]] inline Quaternion NormalizeOrIdentity(const Quaternion& q) noexcept {
  if (!IsFinite(q)) {
    return Quaternion::Identity();
  }
  const float len_sq = Dot(q, q);
  if (len_sq <= 1.0e-12F) {
    return Quaternion::Identity();
  }
  const float inv_len = 1.0F / std::sqrt(len_sq);
  return {q.x * inv_len, q.y * inv_len, q.z * inv_len, q.w * inv_len};
}

[[nodiscard]] inline Vec3 RotateVec3(const Quaternion& q_in, const Vec3& v) noexcept {
  const Quaternion q = NormalizeOrIdentity(q_in);
  const Vec3 qv{q.x, q.y, q.z};
  const Vec3 t = Cross(qv, v) * 2.0F;
  return v + (t * q.w) + Cross(qv, t);
}

// Shortest-path normalized linear interpolation with antipodal hemisphere alignment.
[[nodiscard]] inline Quaternion Nlerp(const Quaternion& a_in, const Quaternion& b_in,
                                      float t) noexcept {
  const Quaternion a = NormalizeOrIdentity(a_in);
  Quaternion b = NormalizeOrIdentity(b_in);
  if (Dot(a, b) < 0.0F) {
    b = Negate(b);
  }
  const float alpha = std::clamp(t, 0.0F, 1.0F);
  const float inv_alpha = 1.0F - alpha;
  return NormalizeOrIdentity({
      a.x * inv_alpha + b.x * alpha,
      a.y * inv_alpha + b.y * alpha,
      a.z * inv_alpha + b.z * alpha,
      a.w * inv_alpha + b.w * alpha,
  });
}

// Shortest-path spherical linear interpolation with antipodal alignment and NLERP near-parallel
// fallback for numerical stability.
[[nodiscard]] inline Quaternion Slerp(const Quaternion& a_in, const Quaternion& b_in,
                                      float t) noexcept {
  const Quaternion a = NormalizeOrIdentity(a_in);
  Quaternion b = NormalizeOrIdentity(b_in);
  float cos_theta = Dot(a, b);
  if (cos_theta < 0.0F) {
    b = Negate(b);
    cos_theta = -cos_theta;
  }
  const float alpha = std::clamp(t, 0.0F, 1.0F);
  if (cos_theta > 0.9995F) {
    return Nlerp(a, b, alpha);
  }
  cos_theta = std::clamp(cos_theta, -1.0F, 1.0F);
  const float theta = std::acos(cos_theta);
  const float sin_theta = std::sin(theta);
  if (sin_theta <= 1.0e-6F) {
    return Nlerp(a, b, alpha);
  }
  const float w0 = std::sin((1.0F - alpha) * theta) / sin_theta;
  const float w1 = std::sin(alpha * theta) / sin_theta;
  return NormalizeOrIdentity({
      a.x * w0 + b.x * w1,
      a.y * w0 + b.y * w1,
      a.z * w0 + b.z * w1,
      a.w * w0 + b.w * w1,
  });
}

// Shortest-arc geodesic angle in radians [0, pi] between two unit orientations.
[[nodiscard]] inline float AngularDistanceRad(const Quaternion& a_in,
                                              const Quaternion& b_in) noexcept {
  const Quaternion a = NormalizeOrIdentity(a_in);
  Quaternion b = NormalizeOrIdentity(b_in);
  if (Dot(a, b) < 0.0F) {
    b = Negate(b);
  }
  const Quaternion delta = Multiply(b, Conjugate(a));
  const float v_norm = std::sqrt(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
  return 2.0F * std::atan2(v_norm, std::fabs(delta.w));
}

struct Pose {
  Quaternion orientation{};
  Vec3 position{};

  friend constexpr bool operator==(const Pose&, const Pose&) noexcept = default;
};

[[nodiscard]] inline bool IsFinite(const Pose& p) noexcept {
  return IsFinite(p.orientation) && IsFinite(p.position);
}

// Parameters for the adaptive One Euro filter (Casiez et al., CHI 2012).
struct OneEuroParams {
  float min_cutoff = 1.0F;  // Minimum cutoff frequency (Hz) when stationary (> 0)
  float beta = 0.0F;        // Speed coefficient (>= 0) increasing cutoff with velocity
  float d_cutoff = 1.0F;    // Cutoff frequency (Hz) for derivative low-pass filter (> 0)
  float min_dt = 1.0e-5F;   // Minimum dt floor (seconds) preventing division blow-up
  float max_dt = 0.5F;      // Maximum dt gap (seconds) above which filter snaps to new sample

  [[nodiscard]] OneEuroParams Sanitized() const noexcept {
    OneEuroParams out = *this;
    if (!std::isfinite(out.min_cutoff) || out.min_cutoff <= 0.0F) {
      out.min_cutoff = 1.0F;
    } else {
      out.min_cutoff = std::clamp(out.min_cutoff, 1.0e-3F, 1.0e4F);
    }
    if (!std::isfinite(out.beta) || out.beta < 0.0F) {
      out.beta = 0.0F;
    } else {
      out.beta = std::min(out.beta, 1.0e4F);
    }
    if (!std::isfinite(out.d_cutoff) || out.d_cutoff <= 0.0F) {
      out.d_cutoff = 1.0F;
    } else {
      out.d_cutoff = std::clamp(out.d_cutoff, 1.0e-3F, 1.0e4F);
    }
    if (!std::isfinite(out.min_dt) || out.min_dt <= 0.0F) {
      out.min_dt = 1.0e-5F;
    } else {
      out.min_dt = std::clamp(out.min_dt, 1.0e-6F, 0.1F);
    }
    if (!std::isfinite(out.max_dt) || out.max_dt < out.min_dt) {
      out.max_dt = std::max(0.5F, out.min_dt);
    } else {
      out.max_dt = std::clamp(out.max_dt, out.min_dt, 10.0F);
    }
    return out;
  }
};

// Smoothing factor alpha = 1 / (1 + tau / dt), tau = 1 / (2 * pi * cutoff_hz).
[[nodiscard]] inline float ComputeOneEuroAlpha(float cutoff_hz, float dt_sec) noexcept {
  constexpr float kTwoPi = 6.28318530717958647692F;
  if (!std::isfinite(cutoff_hz) || !std::isfinite(dt_sec) || cutoff_hz <= 0.0F || dt_sec <= 0.0F) {
    return 1.0F;
  }
  const float r = kTwoPi * cutoff_hz * dt_sec;
  return std::clamp(r / (1.0F + r), 0.0F, 1.0F);
}

// Adaptive One Euro filter for scalar floats (Casiez et al., 2012).
class OneEuroFilter {
 public:
  OneEuroFilter() noexcept = default;
  explicit OneEuroFilter(const OneEuroParams& params) noexcept : params_(params.Sanitized()) {}

  void SetParams(const OneEuroParams& params) noexcept { params_ = params.Sanitized(); }
  [[nodiscard]] const OneEuroParams& Params() const noexcept { return params_; }
  [[nodiscard]] bool IsInitialized() const noexcept { return initialized_; }
  [[nodiscard]] float LastValue() const noexcept { return x_prev_; }

  void Reset() noexcept {
    initialized_ = false;
    has_timestamp_ = false;
    x_prev_ = 0.0F;
    dx_prev_ = 0.0F;
    last_timestamp_sec_ = 0.0;
  }

  [[nodiscard]] float Filter(float value, float dt_sec) noexcept {
    if (!std::isfinite(value)) {
      return initialized_ ? x_prev_ : 0.0F;
    }
    if (!initialized_ || !std::isfinite(dt_sec) || dt_sec > params_.max_dt) {
      initialized_ = true;
      x_prev_ = value;
      dx_prev_ = 0.0F;
      return value;
    }
    if (dt_sec <= 0.0F) {
      return x_prev_;
    }

    const float dt = std::max(dt_sec, params_.min_dt);
    const float dx = (value - x_prev_) / dt;
    const float a_d = ComputeOneEuroAlpha(params_.d_cutoff, dt);
    const float dx_hat = a_d * dx + (1.0F - a_d) * dx_prev_;

    const float cutoff = params_.min_cutoff + params_.beta * std::fabs(dx_hat);
    const float a = ComputeOneEuroAlpha(cutoff, dt);
    const float x_hat = a * value + (1.0F - a) * x_prev_;

    x_prev_ = x_hat;
    dx_prev_ = dx_hat;
    return x_hat;
  }

  [[nodiscard]] float FilterWithTimestamp(float value, double timestamp_sec) noexcept {
    if (!std::isfinite(timestamp_sec)) {
      return Filter(value, params_.max_dt + 1.0F);
    }
    if (!has_timestamp_) {
      has_timestamp_ = true;
      last_timestamp_sec_ = timestamp_sec;
      return Filter(value, params_.max_dt + 1.0F);
    }
    const double delta = timestamp_sec - last_timestamp_sec_;
    if (delta <= 0.0) {
      return initialized_ ? x_prev_ : Filter(value, params_.max_dt + 1.0F);
    }
    last_timestamp_sec_ = timestamp_sec;
    return Filter(value, static_cast<float>(delta));
  }

 private:
  OneEuroParams params_{};
  bool initialized_ = false;
  bool has_timestamp_ = false;
  float x_prev_ = 0.0F;
  float dx_prev_ = 0.0F;
  double last_timestamp_sec_ = 0.0;
};

// Isotropic 3D One Euro filter using Euclidean filtered velocity magnitude so adaptive cutoff
// remains rotation-invariant across X/Y/Z axes.
class OneEuroFilterVec3 {
 public:
  OneEuroFilterVec3() noexcept = default;
  explicit OneEuroFilterVec3(const OneEuroParams& params) noexcept
      : params_(params.Sanitized()) {}

  void SetParams(const OneEuroParams& params) noexcept { params_ = params.Sanitized(); }
  [[nodiscard]] const OneEuroParams& Params() const noexcept { return params_; }
  [[nodiscard]] bool IsInitialized() const noexcept { return initialized_; }
  [[nodiscard]] const Vec3& LastValue() const noexcept { return x_prev_; }

  void Reset() noexcept {
    initialized_ = false;
    x_prev_ = {};
    dx_prev_ = {};
  }

  [[nodiscard]] Vec3 Filter(const Vec3& value, float dt_sec) noexcept {
    if (!IsFinite(value)) {
      return initialized_ ? x_prev_ : Vec3{};
    }
    if (!initialized_ || !std::isfinite(dt_sec) || dt_sec > params_.max_dt) {
      initialized_ = true;
      x_prev_ = value;
      dx_prev_ = {};
      return value;
    }
    if (dt_sec <= 0.0F) {
      return x_prev_;
    }

    const float dt = std::max(dt_sec, params_.min_dt);
    const Vec3 dx = (value - x_prev_) * (1.0F / dt);
    const float a_d = ComputeOneEuroAlpha(params_.d_cutoff, dt);
    const Vec3 dx_hat = Lerp(dx_prev_, dx, a_d);

    const float speed = Length(dx_hat);
    const float cutoff = params_.min_cutoff + params_.beta * speed;
    const float a = ComputeOneEuroAlpha(cutoff, dt);
    const Vec3 x_hat = Lerp(x_prev_, value, a);

    x_prev_ = x_hat;
    dx_prev_ = dx_hat;
    return x_hat;
  }

 private:
  OneEuroParams params_{};
  bool initialized_ = false;
  Vec3 x_prev_{};
  Vec3 dx_prev_{};
};

// Adaptive One Euro filter for unit Quaternions with antipodal sign alignment and SLERP/NLERP
// interpolation driven by filtered geodesic angular speed (rad/s).
class OneEuroFilterQuaternion {
 public:
  OneEuroFilterQuaternion() noexcept = default;
  explicit OneEuroFilterQuaternion(const OneEuroParams& params, bool use_slerp = true) noexcept
      : params_(params.Sanitized()), use_slerp_(use_slerp) {}

  void SetParams(const OneEuroParams& params) noexcept { params_ = params.Sanitized(); }
  void SetUseSlerp(bool use_slerp) noexcept { use_slerp_ = use_slerp; }
  [[nodiscard]] const OneEuroParams& Params() const noexcept { return params_; }
  [[nodiscard]] bool UseSlerp() const noexcept { return use_slerp_; }
  [[nodiscard]] bool IsInitialized() const noexcept { return initialized_; }
  [[nodiscard]] const Quaternion& LastValue() const noexcept { return q_prev_; }

  void Reset() noexcept {
    initialized_ = false;
    q_prev_ = Quaternion::Identity();
    omega_prev_ = 0.0F;
  }

  [[nodiscard]] Quaternion Filter(const Quaternion& raw_value, float dt_sec) noexcept {
    if (!IsFinite(raw_value) || Dot(raw_value, raw_value) <= 1.0e-12F) {
      return initialized_ ? q_prev_ : Quaternion::Identity();
    }
    Quaternion value = NormalizeOrIdentity(raw_value);
    if (!initialized_ || !std::isfinite(dt_sec) || dt_sec > params_.max_dt) {
      initialized_ = true;
      q_prev_ = value;
      omega_prev_ = 0.0F;
      return value;
    }
    if (dt_sec <= 0.0F) {
      return q_prev_;
    }

    // Antipodal hemisphere alignment so q and q_prev_ always take the shortest geodesic arc.
    if (Dot(value, q_prev_) < 0.0F) {
      value = Negate(value);
    }

    const float dt = std::max(dt_sec, params_.min_dt);
    const float angle_rad = AngularDistanceRad(q_prev_, value);
    const float omega = angle_rad / dt;

    const float a_d = ComputeOneEuroAlpha(params_.d_cutoff, dt);
    const float omega_hat = a_d * omega + (1.0F - a_d) * omega_prev_;

    const float cutoff = params_.min_cutoff + params_.beta * std::fabs(omega_hat);
    const float a = ComputeOneEuroAlpha(cutoff, dt);
    const Quaternion q_hat =
        use_slerp_ ? Slerp(q_prev_, value, a) : Nlerp(q_prev_, value, a);

    q_prev_ = q_hat;
    omega_prev_ = omega_hat;
    return q_hat;
  }

 private:
  OneEuroParams params_{};
  bool use_slerp_ = true;
  bool initialized_ = false;
  Quaternion q_prev_ = Quaternion::Identity();
  float omega_prev_ = 0.0F;
};

class OneEuroFilterPose {
 public:
  OneEuroFilterPose() noexcept = default;
  explicit OneEuroFilterPose(const OneEuroParams& pos_params,
                             const OneEuroParams& rot_params = {}, bool use_slerp = true) noexcept
      : pos_filter_(pos_params), rot_filter_(rot_params, use_slerp) {}

  void SetParams(const OneEuroParams& pos_params, const OneEuroParams& rot_params) noexcept {
    pos_filter_.SetParams(pos_params);
    rot_filter_.SetParams(rot_params);
  }

  void Reset() noexcept {
    pos_filter_.Reset();
    rot_filter_.Reset();
  }

  [[nodiscard]] bool IsInitialized() const noexcept {
    return pos_filter_.IsInitialized() && rot_filter_.IsInitialized();
  }

  [[nodiscard]] Pose Filter(const Pose& pose, float dt_sec) noexcept {
    return {rot_filter_.Filter(pose.orientation, dt_sec),
            pos_filter_.Filter(pose.position, dt_sec)};
  }

 private:
  OneEuroFilterVec3 pos_filter_;
  OneEuroFilterQuaternion rot_filter_;
};

}  // namespace openpico::vr
