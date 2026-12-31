#include "tap_band.h"

#include "../gl_compat.h"  // is_touch_mode
#include "../touch_controls.h"  // touch_one_handed / touch_one_hand_side
#include "../typer.h"

TapBand TapBand::return_to_menu() {
  return is_touch_mode() ? TapBand(0.5f, -424, 20, 54.0f, false, true)
                         : TapBand(0.5f, -420, 13, 50.0f, false, true);
}

float TapBand::touch_spread() {
  float stretch = Typer::scaled_window_height / Typer::original_window_height;
  return stretch > 1.0f ? 1.0f + 0.5f * (stretch - 1.0f) : 1.0f;
}

// Replay controls: side-by-side thirds at one height, clear of the exit
// band below (its reach tops out around -370). Landscape geometry —
// bottom_lift() re-anchors the whole stack for portrait.
const TapBand TapBand::replay_slower(0.18f, -290, 22, 36.0f, false, false,
                                     0.00f, 0.35f);
const TapBand TapBand::replay_pause(0.50f, -290, 22, 36.0f, false, false,
                                    0.35f, 0.65f);
const TapBand TapBand::replay_faster(0.82f, -290, 22, 36.0f, false, false,
                                     0.65f, 1.00f);

float TapBand::bottom_lift() {
  // Negative in portrait (the stretched half-height), pushing anchors back
  // down to the bottom edge they were tuned against; exactly 0 in
  // landscape, where scaled == original.
  return (float)Typer::original_window_height - Typer::scaled_window_height;
}

TapBand TapBand::lifted(float dy) const {
  return TapBand(nx, y + dy, size, pad, to_top, to_bottom, nx_min, nx_max);
}

// Landscape: name lines at 230 / 80 / -70 (pitch 150, the touch board
// list's), the action zones 54 under each: block 2's zone bottoms out at
// -196, clear of the anon band (its zone starts at -232) and of every
// bottom band (the exit zone starts at -370). Portrait multiplies the
// anchors and the pads by touch_spread, so the same clearances hold.
float TapBand::roster_heading_y() { return 345.0f * touch_spread(); }
float TapBand::roster_row_y(int block) {
  return (230.0f - 150.0f * block) * touch_spread();
}

TapBand TapBand::roster_action(int block, bool ban_half, bool split) {
  float k = touch_spread();
  float y = roster_row_y(block) - 54.0f * k;
  // CONFIRM KICK (12 glyphs) is 576 wide at 24: inside its 640-wide half.
  const int size = 24;
  float pad = 48.0f * k - size;
  if (pad > 60.0f) pad = 60.0f;
  if (!split)
    return TapBand(0.5f, y, size, pad, false, false, 0.15f, 0.85f);
  return ban_half ? TapBand(0.71f, y, size, pad, false, false, 0.50f, 0.95f)
                  : TapBand(0.29f, y, size, pad, false, false, 0.05f, 0.50f);
}

TapBand TapBand::roster_anon() {
  return TapBand(0.5f, -266.0f * touch_spread(), 18, 34.0f);
}

const TouchZone TouchZone::zoom_in (0.88f, 0.40f, 1.0f, 0.50f);
const TouchZone TouchZone::zoom_out(0.88f, 0.50f, 1.0f, 0.60f);

// See the header note: HANDEDNESS LEFT mirrors the column (both input
// methods — the two-hand layout flips wholesale with it).
TouchZone TouchZone::zoom_in_placed() {
  return touch_layout_mirrored() ? zoom_in.mirrored_x() : zoom_in;
}
TouchZone TouchZone::zoom_out_placed() {
  return touch_layout_mirrored() ? zoom_out.mirrored_x() : zoom_out;
}

TapBand TapBand::for_pointer() const {
  if (is_touch_mode()) return *this;
  // A mouse lands where it is pointed: no finger pad, and no edge run —
  // an edge band exists so a thumb near the bezel still counts, which is
  // not a thing a cursor does.
  return TapBand(nx, y, size, 6.0f, false, false, nx_min, nx_max);
}

void TapBand::draw(const char *text, int time) const {
  float vx = (2.0f * nx - 1.0f) * Typer::scaled_window_width;
  Typer::draw_centered(vx, y, text, (float)size, time);
}

bool TapBand::contains(float tx, float ty) const {
  if (tx < nx_min || tx > nx_max) return false;
  float vy = (1.0f - 2.0f * ty) * Typer::scaled_window_height;
  float mid = y - size;  // centre of the glyph box (glyphs reach y - 2*size)
  float half = size + pad;
  if (!to_top && vy > mid + half) return false;
  if (!to_bottom && vy < mid - half) return false;
  return true;
}
