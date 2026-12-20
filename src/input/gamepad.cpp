#include "input/gamepad.hpp"

#include "common.hpp"

#if defined(VRP_HAS_SDL2)
#include <SDL.h>
#endif

namespace vrp {

namespace {
constexpr auto kStartLongPress = std::chrono::milliseconds(700);
}

GamepadInput::GamepadInput() {
#if defined(VRP_HAS_SDL2)
  available_ = true;
#else
  available_ = false;
#endif
}

GamepadInput::~GamepadInput() { close(); }

void GamepadInput::close() {
#if defined(VRP_HAS_SDL2)
  if (controller_) {
    SDL_GameControllerClose(static_cast<SDL_GameController*>(controller_));
    controller_ = nullptr;
  }
  device_index_ = -1;
  if (sdl_ready_) {
    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
    sdl_ready_ = false;
  }
#endif
}

bool GamepadInput::ensure_open() {
#if !defined(VRP_HAS_SDL2)
  return false;
#else
  if (!available_) return false;
  if (!sdl_ready_) {
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
      VRP_ERR("SDL_InitSubSystem(GAMECONTROLLER): %s", SDL_GetError());
      available_ = false;
      return false;
    }
    SDL_GameControllerEventState(SDL_ENABLE);
    sdl_ready_ = true;
  }

  SDL_PumpEvents();
  SDL_JoystickUpdate();

  if (controller_) {
    auto* gc = static_cast<SDL_GameController*>(controller_);
    if (SDL_GameControllerGetAttached(gc)) return true;
    SDL_GameControllerClose(gc);
    controller_ = nullptr;
    device_index_ = -1;
  }

  const int n = SDL_NumJoysticks();
  for (int i = 0; i < n; ++i) {
    if (!SDL_IsGameController(i)) continue;
    SDL_GameController* gc = SDL_GameControllerOpen(i);
    if (!gc) continue;
    controller_ = gc;
    device_index_ = i;
    const char* name = SDL_GameControllerName(gc);
    VRP_LOG("Gamepad opened: %s (index %d)", name ? name : "(unnamed)", i);
    return true;
  }
  return false;
#endif
}

std::vector<std::string> GamepadInput::list_names() {
  std::vector<std::string> out;
#if defined(VRP_HAS_SDL2)
  if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) return out;
  const int n = SDL_NumJoysticks();
  for (int i = 0; i < n; ++i) {
    if (!SDL_IsGameController(i)) continue;
    const char* name = SDL_GameControllerNameForIndex(i);
    out.push_back(name ? name : "Game Controller");
  }
  SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
#endif
  return out;
}

GamepadInput::State GamepadInput::poll() {
  State st;
#if !defined(VRP_HAS_SDL2)
  return st;
#else
  if (!ensure_open()) return st;
  auto* gc = static_cast<SDL_GameController*>(controller_);
  st.present = true;
  if (const char* name = SDL_GameControllerName(gc)) st.name = name;

  auto axis = [&](SDL_GameControllerAxis a) -> float {
    const Sint16 v = SDL_GameControllerGetAxis(gc, a);
    constexpr float dead = 8000.f;
    if (v > -dead && v < dead) return 0.f;
    return static_cast<float>(v) / 32767.f;
  };

  float sx = axis(SDL_CONTROLLER_AXIS_LEFTX);
  float sy = -axis(SDL_CONTROLLER_AXIS_LEFTY);
  if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_LEFT)) sx = -1.f;
  if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) sx = 1.f;
  if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_UP)) sy = 1.f;
  if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_DOWN)) sy = -1.f;
  st.stick_x = sx;
  st.stick_y = sy;

  auto edge = [](bool now, bool& prev) {
    const bool e = now && !prev;
    prev = now;
    return e;
  };

  const bool a = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_A) != 0;  // ✕
  const bool b = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_B) != 0;  // ○
  const bool start = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_START) != 0;
  const bool guide = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_GUIDE) != 0;  // PS
  const bool rb = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) != 0;  // R1
  const bool r3 = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_RIGHTSTICK) != 0;
  const float r2 = axis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT);

  // R2 = confirm; ✕ = FSR; ○ = distance; R1 = playback; stick = seek; PS = menu
  const bool trigger = r2 > 0.55f;
  st.confirm = edge(trigger, prev_trigger_);
  st.confirm_held = trigger;
  st.cross_pressed = edge(a, prev_cross_);
  st.circle_pressed = edge(b, prev_circle_);
  st.grip_held = rb;
  st.grip_pressed = edge(rb, prev_grip_);
  st.recenter = edge(r3, prev_r3_);
  const auto now = std::chrono::steady_clock::now();

  const bool menu_btn = start || guide;
  if (menu_btn) {
    if (!start_down_) {
      start_down_ = true;
      start_long_fired_ = false;
      start_down_at_ = now;
    } else if (!start_long_fired_ && start && now - start_down_at_ >= kStartLongPress) {
      st.recenter = true;
      start_long_fired_ = true;
    }
  } else if (start_down_) {
    if (!start_long_fired_) st.menu_toggle = true;
    start_down_ = false;
    start_long_fired_ = false;
  }

  return st;
#endif
}

}  // namespace vrp
