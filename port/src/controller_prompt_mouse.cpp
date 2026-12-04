#include "generated/default/wwe13_init.h"

#include "controller_prompt_mouse.h"
#include "menu_navigation_mouse.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/cvar.h>

REXCVAR_DECLARE(bool, wwe13_pause_menu_mouse);
REX_EXTERN(__imp__sub_82AB9CF8);  // Draw a UTF-16 string.
REX_EXTERN(__imp__sub_82AB97D8);  // Draw one glyph.
#if !defined(SVR_NATIVE_RENDERER)
REX_EXTERN(__imp__sub_82B9B2E0);  // Present the guest frame in the Xenos renderer.
#endif

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kFrameLifetime = std::chrono::milliseconds(120);
constexpr auto kButtonHold = std::chrono::milliseconds(50);
constexpr auto kButtonRelease = std::chrono::milliseconds(50);
constexpr auto kClickLifetime = std::chrono::milliseconds(750);
constexpr size_t kMaxClicks = 8;

enum class Input : uint16_t {
  kNone,
  kDpadUp = 0x0001, kDpadDown = 0x0002, kDpadLeft = 0x0004, kDpadRight = 0x0008,
  kStart = 0x0010, kBack = 0x0020, kLeftStickClick = 0x0040, kRightStickClick = 0x0080,
  kLeftBumper = 0x0100, kRightBumper = 0x0200,
  kA = 0x1000, kB = 0x2000, kX = 0x4000, kY = 0x8000,
  kLeftTrigger = 0x8010, kRightTrigger,
  kLeftStickUp, kLeftStickDown, kLeftStickRight, kLeftStickLeft,
  kRightStickUp, kRightStickDown, kRightStickRight, kRightStickLeft,
};

Input InputForGlyph(uint32_t code) {
  // The Xbox glyphs in the game's YFB fonts include alternate art for the face buttons.
  switch (code) {
    case 0xe000: return Input::kStart;
    case 0xe001: return Input::kBack;
    case 0xe003: case 0xe02d: return Input::kDpadUp;
    case 0xe004: case 0xe02e: return Input::kDpadDown;
    case 0xe005: case 0xe02f: return Input::kDpadRight;
    case 0xe006: case 0xe030: return Input::kDpadLeft;
    case 0xe007: case 0xe015: return Input::kY;
    case 0xe008: case 0xe014: return Input::kB;
    case 0xe009: case 0xe013: return Input::kA;
    case 0xe00a: case 0xe016: return Input::kX;
    case 0xe00b: return Input::kLeftBumper;
    case 0xe00c: return Input::kLeftTrigger;
    case 0xe00d: return Input::kLeftStickClick;
    case 0xe00e: return Input::kRightBumper;
    case 0xe00f: return Input::kRightTrigger;
    case 0xe010: return Input::kRightStickClick;
    case 0xe01b: return Input::kLeftStickUp;
    case 0xe01c: return Input::kLeftStickDown;
    case 0xe01d: return Input::kLeftStickRight;
    case 0xe01e: return Input::kLeftStickLeft;
    case 0xe024: return Input::kRightStickUp;
    case 0xe025: return Input::kRightStickDown;
    case 0xe026: return Input::kRightStickRight;
    case 0xe027: return Input::kRightStickLeft;
    default: return Input::kNone;
  }
}
constexpr float kCanvasCenterX = 640;
constexpr float kCanvasCenterY = 360;

struct Bounds {
  float left;
  float top;
  float right;
  float bottom;

  bool Contains(double x, double y) const {
    return x >= left && x < right && y >= top - 2 && y < bottom + 2;
  }
};

struct Prompt {
  Bounds bounds{};
  Input input = Input::kNone;
  uint32_t text_id = 0;
};

struct Frame {
  std::vector<Prompt> prompts;

