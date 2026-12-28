#include "typer.h"
#include "pad_style.h"

#include "net_identity.h"  // declares net_name_char_drawable (defined here)

#include <cstdio>
#include <cstring>
#include <map>
#include <math.h>
#include <set>
#include <string>
#include <vector>
#include "glship.h"
#include "gl_compat.h"
#include "mat4.h"

float Typer::colour[] = {0.0f,1.0f,0.0f};
Mesh* Typer::char_meshes[256] = {};
bool Typer::meshes_initialized = false;

// CPU copies of the glyph geometry (aliased upper/lower like char_meshes),
// kept so whole strings can be assembled into one cached mesh: one
// thick-line draw per string instead of one per character — the per-draw
// CPU projection + stream upload in gles2_draw_thick_lines_mvp() made
// per-char HUD text a measurable slice of the Android frame.
static MeshBuilder* s_char_builders[256] = {};
static std::map<std::string, Mesh*> s_string_meshes;

// Build (or fetch) the combined mesh for a whole string. Glyphs are baked at
// their per-column offset in glyph-local units (advance = 2.0), so the one
// pre_draw(x, y, size) transform positions the entire string exactly where
// the per-char path would have. Returns NULL if any drawable char has no
// prebuilt builder (the animated char) — caller falls back to per-char.
static Mesh* string_mesh(const char* text) {
  auto it = s_string_meshes.find(text);
  if (it != s_string_meshes.end()) return it->second;

  MeshBuilder combined;
  int col = 0;
  for (const char* c = text; *c; c++) {
    unsigned char uc = (unsigned char)*c;
    if (uc == '\'') continue;  // no glyph, no gap (matches Typer::draw)
    MeshBuilder* gb = s_char_builders[uc];
    if (gb) combined.append_translated(*gb, col * 2.0f);
    else if (uc != ' ') return NULL;  // animated/unknown glyph: per-char path
    col++;
  }
  combined.flatten_to_lines();

  // Bound the cache: scores and countdowns mint new strings over a long
  // session. Dropping everything on overflow is a one-frame rebuild.
  if (s_string_meshes.size() >= 512) {
    for (auto& e : s_string_meshes) delete e.second;
    s_string_meshes.clear();
  }
  Mesh* m = new Mesh();
  m->upload(combined);
  s_string_meshes[text] = m;
  return m;
}
const int Typer::original_window_width = 800;
int Typer::window_width = Typer::original_window_width;
float Typer::scaled_window_height = Typer::window_height;
const int Typer::original_window_height = 600;
int Typer::window_height = Typer::original_window_height;
float Typer::scaled_window_width = Typer::window_width;
float Typer::scale = 1.0f;
float Typer::window_x_scale = 1.0f;
float Typer::window_y_scale = 1.0f;
float Typer::aspect_ratio = window_width / window_height;
//}
 void Typer::draw_centered(float x, float y, int number, float size, int time) {
   int length = -1;
   int temp = number/10;
   while(temp != 0) {
     temp /= 10;
     length++;
   }
   draw(x+(length+0.5)*size, y, number, size, time);
}

void Typer::resize(int x, int y) {
  window_width = x;
  window_height = y;
  window_x_scale = (float)window_width / (float)original_window_width;
  window_y_scale = (float)window_height / (float)original_window_height;
  scale = window_x_scale;
  aspect_ratio = (float)window_x_scale / (float)window_y_scale;
  if(window_y_scale < window_x_scale) {
    scale = window_y_scale;
  }
  if(aspect_ratio > 1) {
    scaled_window_width = original_window_width * aspect_ratio;
    scaled_window_height = original_window_height;
  } else {
    scaled_window_width = original_window_width;
    scaled_window_height = original_window_height / aspect_ratio;
  }
  cout << "scale:" << scale << endl;
}

const MeshBuilder *Typer::glyph_builder(unsigned char c) {
  if (!meshes_initialized) init_meshes();
  return s_char_builders[c];
}

const float *Typer::text_colour() {
  return colour;
}

void Typer::set_dimmed(bool dimmed) {
  colour[1] = dimmed ? 0.35f : 1.0f;
}

std::string Typer::cursored(const std::string &text, bool selected) {
  return selected ? "> " + text + " <" : "  " + text + "  ";
}

void Typer::draw_lefted(float x, float y, int number, float size, int time) {
  int length = -1;
  int temp = number/10;
  while(temp != 0) {
    temp /= 10;
    length++;
  }
  draw(x+length*size*2, y, number, size, time);
}

