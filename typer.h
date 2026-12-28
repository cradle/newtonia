#ifndef TYPER_H
#define TYPER_H

#include "glship.h"
#include "mesh.h"
#include <string>
class GLShip;

class Typer {
public:
  // Selection cursor for a draw_centered row: "> ITEM <" when selected,
  // "  ITEM  " when not. Both forms pad symmetrically, so the item's own
  // glyphs sit on the centre line either way — a bare "> " prefix shifted
  // every selected row right by half a cursor's width.
  static std::string cursored(const std::string &text, bool selected);
  static void draw_lefted(float x, float y, int number, float size = 1, int time = 0);
  static void draw(float x, float y, int number, float size = 1, int time = 0);
  static void draw(float x, float y, const char *text, float size = 1, int time = 0);
  static void draw_centered(float x, float y, int number, float size = 1, int time = 0);
  static void draw_centered(float x, float y, const char *text, float size = 1, int time = 0);
  static void draw_lives(float x, float y, const GLShip *ship, float size = 1, int time = 0);
  static void draw(float x, float y, char character, float size = 1, int time = 0);
  // Centred text with an optional "verified" tick after it (netplay identity
  // attestation, NETPLAY.md V0). The tick is drawn LARGER than the text and
  // so cannot ride the string — this draws the pair as one centred unit.
  // `suffix` (the badge rows' score, ": 4200") joins that unit AFTER the
  // tick, at plain text size — the tick must sit beside the identity it
  // vouches for, never after the score. verified == false is exactly
  // draw_centered() of text (+ " " + suffix when one is given).
  static void draw_centered_verified(float x, float y, const char *text,
                                     float size, bool verified, int time = 0,
                                     const char *suffix = nullptr);
  static void draw_button(float x, float y, char c, float size = 1);
  static void resize(int width, int height);
  static void cleanup();
  // Batch support: read-only access to a glyph's retained CPU builder and
  // the current text colour, so many labels can be baked into ONE mesh
  // (AsteroidDrawer's dead-asteroid score labels) instead of one Typer draw
  // + two viewport swaps each. NULL for glyphs without a prebuilt builder.
  static const MeshBuilder *glyph_builder(unsigned char c);
  static const float *text_colour();
  // Draw the following text at a dim green (an unavailable row) until
  // called again with false. Callers set it around a draw and clear it.
  static void set_dimmed(bool dimmed);
  // The verified-tick glyph's character slot. A CONTROL byte deliberately:
  // net_sanitize_name() strips control bytes as a security boundary, so a
  // peer cannot smuggle this character into a display name and fake an
  // attestation. It is also absent from net_name_char_drawable's whitelist.
  static const char VERIFIED_TICK = '\x01';
  // Inline controller button: this byte before a face-button label's one
  // character ("press " + BUTTON_MARK + "A") draws that character circled
  // by draw_button, in the column it would have taken as plain text — the
  // physical-button look of the F1 card, inside a sentence. The mark takes
  // no column of its own (draw_centered skips it), and the button's
  // neighbours in a hint are spaces, which the ring's overhang fills.
  // Another CONTROL byte, so like the tick a peer name can never carry one.
  static const char BUTTON_MARK = '\x06';
  // A pad button label ready to go into a hint line: a face button (one
  // letter, or a PlayStation shape) gets BUTTON_MARK in front, so it draws
  // circled like the physical button; a word (LB, START, VIEW BUTTON) and
  // the unbound marker come back unchanged. Every hint that names a pad
  // button goes through this, so no screen spells a bare "B".
  static std::string button_text(const char *label);
  static const int original_window_width, original_window_height;
  static float scaled_window_width, scaled_window_height;
  static int window_width, window_height;
  static float aspect_ratio;
  static float window_x_scale, window_y_scale, scale;

private:
  static float colour[3];
  static void pre_draw(float x, float y, float size = 1);
  static void post_draw();
  static void draw_life(float x, float y, const GLShip *ship, float size = 1);
  static void init_meshes();
  static Mesh* char_meshes[256];
  static bool meshes_initialized;
};

#endif