  const Prompt* PromptAt(double x, double y) const {
    // A later draw is on top if two prompt strips overlap during a transition.
    for (auto prompt = prompts.rbegin(); prompt != prompts.rend(); ++prompt) {
      if (prompt->bounds.Contains(x, y)) return &*prompt;
    }
    return nullptr;
  }
};

struct DrawnLine {
  std::vector<Prompt> prompts;
  Prompt current;
  uint32_t text_id;
  bool read_labels;
  bool read_press_label;
  bool title_start;
  int dialog_choice;
  std::optional<Bounds> choice_bounds;
  std::optional<Bounds> press_label;

  void FinishPrompt() {
    if (current.input != Input::kNone) prompts.push_back(current);
    current = {};
  }

  void Glyph(uint32_t code, Bounds bounds) {
    if (dialog_choice >= 0) {
      if (!choice_bounds) choice_bounds = bounds;
      choice_bounds->left = std::min(choice_bounds->left, bounds.left);
      choice_bounds->top = std::min(choice_bounds->top, bounds.top);
      choice_bounds->right = std::max(choice_bounds->right, bounds.right);
      choice_bounds->bottom = std::max(choice_bounds->bottom, bounds.bottom);
      return;
    }
    if (title_start && current.input == Input::kNone) {
      current = {bounds, Input::kStart, text_id};
    }
    if (code >= 0xe000 && code <= 0xf8ff) {
      FinishPrompt();
      current = {bounds, InputForGlyph(code), text_id};
      if (press_label && bounds.left - press_label->right <= 24 &&
          bounds.top <= press_label->bottom && bounds.bottom >= press_label->top) {
        current.bounds.left = press_label->left;
      }
      press_label.reset();
      return;
    }
    if (read_press_label && code > 0x20) {
      if (!press_label) press_label = bounds;
      press_label->right = bounds.right;
    }
    if (!read_labels || code <= 0x20) return;
    if (current.input == Input::kNone) return;
    const double center_y = (bounds.top + bounds.bottom) * 0.5;
    if (center_y < current.bounds.top || center_y > current.bounds.bottom ||
        bounds.left > current.bounds.right + 24 || bounds.left < current.bounds.left) {
      FinishPrompt();
      return;
    }
    current.bounds.right = std::max(current.bounds.right, bounds.right);
    current.bounds.top = std::min(current.bounds.top, bounds.top);
    current.bounds.bottom = std::max(current.bounds.bottom, bounds.bottom);
  }
};

thread_local DrawnLine* g_drawing = nullptr;

struct Click {
  Input input;
  uint32_t text_id;
  double x;
  double y;
  Clock::time_point time;
};

std::mutex g_mutex;
Frame g_pending_frame;
Frame g_visible_frame;
Clock::time_point g_presented{};
std::deque<Click> g_clicks;
Input g_navigation_input = Input::kNone;
Clock::time_point g_navigation_time{};
Input g_held = Input::kNone;
Clock::time_point g_release_at{};
Clock::time_point g_ready_at{};

uint16_t LoadCharacter(const uint8_t* base, uint32_t address) {
  uint16_t value;
  std::memcpy(&value, base + address, sizeof(value));
  return __builtin_bswap16(value);
}

float LoadFloat(const uint8_t* base, uint32_t address) {
  uint32_t value;
  std::memcpy(&value, base + address, sizeof(value));
  return std::bit_cast<float>(__builtin_bswap32(value));
}

struct LineKind {
  uint32_t text_id = 2166136261u;
  bool has_button = false;
  bool starts_with_icon = false;
  bool press_prompt = false;
  bool title_start = false;
};

