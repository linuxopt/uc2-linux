#include "input/input.h"

#include "cpu/time.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <toml++/toml.hpp>
#include <vector>

namespace uc2rt::input {
namespace {

// One Xbox input a key or mouse button can drive.
enum Target { T_FWD, T_BACK, T_LEFT, T_RIGHT, T_RT, T_LT, T_A, T_B, T_X, T_Y, T_BLACK, T_WHITE, T_LCLICK, T_RCLICK,
              T_DUP, T_DDOWN, T_DLEFT, T_DRIGHT, T_START, T_BACKBTN, T_WNEXT, T_WPREV, T_COUNT };

struct Input {
  const char *key;
  const char *def;
};
// The launcher's Controls tab: setting names and defaults (ControlsTab.qml).
constexpr Input INPUTS[T_COUNT] = {
    {"move_forward", "W"},        {"move_back", "S"},          {"move_left", "A"},     {"move_right", "D"},
    {"trigger_right", "Mouse Left"}, {"trigger_left", "Mouse Right"}, {"button_a", "Space"},
    {"button_b", "Left Ctrl"},    {"button_x", "E"},           {"button_y", "Q"},      {"button_black", "R"},
    {"button_white", "F"},        {"stick_left_click", "Left Shift"}, {"stick_right_click", "Mouse Middle"},
    {"dpad_up", "1"},             {"dpad_down", "2"},          {"dpad_left", "3"},     {"dpad_right", "4"},
    {"start", "Escape"},          {"back", "Tab"},             {"weapon_next", "Wheel Up"},
    {"weapon_prev", "Wheel Down"}};

struct Settings {
  bool keyboard_player1 = false;
  double sens_x = 8.0, sens_y = 8.0;  // degrees per 100 counts
  bool invert_y = false;
  double deadzone_left = 0.15, deadzone_right = 0.15;
  // [controls] response_curve: the stick's travel (past the dead zone) to
  // its output, out = in ^ curve: original 1, smooth 1.5, exponential 2
  // (finer aim near the centre, full speed at the edge).
  double curve = 1.0;
  bool vibration = true;
  Binding bind[T_COUNT];
};

std::mutex &g_mu = *new std::mutex;
Settings g_set;
SDL_Gamepad *g_pads[4] = {};
Pad g_pad_state[4];             // controllers, by controller slot
bool g_keys[SDL_SCANCODE_COUNT] = {};
bool g_mouse[8] = {};
double g_mouse_dx = 0, g_mouse_dy = 0;  // counts since the game last read port 0
int g_wheel_up = 0, g_wheel_down = 0;   // reads left to hold the wheel "button"
std::chrono::steady_clock::time_point g_last_read = std::chrono::steady_clock::now();
bool g_ready = false;

std::string settings_path() {
  const char *x = std::getenv("XDG_CONFIG_HOME");
  std::string base = x && *x ? x : std::string(std::getenv("HOME") ? std::getenv("HOME") : ".") + "/.config";
  return base + "/uc2-native/settings.toml";
}

void load_settings() {
  Settings s;
  toml::table t;
  try {
    t = toml::parse_file(settings_path());
  } catch (const std::exception &) {
    // No settings yet: the defaults.
  }
  const auto c = t["controls"];
  // Default: controller 1 is player 1 (the keyboard and mouse are merged
  // into player 1 either way, so they still work without a controller).
  s.keyboard_player1 = c["player1_device"].value_or(std::string("controller1")) == "keyboard_mouse";
  s.sens_x = c["sensitivity_x"].value_or(8.0);
  s.sens_y = c["sensitivity_y"].value_or(8.0);
  s.invert_y = c["invert_y"].value_or(false);
  s.deadzone_left = c["deadzone_left"].value_or(15.0) / 100.0;
  s.deadzone_right = c["deadzone_right"].value_or(15.0) / 100.0;
  s.vibration = c["vibration"].value_or(true);
  const std::string rc = c["response_curve"].value_or(std::string("original"));
  s.curve = rc == "exponential" ? 2.0 : rc == "smooth" ? 1.5 : 1.0;  // "linear" (older settings): original
  const auto kb = t["controls"]["keyboard"];
  for (int i = 0; i < T_COUNT; i++) {
    const std::string name = kb[INPUTS[i].key].value_or(std::string(INPUTS[i].def));
    s.bind[i] = parse_binding(name.c_str());
  }
  g_set = s;
}

bool held(Target t) {
  const Binding &b = g_set.bind[t];
  switch (b.kind) {
    case Binding::Key: return b.code > 0 && b.code < SDL_SCANCODE_COUNT && g_keys[b.code];
    case Binding::MouseButton: return b.code >= 0 && b.code < 8 && g_mouse[b.code];
    case Binding::WheelUp: return g_wheel_up > 0;
    case Binding::WheelDown: return g_wheel_down > 0;
    default: return false;
  }
}

int16_t axis(double v) { return int16_t(std::clamp(v, -1.0, 1.0) * 32767.0); }

// A stick with a radial dead zone, rescaled to start at zero past it.
void stick(double x, double y, double dz, int16_t *ox, int16_t *oy) {
  const double m = std::sqrt(x * x + y * y);
  if (m <= dz || m == 0.0) {
    *ox = *oy = 0;
    return;
  }
  double r = std::min(1.0, (m - dz) / (1.0 - dz));
  if (g_set.curve != 1.0) r = std::pow(r, g_set.curve);
  const double k = r / m;
  *ox = axis(x * k);
  *oy = axis(y * k);
}

void read_controllers() {
  for (int i = 0; i < 4; i++) {
    Pad p;
    SDL_Gamepad *g = g_pads[i];
    if (!g) {
      g_pad_state[i] = p;
      continue;
    }
    auto btn = [&](SDL_GamepadButton b) { return SDL_GetGamepadButton(g, b); };
    auto ax = [&](SDL_GamepadAxis a) { return double(SDL_GetGamepadAxis(g, a)) / 32767.0; };
    if (btn(SDL_GAMEPAD_BUTTON_DPAD_UP)) p.buttons |= DPAD_UP;
    if (btn(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) p.buttons |= DPAD_DOWN;
    if (btn(SDL_GAMEPAD_BUTTON_DPAD_LEFT)) p.buttons |= DPAD_LEFT;
    if (btn(SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) p.buttons |= DPAD_RIGHT;
    if (btn(SDL_GAMEPAD_BUTTON_START)) p.buttons |= START;
    if (btn(SDL_GAMEPAD_BUTTON_BACK)) p.buttons |= BACK;
    if (btn(SDL_GAMEPAD_BUTTON_LEFT_STICK)) p.buttons |= LEFT_THUMB;
    if (btn(SDL_GAMEPAD_BUTTON_RIGHT_STICK)) p.buttons |= RIGHT_THUMB;
    p.analog[A] = btn(SDL_GAMEPAD_BUTTON_SOUTH) ? 255 : 0;
    p.analog[B] = btn(SDL_GAMEPAD_BUTTON_EAST) ? 255 : 0;
    p.analog[X] = btn(SDL_GAMEPAD_BUTTON_WEST) ? 255 : 0;
    p.analog[Y] = btn(SDL_GAMEPAD_BUTTON_NORTH) ? 255 : 0;
    // The original pad's white and black buttons sit where shoulders are now.
    p.analog[WHITE] = btn(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) ? 255 : 0;
    p.analog[BLACK] = btn(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) ? 255 : 0;
    p.analog[LEFT_TRIGGER] = uint8_t(std::clamp(ax(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), 0.0, 1.0) * 255.0);
    p.analog[RIGHT_TRIGGER] = uint8_t(std::clamp(ax(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER), 0.0, 1.0) * 255.0);
    // SDL's y axes point down, the Xbox's up.
    stick(ax(SDL_GAMEPAD_AXIS_LEFTX), -ax(SDL_GAMEPAD_AXIS_LEFTY), g_set.deadzone_left, &p.lx, &p.ly);
    stick(ax(SDL_GAMEPAD_AXIS_RIGHTX), -ax(SDL_GAMEPAD_AXIS_RIGHTY), g_set.deadzone_right, &p.rx, &p.ry);
    g_pad_state[i] = p;
  }
}

// The port each controller slot plays on.
int controller_port(int slot) { return g_set.keyboard_player1 ? slot + 1 : slot; }

void add_gamepad(SDL_JoystickID id) {
  // Scripted test runs: real controllers would add stray input.
  if (const char *s = std::getenv("UC2_INPUT_NO_GAMEPADS"); s && *s && *s != '0') return;
  for (SDL_Gamepad *g : g_pads)
    if (g && SDL_GetGamepadID(g) == id) return;
  for (int i = 0; i < 4; i++) {
    if (g_pads[i]) continue;
    if (controller_port(i) > 3) break;
    g_pads[i] = SDL_OpenGamepad(id);
    if (g_pads[i]) log("input: controller \"%s\" on port %d", SDL_GetGamepadName(g_pads[i]), controller_port(i) + 1);
    return;
  }
}

void remove_gamepad(SDL_JoystickID id) {
  for (SDL_Gamepad *&g : g_pads)
    if (g && SDL_GetGamepadID(g) == id) {
      SDL_CloseGamepad(g);
      g = nullptr;
      log("input: a controller was removed");
    }
}

// UC2_INPUT_SCRIPT="secs:control[/hold],...": port 0 input at those times
// after boot (the log's timestamps), held for `hold` seconds (default 0.2), for testing without a
// person at the controls. Controls: start, back, a, b, x, y, black, white,
// up, down, left, right (D-pad), lt, rt (triggers), lthumb, rthumb (stick
// clicks), and full stick deflections lx+, lx-, ly+, ly-, rx+, rx-, ry+, ry-
// (ly+ is forward).
void scripted(Pad *p) {
  struct Press {
    double at, hold;
    std::string control;
  };
  static std::vector<Press> &script = *[] {
    auto *v = new std::vector<Press>;
    if (const char *s = std::getenv("UC2_INPUT_SCRIPT")) {
      std::string all = s;
      size_t pos = 0;
      while (pos < all.size()) {
        const size_t end = std::min(all.find(',', pos), all.size());
        const std::string item = all.substr(pos, end - pos);
        const size_t colon = item.find(':');
        if (colon != std::string::npos) {
          std::string control = item.substr(colon + 1);
          double hold = 0.2;
          const size_t slash = control.find('/');
          if (slash != std::string::npos) {
            hold = std::atof(control.c_str() + slash + 1);
            control.resize(slash);
          }
          v->push_back({std::atof(item.c_str()), hold, control});
        }
        pos = end + 1;
      }
    }
    return v;
  }();
  // Seconds since boot: the clock the log's timestamps use.
  const double t = double(clock::mono_ns()) / 1e9;
  for (const Press &pr : script) {
    if (t < pr.at || t > pr.at + pr.hold) continue;
    const std::string &b = pr.control;
    if (b == "start") p->buttons |= START;
    else if (b == "back") p->buttons |= BACK;
    else if (b == "up") p->buttons |= DPAD_UP;
    else if (b == "down") p->buttons |= DPAD_DOWN;
    else if (b == "left") p->buttons |= DPAD_LEFT;
    else if (b == "right") p->buttons |= DPAD_RIGHT;
    else if (b == "lthumb") p->buttons |= LEFT_THUMB;
    else if (b == "rthumb") p->buttons |= RIGHT_THUMB;
    else if (b == "a") p->analog[A] = 255;
    else if (b == "b") p->analog[B] = 255;
    else if (b == "x") p->analog[X] = 255;
    else if (b == "y") p->analog[Y] = 255;
    else if (b == "black") p->analog[BLACK] = 255;
    else if (b == "white") p->analog[WHITE] = 255;
    else if (b == "lt") p->analog[LEFT_TRIGGER] = 255;
    else if (b == "rt") p->analog[RIGHT_TRIGGER] = 255;
    else if (b == "lx+") p->lx = 32767;
    else if (b == "lx-") p->lx = -32768;
    else if (b == "ly+") p->ly = 32767;
    else if (b == "ly-") p->ly = -32768;
    else if (b == "rx+") p->rx = 32767;
    else if (b == "rx-") p->rx = -32768;
    else if (b == "ry+") p->ry = 32767;
    else if (b == "ry-") p->ry = -32768;
  }
}

}  // namespace

Binding parse_binding(const char *name) {
  Binding b;
  if (!name || !*name) return b;
  const std::string n = name;
  if (n == "Wheel Up") return {Binding::WheelUp, 0};
  if (n == "Wheel Down") return {Binding::WheelDown, 0};
  if (n.rfind("Mouse ", 0) == 0) {
    const std::string m = n.substr(6);
    const int code = m == "Left" ? SDL_BUTTON_LEFT : m == "Right" ? SDL_BUTTON_RIGHT : m == "Middle" ? SDL_BUTTON_MIDDLE
                     : m == "X1" ? SDL_BUTTON_X1 : m == "X2" ? SDL_BUTTON_X2 : 0;
    return code ? Binding{Binding::MouseButton, code} : b;
  }
  const SDL_Scancode sc = SDL_GetScancodeFromName(name);
  if (sc != SDL_SCANCODE_UNKNOWN) return {Binding::Key, int(sc)};
  return b;
}

void init() {
  std::lock_guard<std::mutex> lk(g_mu);
  load_settings();
  if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) log("input: no gamepad support: %s", SDL_GetError());
  int n = 0;
  if (SDL_JoystickID *ids = SDL_GetGamepads(&n)) {
    for (int i = 0; i < n; i++) add_gamepad(ids[i]);
    SDL_free(ids);
  }
  g_ready = true;
  log("input: player 1 uses %s", g_set.keyboard_player1 ? "the keyboard and mouse" : "controller 1");
}

void pump(const SDL_Event &e) {
  std::lock_guard<std::mutex> lk(g_mu);
  switch (e.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
      if (e.key.scancode < SDL_SCANCODE_COUNT) g_keys[e.key.scancode] = e.type == SDL_EVENT_KEY_DOWN;
      break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
      if (e.button.button < 8) g_mouse[e.button.button] = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
      break;
    case SDL_EVENT_MOUSE_MOTION:
      g_mouse_dx += e.motion.xrel;
      g_mouse_dy += e.motion.yrel;
      break;
    case SDL_EVENT_MOUSE_WHEEL:
      // A wheel step holds its button for a few reads (the game polls).
      if (e.wheel.y > 0) g_wheel_up = 3;
      if (e.wheel.y < 0) g_wheel_down = 3;
      break;
    case SDL_EVENT_GAMEPAD_ADDED:
      add_gamepad(e.gdevice.which);
      break;
    case SDL_EVENT_GAMEPAD_REMOVED:
      remove_gamepad(e.gdevice.which);
      break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      std::memset(g_keys, 0, sizeof g_keys);
      std::memset(g_mouse, 0, sizeof g_mouse);
      break;
    default:
      break;
  }
}

void refresh() {
  std::lock_guard<std::mutex> lk(g_mu);
  read_controllers();
}

uint32_t connected() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_ready) return 0;
  uint32_t m = g_set.keyboard_player1 ? 1u : 0u;
  for (int i = 0; i < 4; i++)
    if (g_pads[i] && controller_port(i) < 4) m |= 1u << controller_port(i);
  if (!g_set.keyboard_player1) m |= 1u;  // the keyboard stands in for a missing controller 1
  return m;
}

