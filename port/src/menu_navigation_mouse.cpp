#include "generated/default/wwe13_init.h"

#include "controller_prompt_mouse.h"
#include "menu_navigation_mouse.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

#include <rex/cvar.h>

REXCVAR_DECLARE(bool, wwe13_pause_menu_mouse);
REX_EXTERN(__imp__sub_82784590);  // Main menu input update.
REX_EXTERN(__imp__sub_82780ED0);  // Check whether a main-menu row can be selected.
REX_EXTERN(__imp__sub_8276DC40);  // Wrestler selection screen update.
REX_EXTERN(__imp__sub_82775178);  // Resolve the grid move and update the player marker.
REX_EXTERN(sub_82794F90);         // Resolve a cursor's grid position.
REX_EXTERN(sub_827983B0);         // Refresh the selected wrestler and portrait.
REX_EXTERN(__imp__sub_82832090);  // Update an active message dialog.
REX_EXTERN(sub_828330A8);         // Change the highlighted Yes or No choice.

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kVisibleFor = std::chrono::milliseconds(125);
constexpr auto kTargetTimeout = std::chrono::milliseconds(1500);
constexpr size_t kMaxShortButtons = 32;
constexpr uint16_t kUp = 0x0001, kDown = 0x0002;
constexpr uint16_t kStart = 0x0010, kConfirm = 0x1000, kBack = 0x2000;
constexpr uint32_t kMainMenuVtable = 0x8203c39c;
constexpr uint32_t kRosterVtable = 0x8203bdc8;
constexpr uint32_t kDialogVtable = 0x820472d0;
constexpr uint32_t kDialogSlot = 0x835ae82c;

struct Pointer {
  double x, y;
  MenuMouseAction action;
};

struct PointerContext {
  uint32_t owner;
  uint32_t page;
  uint32_t player;
  bool operator==(const PointerContext&) const = default;
};

struct PointerState {
  PointerContext context{};
  uint64_t generation = 0;
  uint64_t context_generation = 0;
  Clock::time_point seen{};
  std::optional<Pointer> pending;
  std::deque<uint16_t> buttons;
};

std::mutex g_pointer_mutex;
PointerState g_pointer;

struct PointerUpdate {
  uint64_t generation;
  uint64_t context_generation;
  std::optional<Pointer> event;
  bool short_button_pending;
};

PointerUpdate ReadPointer(PointerContext context) {
  std::lock_guard lock(g_pointer_mutex);
  const auto now = Clock::now();
  const bool expired = now - g_pointer.seen > kVisibleFor;
  if (context.owner != g_pointer.context.owner || expired) ++g_pointer.generation;
  if (expired) g_pointer.pending.reset();
  if (g_pointer.context != context) {
    ++g_pointer.context_generation;
    g_pointer.pending.reset();
    g_pointer.buttons.clear();
  }
  g_pointer.context = context;
  g_pointer.seen = now;
  if (!g_pointer.buttons.empty()) {
    // Keep the button at the head of the queue until the input path is idle.
    if (Wwe13TryMenuMouseButton(g_pointer.buttons.front())) g_pointer.buttons.pop_front();
    return {g_pointer.generation, g_pointer.context_generation, std::nullopt, true};
  }
  return {g_pointer.generation, g_pointer.context_generation,
          std::exchange(g_pointer.pending, std::nullopt), false};
}

void InvalidatePointer(uint32_t owner) {
  std::lock_guard lock(g_pointer_mutex);
  if (owner && owner != g_pointer.context.owner) return;
  g_pointer.context = {};
  g_pointer.pending.reset();
  g_pointer.buttons.clear();
  ++g_pointer.generation;
  ++g_pointer.context_generation;
}

uint32_t Load(const uint8_t* base, uint32_t address) {
  uint32_t value;
  std::memcpy(&value, base + address, sizeof value);
  return __builtin_bswap32(value);
}

void Store(uint8_t* base, uint32_t address, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(base + address, &value, sizeof value);
}

float LoadFloat(const uint8_t* base, uint32_t address) {
  return std::bit_cast<float>(Load(base, address));
}

bool ObjectAddress(uint32_t a) {
  return (a >= 0x40000000 && a < 0x80000000) || (a >= 0xa0000000 && a < 0xc0000000);
}