LineKind GetLineKind(const uint8_t* base, uint32_t text, uint32_t length) {
  if (!text) return {};
  constexpr std::u16string_view kTitleStart = u"press start button";
  constexpr std::u16string_view kPress = u"press ";
  LineKind kind;
  uint32_t size = 0;
  bool matches_start = true;
  bool matches_press = true;
  bool seen_text = false;
  // The guest stops at a terminator even if its caller passes a larger limit.
  for (; size < length; ++size) {
    auto code = LoadCharacter(base, text + 2 * size);
    if (!code) break;
    kind.text_id = (kind.text_id ^ code) * 16777619u;
    if (!seen_text && code != ' ') {
      seen_text = true;
      kind.starts_with_icon = code >= 0xe000 && code <= 0xf8ff;
    }
    kind.has_button |= InputForGlyph(code) != Input::kNone;
    if (code >= 'A' && code <= 'Z') code += 'a' - 'A';
    if (size >= kTitleStart.size() || code != kTitleStart[size]) matches_start = false;
    if (size < kPress.size() && code != kPress[size]) matches_press = false;
  }
  kind.press_prompt = matches_press && kind.has_button && size == kPress.size() + 1;
  kind.title_start = matches_start && size == kTitleStart.size();
  return kind;
}

Input ReadControllerPromptInput(Clock::time_point now) {
  std::lock_guard lock(g_mutex);
  if (g_held != Input::kNone) {
    if (now < g_release_at) return g_held;
    g_held = Input::kNone;
    g_ready_at = now + kButtonRelease;
  }
  if (now < g_ready_at) return Input::kNone;
  while (!g_clicks.empty()) {
    const Click click = g_clicks.front();
    g_clicks.pop_front();
    const auto* prompt = g_visible_frame.PromptAt(click.x, click.y);
    if (now - click.time > kClickLifetime || now - g_presented > kFrameLifetime ||
        !prompt || prompt->input != click.input || prompt->text_id != click.text_id) {
      continue;
    }
    g_held = click.input;
    g_release_at = now + kButtonHold;
    return g_held;
  }
  const Input navigation = std::exchange(g_navigation_input, Input::kNone);
  if (now - g_navigation_time <= kFrameLifetime && navigation != Input::kNone) {
    g_held = navigation;
    g_release_at = now + kButtonHold;
  }
  return g_held;
}

void ApplyInput(uint8_t* pad, Input input) {
  if (input == Input::kNone) return;
  if (input < Input::kLeftTrigger) {
    const auto mask = static_cast<uint16_t>(input);
    pad[0] |= static_cast<uint8_t>(mask >> 8);
    pad[1] |= static_cast<uint8_t>(mask);
    return;
  }
  if (input == Input::kLeftTrigger || input == Input::kRightTrigger) {
    pad[input == Input::kLeftTrigger ? 2 : 3] = 0xff;
    return;
  }

  const auto direction = static_cast<int>(input) - static_cast<int>(Input::kLeftStickUp);
  const int offset = 4 + (direction / 4) * 4 + (direction % 4 < 2 ? 2 : 0);
  // Use the requested direction when the physical axis is inside its dead zone.
  const int16_t axis = std::bit_cast<int16_t>(uint16_t((pad[offset] << 8) | pad[offset + 1]));
  if (std::abs(static_cast<int>(axis)) > 8000) return;
  const bool positive = direction % 2 == 0;
  pad[offset] = positive ? 0x7f : 0x80;
  pad[offset + 1] = positive ? 0xff : 0;
}

}  // namespace

bool Wwe13ClickControllerPrompt(double x, double y) {
  std::lock_guard lock(g_mutex);
  const auto now = Clock::now();
  if (now - g_presented > kFrameLifetime) return false;
  const auto* prompt = g_visible_frame.PromptAt(x, y);
  if (!prompt) return false;
  g_navigation_input = Input::kNone;
  if (g_clicks.size() < kMaxClicks)
    g_clicks.push_back({prompt->input, prompt->text_id, x, y, now});
  return true;
}

void Wwe13ClearControllerPromptClick() {
  std::lock_guard lock(g_mutex);
  g_clicks.clear();
  g_navigation_input = Input::kNone;
  g_held = Input::kNone;
  g_ready_at = {};
  g_presented = {};
  g_pending_frame.prompts.clear();
  g_visible_frame.prompts.clear();
}