void Typer::draw(float x, float y, int number, float size, int time) {
  // Anchor stays on the LAST digit (digits historically drew right-to-left
  // from x); the string path draws left-to-right, so shift the start left.
  char buf[16];
  snprintf(buf, sizeof(buf), "%d", number);
  size_t len = strlen(buf);
  draw(x - (float)(len - 1) * size * 2.0f, y, buf, size, time);
}

void Typer::draw_lives(float x, float y, const GLShip *ship, float size, int time) {
  for(int i = 0; i < ship->ship->lives; i++) {
    draw_life(x-i*size*2, y, ship, size);
  }
}

void Typer::draw_centered(float x, float y, const char * text, float size, int time) {
  // The font has no apostrophe glyph; draw() skips them entirely, so the
  // centering width must not count them either.
  size_t n = 0;
  for (const char *c = text; *c; c++)
    if (*c != '\'' && *c != BUTTON_MARK) n++;
  draw(x-size*(n+0.5)+size, y, text, size, time);
}

// Verified-tick layout. GAP is in COLUMN ADVANCES after the last character
// (an advance is 2 * size; the normal inter-glyph gap is 1 * size, so 0.6
// advances leaves 2.2 * size of air — enough that the tick reads as a mark
// about the name rather than its last letter). SCALE lifts it clear of the
// cap line so it registers without a second ink colour, which this HUD does
// not have (Typer::colour is fixed green).
static const float TICK_GAP = 0.6f;
static const float TICK_SCALE = 1.4f;

void Typer::draw_centered_verified(float x, float y, const char *text,
                                   float size, bool verified, int time,
                                   const char *suffix) {
  if (!verified) {
    // No tick: the suffix can simply ride the string, one space between.
    if (suffix && *suffix) {
      std::string joined = std::string(text) + " " + suffix;
      draw_centered(x, y, joined.c_str(), size, time);
    } else {
      draw_centered(x, y, text, size, time);
    }
    return;
  }
  size_t n = 0;
  for (const char *c = text; *c; c++)
    if (*c != '\'') n++;  // no apostrophe glyph — matches draw()/draw_centered
  size_t m = 0;
  if (suffix)
    for (const char *c = suffix; *c; c++)
      if (*c != '\'') m++;
  // Centre the UNIT: text's first column to the far edge of the tick — (n +
  // GAP) advances plus the tick's own width — plus, when a suffix rides
  // along, a full advance of air (the unverified branch's joining space
  // reads the same) and the suffix's m advances.
  float start = x - size * ((float)n + TICK_GAP + TICK_SCALE * 0.5f +
                            (m ? (float)m + 0.5f : 0.0f));
  draw(start, y, text, size, time);
  // pre_draw anchors a glyph by its CAP TOP, so a bigger glyph on the same y
  // would grow upward and sit high; this offset keeps the tick's ink centred
  // on the text's mid-line instead.
  draw(start + ((float)n + TICK_GAP) * 2.0f * size,
       y + size * (TICK_SCALE - 1.0f), VERIFIED_TICK, size * TICK_SCALE, time);
  if (m)
    draw(start + size * (((float)n + TICK_GAP) * 2.0f + TICK_SCALE + 2.0f),
         y, suffix, size, time);
}

std::string Typer::button_text(const char *label) {
  if (!label) return std::string();
  if (pad_label_is_face(label)) return std::string(1, BUTTON_MARK) + label;
  return label;
}

void Typer::draw(float x, float y, const char * text, float size, int time) {
  if (!meshes_initialized) init_meshes();
  // Inline buttons: draw the line with each marked character blanked (so
  // the rest still takes the cached whole-string mesh), then ring each
  // button in the column it left.
  if (strchr(text, BUTTON_MARK)) {
    std::string plain;
    std::vector<std::pair<unsigned int, char> > buttons;
    unsigned int col = 0;
    for (const char *c = text; *c; c++) {
      if (*c == '\'') { plain += *c; continue; }  // no column, as below
      if (*c == BUTTON_MARK && c[1]) {
        c++;
        buttons.push_back(std::make_pair(col, *c));
        plain += ' ';
      } else if (*c == BUTTON_MARK) {
        continue;  // a trailing mark marks nothing
      } else {
        plain += *c;
      }
      col++;
    }
    draw(x, y, plain.c_str(), size, time);
    for (size_t i = 0; i < buttons.size(); i++)
      draw_button(x + buttons[i].first * size * 2, y, buttons[i].second, size);
    return;
  }
  // Whole string as one cached mesh where possible: one thick-line draw
  // instead of one per character. string_mesh() returns NULL for strings
  // containing the animated char — those take the per-char path below.
  if (text[0] && text[1]) {
    Mesh* m = string_mesh(text);
    if (m) {
      pre_draw(x, y, size);
      m->draw_tinted(colour[0], colour[1], colour[2], 1.0f);
      post_draw();
      return;
    }
  }
  unsigned int col = 0;
  for(unsigned int i = 0; i < strlen(text); i++) {
    if (text[i] == '\'') continue;  // no apostrophe glyph — skip, no gap
    draw(x+col*size*2, y, text[i], size, time);
    col++;
  }
}