struct DialogId {
  uint32_t object = 0;
  uint32_t message = 0;
  bool operator==(const DialogId&) const = default;
};

struct DialogBox {
  float left = 0, top = 0, right = 0, bottom = 0;
  Clock::time_point seen{};

  bool Contains(double x, double y) const {
    return Clock::now() - seen <= kVisibleFor &&
           x >= left - 12 && x <= right + 12 && y >= top - 6 && y <= bottom + 6;
  }
};

struct DialogSelection {
  int choice;
  bool confirm;
  Clock::time_point expires;
};

std::mutex g_dialog_mutex;
DialogId g_dialog;
std::array<DialogBox, 2> g_dialog_boxes;
std::optional<DialogSelection> g_dialog_selection;

DialogId CurrentDialog(const uint8_t* base) {
  const uint32_t dialog = Load(base, kDialogSlot);
  if (!ObjectAddress(dialog) || Load(base, dialog) != kDialogVtable ||
      Load(base, dialog + 0x10) != 2 || !Load(base, dialog + 0x778)) return {};
  const uint32_t type = Load(base, dialog + 0x704);
  if ((type != 2 && type != 3) || Load(base, dialog + 0x708) != 2) return {};
  return {dialog, Load(base, dialog + 0x700)};
}

uint32_t DialogLabelId(const uint8_t* text) {
  // The choice components use UTF-8; the font renderer uses UTF-16.
  uint32_t hash = 2166136261u;
  for (size_t i = 0; i < 48;) {
    const uint8_t first = text[i++];
    if (!first) return hash;
    uint32_t code = first;
    if (first >= 0x80) {
      const int extra = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
      if (first < 0xc2 || first > 0xf4 || i + extra > 48) return 0;
      code = first & (0x7f >> (extra + 1));
      for (int c = 0; c < extra; ++c) {
        const auto next = text[i++];
        if ((next & 0xc0) != 0x80) return 0;
        code = (code << 6) | (next & 0x3f);
      }
      if (code > 0x10ffff) return 0;
      if (code >= 0x10000) {
        code -= 0x10000;
        hash = (hash ^ (0xd800 + (code >> 10))) * 16777619u;
        code = 0xdc00 + (code & 0x3ff);
      }
    }
    hash = (hash ^ code) * 16777619u;
  }
  return 0;
}

void UpdateDialog(PPCContext& ctx, uint8_t* base, DialogId dialog) {
  if (!dialog.object || dialog.object != ctx.r3.u32) return;
  std::optional<DialogSelection> selection;
  {
    std::lock_guard lock(g_dialog_mutex);
    if (g_dialog == dialog) selection = std::exchange(g_dialog_selection, std::nullopt);
  }
  if (!selection || Clock::now() >= selection->expires) return;
  if (Load(base, dialog.object + 0x40) != static_cast<uint32_t>(selection->choice)) {
    PPCContext call = ctx;
    call.r4.u64 = 1 - selection->choice;
    sub_828330A8(call, base);
  }
  if (selection->confirm && !Wwe13TryMenuMouseButton(kConfirm)) {
    std::lock_guard lock(g_dialog_mutex);
    if (g_dialog == dialog && !g_dialog_selection) g_dialog_selection = selection;
  }
}

uint16_t ShortAction(MenuMouseAction action) {
  switch (action) {
    case MenuMouseAction::kBack: return kBack;
    case MenuMouseAction::kStart: return kStart;
    case MenuMouseAction::kUp: return kUp;
    case MenuMouseAction::kDown: return kDown;
    default: return 0;
  }
}

struct MenuTarget {
  uint32_t catalog;
  uint32_t row;
  bool enter_preview;
  bool choose;
  Clock::time_point expires;
};

struct MenuMove {
  uint32_t menu;
  uint32_t row;
};

thread_local const MenuMove* g_menu_move = nullptr;

struct Column {
  uint32_t model = 0;
  uint32_t nodes = 0;
  uint32_t ids = 0;
  uint32_t node_count = 0;
  uint32_t catalog = 0;
  uint32_t first = 0;
  uint32_t visible = 0;
};

