#include "input/gamepad_touch_overlay.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_touch.h>

#include <rex/cvar.h>
#include <rex/input/absolute_pointer.h>
#include <rex/input/input.h>

REXCVAR_DEFINE_STRING(gta4_touch_layout, "gamepad", "GTA IV/Input/Touch",
                      "On-screen touch controls: gamepad (a fixed Xbox 360 controller) or context "
                      "(the context-sensitive layout)")
    .allowed({"gamepad", "context"});
REXCVAR_DEFINE_DOUBLE(gta4_touch_scale, 1.0, "GTA IV/Input/Touch",
                      "Global size multiplier for the on-screen gamepad overlay")
    .range(0.5, 1.8);
REXCVAR_DEFINE_DOUBLE(gta4_touch_opacity, 1.0, "GTA IV/Input/Touch",
                      "Global opacity multiplier for the on-screen gamepad overlay")
    .range(0.15, 1.5);
REXCVAR_DEFINE_BOOL(gta4_touch_edit_button, true, "GTA IV/Input/Touch",
                    "Show a small in-game EDIT button to reposition and resize touch controls");

namespace gta4::input {
namespace {

enum class Kind : uint8_t { kStick, kButton, kTrigger, kArrow };

struct Control {
  Kind kind = Kind::kButton;
  float x = 0.0f, y = 0.0f, r = 0.0f;  // display pixels; a stick's resting position
  uint16_t button = 0;                  // buttons, arrows
  uint8_t index = 0;                    // stick 0/1, trigger 0/1, arrow 0..3 (up, down, left, right)
  const char* id = "";                  // stable identifier for touch_layout.txt
  const char* label = "";
  ImU32 label_color = 0;                // 0: the common label colour
};

struct ControlOverride {
  bool has_pos = false;
  float nx = 0.5f;  // normalized center (0..1)
  float ny = 0.5f;
  float scale = 1.0f;
};

struct Rect {
  float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
  bool Contains(float px, float py) const noexcept {
    return px >= x0 && px <= x1 && py >= y0 && py <= y1;
  }
  ImVec2 Min() const noexcept { return ImVec2(x0, y0); }
  ImVec2 Max() const noexcept { return ImVec2(x1, y1); }
  ImVec2 Center() const noexcept { return ImVec2((x0 + x1) * 0.5f, (y0 + y1) * 0.5f); }
};

constexpr size_t kControlCount = 20;
constexpr size_t kLeftStick = 0;
constexpr size_t kRightStick = 1;
constexpr float kDeadZone = 0.12f;
constexpr float kMinScale = 0.5f;
constexpr float kMaxScale = 1.8f;
constexpr float kMinOpacity = 0.15f;
constexpr float kMaxOpacity = 1.5f;

// Grey and see-through, so the overlay does not hide the game.
constexpr ImU32 kFill = IM_COL32(90, 90, 90, 55);
constexpr ImU32 kFillHeld = IM_COL32(200, 200, 200, 105);
constexpr ImU32 kRing = IM_COL32(215, 215, 215, 105);
constexpr ImU32 kLabel = IM_COL32(230, 230, 230, 150);
constexpr ImU32 kKnob = IM_COL32(225, 225, 225, 130);
constexpr ImU32 kSelectedRing = IM_COL32(63, 169, 245, 230);
constexpr ImU32 kEditBg = IM_COL32(22, 27, 34, 185);
constexpr ImU32 kEditBgActive = IM_COL32(63, 169, 245, 210);
constexpr ImU32 kEditBorder = IM_COL32(215, 215, 215, 160);
constexpr ImU32 kEditText = IM_COL32(240, 246, 252, 240);

ImU32 WithOpacity(ImU32 color, float opacity) noexcept {
  const float a = float((color >> IM_COL32_A_SHIFT) & 0xFF);
  const uint32_t scaled = uint32_t(std::clamp(std::lround(a * opacity), 0L, 255L));
  return (color & ~IM_COL32_A_MASK) | (scaled << IM_COL32_A_SHIFT);
}

std::filesystem::path LayoutFilePath() noexcept {
  const char* base = std::getenv("XDG_DATA_HOME");
  if (!base || !base[0]) base = std::getenv("HOME");
  if (!base || !base[0]) return {};
  return std::filesystem::path(base) / "touch_layout.txt";
}

struct Finger {
  int control = -1;
};

struct EditDrag {
  int control = -1;
  float offset_x = 0.0f;
  float offset_y = 0.0f;
  bool on_ui = false;
};

enum class EditAction : uint8_t {
  kNone,
  kToggleEdit,
  kDone,
  kReset,
  kSizeDown,
  kSizeUp,
  kOpacityDown,
  kOpacityUp,
};

struct UiButton {
  Rect rect;
  const char* label = "";
  EditAction action = EditAction::kNone;
  bool accent = false;
};

struct State {
  std::mutex mutex;
  bool visible = false;
  bool layout_loaded = false;
  bool edit_mode = false;
  int selected_control = -1;
  float user_scale = 1.0f;
  float user_opacity = 1.0f;
  bool has_user_scale = false;
  bool has_user_opacity = false;
  std::array<Control, kControlCount> controls{};
  std::array<ControlOverride, kControlCount> overrides{};
  std::array<bool, kControlCount> held{};
  // Sticks float: the centre is where the finger came down.
  ImVec2 stick_origin[2] = {{0, 0}, {0, 0}};
  float stick_x[2] = {0, 0};  // -1..1, screen space (y down)
  float stick_y[2] = {0, 0};
  std::unordered_map<uint64_t, Finger> fingers;
  std::unordered_map<uint64_t, EditDrag> edit_drags;
  std::unordered_map<uint64_t, bool> ui_fingers;
};

State& state() {
  static State s;
  return s;
}

float EffectiveScale(const State& s) noexcept {
  const double cvar_scale = REXCVAR_GET(gta4_touch_scale);
  const float base = s.has_user_scale ? s.user_scale : float(cvar_scale);
  return std::clamp(base, kMinScale, kMaxScale);
}

float EffectiveOpacity(const State& s) noexcept {
  const double cvar_opacity = REXCVAR_GET(gta4_touch_opacity);
  const float base = s.has_user_opacity ? s.user_opacity : float(cvar_opacity);
  return std::clamp(base, kMinOpacity, kMaxOpacity);
}

std::array<Control, kControlCount> BuildDefaultLayout(float w, float h) {
  std::array<Control, kControlCount> c{};
  size_t n = 0;
  const auto add = [&](Kind kind, float x, float y, float r, uint16_t button, uint8_t index,
                       const char* id, const char* label, ImU32 color = 0) {
    c[n++] = Control{kind, x, y, r, button, index, id, label, color};
  };
  const float lx = 0.12f * w;
  // Sticks first: kLeftStick, kRightStick. The right stick has no resting
  // place during play; it appears where the camera finger lands.
  add(Kind::kStick, lx, 0.72f * h, 0.105f * h, 0, 0, "L_STICK", "L");
  add(Kind::kStick, w * 0.75f, 0.60f * h, 0.095f * h, 0, 1, "R_STICK", "R");
  // D-pad, right of the left stick.
  const float dx = lx + 0.26f * h, dy = 0.86f * h, arm = 0.078f * h, dr = 0.042f * h;
  add(Kind::kArrow, dx, dy - arm, dr, rex::input::X_INPUT_GAMEPAD_DPAD_UP, 0, "DPAD_UP", "");
  add(Kind::kArrow, dx, dy + arm, dr, rex::input::X_INPUT_GAMEPAD_DPAD_DOWN, 1, "DPAD_DOWN", "");
  add(Kind::kArrow, dx - arm, dy, dr, rex::input::X_INPUT_GAMEPAD_DPAD_LEFT, 2, "DPAD_LEFT", "");
  add(Kind::kArrow, dx + arm, dy, dr, rex::input::X_INPUT_GAMEPAD_DPAD_RIGHT, 3, "DPAD_RIGHT", "");
  // LT over LB above the left stick, L3 beside LB.
  const float br = 0.048f * h, small = 0.036f * h;
  add(Kind::kTrigger, lx, 0.355f * h, br, 0, 0, "LT", "LT");
  add(Kind::kButton, lx, 0.475f * h, br, rex::input::X_INPUT_GAMEPAD_LEFT_SHOULDER, 0, "LB", "LB");
  add(Kind::kButton, lx + 0.115f * h, 0.475f * h, small, rex::input::X_INPUT_GAMEPAD_LEFT_THUMB, 0,
      "L3", "L3");
  // A/B/X/Y diamond in the lower right, with the Xbox 360 letter colours.
  const float fx = w - 0.52f * h, fy = 0.80f * h, fs = 0.097f * h, fr = 0.052f * h;
  add(Kind::kButton, fx, fy + fs, fr, rex::input::X_INPUT_GAMEPAD_A, 0, "A", "A",
      IM_COL32(110, 205, 80, 170));
  add(Kind::kButton, fx + fs, fy, fr, rex::input::X_INPUT_GAMEPAD_B, 0, "B", "B",
      IM_COL32(235, 75, 70, 170));
  add(Kind::kButton, fx - fs, fy, fr, rex::input::X_INPUT_GAMEPAD_X, 0, "X", "X",
      IM_COL32(75, 145, 240, 170));
  add(Kind::kButton, fx, fy - fs, fr, rex::input::X_INPUT_GAMEPAD_Y, 0, "Y", "Y",
      IM_COL32(245, 205, 50, 170));
  // RT over RB at the right edge, R3 beside RB.
  const float rx = w - 0.17f * h;
  add(Kind::kTrigger, rx, 0.47f * h, br, 0, 1, "RT", "RT");
  add(Kind::kButton, rx, 0.59f * h, br, rex::input::X_INPUT_GAMEPAD_RIGHT_SHOULDER, 0, "RB", "RB");
  add(Kind::kButton, rx - 0.115f * h, 0.59f * h, small, rex::input::X_INPUT_GAMEPAD_RIGHT_THUMB, 0,
      "R3", "R3");
  // Back and Start in the middle of the top edge.
  const float sr = 0.036f * h;
  add(Kind::kButton, 0.44f * w, 0.075f * h, sr, rex::input::X_INPUT_GAMEPAD_BACK, 0, "BACK",
      "BACK");
  add(Kind::kButton, 0.56f * w, 0.075f * h, sr, rex::input::X_INPUT_GAMEPAD_START, 0, "START",
      "START");
  return c;
}

void LoadLayoutIfNeeded(State& s) noexcept {
  if (s.layout_loaded) return;
  s.layout_loaded = true;
  const auto path = LayoutFilePath();
  if (path.empty()) return;
  std::ifstream file(path);
  if (!file.is_open()) return;

  const auto defaults = BuildDefaultLayout(1.0f, 1.0f);
  std::string line;
  while (std::getline(file, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream iss(line);
    std::string key;
    if (!(iss >> key)) continue;
    if (key == "global_scale") {
      float v = 1.0f;
      if (iss >> v && std::isfinite(v)) {
        s.user_scale = std::clamp(v, kMinScale, kMaxScale);
        s.has_user_scale = true;
      }
      continue;
    }
    if (key == "global_opacity") {
      float v = 1.0f;
      if (iss >> v && std::isfinite(v)) {
        s.user_opacity = std::clamp(v, kMinOpacity, kMaxOpacity);
        s.has_user_opacity = true;
      }
      continue;
    }
    float nx = 0.0f, ny = 0.0f, scale = 1.0f;
    if (!(iss >> nx >> ny >> scale)) continue;
    if (!std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(scale)) continue;
    for (size_t i = 0; i < kControlCount; ++i) {
      if (defaults[i].id[0] && key == defaults[i].id) {
        s.overrides[i].has_pos = true;
        s.overrides[i].nx = std::clamp(nx, 0.02f, 0.98f);
        s.overrides[i].ny = std::clamp(ny, 0.02f, 0.98f);
        s.overrides[i].scale = std::clamp(scale, kMinScale, kMaxScale);
        break;
      }
    }
  }
}

void SaveLayout(const State& s) noexcept {
  const auto path = LayoutFilePath();
  if (path.empty()) return;
  std::ofstream file(path, std::ios::trunc);
  if (!file.is_open()) return;
  file << "# LibertyRecompAndroid custom touch layout (normalized coordinates)\n";
  if (s.has_user_scale) {
    file << "global_scale " << s.user_scale << '\n';
  }
  if (s.has_user_opacity) {
    file << "global_opacity " << s.user_opacity << '\n';
  }
  const auto defaults = BuildDefaultLayout(1.0f, 1.0f);
  for (size_t i = 0; i < kControlCount; ++i) {
    if (!defaults[i].id[0] || !s.overrides[i].has_pos) continue;
    file << defaults[i].id << ' ' << s.overrides[i].nx << ' ' << s.overrides[i].ny << ' '
         << s.overrides[i].scale << '\n';
  }
}

void DeleteLayoutFile() noexcept {
  const auto path = LayoutFilePath();
  if (path.empty()) return;
  std::error_code ec;
  std::filesystem::remove(path, ec);
}

// Sized from the screen height so the controls keep their physical size on
// 16:9 and 20:9 panels, then adjusted by global scale and any saved overrides.
std::array<Control, kControlCount> BuildLayout(const State& s, float w, float h) {
  auto c = BuildDefaultLayout(w, h);
  const float global_scale = EffectiveScale(s);
  for (size_t i = 0; i < kControlCount; ++i) {
    if (c[i].r <= 0.0f) continue;
    const auto& ov = s.overrides[i];
    if (ov.has_pos) {
      c[i].x = std::clamp(ov.nx, 0.02f, 0.98f) * w;
      c[i].y = std::clamp(ov.ny, 0.02f, 0.98f) * h;
    }
    const float radius = c[i].r * global_scale * std::clamp(ov.scale, kMinScale, kMaxScale);
    c[i].r = std::clamp(radius, 12.0f, std::min(w, h) * 0.25f);
  }
  return c;
}

std::vector<UiButton> BuildEditToolbar(float w, float h, bool edit_mode) {
  std::vector<UiButton> buttons;
  if (!edit_mode) {
    if (!REXCVAR_GET(gta4_touch_edit_button)) return buttons;
    const float bw = std::clamp(h * 0.11f, 52.0f, 88.0f);
    const float bh = std::clamp(h * 0.056f, 26.0f, 44.0f);
    const float cx = w * 0.50f;
    const float cy = 0.075f * h;
    buttons.push_back(UiButton{{cx - bw * 0.5f, cy - bh * 0.5f, cx + bw * 0.5f, cy + bh * 0.5f},
                               "EDIT", EditAction::kToggleEdit, false});
    return buttons;
  }
  const float bh = std::clamp(h * 0.075f, 34.0f, 54.0f);
  const float gap = std::clamp(h * 0.015f, 6.0f, 12.0f);
  const float bw_sm = std::clamp(h * 0.135f, 64.0f, 110.0f);
  const float bw_md = std::clamp(h * 0.155f, 76.0f, 128.0f);
  const float total = bw_sm * 4 + bw_md * 2 + gap * 5;
  float x = (w - total) * 0.5f;
  const float y = std::clamp(h * 0.04f, 14.0f, 28.0f);
  const auto push = [&](float bw, const char* label, EditAction action, bool accent = false) {
    buttons.push_back(UiButton{{x, y, x + bw, y + bh}, label, action, accent});
    x += bw + gap;
  };
  push(bw_sm, "SIZE -", EditAction::kSizeDown);
  push(bw_sm, "SIZE +", EditAction::kSizeUp);
  push(bw_sm, "OPAC -", EditAction::kOpacityDown);
  push(bw_sm, "OPAC +", EditAction::kOpacityUp);
  push(bw_md, "RESET", EditAction::kReset);
  push(bw_md, "DONE", EditAction::kDone, true);
  return buttons;
}

void ApplyEditAction(State& s, EditAction action, float width, float height) noexcept {
  switch (action) {
    case EditAction::kToggleEdit:
      s.edit_mode = true;
      s.selected_control = -1;
      s.fingers.clear();
      s.edit_drags.clear();
      s.held.fill(false);
      s.stick_x[0] = s.stick_x[1] = s.stick_y[0] = s.stick_y[1] = 0.0f;
      break;
    case EditAction::kDone:
      SaveLayout(s);
      s.edit_mode = false;
      s.selected_control = -1;
      s.edit_drags.clear();
      s.fingers.clear();
      break;
    case EditAction::kReset:
      s.overrides = {};
      s.has_user_scale = false;
      s.has_user_opacity = false;
      s.selected_control = -1;
      DeleteLayoutFile();
      break;
    case EditAction::kSizeDown:
    case EditAction::kSizeUp: {
      const float delta = action == EditAction::kSizeUp ? 0.1f : -0.1f;
      if (s.selected_control >= 0 && s.selected_control < int(kControlCount) &&
          s.controls[s.selected_control].r > 0.0f) {
        auto& ov = s.overrides[s.selected_control];
        if (!ov.has_pos) {
          ov.has_pos = true;
          ov.nx = std::clamp(s.controls[s.selected_control].x / width, 0.02f, 0.98f);
          ov.ny = std::clamp(s.controls[s.selected_control].y / height, 0.02f, 0.98f);
        }
        ov.scale = std::clamp(ov.scale + delta, kMinScale, kMaxScale);
      } else {
        s.user_scale = std::clamp(EffectiveScale(s) + delta, kMinScale, kMaxScale);
        s.has_user_scale = true;
      }
      break;
    }
    case EditAction::kOpacityDown:
    case EditAction::kOpacityUp: {
      const float delta = action == EditAction::kOpacityUp ? 0.1f : -0.1f;
      s.user_opacity = std::clamp(EffectiveOpacity(s) + delta, kMinOpacity, kMaxOpacity);
      s.has_user_opacity = true;
      break;
    }
    case EditAction::kNone:
      break;
  }
}

// The button under a finger (for edit mode we also hit-test sticks directly).
int HitTestButton(const std::array<Control, kControlCount>& controls, float px, float py,
                  bool include_sticks) {
  int best = -1;
  float best_distance = FLT_MAX;
  for (size_t i = 0; i < controls.size(); ++i) {
    const auto& control = controls[i];
    if (control.r <= 0.0f) continue;
    if (!include_sticks && control.kind == Kind::kStick) continue;
    const float capture = include_sticks ? control.r * 1.15f : control.r * 1.25f;
    const float distance = std::hypot(px - control.x, py - control.y);
    if (distance <= capture && distance / capture < best_distance) {
      best_distance = distance / capture;
      best = int(i);
    }
  }
  return best;
}

// The button under a finger, or the stick of that half of the screen.
int HitTest(const std::array<Control, kControlCount>& controls, float px, float py, float w) {
  const int best = HitTestButton(controls, px, py, false);
  if (best >= 0) return best;
  return int(px < w * 0.5f ? kLeftStick : kRightStick);
}

// The origin that draws a label's ink centred on `center`: horizontally by its
// advance, vertically by the glyph box of its first letter (labels are capitals),
// not by the line height, which leaves letters sitting high.
ImVec2 LabelOrigin(ImFont* font, float size, const char* label, ImVec2 center) {
  const ImVec2 text = font->CalcTextSizeA(size, FLT_MAX, 0.0f, label);
  float y = center.y - text.y * 0.5f;
  float x = center.x - text.x * 0.5f;
  if (ImFontBaked* baked = font->GetFontBaked(size)) {
    if (const ImFontGlyph* glyph = baked->FindGlyphNoFallback(ImWchar(label[0]))) {
      const float scale = baked->Size > 0.0f ? size / baked->Size : 1.0f;
      y = center.y - (glyph->Y0 + glyph->Y1) * 0.5f * scale;
      if (label[1] == 0) x = center.x - (glyph->X0 + glyph->X1) * 0.5f * scale;
    }
  }
  return ImVec2(x, y);
}

void DrawUiButtons(ImDrawList* draw, ImFont* font, float font_size,
                   const std::vector<UiButton>& buttons, float opacity, bool edit_mode) {
  for (const auto& button : buttons) {
    const float alpha = edit_mode ? 1.0f : std::max(0.55f, opacity);
    const ImU32 bg = WithOpacity(button.accent ? kEditBgActive : kEditBg, alpha);
    const ImU32 border = WithOpacity(kEditBorder, alpha);
    const ImU32 text_color = WithOpacity(kEditText, alpha);
    const float rounding = (button.rect.y1 - button.rect.y0) * 0.35f;
    draw->AddRectFilled(button.rect.Min(), button.rect.Max(), bg, rounding);
    draw->AddRect(button.rect.Min(), button.rect.Max(), border, rounding, 0, 1.5f);
    const float target_size = std::min(font_size, (button.rect.y1 - button.rect.y0) * 0.48f);
    const ImVec2 natural = font->CalcTextSizeA(target_size, FLT_MAX, 0.0f, button.label);
    const float max_w = (button.rect.x1 - button.rect.x0) * 0.85f;
    const float size = natural.x > max_w && natural.x > 0.0f ? target_size * max_w / natural.x
                                                             : target_size;
    draw->AddText(font, size, LabelOrigin(font, size, button.label, button.rect.Center()),
                  text_color, button.label);
  }
}

void Draw(ImDrawList* draw, ImFont* font, float font_size, const State& s,
          const std::vector<UiButton>& ui_buttons, float width, float height) {
  const float opacity = s.edit_mode ? std::max(0.5f, EffectiveOpacity(s)) : EffectiveOpacity(s);
  const ImU32 fill = WithOpacity(kFill, opacity);
  const ImU32 fill_held = WithOpacity(kFillHeld, opacity);
  const ImU32 ring = WithOpacity(kRing, opacity);
  const ImU32 label_color = WithOpacity(kLabel, opacity);
  const ImU32 knob_color = WithOpacity(kKnob, opacity);

  if (s.edit_mode) {
    draw->AddRectFilled(ImVec2(0, 0), ImVec2(width, height), IM_COL32(0, 0, 0, 90));
    char status[160];
    if (s.selected_control >= 0 && s.selected_control < int(kControlCount) &&
        s.controls[s.selected_control].id[0]) {
      const float sel_scale = s.overrides[s.selected_control].scale;
      std::snprintf(status, sizeof(status), "EDIT MODE  |  Selected: %s (%.0f%%)  |  Opacity: %.0f%%",
                    s.controls[s.selected_control].id, sel_scale * 100.0f,
                    EffectiveOpacity(s) * 100.0f);
    } else {
      std::snprintf(status, sizeof(status),
                    "EDIT MODE  |  Drag controls to move  |  Size: %.0f%%  |  Opacity: %.0f%%",
                    EffectiveScale(s) * 100.0f, EffectiveOpacity(s) * 100.0f);
    }
    const float banner_size = std::clamp(font_size * 0.85f, 12.0f, 22.0f);
    const ImVec2 sz = font->CalcTextSizeA(banner_size, FLT_MAX, 0.0f, status);
    const ImVec2 pos((width - sz.x) * 0.5f, std::clamp(height * 0.14f, 52.0f, 110.0f));
    draw->AddText(font, banner_size, pos, kEditText, status);
  }

  for (size_t i = 0; i < s.controls.size(); ++i) {
    const auto& control = s.controls[i];
    if (control.r <= 0.0f) continue;
    const bool active = !s.edit_mode && s.held[i];
    const bool selected = s.edit_mode && int(i) == s.selected_control;
    const float radius = control.r;
    const ImU32 stroke = selected ? kSelectedRing : ring;
    const float stroke_w = selected ? std::max(2.5f, radius * 0.06f) : std::max(1.0f, radius * 0.025f);

    if (control.kind == Kind::kStick) {
      // During play the camera stick shows only while it is being used; in edit
      // mode both sticks stay visible so the user can reposition or resize them.
      if (!s.edit_mode && control.index == 1 && !active) continue;
      const ImVec2 center = active ? s.stick_origin[control.index] : ImVec2(control.x, control.y);
      draw->AddCircleFilled(center, radius, fill, 48);
      draw->AddCircle(center, radius, stroke, 48, stroke_w);
      const ImVec2 knob(center.x + (s.edit_mode ? 0.0f : s.stick_x[control.index] * radius * 0.55f),
                        center.y + (s.edit_mode ? 0.0f : s.stick_y[control.index] * radius * 0.55f));
      draw->AddCircleFilled(knob, radius * 0.34f, knob_color, 32);
      if (s.edit_mode) {
        const float size = radius * 0.45f;
        draw->AddText(font, size, LabelOrigin(font, size, control.label, center), kEditText,
                      control.label);
      }
      continue;
    }
    const ImVec2 center(control.x, control.y);
    draw->AddCircleFilled(center, radius, active ? fill_held : fill, 48);
    draw->AddCircle(center, radius, stroke, 48, stroke_w);
    if (control.kind == Kind::kArrow) {
      const float t = radius * 0.42f;
      ImVec2 a, b, c;
      switch (control.index) {
        case 0: a = {center.x, center.y - t}; b = {center.x - t, center.y + t * 0.6f}; c = {center.x + t, center.y + t * 0.6f}; break;
        case 1: a = {center.x, center.y + t}; b = {center.x + t, center.y - t * 0.6f}; c = {center.x - t, center.y - t * 0.6f}; break;
        case 2: a = {center.x - t, center.y}; b = {center.x + t * 0.6f, center.y + t}; c = {center.x + t * 0.6f, center.y - t}; break;
        default: a = {center.x + t, center.y}; b = {center.x - t * 0.6f, center.y - t}; c = {center.x - t * 0.6f, center.y + t}; break;
      }
      draw->AddTriangleFilled(a, b, c, label_color);
      continue;
    }
    // Letters fill most of the circle; longer labels are fitted to its width.
    const ImVec2 natural = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, control.label);
    const float size = control.label[1] == 0 ? radius * 0.95f
        : natural.x > 0.0f ? std::min(radius * 0.62f, font_size * radius * 1.35f / natural.x)
                           : font_size;
    const ImU32 text_col = WithOpacity(control.label_color ? control.label_color : kLabel, opacity);
    draw->AddText(font, size, LabelOrigin(font, size, control.label, center), text_col,
                  control.label);
  }

  DrawUiButtons(draw, font, font_size, ui_buttons, opacity, s.edit_mode);
}

}  // namespace

bool GamepadTouchLayoutSelected() noexcept {
  return REXCVAR_GET(gta4_touch_layout) == "gamepad";
}

bool GamepadTouchOverlayVisible() noexcept {
  if (!GamepadTouchLayoutSelected()) return false;
  std::lock_guard lock(state().mutex);
  return state().visible;
}

bool UpdateAndDrawGamepadTouchOverlay(ImDrawList* draw, ImFont* font, float font_size,
                                      float width, float height) noexcept {
  auto& s = state();
  const bool visible = GamepadTouchLayoutSelected() && rex::input::TouchControlsVisible() &&
                       width > 0.0f && height > 0.0f;
  std::lock_guard lock(s.mutex);
  if (!visible) {
    s.visible = false;
    s.edit_mode = false;
    s.fingers.clear();
    s.edit_drags.clear();
    s.ui_fingers.clear();
    s.held.fill(false);
    s.stick_x[0] = s.stick_x[1] = s.stick_y[0] = s.stick_y[1] = 0.0f;
    return false;
  }
  LoadLayoutIfNeeded(s);
  s.visible = true;
  s.controls = BuildLayout(s, width, height);
  auto ui_buttons = BuildEditToolbar(width, height, s.edit_mode);

  // Every finger currently on the screen, from every touch device.
  std::unordered_map<uint64_t, ImVec2> touches;
  int device_count = 0;
  if (SDL_TouchID* devices = SDL_GetTouchDevices(&device_count)) {
    for (int d = 0; d < device_count; ++d) {
      int finger_count = 0;
      if (SDL_Finger** fingers = SDL_GetTouchFingers(devices[d], &finger_count)) {
        for (int f = 0; f < finger_count; ++f) {
          const uint64_t key = (uint64_t(devices[d]) << 32) ^ uint64_t(fingers[f]->id);
          touches[key] = ImVec2(fingers[f]->x * width, fingers[f]->y * height);
        }
        SDL_free(fingers);
      }
    }
    SDL_free(devices);
  }

  for (auto it = s.ui_fingers.begin(); it != s.ui_fingers.end();) {
    it = touches.count(it->first) ? std::next(it) : s.ui_fingers.erase(it);
  }

  if (s.edit_mode) {
    s.held.fill(false);
    s.stick_x[0] = s.stick_x[1] = s.stick_y[0] = s.stick_y[1] = 0.0f;
    for (auto it = s.edit_drags.begin(); it != s.edit_drags.end();) {
      it = touches.count(it->first) ? std::next(it) : s.edit_drags.erase(it);
    }
    EditAction pending_action = EditAction::kNone;
    for (const auto& [key, position] : touches) {
      auto found = s.edit_drags.find(key);
      if (found == s.edit_drags.end()) {
        EditDrag drag{};
        bool hit_ui = false;
        for (const auto& button : ui_buttons) {
          if (button.rect.Contains(position.x, position.y)) {
            hit_ui = true;
            drag.on_ui = true;
            if (!s.ui_fingers.count(key)) {
              pending_action = button.action;
              s.ui_fingers[key] = true;
            }
            break;
          }
        }
        if (!hit_ui) {
          const int hit = HitTestButton(s.controls, position.x, position.y, true);
          drag.control = hit;
          if (hit >= 0) {
            s.selected_control = hit;
            drag.offset_x = s.controls[hit].x - position.x;
            drag.offset_y = s.controls[hit].y - position.y;
          } else {
            s.selected_control = -1;
          }
        }
        found = s.edit_drags.emplace(key, drag).first;
      }
      if (!found->second.on_ui && found->second.control >= 0) {
        const int idx = found->second.control;
        const float cx = std::clamp(position.x + found->second.offset_x, width * 0.02f, width * 0.98f);
        const float cy = std::clamp(position.y + found->second.offset_y, height * 0.02f, height * 0.98f);
        s.overrides[idx].has_pos = true;
        s.overrides[idx].nx = cx / width;
        s.overrides[idx].ny = cy / height;
        s.controls[idx].x = cx;
        s.controls[idx].y = cy;
      }
    }
    if (pending_action != EditAction::kNone) {
      ApplyEditAction(s, pending_action, width, height);
      s.controls = BuildLayout(s, width, height);
      ui_buttons = BuildEditToolbar(width, height, s.edit_mode);
    }
    if (draw && font && font_size > 0.0f) {
      Draw(draw, font, font_size, s, ui_buttons, width, height);
    }
    return true;
  }

  for (auto it = s.fingers.begin(); it != s.fingers.end();) {
    it = touches.count(it->first) ? std::next(it) : s.fingers.erase(it);
  }
  bool stick_taken[2] = {false, false};
  for (const auto& [key, finger] : s.fingers) {
    if (finger.control >= 0 && s.controls[finger.control].kind == Kind::kStick) {
      stick_taken[s.controls[finger.control].index] = true;
    }
  }

  s.held.fill(false);
  bool stick_owned[2] = {false, false};
  bool enter_edit = false;
  for (const auto& [key, position] : touches) {
    if (s.ui_fingers.count(key)) continue;
    auto found = s.fingers.find(key);
    if (found == s.fingers.end()) {
      bool hit_edit = false;
      for (const auto& button : ui_buttons) {
        if (button.rect.Contains(position.x, position.y)) {
          s.ui_fingers[key] = true;
          enter_edit = true;
          hit_edit = true;
          break;
        }
      }
      if (hit_edit) continue;
      // A finger belongs to what it first landed on until it lifts. A stick
      // centres under the finger, kept fully on screen; one finger per stick.
      int control = HitTest(s.controls, position.x, position.y, width);
      if (control >= 0 && s.controls[control].kind == Kind::kStick) {
        const auto& stick = s.controls[control];
        if (stick_taken[stick.index]) {
          control = -1;
        } else {
          stick_taken[stick.index] = true;
          s.stick_origin[stick.index] =
              ImVec2(std::clamp(position.x, stick.r, width - stick.r),
                     std::clamp(position.y, stick.r, height - stick.r));
        }
      }
      found = s.fingers.emplace(key, Finger{control}).first;
    }
    const int control_index = found->second.control;
    if (control_index < 0) continue;
    const Control& control = s.controls[control_index];
    s.held[control_index] = true;
    if (control.kind != Kind::kStick) continue;
    const ImVec2 origin = s.stick_origin[control.index];
    float x = (position.x - origin.x) / (control.r * 0.85f);
    float y = (position.y - origin.y) / (control.r * 0.85f);
    const float length = std::hypot(x, y);
    if (length > 1.0f) {
      x /= length;
      y /= length;
    }
    s.stick_x[control.index] = x;
    s.stick_y[control.index] = y;
    stick_owned[control.index] = true;
  }
  for (int i = 0; i < 2; ++i) {
    if (!stick_owned[i]) s.stick_x[i] = s.stick_y[i] = 0.0f;
  }

  if (enter_edit) {
    ApplyEditAction(s, EditAction::kToggleEdit, width, height);
    s.controls = BuildLayout(s, width, height);
    ui_buttons = BuildEditToolbar(width, height, s.edit_mode);
  }

  if (draw && font && font_size > 0.0f) {
    Draw(draw, font, font_size, s, ui_buttons, width, height);
  }
  return true;
}

bool ReadGamepadTouchOverlay(uint32_t user, rex::input::X_INPUT_GAMEPAD* output) noexcept {
  if (!output || user != 0) return false;
  auto& s = state();
  std::lock_guard lock(s.mutex);
  if (!s.visible || s.edit_mode) return false;
  uint16_t buttons = 0;
  uint8_t triggers[2] = {0, 0};
  for (size_t i = 0; i < s.controls.size(); ++i) {
    const auto& control = s.controls[i];
    if (!s.held[i]) continue;
    if (control.kind == Kind::kTrigger) {
      triggers[control.index] = 255;
    } else if (control.kind != Kind::kStick) {
      buttons |= control.button;
    }
  }
  // Radial dead zone per stick; screen Y points down, the pad's up.
  const auto stick = [&](int i, int16_t* x_out, int16_t* y_out) {
    const float x = s.stick_x[i], y = s.stick_y[i];
    const float length = std::hypot(x, y);
    if (length < kDeadZone) {
      *x_out = *y_out = 0;
      return;
    }
    const float scale = std::min((length - kDeadZone) / (1.0f - kDeadZone), 1.0f) / length;
    *x_out = int16_t(std::clamp(x * scale, -1.0f, 1.0f) * 32767.0f);
    *y_out = int16_t(std::clamp(-y * scale, -1.0f, 1.0f) * 32767.0f);
  };
  int16_t lx = 0, ly = 0, rx = 0, ry = 0;
  stick(0, &lx, &ly);
  stick(1, &rx, &ry);
  *output = {};
  output->buttons = buttons;
  output->left_trigger = triggers[0];
  output->right_trigger = triggers[1];
  output->thumb_lx = lx;
  output->thumb_ly = ly;
  output->thumb_rx = rx;
  output->thumb_ry = ry;
  return true;
}

}  // namespace gta4::input