static float s_saved_vp[16];
static float s_saved_line_core_scale = 0.1f;

void Typer::pre_draw(float x, float y, float size) {
  gles2_get_mvp(s_saved_vp);
  float tx = x * scale, ty = y * scale - 2.0f * size * scale;
  float sx = size * scale, sy = size * scale;
  float char_vp[16];
  mat4_translate(char_vp, s_saved_vp, tx, ty, 0.0f);
  mat4_scale(char_vp, char_vp, sx, sy, 1.0f);
  gles2_set_vp(char_vp);
  glLineWidth(1.1f * scale);
  // Keep text at the legacy thin core weight even on platforms (web) whose
  // default core scale is thicker for game-world strokes.
  s_saved_line_core_scale = gles2_get_line_core_scale();
  gles2_set_line_core_scale(0.1f);
}

void Typer::post_draw() {
  gles2_set_vp(s_saved_vp);
  gles2_set_line_core_scale(s_saved_line_core_scale);
}

void Typer::draw_life(float x, float y, const GLShip* ship, float size) {
  pre_draw(x,y,size);
  ship->draw_body();
  post_draw();
}

// Geometry constants shared between init_meshes() and the animated-char fallback.
// These match the local variables that were previously declared inside draw(char).
static const float TQ  = 0.25f;        // quarter_size
static const float TH  = 2.0f;         // height
static const float TMU = TH - TQ;      // mid_upper_height  = 1.75
static const float TM  = TH * 0.6f;    // mid_height        = 1.2
static const float TML = TM - TQ;      // mid_lower_height  = 0.95
static const float TW  = 1.0f;         // width
static const float TMW = TW * 0.67f;   // mid_width         = 0.67
static const float TC  = TW / 2.0f;    // center            = 0.5

// Upload the vertex geometry for every supported character into a GPU Mesh so
// that draw(char) becomes pre_draw + draw_tinted + post_draw instead of many
// individual glBegin/glEnd pairs.
// The animated character (case '©') is excluded; its mesh pointer stays null.
// Which characters the font can draw — the pure-data mirror of the glyph
// uploads in init_meshes() below, kept in THIS file so a glyph added or
// removed there is edited alongside its entry here. Declared in
// net_identity.h (net_sanitize_name filters peer display names through it)
// because the net layer must stay free of typer.h's SDL/GL includes.
// Deliberately excludes the fallback-path glyphs ('?' and the animated ©):
// they draw, but per-char only, and have no place in a player name.
// It also excludes Typer::VERIFIED_TICK, and that exclusion is a SECURITY
// one rather than a cosmetic one: a name allowed to contain the tick could
// forge an attestation badge. The whitelist below is the second line of
// defence — the first is net_sanitize_name stripping control bytes, which
// the tick's slot deliberately is.
bool net_name_char_drawable(char c) {
  if (c >= 'A' && c <= 'Z') return true;
  if (c >= 'a' && c <= 'z') return true;
  if (c >= '0' && c <= '9') return true;
  switch (c) {
    case ' ': case '-': case '.': case ',': case '+': case '/':
    case '(': case ')': case '[': case ']': case '<': case '>': case '=':
    case '#':
      return true;
  }
  return false;
}