bool get(unsigned port, Pad *out) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (port > 3 || !g_ready) return false;
  Pad p;
  bool any = false;
  for (int i = 0; i < 4; i++)
    if (g_pads[i] && unsigned(controller_port(i)) == port) {
      p = g_pad_state[i];
      any = true;
    }
  if (port == 0) {
    // The keyboard and mouse, merged over controller 1 when that is player 1.
    any = true;
    auto on = [&](Target t, uint16_t bit) {
      if (held(t)) p.buttons |= bit;
    };
    auto an = [&](Target t, int i) {
      if (held(t)) p.analog[i] = 255;
    };
    on(T_DUP, DPAD_UP);
    on(T_DDOWN, DPAD_DOWN);
    on(T_DLEFT, DPAD_LEFT);
    on(T_DRIGHT, DPAD_RIGHT);
    on(T_START, START);
    on(T_BACKBTN, BACK);
    on(T_LCLICK, LEFT_THUMB);
    on(T_RCLICK, RIGHT_THUMB);
    an(T_A, A);
    an(T_B, B);
    an(T_X, X);
    an(T_Y, Y);
    an(T_BLACK, BLACK);
    an(T_WHITE, WHITE);
    an(T_LT, LEFT_TRIGGER);
    an(T_RT, RIGHT_TRIGGER);
    // Weapon switching is the Y button on the original controls.
    if (held(T_WNEXT) || held(T_WPREV)) p.analog[Y] = 255;
    const int mx = (held(T_RIGHT) ? 1 : 0) - (held(T_LEFT) ? 1 : 0);
    const int my = (held(T_FWD) ? 1 : 0) - (held(T_BACK) ? 1 : 0);
    if (mx || my) {
      const double k = (mx && my) ? std::sqrt(0.5) : 1.0;
      p.lx = axis(mx * k);
      p.ly = axis(my * k);
    }
    // The mouse turns: its speed (counts per second) as a deflection of the
    // right stick, scaled so `sensitivity` degrees per 100 counts matches
    // the game's turn rate at full deflection (about 180 degrees/s).
    const auto now = std::chrono::steady_clock::now();
    const double dt = std::max(0.004, std::chrono::duration<double>(now - g_last_read).count());
    g_last_read = now;
    constexpr double FULL_TURN_DEG_PER_S = 180.0;
    const double vx = g_mouse_dx / dt, vy = g_mouse_dy / dt;
    g_mouse_dx = g_mouse_dy = 0;
    if (vx != 0.0 || vy != 0.0) {
      const double sx = vx * g_set.sens_x / 100.0 / FULL_TURN_DEG_PER_S;
      const double sy = -vy * g_set.sens_y / 100.0 / FULL_TURN_DEG_PER_S * (g_set.invert_y ? -1.0 : 1.0);
      p.rx = axis(std::clamp(double(p.rx) / 32767.0 + sx, -1.0, 1.0));
      p.ry = axis(std::clamp(double(p.ry) / 32767.0 + sy, -1.0, 1.0));
    }
    if (g_wheel_up > 0) g_wheel_up--;
    if (g_wheel_down > 0) g_wheel_down--;
    scripted(&p);
  }
  *out = p;
  return any;
}

void rumble(unsigned port, uint16_t left, uint16_t right) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_set.vibration) return;
  for (int i = 0; i < 4; i++)
    if (g_pads[i] && unsigned(controller_port(i)) == port) SDL_RumbleGamepad(g_pads[i], left, right, 1000);
}

}  // namespace uc2rt::input