Column ReadColumn(const uint8_t* base, uint32_t menu, uint32_t mode, bool preview) {
  const uint32_t index = preview ? 0 : 1;
  const uint32_t model = menu + 0x1e4 + (9 * mode + index) * 0x1f8;
  const uint32_t view = Load(base, menu + (preview ? 0x2670 : 0x266c));
  if (!ObjectAddress(view)) return {};
  const uint32_t ids = Load(base, view);
  const uint32_t handle = Load(base, view + 0x14);
  if (!ObjectAddress(ids) || !ObjectAddress(handle)) return {};
  const uint32_t instance = Load(base, handle + 0xc);
  if (!ObjectAddress(instance)) return {};
  const uint32_t scene = Load(base, instance + 4);
  const uint32_t nodes = Load(base, instance + 0xc);
  if (!ObjectAddress(scene) || !ObjectAddress(nodes)) return {};
  const uint32_t first = Load(base, model);
  const uint32_t count = Load(base, model + 0x10);
  if (count > 20 || first >= count) return {};
  const uint32_t slots = std::min(Load(base, view + 4), 8u);
  return {model, nodes, ids, Load(base, scene + 0xc), Load(base, model + 8),
          first, std::min(slots, count - first)};
}

std::optional<MenuTarget> HitMenuRow(const uint8_t* base, const Column& active,
                                     const Column& preview, Pointer pointer) {
  std::optional<MenuTarget> result;
  double closest = 1e9;
  for (bool child : {false, true}) {
    if (child && pointer.action != MenuMouseAction::kConfirm) continue;
    const Column& column = child ? preview : active;
    for (uint32_t i = 0; i < column.visible; ++i) {
      const uint32_t id = Load(base, column.ids + i * 4);
      if (id >= column.node_count) continue;
      const uint32_t node = Load(base, column.nodes + id * 4);
      if (!ObjectAddress(node) || !Load(base, node + 0x1f0) || !Load(base, node + 0x1f4))
        continue;

      const double dx = std::abs(pointer.x - (LoadFloat(base, node + 0x230) - 640));
      const double dy = std::abs(pointer.y - (LoadFloat(base, node + 0x234) - 360));
      if (!(dx < 128 && dy < 12.5 && dx + dy < closest)) continue;
      const auto row = Load(base, column.model + 0xb8 + 4 * (column.first + i));
      if (row >= 20) continue;
      result = MenuTarget{column.catalog, row, child, pointer.action == MenuMouseAction::kConfirm,
                          Clock::now() + kTargetTimeout};
      closest = dx + dy;
    }
  }
  return result;
}

std::optional<uint32_t> UpdateMainMenu(uint8_t* base, uint32_t menu, uint32_t mode) {
  static uint64_t last_generation = 0;
  static std::optional<MenuTarget> target;
  const auto active = ReadColumn(base, menu, mode, false);
  if (!active.visible || CurrentDialog(base).object) {
    InvalidatePointer(menu);
    return std::nullopt;
  }
  const auto preview = ReadColumn(base, menu, mode, true);
  const auto pointer = ReadPointer({menu, active.catalog, mode});
  if (pointer.generation != std::exchange(last_generation, pointer.generation)) target.reset();

  if (pointer.short_button_pending) {
    target.reset();
    return std::nullopt;
  }
  const auto& event = pointer.event;
  if (event) {
    if (!target || !target->choose || event->action == MenuMouseAction::kConfirm)
      target = HitMenuRow(base, active, preview, *event);
  }
  if (!target) return std::nullopt;
  if (Clock::now() >= target->expires) {
    target.reset();
    return std::nullopt;
  }
  // Selecting a preview row first enters that exact submenu via the game's A action.
  if (target->enter_preview) {
    if (preview.catalog != target->catalog || !preview.visible) {
      target.reset();
    } else if (Wwe13TryMenuMouseButton(kConfirm)) {
      target->enter_preview = false;
    }
    return std::nullopt;
  }
  if (active.catalog != target->catalog) return std::nullopt;
  const uint32_t selected = Load(base, menu + 0x160);
  if (selected != target->row) return target->row;
  if (!target->choose || Wwe13TryMenuMouseButton(kConfirm)) target.reset();
  return std::nullopt;
}

struct Cell {
  uint32_t column, row;
  bool operator==(const Cell&) const = default;
};