void Typer::init_meshes() {
  meshes_initialized = true;

  // Helper: build a mesh for character c from a MeshBuilder.
  // flatten_to_lines() merges multi-group line meshes into a single GL_LINES
  // group, which avoids WebGL per-attribute state caching bugs on some
  // drivers (Safari/Metal, Emscripten FULL_ES2) that elide the second
  // glVertexAttribPointer call when its parameters match the first group's call.
  auto upload = [](unsigned char c, MeshBuilder& mb) {
    mb.flatten_to_lines();
    char_meshes[c] = new Mesh();
    char_meshes[c]->upload(mb);
    delete s_char_builders[c];
    s_char_builders[c] = new MeshBuilder(mb);   // CPU copy for string_mesh()
  };

  { MeshBuilder mb;
    mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(0,TM); mb.vertex(TW,TM);
    mb.end(); upload('-', mb); }

  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(0,TH*0.65f); mb.vertex(TW,TH*0.65f);
    mb.vertex(0,TH*0.35f); mb.vertex(TW,TH*0.35f);
    mb.end(); upload('=', mb); }

  // A short baseline dash, NOT a GL_POINTS vertex: an unsized point
  // rasterizes as one device pixel — invisible on retina/high-DPI (the
  // leaderboard SEASON row was the first prominent dotted string and its
  // dots simply didn't show). Lines go through the thickening path on
  // every platform. (The '?' glyph's dot is the same dash in its own
  // mesh — it was the text path's last GL_POINTS draw, and a field GPU
  // drops whole point draws; see CLAUDE.md "Particles".)
  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(TW*0.38f, TH*0.125f); mb.vertex(TW*0.62f, TH*0.125f);
    mb.end(); upload('.', mb); }

  // ':' — the netplay badge rows' score separator ("BOB - DESKTOP : 4200").
  // Two of the '.' glyph's dashes: one at the '.' baseline spot, one at the
  // '-' dash's height. Like '%', drawable but deliberately NOT in the
  // net_name_char_drawable whitelist — HUD punctuation, not a name character.
  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(TW*0.38f, TM); mb.vertex(TW*0.62f, TM);
    mb.vertex(TW*0.38f, TH*0.125f); mb.vertex(TW*0.62f, TH*0.125f);
    mb.end(); upload(':', mb); }

  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(0,TM); mb.vertex(TW,TM);
    mb.vertex(TW*0.5f,1.75f); mb.vertex(TW*0.5f,0.25f);
    mb.end(); upload('+', mb); }

  // '#' — two verticals, two horizontals (the leaderboard rank prefix).
  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(TW*0.33f,0); mb.vertex(TW*0.33f,TH);
    mb.vertex(TW*0.67f,0); mb.vertex(TW*0.67f,TH);
    mb.vertex(0,TH*0.63f); mb.vertex(TW,TH*0.63f);
    mb.vertex(0,TH*0.37f); mb.vertex(TW,TH*0.37f);
    mb.end(); upload('#', mb); }

  // '%' — full-height diagonal plus two small squares (top-left,
  // bottom-right). The upload progress label's glyph.
  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(0,0); mb.vertex(TW,TH);                       // the slash
    mb.vertex(0,TH); mb.vertex(TW*0.3f,TH);                 // top-left box
    mb.vertex(TW*0.3f,TH); mb.vertex(TW*0.3f,TH*0.7f);
    mb.vertex(TW*0.3f,TH*0.7f); mb.vertex(0,TH*0.7f);
    mb.vertex(0,TH*0.7f); mb.vertex(0,TH);
    mb.vertex(TW*0.7f,TH*0.3f); mb.vertex(TW,TH*0.3f);      // bottom-right box
    mb.vertex(TW,TH*0.3f); mb.vertex(TW,0);
    mb.vertex(TW,0); mb.vertex(TW*0.7f,0);
    mb.vertex(TW*0.7f,0); mb.vertex(TW*0.7f,TH*0.3f);
    mb.end(); upload('%', mb); }

  // Parentheses: five segments tracing a rough semicircle at full height.
  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    for (int i = 0; i <= 5; i++) {
      float a = (float)M_PI * (0.5f + i / 5.0f);  // 90° (top) → 270° (bottom)
      mb.vertex(TW*0.65f + TW*0.35f*cosf(a), TH*0.5f + TH*0.5f*sinf(a));
    }
    mb.end(); upload('(', mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    for (int i = 0; i <= 5; i++) {
      float a = (float)M_PI * (0.5f + i / 5.0f);
      mb.vertex(TW*0.35f - TW*0.35f*cosf(a), TH*0.5f + TH*0.5f*sinf(a));
    }
    mb.end(); upload(')', mb); }


  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_LOOP); mb.vertex(0,TH); mb.vertex(TW,TH); mb.vertex(TW,0); mb.vertex(0,0); mb.end();
    mb.begin(GL_LINES);     mb.vertex(TW,TH); mb.vertex(0,0); mb.end();
    upload('0', mb); }

  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(TMW,TH); mb.vertex(TMW,0);
    mb.end(); upload('1', mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(0,TH); mb.vertex(TW,TH); mb.vertex(TW,TM); mb.vertex(0,TM); mb.vertex(0,0); mb.vertex(TW,0);
    mb.end(); upload('2', mb); }

  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_STRIP); mb.vertex(0,TH); mb.vertex(TW,TH); mb.vertex(TW,0); mb.vertex(0,0); mb.end();
    mb.begin(GL_LINES);      mb.vertex(0,TM); mb.vertex(TW,TM); mb.end();
    upload('3', mb); }

  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_STRIP); mb.vertex(0,TH); mb.vertex(0,TM); mb.vertex(TW,TM); mb.vertex(TW,TH); mb.end();
    mb.begin(GL_LINES);      mb.vertex(TW,TM); mb.vertex(TW,0); mb.end();
    upload('4', mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW,TH); mb.vertex(0,TH); mb.vertex(0,TM); mb.vertex(TW,TM); mb.vertex(TW,0); mb.vertex(0,0);
    mb.end(); upload('5', mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW,TH); mb.vertex(0,TH); mb.vertex(0,0); mb.vertex(TW,0); mb.vertex(TW,TM); mb.vertex(0,TM);
    mb.end(); upload('6', mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(0,TH); mb.vertex(TW,TH); mb.vertex(TW,0);
    mb.end(); upload('7', mb); }

  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_LOOP); mb.vertex(TW,TH); mb.vertex(0,TH); mb.vertex(0,0); mb.vertex(TW,0); mb.end();
    mb.begin(GL_LINES);     mb.vertex(0,TM); mb.vertex(TW,TM); mb.end();
    upload('8', mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(0,0); mb.vertex(TW,0); mb.vertex(TW,TH); mb.vertex(0,TH); mb.vertex(0,TM); mb.vertex(TW,TM);
    mb.end(); upload('9', mb); }

  // Letters — upper and lower case share the same Mesh pointer.
  auto upload_ab = [&](unsigned char upper, unsigned char lower, MeshBuilder& mb) {
    mb.flatten_to_lines();
    Mesh* m = new Mesh(); m->upload(mb);
    char_meshes[upper] = char_meshes[lower] = m;
    if (s_char_builders[upper] != s_char_builders[lower])
      delete s_char_builders[lower];
    delete s_char_builders[upper];
    s_char_builders[upper] = s_char_builders[lower] = new MeshBuilder(mb);
  };

  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_STRIP); mb.vertex(0,0); mb.vertex(0,TH); mb.vertex(TW,TH); mb.vertex(TW,0); mb.end();
    mb.begin(GL_LINES);      mb.vertex(0,TM); mb.vertex(TW,TM); mb.end();
    upload_ab('A','a',mb); }

  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_STRIP); mb.vertex(0,0); mb.vertex(0,TH); mb.vertex(TMW,TH); mb.vertex(TW,TMU); mb.vertex(TW,TM); mb.vertex(0,TM); mb.end();
    mb.begin(GL_LINE_STRIP); mb.vertex(TMW,TM); mb.vertex(TW,TML); mb.vertex(TW,0); mb.vertex(0,0); mb.end();
    upload_ab('B','b',mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW,0); mb.vertex(0,0); mb.vertex(0,TH); mb.vertex(TW,TH);
    mb.end(); upload_ab('C','c',mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_LOOP); mb.color(1,1,1);
    mb.vertex(0,0); mb.vertex(0,TH); mb.vertex(TMW,TH); mb.vertex(TW,TMU); mb.vertex(TW,TM); mb.vertex(TW,0);
    mb.end(); upload_ab('D','d',mb); }

  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_STRIP); mb.vertex(TW,TH); mb.vertex(0,TH); mb.vertex(0,0); mb.vertex(TW,0); mb.end();
    mb.begin(GL_LINES);      mb.vertex(0,TM); mb.vertex(TMW,TM); mb.end();
    upload_ab('E','e',mb); }

  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_STRIP); mb.vertex(TW,TH); mb.vertex(0,TH); mb.vertex(0,0); mb.end();
    mb.begin(GL_LINES);      mb.vertex(0,TM); mb.vertex(TW,TM); mb.end();
    upload_ab('F','f',mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW,TH); mb.vertex(0,TH); mb.vertex(0,0); mb.vertex(TW,0); mb.vertex(TW,TM);
    mb.end(); upload_ab('G','g',mb); }

  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(TW,TM); mb.vertex(0,TM);
    mb.vertex(0,0);   mb.vertex(0,TH);
    mb.vertex(TW,0);  mb.vertex(TW,TH);
    mb.end(); upload_ab('H','h',mb); }

  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(TC,TH); mb.vertex(TC,0);
    mb.end(); upload_ab('I','i',mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW,TH); mb.vertex(TW,0); mb.vertex(0,0); mb.vertex(0,TM);
    mb.end(); upload_ab('J','j',mb); }

  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(0,0);   mb.vertex(0,TH);
    mb.vertex(0,TM);  mb.vertex(TW,TM);
    mb.vertex(TW,TM); mb.vertex(TW,0);
    mb.vertex(TMW,TM);mb.vertex(TW,TH);
    mb.end(); upload_ab('K','k',mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(0,TH); mb.vertex(0,0); mb.vertex(TW,0);
    mb.end(); upload_ab('L','l',mb); }

  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_STRIP); mb.vertex(0,0); mb.vertex(0,TH); mb.vertex(TW,TH); mb.vertex(TW,0); mb.end();
    mb.begin(GL_LINES);      mb.vertex(TC,TH); mb.vertex(TC,TM); mb.end();
    upload_ab('M','m',mb); }

  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(0,0);  mb.vertex(0,TH);
    mb.vertex(0,TH); mb.vertex(TW,TM);
    mb.vertex(TW,0); mb.vertex(TW,TH);
    mb.end(); upload_ab('N','n',mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_LOOP); mb.color(1,1,1);
    mb.vertex(0,0); mb.vertex(0,TH); mb.vertex(TW,TH); mb.vertex(TW,0);
    mb.end(); upload_ab('O','o',mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(0,0); mb.vertex(0,TH); mb.vertex(TW,TH); mb.vertex(TW,TM); mb.vertex(0,TM);
    mb.end(); upload_ab('P','p',mb); }

  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_LOOP); mb.vertex(0,0); mb.vertex(0,TH); mb.vertex(TW,TH); mb.vertex(TW,TML); mb.vertex(TC,0); mb.end();
    mb.begin(GL_LINES);     mb.vertex(TC,TML); mb.vertex(TW,0); mb.end();
    upload_ab('Q','q',mb); }

  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_STRIP); mb.vertex(0,0); mb.vertex(0,TH); mb.vertex(TW,TH); mb.vertex(TW,TM); mb.vertex(0,TM); mb.end();
    mb.begin(GL_LINES);      mb.vertex(TC,TM); mb.vertex(TW,0); mb.end();
    upload_ab('R','r',mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW,TH); mb.vertex(0,TH); mb.vertex(0,TM); mb.vertex(TW,TM); mb.vertex(TW,0); mb.vertex(0,0);
    mb.end(); upload_ab('S','s',mb); }

  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(TC,TH); mb.vertex(TC,0);
    mb.vertex(0,TH);  mb.vertex(TW,TH);
    mb.end(); upload_ab('T','t',mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW,TH); mb.vertex(TW,0); mb.vertex(0,0); mb.vertex(0,TH);
    mb.end(); upload_ab('U','u',mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW,TH); mb.vertex(TW,TML); mb.vertex(TC,0); mb.vertex(0,0); mb.vertex(0,TH);
    mb.end(); upload_ab('V','v',mb); }

  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_STRIP); mb.vertex(0,TH); mb.vertex(0,0); mb.vertex(TW,0); mb.vertex(TW,TH); mb.end();
    mb.begin(GL_LINES);      mb.vertex(TC,TM); mb.vertex(TC,0); mb.end();
    upload_ab('W','w',mb); }

  { MeshBuilder mb; mb.begin(GL_LINES); mb.color(1,1,1);
    mb.vertex(TW,TH); mb.vertex(0,0);
    mb.vertex(0,TH);  mb.vertex(TW,0);
    mb.end(); upload_ab('X','x',mb); }

  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINE_STRIP); mb.vertex(0,TH); mb.vertex(0,TM); mb.vertex(TW,TM); mb.vertex(TW,TH); mb.end();
    mb.begin(GL_LINES);      mb.vertex(TC,TM); mb.vertex(TC,0); mb.end();
    upload_ab('Y','y',mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(0,TH); mb.vertex(TW,TH); mb.vertex(0,0); mb.vertex(TW,0);
    mb.end(); upload_ab('Z','z',mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(0,TH*0.9f); mb.vertex(TW,TH/2.0f); mb.vertex(0,TH*0.1f);
    mb.end(); upload('>', mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW,TH*0.9f); mb.vertex(0,TH/2.0f); mb.vertex(TW,TH*0.1f);
    mb.end(); upload('<', mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW,TH); mb.vertex(0,0);
    mb.end(); upload('/', mb); }

  // The verified tick (netplay identity attestation). Vertically inset to
  // TH*0.1..TH*0.9 like '>' and '<' above — the font's convention for a mark
  // that is not a letter. The arms are deliberately ASYMMETRIC (short one
  // ~half the long one, vertex a third across): a symmetric pair reads as
  // the letter V, which is a real collision here since a peer's name can
  // contain one and the HUD has only a single ink colour to distinguish
  // them. Character slot is a control byte — see Typer::VERIFIED_TICK.
  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(0,TML); mb.vertex(TW-TMW,TH*0.1f); mb.vertex(TW,TH*0.9f);
    mb.end(); upload(VERIFIED_TICK, mb); }

  // PlayStation face buttons (pad_style.h) — cross, circle, square,
  // triangle — as control-byte glyphs, so a hint string can carry one
  // beside plain text ("\x03 MENU") and draw_button can circle one like
  // a letter. Each is a square shape TW wide centred on the cell's mid
  // height (TH/2, not the letters' TM: these are marks, not letters, and
  // sit on the visual centre like the physical button prints). Control
  // bytes, like VERIFIED_TICK, so a peer name can never carry one.
  { MeshBuilder mb; mb.color(1,1,1);
    mb.begin(GL_LINES);
    mb.vertex(0,TH/2-TC); mb.vertex(TW,TH/2+TC);
    mb.vertex(0,TH/2+TC); mb.vertex(TW,TH/2-TC);
    mb.end(); upload((unsigned char)PAD_GLYPH_CROSS_C, mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_LOOP); mb.color(1,1,1);
    const int N = 16;
    for (int i = 0; i < N; i++) {
      float a = 2.0f * (float)M_PI * i / N;
      mb.vertex(TC + TC * cosf(a), TH/2 + TC * sinf(a));
    }
    mb.end(); upload((unsigned char)PAD_GLYPH_CIRCLE_C, mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_LOOP); mb.color(1,1,1);
    mb.vertex(0,TH/2-TC); mb.vertex(TW,TH/2-TC); mb.vertex(TW,TH/2+TC); mb.vertex(0,TH/2+TC);
    mb.end(); upload((unsigned char)PAD_GLYPH_SQUARE_C, mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_LOOP); mb.color(1,1,1);
    mb.vertex(TC,TH/2+TC); mb.vertex(TW,TH/2-TC); mb.vertex(0,TH/2-TC);
    mb.end(); upload((unsigned char)PAD_GLYPH_TRIANGLE_C, mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW/2.0f,TH/3.0f); mb.vertex(0,0);
    mb.end(); upload(',', mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW*0.6f,TH); mb.vertex(0,TH); mb.vertex(0,0); mb.vertex(TW*0.6f,0);
    mb.end(); upload('[', mb); }

  { MeshBuilder mb; mb.begin(GL_LINE_STRIP); mb.color(1,1,1);
    mb.vertex(TW*0.4f,TH); mb.vertex(TW,TH); mb.vertex(TW,0); mb.vertex(TW*0.4f,0);
    mb.end(); upload(']', mb); }
}

