#pragma once

#include <openxr/openxr.h>

#include <cmath>
#include <cstdint>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace vrp {

/** vkQuakeVR-style pitch offset (degrees) applied when synthesizing a 3DoF aim. */
inline constexpr float kControllerGunAngleDeg = 32.f;

inline XrQuaternionf quat_conj(const XrQuaternionf& q) { return {-q.x, -q.y, -q.z, q.w}; }

inline XrQuaternionf quat_mul(const XrQuaternionf& a, const XrQuaternionf& b) {
  return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
          a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
          a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
          a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

inline XrQuaternionf quat_from_axis_angle(float ax, float ay, float az, float radians) {
  const float half = radians * 0.5f;
  const float s = std::sin(half);
  const float len = std::sqrt(ax * ax + ay * ay + az * az);
  if (len < 1e-8f) return {0.f, 0.f, 0.f, 1.f};
  const float inv = s / len;
  return {ax * inv, ay * inv, az * inv, std::cos(half)};
}

inline XrVector3f quat_rotate(const XrQuaternionf& q, const XrVector3f& v) {
  // t = 2 * cross(q.xyz, v); v' = v + q.w * t + cross(q.xyz, t)
  const XrVector3f u{q.x, q.y, q.z};
  const XrVector3f t{2.f * (u.y * v.z - u.z * v.y), 2.f * (u.z * v.x - u.x * v.z),
                     2.f * (u.x * v.y - u.y * v.x)};
  return {v.x + q.w * t.x + (u.y * t.z - u.z * t.y),
          v.y + q.w * t.y + (u.z * t.x - u.x * t.z),
          v.z + q.w * t.z + (u.x * t.y - u.y * t.x)};
}

inline XrVector3f aim_forward(const XrQuaternionf& q) {
  return quat_rotate(q, XrVector3f{0.f, 0.f, -1.f});
}

inline XrVector3f vec_sub(const XrVector3f& a, const XrVector3f& b) {
  return {a.x - b.x, a.y - b.y, a.z - b.z};
}
inline XrVector3f vec_add(const XrVector3f& a, const XrVector3f& b) {
  return {a.x + b.x, a.y + b.y, a.z + b.z};
}
inline XrVector3f vec_scale(const XrVector3f& v, float s) { return {v.x * s, v.y * s, v.z * s}; }

inline XrPosef pose_identity() {
  XrPosef p{};
  p.orientation.w = 1.f;
  return p;
}

inline XrPosef pose_inverse(const XrPosef& p) {
  XrPosef out{};
  out.orientation = quat_conj(p.orientation);
  const XrVector3f rp = quat_rotate(out.orientation, p.position);
  out.position = {-rp.x, -rp.y, -rp.z};
  return out;
}

inline XrPosef pose_mul(const XrPosef& a, const XrPosef& b) {
  XrPosef out{};
  out.orientation = quat_mul(a.orientation, b.orientation);
  out.position = vec_add(a.position, quat_rotate(a.orientation, b.position));
  return out;
}

/** Grab: keep the screen pose relative to the controller at grab start. */
inline XrPosef grab_follow(const XrPosef& ctrl_now, const XrPosef& ctrl_start, const XrPosef& screen_start) {
  return pose_mul(ctrl_now, pose_mul(pose_inverse(ctrl_start), screen_start));
}

/**
 * When the runtime reports orientation-only tracking (Daydream / Monado 3DoF),
 * hang the controller off the head with a simple arm model and apply vkQuakeVR's
 * gunangle pitch so aiming at the HUD feels natural.
 */
inline XrPosef synthesize_3dof_aim(const XrPosef& head, const XrQuaternionf& ctrl_orient, bool left_hand) {
  const float side = left_hand ? -0.22f : 0.22f;
  const XrVector3f local{side, -0.32f, -0.38f};
  const XrVector3f world = quat_rotate(head.orientation, local);

  XrPosef out{};
  out.position.x = head.position.x + world.x;
  out.position.y = head.position.y + world.y;
  out.position.z = head.position.z + world.z;

  const float rad = kControllerGunAngleDeg * static_cast<float>(M_PI) / 180.f;
  // Local +X pitch (controller frame), matching vkQuakeVR gunangle usage.
  out.orientation = quat_mul(ctrl_orient, quat_from_axis_angle(1.f, 0.f, 0.f, rad));
  return out;
}

struct HudPlaneLayout {
  float half_w = 0.55f;   // SceneRenderer set_hud_layout half-width param
  float distance = 1.5f;  // meters in front of origin (−Z)
  float aspect = 720.f / 1280.f;
  float y = 0.f;          // SceneRenderer set_hud_layout y offset, meters up
};

/**
 * Ray vs HUD plane. Matches SceneRenderer::draw_view HUD transform:
 * mesh base half-size is (16/9, 1); scaled by (half_w, half_w*aspect).
 */
inline bool ray_intersect_hud(const XrPosef& aim, const HudPlaneLayout& hud, float& out_u,
                              float& out_v, float& out_hit_dist, XrVector3f& out_hit) {
  constexpr float kMeshHalfW = 16.f / 9.f;
  const float half_x = kMeshHalfW * hud.half_w;
  const float half_y = hud.half_w * hud.aspect;
  const float plane_z = -hud.distance;

  const XrVector3f origin = aim.position;
  const XrVector3f dir = aim_forward(aim.orientation);
  if (std::fabs(dir.z) < 1e-6f) return false;

  const float t = (plane_z - origin.z) / dir.z;
  if (t < 0.05f || t > 8.f) return false;

  const float x = origin.x + dir.x * t;
  const float y = origin.y + dir.y * t;
  const float local_y = y - hud.y;
  if (std::fabs(x) > half_x || std::fabs(local_y) > half_y) return false;

  out_u = 0.5f * (x / half_x + 1.f);
  out_v = 0.5f * (1.f - local_y / half_y);  // mesh: y=+half → v=0
  out_hit_dist = t;
  out_hit = {x, y, plane_z};
  return true;
}

inline bool ray_intersect_sphere(const XrPosef& aim, const XrVector3f& center, float radius,
                                 float& out_hit_dist, XrVector3f& out_hit) {
  if (radius < 0.2f) return false;
  const XrVector3f origin = aim.position;
  const XrVector3f dir = aim_forward(aim.orientation);
  const XrVector3f oc = vec_sub(origin, center);
  const float b = oc.x * dir.x + oc.y * dir.y + oc.z * dir.z;
  const float c = oc.x * oc.x + oc.y * oc.y + oc.z * oc.z - radius * radius;
  const float disc = b * b - c;
  if (disc < 0.f) return false;
  const float s = std::sqrt(disc);
  float t = -b - s;
  if (t < 0.05f) t = -b + s;
  if (t < 0.05f || t > 40.f) return false;
  out_hit_dist = t;
  out_hit = vec_add(origin, vec_scale(dir, t));
  return true;
}

struct ControllerAimState {
  bool active = false;
  bool synthesized_3dof = false;  // position came from arm model
  XrPosef pose{};
  bool hud_hit = false;     // hit HUD or VR screen (laser length + cursor)
  bool screen_hit = false;  // VR sphere / screen, not HUD
  float hud_u = 0.f;
  float hud_v = 0.f;
  float hit_dist = 0.f;
  XrVector3f hit{};
};

}  // namespace vrp