std::optional<Cell> HitPortrait(Pointer pointer) {
  // The Xbox roster places 22 portraits on 44x54 cells in UI canvas units.
  const double x = pointer.x + 640 - 176;
  const double y = pointer.y + 360 - 374;
  if (!(x >= 0 && x < 22 * 44 && y >= 0 && y < 4 * 54)) return std::nullopt;
  return Cell{static_cast<uint32_t>(x / 44), static_cast<uint32_t>(y / 54)};
}

bool CellOccupied(const uint8_t* base, uint32_t grid, Cell cell) {
  const uint32_t page = Load(base, grid + 0x58);
  if (page >= 5) return false;
  const uint32_t descriptor = grid + page * 12;
  if (cell.column >= Load(base, descriptor + 0x30) || cell.row >= Load(base, descriptor + 0x34))
    return false;
  const uint32_t rows = Load(base, descriptor + 0x38);
  if (!ObjectAddress(rows)) return false;
  const uint32_t row = Load(base, rows + cell.row * 4);
  return ObjectAddress(row) && Load(base, row + cell.column * 4) != UINT32_MAX;
}

struct RosterTarget {
  Cell cell;
  bool choose;
  bool claim_sent = false;
  Clock::time_point expires;
};

struct RosterMove {
  uint32_t grid_cursor;
  uint32_t player;
  Cell cell;
};

thread_local const RosterMove* g_roster_move = nullptr;

bool MoveRosterCursor(PPCContext& ctx, uint8_t* base, uint32_t roster, uint32_t cursor,
                      uint32_t player, Cell cell) {
  if (Cell{Load(base, cursor + 0x50), Load(base, cursor + 0x40)} == cell) return true;
  const uint32_t grid_cursor = Load(base, roster + 0xddc8);
  if (player >= 6 || !ObjectAddress(grid_cursor) || Load(base, grid_cursor + 0x10) != roster)
    return false;
  const RosterMove move{grid_cursor, player, cell};
  const auto* previous = std::exchange(g_roster_move, &move);
  PPCContext call = ctx;
  call.r3.u64 = cursor;
  call.r4.u64 = 1;
  sub_82794F90(call, base);
  g_roster_move = previous;
  if ((call.r3.u32 != 3 && call.r3.u32 != 4) ||
      Cell{Load(base, cursor + 0x50), Load(base, cursor + 0x40)} != cell)
    return false;
  call = ctx;
  call.r3.u64 = cursor;
  call.r4.u64 = 0;
  sub_827983B0(call, base);
  return true;
}

void UpdateRoster(PPCContext& ctx, uint8_t* base, uint32_t roster, uint32_t grid) {
  static uint64_t last_context_generation = 0;
  static std::optional<RosterTarget> target;
  uint32_t cursor = 0, unclaimed = 0;
  for (uint32_t i = 0; i < 6; ++i) {
    const uint32_t object = Load(base, roster + 0x2c + i * 4);
    if (!ObjectAddress(object) || Load(base, object + 0x108) != roster) continue;
    const uint32_t phase = Load(base, object + 0x1b0c);
    // Player 2 and CPU-controlled opponent slots enter the same roster-picking phase.
    if (phase == 4 && Load(base, object + 0x8dc4) == 0 &&
        (i < 2 || Load(base, object + 0x120) == 2)) {
      cursor = object;
      break;
    }
    if (i == 0 && phase == 0) unclaimed = object;
  }

  // Record input against the page and cursor object visible when it arrives.
  // The unclaimed first player retains its cursor object when it joins.
  const auto pointer = ReadPointer({roster, Load(base, grid + 0x58), cursor ? cursor : unclaimed});
  if (pointer.context_generation != std::exchange(last_context_generation, pointer.context_generation) ||
      pointer.short_button_pending) {
    target.reset();
  }
  if (pointer.short_button_pending) return;
  const auto& event = pointer.event;
  if (event) {
    if (!target || !target->choose || event->action == MenuMouseAction::kConfirm) {
      target.reset();
      if (const auto cell = HitPortrait(*event); cell && CellOccupied(base, grid, *cell)) {
        target = RosterTarget{.cell = *cell, .choose = event->action == MenuMouseAction::kConfirm,
                              .expires = Clock::now() + kTargetTimeout};
      }
    }
  }
  if (!target) return;
  if (Clock::now() >= target->expires || !CellOccupied(base, grid, target->cell)) {
    target.reset();
    return;
  }
  if (!cursor) {
    if (target->choose && unclaimed && !target->claim_sent)
      target->claim_sent = Wwe13TryMenuMouseButton(kConfirm);
    return;
  }
  if (!MoveRosterCursor(ctx, base, roster, cursor, Load(base, cursor + 0x114), target->cell)) {
    target.reset();
    return;
  }
  if (!target->choose || Wwe13TryMenuMouseButton(kConfirm)) target.reset();
}

}  // namespace