// Draw a single character inside a circle, mimicking a physical controller button.
// The circle is centred on the character glyph; x/y/size use the same convention
// as draw(char): x is the left edge of the character slot, y is the top baseline.
void Typer::draw_button(float x, float y, char c, float size) {
  static Mesh circle_mesh;
  static bool circle_initialized = false;
  // stale(): built once per GL context, not once per process (Android
  // re-enters SDL_main in the same process after a quit).
  if (!circle_initialized || circle_mesh.stale()) {
    circle_initialized = true;
    MeshBuilder mb;
    mb.begin(GL_LINE_LOOP); mb.color(1,1,1);
    const int N = 20;
    for (int i = 0; i < N; i++) {
      float a = 2.0f * (float)M_PI * i / N;
      mb.vertex(cosf(a), sinf(a));
    }
    mb.end();
    circle_mesh.upload(mb);
  }

  // Character glyph occupies game-unit box: x to x+size (width), y-2*size to y (height).
  // Centre of that box: (x+size, y-size).  Radius slightly larger than half-height (size).
  float saved[16]; gles2_get_mvp(saved);
  float r = size * 1.3f;
  float circle_vp[16];
  mat4_translate(circle_vp, saved, (x + size) * scale, (y - size) * scale, 0.0f);
  mat4_scale(circle_vp, circle_vp, r * scale, r * scale, 1.0f);
  gles2_set_vp(circle_vp);
  glLineWidth(1.1f * scale);
  float saved_core = gles2_get_line_core_scale();
  gles2_set_line_core_scale(0.1f);   // keep HUD button outline at legacy weight
  circle_mesh.draw_tinted(colour[0], colour[1], colour[2], 1.0f);
  gles2_set_line_core_scale(saved_core);
  gles2_set_vp(saved);

  // Draw letter at 70% size, centred on the circle centre (x+size, y-size).
  // draw(px, py, c, ls) places glyph with centre at (px + ls/2, py - ls),
  // so px = circle_cx - ls/2, py = circle_cy + ls.
  // A PlayStation shape is only TW tall (half a letter's TH), so it takes
  // the full size to fill the ring the way a letter's 70% does.
  float ls = size * (pad_glyph_is_shape(c) ? 1.0f : 0.7f);
  draw(x + size - ls * 0.5f, y - size + ls, c, ls);
}

