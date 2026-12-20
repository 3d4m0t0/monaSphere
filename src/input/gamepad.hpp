#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace vrp {

/** Desktop / USB / Bluetooth gamepad via SDL2 GameController. */
class GamepadInput {
 public:
  struct State {
    bool present = false;
    std::string name;
    float stick_x = 0.f;
    float stick_y = 0.f;  // +up
    bool confirm = false;  // A / R2 edge
    bool confirm_held = false;
    bool back = false;
    bool back_held = false;
    bool menu_toggle = false;  // Start/Guide short press
    bool recenter = false;     // R3 click, or Start long press
    bool seek_back = false;
    bool seek_forward = false;
    bool seek_scrubbing = false;
    bool grip_held = false;      // R1 held
    bool grip_pressed = false;   // R1 edge — playback
    bool circle_pressed = false; // ○ edge — distance
    bool cross_pressed = false;  // ✕ edge — FSR
  };

  GamepadInput();
  ~GamepadInput();

  GamepadInput(const GamepadInput&) = delete;
  GamepadInput& operator=(const GamepadInput&) = delete;

  bool available() const { return available_; }
  bool ensure_open();
  void close();
  State poll();

  static std::vector<std::string> list_names();

 private:
  bool available_ = false;
  bool sdl_ready_ = false;
  int device_index_ = -1;
  void* controller_ = nullptr;
  bool prev_trigger_ = false;
  bool prev_cross_ = false;
  bool prev_circle_ = false;
  bool prev_grip_ = false;
  bool prev_r3_ = false;
  bool start_down_ = false;
  bool start_long_fired_ = false;
  std::chrono::steady_clock::time_point start_down_at_{};
};

}  // namespace vrp