int Wwe13DialogChoiceForText(const uint8_t* base, uint32_t text_id) {
  const auto dialog = CurrentDialog(base);
  if (!dialog.object) return -1;
  const uint32_t scene = Load(base, dialog.object + 0x798);
  if (!ObjectAddress(scene) || Load(base, scene + 0x18) <= 0x92) return -1;
  const uint32_t components = Load(base, scene + 8);
  if (!ObjectAddress(components)) return -1;
  for (int i = 0; i < 2; ++i) {
    // The dialog's two choice labels are scene components 0x91 and 0x92.
    const auto label = Load(base, components + (0x91 + i) * 0xc0 + 0xa4);
    if (ObjectAddress(label) && DialogLabelId(base + label) == text_id) return i;
  }
  return -1;
}

void Wwe13ObserveDialogChoice(const uint8_t* base, int choice, float left, float top,
                              float right, float bottom) {
  const auto dialog = CurrentDialog(base);
  if (!dialog.object || choice < 0 || choice >= 2 || bottom <= top || right <= left) return;
  const float center = (left + right) / 2;
  if ((choice == 0 && center >= -10) || (choice == 1 && center <= 10)) return;
  std::lock_guard lock(g_dialog_mutex);
  if (g_dialog != dialog) {
    g_dialog = dialog;
    g_dialog_boxes = {};
    g_dialog_selection.reset();
  }
  g_dialog_boxes[choice] = {left, top, right, bottom, Clock::now()};
}

bool Wwe13RecordDialogPointer(double x, double y, MenuMouseAction action) {
  if (action != MenuMouseAction::kHover && action != MenuMouseAction::kConfirm) return false;
  std::lock_guard lock(g_dialog_mutex);
  if (!g_dialog.object) return false;
  for (int i = 0; i < 2; ++i) {
    if (!g_dialog_boxes[i].Contains(x, y)) continue;
    if (!g_dialog_selection || !g_dialog_selection->confirm || action == MenuMouseAction::kConfirm) {
      g_dialog_selection = DialogSelection{i, action == MenuMouseAction::kConfirm,
                                           Clock::now() + kVisibleFor};
    }
    return true;
  }
  return false;
}

bool Wwe13RecordMenuPointer(double x, double y, MenuMouseAction action) {
  std::lock_guard lock(g_pointer_mutex);
  if (!g_pointer.context.owner || Clock::now() - g_pointer.seen > kVisibleFor) return false;
  if (const uint16_t button = ShortAction(action)) {
    g_pointer.pending.reset();
    if (g_pointer.buttons.size() < kMaxShortButtons) g_pointer.buttons.push_back(button);
    return true;
  }
  if (action != MenuMouseAction::kHover || !g_pointer.pending ||
      g_pointer.pending->action == MenuMouseAction::kHover) {
    g_pointer.pending = Pointer{x, y, action};
  }
  return true;
}

void Wwe13CancelMenuTarget() {
  {
    std::lock_guard lock(g_dialog_mutex);
    g_dialog_selection.reset();
  }
  std::lock_guard lock(g_pointer_mutex);
  g_pointer.pending.reset();
  ++g_pointer.generation;
  ++g_pointer.context_generation;
}

void Wwe13ClearMenuPointer() {
  Wwe13CancelMenuTarget();
  InvalidatePointer(0);
}