void Typer::cleanup() {
  if (!meshes_initialized) return;
  // Upper and lower case share the same Mesh pointer, so track freed pointers
  // to avoid double-deleting.
  std::set<Mesh*> freed;
  for (int i = 0; i < 256; i++) {
    if (char_meshes[i] && freed.find(char_meshes[i]) == freed.end()) {
      freed.insert(char_meshes[i]);
      delete char_meshes[i];
    }
    char_meshes[i] = nullptr;
  }
  // Same aliasing applies to the CPU glyph builders.
  std::set<MeshBuilder*> freed_b;
  for (int i = 0; i < 256; i++) {
    if (s_char_builders[i] && freed_b.find(s_char_builders[i]) == freed_b.end()) {
      freed_b.insert(s_char_builders[i]);
      delete s_char_builders[i];
    }
    s_char_builders[i] = nullptr;
  }
  for (auto& e : s_string_meshes) delete e.second;
  s_string_meshes.clear();
  meshes_initialized = false;
}

void Typer::draw(float x, float y, char character, float size, int time) {
  if (!meshes_initialized) init_meshes();

  // Fast path: geometry is pre-built on the GPU.
  Mesh* m = char_meshes[(unsigned char)character];
  if (m) {
    pre_draw(x, y, size);
    m->draw_tinted(colour[0], colour[1], colour[2], 1.0f);
    post_draw();
    return;
  }

  // Fallback for characters with time-dependent geometry (the animated char).
  float segment_size = 360.0f / 7;
  pre_draw(x, y, size);
  switch(character) {
    case '\xa9': {
      static Mesh copyright_mesh;
      MeshBuilder mb;
      mb.color(colour[0], colour[1], colour[2]);

      // C-bracket (static geometry in pre_draw local space)
      mb.begin(GL_LINE_STRIP);
      mb.vertex(TW*TQ*3, TML);
      mb.vertex(TW*TQ,   TML);
      mb.vertex(TW*TQ,   TMU);
      mb.vertex(TW*TQ*3, TMU);
      mb.end();

      // Spinning circle: bake rotate(time/-16) + scale(1,1.2) + translate(0.5,TM)
      // into vertex positions. The original GL code applied scale *after* rotate
      // (GL matrix ops apply right-to-left to vertices), so we must do the same:
      // rotate the unit circle point first, then scale Y, then translate.
      float angle_r = (float)(time / -16.0) * (float)M_PI / 180.0f;
      float cos_a = cosf(angle_r), sin_a = sinf(angle_r);
      mb.begin(GL_LINE_LOOP);
      for (float i = 0.0f; i < 360.0f; i += segment_size) {
        float d = i * (float)M_PI / 180.0f;
        float lx = cosf(d), ly = sinf(d);
        float rx = lx * cos_a - ly * sin_a;
        float ry = lx * sin_a + ly * cos_a;
        mb.vertex(rx + 0.5f, ry * 1.2f + TM);
      }
      mb.end();

      mb.flatten_to_lines();
      copyright_mesh.upload(mb, GL_STREAM_DRAW);
      copyright_mesh.draw();
      break;
    }
    case '?': {
      static Mesh q_arc;
      static Mesh q_dot;
      static bool q_init = false;
      if (!q_init || q_arc.stale()) {  // once per GL context, as draw_button
        q_init = true;
        { MeshBuilder mb; mb.color(1,1,1);
          mb.begin(GL_LINE_STRIP);
          mb.vertex(0,TMU); mb.vertex(0,TH); mb.vertex(TW,TH); mb.vertex(TW,TM); mb.vertex(TC,TM); mb.vertex(TC,TQ);
          mb.end();
          mb.flatten_to_lines();
          q_arc.upload(mb);
        }
        { MeshBuilder mb; mb.color(1,1,1);
          // The '.' glyph's dash (see init_meshes), centred where the old
          // GL_POINTS dot sat.
          mb.begin(GL_LINES);
          mb.vertex(TC - TW*0.12f, 0); mb.vertex(TC + TW*0.12f, 0);
          mb.end();
          q_dot.upload(mb);
        }
      }
      q_arc.draw_tinted(colour[0], colour[1], colour[2], 1.0f);
      q_dot.draw_tinted(colour[0], colour[1], colour[2], 1.0f);
      break;
    }
  }
  post_draw();
}
