#include "generated/default/wwe13_init.h"

#include "controller_prompt_mouse.h"
#include "menu_navigation_mouse.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <utility>

#include <rex/cvar.h>
#include <rex/ui/window.h>

#if defined(SVR_NATIVE_RENDERER)
#include "gpu/output.h"
#else
REXCVAR_DECLARE(bool, present_letterbox);
#endif

REXCVAR_DEFINE_BOOL(wwe13_pause_menu_mouse, false, "WWE13",
                    "Experimental mouse navigation for menus, the wrestler roster, and controller prompts");

REX_EXTERN(__imp__sub_8232C318);  // Draw the pause menu.
REX_EXTERN(sub_8232B7D0);         // Select a row and update its highlight.
REX_EXTERN(sub_8232C0A0);         // Confirm the selected row.
REX_EXTERN(sub_8232C228);         // Go back from the current page.

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kDrawInterval = std::chrono::milliseconds(120);
constexpr uint32_t kPauseMenuVtable = 0x8200f6e8;
constexpr uint32_t kDrawInterfaceOffset = 0x40;
constexpr uint32_t kInputInterfaceOffset = 0x1c;
constexpr uint32_t kInputSenderOffset = 0x24;
constexpr uint32_t kRowsOffset = 0x28;
constexpr uint32_t kRowCountOffset = 0x2c;
constexpr uint32_t kSelectionOffset = 0x30;
constexpr uint32_t kPageOffset = 0x188;
constexpr uint32_t kTransitionOffset = 0x1a4;
constexpr uint32_t kVisibleOffset = 0x1f4;
constexpr uint32_t kRowSize = 20;
constexpr uint32_t kHiddenOffset = 4;
constexpr uint32_t kLabelOffset = 16;
constexpr uint32_t kReturnToGame = 2485;
constexpr uint32_t kMaxRows = 8;

using Action = MenuMouseAction;

struct PointerEvent {
  Action action;
  int32_t x;
  int32_t y;
  uint32_t width;
  uint32_t height;
  Clock::time_point time;
};

struct Point {
  double x;
  double y;
};

std::optional<Point> ToCanvas(const PointerEvent& event);

// Input events arrive on the window thread and the menu is drawn on the guest thread.
class MouseListener final : public rex::ui::WindowListener, public rex::ui::WindowInputListener {
 public:
  void OnMouseMove(rex::ui::MouseEvent& event) override { Record(event, Action::kHover); }

  void OnMouseDown(rex::ui::MouseEvent& event) override {
    using Button = rex::ui::MouseEvent::Button;
    if (event.button() == Button::kLeft) Record(event, Action::kConfirm);
    if (event.button() == Button::kRight) Record(event, Action::kBack);
    if (event.button() == Button::kMiddle) Record(event, Action::kStart);
  }

  void OnMouseWheel(rex::ui::MouseEvent& event) override {
    if (event.scroll_y()) Record(event, event.scroll_y() > 0 ? Action::kUp : Action::kDown);
  }

  void OnLostFocus(rex::ui::UISetupEvent&) override { Clear(); }
  void OnClosing(rex::ui::UIEvent&) override { Clear(); }
  void OnResize(rex::ui::UISetupEvent&) override { Clear(); }

  std::optional<PointerEvent> NextFrame(uint32_t menu) {
    std::lock_guard lock(mutex_);
    const auto now = Clock::now();
    const bool same_menu = menu && menu == menu_ && now - last_draw_ <= kDrawInterval;
    menu_ = menu;
    last_draw_ = now;
    auto event = std::exchange(pending_, std::nullopt);
    if (same_menu && event && now - event->time <= kDrawInterval) return event;
    return std::nullopt;
  }

 private:
  void Clear() {
    Wwe13ClearControllerPromptClick();
    Wwe13ClearMenuPointer();
    std::lock_guard lock(mutex_);
    menu_ = 0;
    pending_.reset();
    last_position_.reset();
  }

  void Record(rex::ui::MouseEvent& event, Action action) {
    if (event.is_handled() || !REXCVAR_GET(wwe13_pause_menu_mouse)) return;
    auto* window = event.target();
    if (!window->HasFocus()) return;

    const auto now = Clock::now();
    const PointerEvent pointer{action, event.x(), event.y(), window->GetActualPhysicalWidth(),
                               window->GetActualPhysicalHeight(), now};
    if (const auto point = ToCanvas(pointer)) {
      if (action == Action::kConfirm && Wwe13ClickControllerPrompt(point->x, point->y)) {
        Wwe13ClearMenuPointer();
        event.set_handled(true);
        return;
      }
      if (Wwe13RecordDialogPointer(point->x, point->y, action) ||
          Wwe13RecordMenuPointer(point->x, point->y, action)) {
        if (action != Action::kHover) event.set_handled(true);
        return;
      }
    }
    if (action != Action::kHover && action != Action::kConfirm && action != Action::kBack) return;

    std::lock_guard lock(mutex_);
    const auto position = std::pair{event.x(), event.y()};
    const bool moved = last_position_ != position;
    last_position_ = position;
    if (!menu_ || now - last_draw_ > kDrawInterval) return;
    if (action == Action::kHover && (!moved || (pending_ && pending_->action != Action::kHover))) {
      return;
    }

    pending_ = pointer;
  }

  std::mutex mutex_;
  std::optional<PointerEvent> pending_;
  std::optional<std::pair<int32_t, int32_t>> last_position_;
  uint32_t menu_ = 0;
  Clock::time_point last_draw_{};
};

MouseListener g_mouse;