extern "C" REX_FUNC(sub_82784590) {
  const uint32_t input = ctx.r3.u32;
  const uint32_t menu = input - 0x14;
  if (REXCVAR_GET(wwe13_pause_menu_mouse) && Load(base, menu) == kMainMenuVtable) {
    const uint32_t mode = Load(base, menu + 0x10c);
    const uint32_t group = Load(base, menu + 0x16c);
    const uint32_t modal = Load(base, menu + 0x1b4);
    if (mode <= 1 && group < 1000 && ObjectAddress(modal) && !Load(base, modal + 0x38)) {
      const auto target = UpdateMainMenu(base, menu, mode);
      const uint32_t device = Load(base, input + 0x28);
      if (target && device < 7 && !Load(base, input + 0x54)) {
        const bool down = *target > Load(base, menu + 0x160);
        const uint32_t mask = Load(base, 0x82011808 + 16 * device + (down ? 8 : 0));
        const MenuMove move{menu, *target};
        const auto* previous = std::exchange(g_menu_move, &move);
        Store(base, input + 0x54, mask);
        __imp__sub_82784590(ctx, base);
        Store(base, input + 0x54, Load(base, input + 0x54) & ~mask);
        g_menu_move = previous;
        return;
      }
    } else {
      InvalidatePointer(menu);
    }
  }
  __imp__sub_82784590(ctx, base);
}

extern "C" REX_FUNC(sub_82780ED0) {
  // The two call sites are the original Up and Down candidate loops. Skip
  // intermediate candidates so the native handler selects the target in one update.
  if (g_menu_move && ctx.r3.u32 == g_menu_move->menu &&
      (ctx.lr == 0x827849fc || ctx.lr == 0x82784b4c) && ctx.r5.u32 != g_menu_move->row) {
    ctx.r3.s64 = -1;
    return;
  }
  __imp__sub_82780ED0(ctx, base);
}

extern "C" REX_FUNC(sub_8276DC40) {
  const uint32_t roster = ctx.r3.u32;
  if (REXCVAR_GET(wwe13_pause_menu_mouse) && Load(base, roster) == kRosterVtable &&
      Load(base, roster + 0xddb0) == 3 && Load(base, roster + 0xbd30) == 0 &&
      !CurrentDialog(base).object) {
    const uint32_t grid = Load(base, roster + 0xddc4);
    if (ObjectAddress(grid) && Load(base, grid + 0x4c) == 2) {
      UpdateRoster(ctx, base, roster, grid);
      __imp__sub_8276DC40(ctx, base);
      return;
    }
  }
  InvalidatePointer(roster);
  __imp__sub_8276DC40(ctx, base);
}

extern "C" REX_FUNC(sub_82775178) {
  if (!g_roster_move || ctx.r3.u32 != g_roster_move->grid_cursor ||
      ctx.r4.u32 != g_roster_move->player) {
    __imp__sub_82775178(ctx, base);
    return;
  }

  const auto cell = g_roster_move->cell;
  const uint32_t column = ctx.r7.u32, row = ctx.r8.u32;
  const Cell previous{Load(base, column), Load(base, row)};
  // The native resolver writes both the cursor coordinates and the per-player
  // grid record used to draw the 1P/2P marker. Give it a target with no D-pad step.
  constexpr uint32_t kMarkerColumn = 0x10fac;
  constexpr uint32_t kMarkerRow = 0x10fb0;
  const uint32_t record = ctx.r3.u32 + ctx.r4.u32 * 32;
  const Cell marker{Load(base, record + kMarkerColumn), Load(base, record + kMarkerRow)};
  Store(base, column, cell.column);
  Store(base, row, cell.row);
  ctx.r5.u64 = 0;
  ctx.r6.u64 = 0;
  __imp__sub_82775178(ctx, base);
  if (Cell{Load(base, column), Load(base, row)} != cell) {
    // The keyboard path can fall back to another cell. Keep the current
    // selection if the exact cell under the mouse failed validation.
    Store(base, column, previous.column);
    Store(base, row, previous.row);
    Store(base, record + kMarkerColumn, marker.column);
    Store(base, record + kMarkerRow, marker.row);
  }
}

extern "C" REX_FUNC(sub_82832090) {
  if (REXCVAR_GET(wwe13_pause_menu_mouse)) UpdateDialog(ctx, base, CurrentDialog(base));
  __imp__sub_82832090(ctx, base);
}