bool Wwe13TryMenuMouseButton(uint16_t button) {
  std::lock_guard lock(g_mutex);
  const auto now = Clock::now();
  if (g_held != Input::kNone || !g_clicks.empty() || now < g_ready_at ||
      (g_navigation_input != Input::kNone && now - g_navigation_time <= kFrameLifetime)) {
    return false;
  }
  g_navigation_input = static_cast<Input>(button);
  g_navigation_time = now;
  return true;
}

void Wwe13ApplyControllerPromptInput(uint8_t* gamepad) {
  if (REXCVAR_GET(wwe13_pause_menu_mouse))
    ApplyInput(gamepad, ReadControllerPromptInput(Clock::now()));
}

void Wwe13PublishControllerPrompts() {
  if (!REXCVAR_GET(wwe13_pause_menu_mouse)) return;
  std::lock_guard lock(g_mutex);
  std::swap(g_visible_frame, g_pending_frame);
  g_pending_frame.prompts.clear();
  g_presented = Clock::now();
}

extern "C" REX_FUNC(sub_82AB9CF8) {
  if (!REXCVAR_GET(wwe13_pause_menu_mouse)) {
    __imp__sub_82AB9CF8(ctx, base);
    return;
  }
  const auto kind = GetLineKind(base, ctx.r4.u32, ctx.r5.u32);
  const int dialog_choice = Wwe13DialogChoiceForText(base, kind.text_id);
  if (!kind.has_button && !kind.title_start && dialog_choice < 0) {
    __imp__sub_82AB9CF8(ctx, base);
    return;
  }
  DrawnLine line{.text_id = kind.text_id,
                 .read_labels = kind.starts_with_icon || kind.title_start,
                 .read_press_label = kind.press_prompt,
                 .title_start = kind.title_start,
                 .dialog_choice = dialog_choice};
  DrawnLine* previous = std::exchange(g_drawing, &line);
  __imp__sub_82AB9CF8(ctx, base);
  g_drawing = previous;
  if (line.choice_bounds) {
    const auto& b = *line.choice_bounds;
    Wwe13ObserveDialogChoice(base, dialog_choice, b.left, b.top, b.right, b.bottom);
  }
  line.FinishPrompt();
  if (line.prompts.empty()) return;
  std::lock_guard lock(g_mutex);
  auto& pending = g_pending_frame.prompts;
  pending.insert(pending.end(), line.prompts.begin(), line.prompts.end());
}

extern "C" REX_FUNC(sub_82AB97D8) {
  if (g_drawing && ctx.r4.u32 > 0x20 && ctx.r6.u32) {
    const uint32_t font = ctx.r3.u32;
    // The font renderer positions glyphs from the top left. Pointer hit tests
    // use the same canvas with its origin at the center.
    const float x0 = LoadFloat(base, font + 0xe0) - kCanvasCenterX;
    const float y0 = LoadFloat(base, font + 0xe4) - kCanvasCenterY;
    const float x1 = LoadFloat(base, font + 0xf0) - kCanvasCenterX;
    const float y1 = LoadFloat(base, font + 0xf4) - kCanvasCenterY;
    if (std::isfinite(x0) && std::isfinite(y0) && std::isfinite(x1) && std::isfinite(y1) &&
        x1 > x0 && y0 != y1) {
      g_drawing->Glyph(ctx.r4.u32, {x0, std::min(y0, y1), x1, std::max(y0, y1)});
    }
  }
  __imp__sub_82AB97D8(ctx, base);
}

#if !defined(SVR_NATIVE_RENDERER)
extern "C" REX_FUNC(sub_82B9B2E0) {
  Wwe13PublishControllerPrompts();
  __imp__sub_82B9B2E0(ctx, base);
}
#endif