uint32_t LoadWord(const uint8_t* base, uint32_t address) {
  uint32_t word;
  std::memcpy(&word, base + address, sizeof(word));
  return __builtin_bswap32(word);
}

bool InRootMenu(const uint8_t* base, uint32_t menu) {
  return menu && LoadWord(base, menu) == kPauseMenuVtable &&
         LoadWord(base, menu + kVisibleOffset) == 1 && LoadWord(base, menu + kPageOffset) == 0 &&
         LoadWord(base, menu + kTransitionOffset) == 0;
}

std::optional<Point> ToCanvas(const PointerEvent& event) {
  if (!event.width || !event.height) return std::nullopt;
  double width = event.width;
  double height = event.height;
  double left = 0;
  double top = 0;
  constexpr double kCanvasWidth = 1280;
  constexpr double kCanvasHeight = 720;
  constexpr double kCanvasAspect = kCanvasWidth / kCanvasHeight;
#if defined(SVR_NATIVE_RENDERER)
  uint32_t fit_width, fit_height;
  int32_t offset_x, offset_y;
  bd::gpu::Output::ComputeFit(event.width, event.height, bd::gpu::Output::RenderAspect(),
                             fit_width, fit_height, offset_x, offset_y);
  width = fit_width;
  height = fit_height;
  left = offset_x;
  top = offset_y;
#else
  if (REXCVAR_GET(present_letterbox)) {
    width = std::min(width, height * kCanvasAspect);
    height = std::min(height, width / kCanvasAspect);
    left = (event.width - width) / 2;
    top = (event.height - height) / 2;
  }
#endif
  if (width <= 0 || height <= 0 || event.x < left || event.x >= left + width ||
      event.y < top || event.y >= top + height) {
    return std::nullopt;
  }

  double x = (event.x - left) * kCanvasWidth / width - kCanvasWidth / 2;
  double y = (event.y - top) * kCanvasHeight / height - kCanvasHeight / 2;
#if defined(SVR_NATIVE_RENDERER)
  x /= bd::gpu::Output::DesignScaleX();
  y /= bd::gpu::Output::DesignScaleY();
#endif
  return Point{x, y};
}

std::optional<uint32_t> HitRow(const uint8_t* base, uint32_t rows, uint32_t count, Point point) {
  // The original draw routine centers the visible rows and spaces them by 12 units
  // on its half-resolution layout grid. The text is centered on the canvas.
  constexpr double kRowSpacing = 24;
  constexpr double kRowHalfWidth = 180;
  if (point.x < -kRowHalfWidth || point.x >= kRowHalfWidth) return std::nullopt;

  uint32_t visible = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (LoadWord(base, rows + i * kRowSize + kHiddenOffset) != 1) ++visible;
  }
  double top = -kRowSpacing * visible / 2;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t row = rows + i * kRowSize;
    if (LoadWord(base, row + kHiddenOffset) == 1) continue;
    if (point.y >= top && point.y < top + kRowSpacing) {
      // Word 0 makes the original draw routine dim the row when set.
      if (LoadWord(base, row) == 0) return i;
      break;
    }
    top += kRowSpacing;
  }
  return std::nullopt;
}

void SelectRow(PPCContext& ctx, uint8_t* base, uint32_t menu, uint32_t row) {
  if (row == LoadWord(base, menu + kSelectionOffset)) return;
  PPCContext call = ctx;
  call.r3.u64 = menu;
  call.r4.u64 = row;
  sub_8232B7D0(call, base);
}

void DispatchClick(PPCContext& ctx, uint8_t* base, uint32_t menu, Action action) {
  if (!InRootMenu(base, menu)) return;
  const uint32_t sender = LoadWord(base, menu + kInputSenderOffset);
  if (!sender) return;
  PPCContext call = ctx;
  call.r4.u64 = sender;
  if (action == Action::kBack) {
    call.r3.u64 = menu;
    sub_8232C228(call, base);
  } else {
    call.r3.u64 = menu + kInputInterfaceOffset;
    sub_8232C0A0(call, base);
  }
}

}  // namespace

void Wwe13PauseMenuMouseInit(rex::ui::Window* window) {
  if (!window) return;
  window->AddListener(&g_mouse);
  window->AddInputListener(&g_mouse, 0);
}

extern "C" REX_FUNC(sub_8232C318) {
  if (!REXCVAR_GET(wwe13_pause_menu_mouse)) {
    __imp__sub_8232C318(ctx, base);
    return;
  }
  const uint32_t draw = ctx.r3.u32;
  const uint32_t menu = draw >= kDrawInterfaceOffset ? draw - kDrawInterfaceOffset : 0;
  const bool active = InRootMenu(base, menu);
  const uint32_t count = active ? LoadWord(base, menu + kRowCountOffset) : 0;
  const uint32_t rows = count > 0 && count <= kMaxRows ? LoadWord(base, menu + kRowsOffset) : 0;
  const bool match_pause = rows && LoadWord(base, rows + kLabelOffset) == kReturnToGame;
  const auto event = g_mouse.NextFrame(match_pause ? menu : 0);
  const auto point = event ? ToCanvas(*event) : std::nullopt;
  const auto hit = point ? HitRow(base, rows, count, *point) : std::nullopt;
  if (hit && event->action != Action::kBack) SelectRow(ctx, base, menu, *hit);

  __imp__sub_8232C318(ctx, base);

  if (point && (event->action == Action::kBack || (hit && event->action == Action::kConfirm))) {
    DispatchClick(ctx, base, menu, event->action);
  }
}
