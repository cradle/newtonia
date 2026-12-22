#include "glstarfield.h"

#include "gl_compat.h"
#include "mesh.h"

#include <math.h>
#include <stdint.h>

static uint32_t next_star_rng(uint32_t &state) {
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

const int GLStarfield::NUM_REAR_LAYERS = 10;
const int GLStarfield::NUM_FRONT_LAYERS = 5;
const float GLStarfield::STAR_DENSITY = 0.000015;
// Layer z is (i - NUM_REAR_LAYERS) * 100 (see the constructor), so the
// deepest rear layer sits NUM_REAR_LAYERS * 100 behind the play plane.
const float GLStarfield::REAR_DEPTH = GLStarfield::NUM_REAR_LAYERS * 100.0f;

// World-space star radius per unit of camera distance. The stars were
// GL_POINTS at 2*Typer::scale px until the maintainer's Linux laptop started
// dropping the layer draws whole every few seconds (2026-08-30 — the same
// driver point-size lottery as the 2026-08-23 debris saga; CLAUDE.md
// "Particles"). As triangles the size lives in the geometry, so each layer's
// quad is scaled by its distance from the camera to project at the size the
// fixed-pixel points had: 0.003 * dist reproduces the old 2 px at the
// 800x600 reference window under both cameras (game: z=1000, fov ~85; menu
// and lobby: z=0, fov 90), and tracks the window like every other
// world-space conversion.
const float GLStarfield::STAR_RADIUS_PER_DIST = 0.003f;

// Star count scales with world AREA (the world jumps +3000 once at gen 14 and
// grows +50 per rollover otherwise, while star_density_scale() also has no
// upper clamp for hand-edited INIs), and each star is six vertices instead of
// one — unbounded, the per-layer VBOs could grow without limit (code review,
// 2026-08-30). The cap binds once the world passes ~16,500 across (~gen 220 at
// FULL star density, or sooner with a hand-raised star_density); by then at
// most a couple of the 3x3 world tiles ever pass the screen cull, so the
// visible sky thins gradually instead of build and draw cost growing unbounded.
static const int MAX_STARS_PER_LAYER = 4096;

GLStarfield::GLStarfield(Point const size, float density_scale, float camera_z,
                         bool parallax)
    : camera_z_(camera_z), parallax_(parallax) {
  int total = NUM_REAR_LAYERS + 1 + NUM_FRONT_LAYERS;
  int num_stars = (int)(size.x()*size.y()*STAR_DENSITY*density_scale);
  if (num_stars > MAX_STARS_PER_LAYER) num_stars = MAX_STARS_PER_LAYER;

  if (!parallax_) {
    // Fixed-plane mode (Options VIDEO -> PARALLAX OFF): flatten stars onto a
    // single plane 1000 units ahead of camera_z_ (z=0 in-game, sitting with
    // the other objects and drawn behind them in render order; z=-1000 in the
    // menu/lobby). A layer at distance d shows (d / plane_dist)^2 times the
    // world area of the fixed plane, so scale the plane's star count by the
    // sum of (d / plane_dist)^2 across visible layers (~3.85 layers in the
    // menu/lobby, ~28.4 in-game) to keep on-screen star density matched
    // between PARALLAX ON and OFF while consuming the exact same rand()
    // sequence as the layered build. Cap at visible_layers * MAX_STARS_PER_LAYER
    // as a backstop so worlds past ~12,400 across (~generation 140 at FULL
    // density, or sooner with a hand-raised star_density) thin gently instead
    // of exceeding the layered build's vertex and lens-scan ceiling.
    const float plane_z = camera_z_ - 1000.0f;
    const float dist = camera_z_ - plane_z;
    const float star_r = STAR_RADIUS_PER_DIST * (dist > 0.0f ? dist : 0.0f);
    int visible_layers = 0;
    float equiv_layers = 0.0f;
    for (int i = 0; i < total; i++) {
      float layer_z = (float)((i - NUM_REAR_LAYERS) * 100);
      float layer_dist = camera_z_ - layer_z;
      if (layer_dist > 0.0f && dist > 0.0f) {
        visible_layers++;
        float ratio = layer_dist / dist;
        equiv_layers += ratio * ratio;
      }
    }
    const int visible_total = visible_layers * num_stars;
    const int max_flat_stars = visible_layers * MAX_STARS_PER_LAYER;
    int target_stars = (int)(equiv_layers * num_stars + 0.5f);
    if (target_stars > max_flat_stars) target_stars = max_flat_stars;
    const int size_x = (int)size.x();
    const int size_y = (int)size.y();
    uint32_t extra_rng = 0x9e3779b9u;
    int vis_idx = 0;

    MeshBuilder mb;
    mb.begin(GL_TRIANGLES);
    for (int i = 0; i < total; i++) {
      float layer_z = (float)((i - NUM_REAR_LAYERS) * 100);
      bool visible_layer = (camera_z_ - layer_z) > 0.0f;
      for (int j = 0; j < num_stars; j++) {
        int red = rand() % 100;
        int green = red > 0 ? rand() % red : 0;
        int blue = rand() % 100;
        int alpha = rand() % 40;
        int rx = rand() % size_x;
        int ry = rand() % size_y;
        extra_rng ^= ((uint32_t)red + ((uint32_t)green << 7) +
                      ((uint32_t)blue << 14) + ((uint32_t)alpha << 21) +
                      ((uint32_t)rx << 5)) ^ ((uint32_t)ry << 16);
        extra_rng = extra_rng ? extra_rng * 2654435761u : 0x9e3779b9u;
        if (!visible_layer) continue;
        bool keep = target_stars >= visible_total ||
                    (((int64_t)(vis_idx + 1) * target_stars) / visible_total >
                     ((int64_t)vis_idx * target_stars) / visible_total);
        vis_idx++;
        if (keep) {
          float r_f = red / 100.0f;
          float g_f = green / 100.0f;
          float b_f = blue / 100.0f;
          float a_f = alpha / 100.0f + 0.6f;
          float x_f = (float)rx;
          float y_f = (float)ry;
          mb.color(r_f, g_f, b_f, a_f);
          mb.dot(x_f, y_f, star_r, plane_z);
          rear_stars.push_back({x_f, y_f, plane_z, r_f, g_f, b_f, a_f});
        }
      }
    }
    if (!extra_rng) extra_rng = 0x9e3779b9u;
    for (int k = visible_total; k < target_stars; k++) {
      int red = (int)(next_star_rng(extra_rng) % 100u);
      int green = red > 0 ? (int)(next_star_rng(extra_rng) % (uint32_t)red) : 0;
      float r_f = red / 100.0f;
      float g_f = green / 100.0f;
      float b_f = (next_star_rng(extra_rng) % 100u) / 100.0f;
      float a_f = (next_star_rng(extra_rng) % 40u) / 100.0f + 0.6f;
      float x_f = (float)(next_star_rng(extra_rng) % (uint32_t)size_x);
      float y_f = (float)(next_star_rng(extra_rng) % (uint32_t)size_y);
      mb.color(r_f, g_f, b_f, a_f);
      mb.dot(x_f, y_f, star_r, plane_z);
      rear_stars.push_back({x_f, y_f, plane_z, r_f, g_f, b_f, a_f});
    }
    mb.end();
    layer_meshes.resize(1);
    layer_meshes[0] = new Mesh();
    layer_meshes[0]->upload(mb);
    return;
  }

  layer_meshes.resize(total);

  int red, green;
  for(int i = 0; i < total; i++) {
    MeshBuilder mb;
    mb.begin(GL_TRIANGLES);

    float z_f = (float)((i - NUM_REAR_LAYERS) * 100);
    // Layers behind the camera (the menu's front layers) are clipped by the
    // projection anyway; a zero radius keeps their quads degenerate.
    float dist = camera_z_ - z_f;
    float star_r = STAR_RADIUS_PER_DIST * (dist > 0.0f ? dist : 0.0f);

    for(int j = 0; j < num_stars; j++) {
      red = rand()%100;
      green = red > 0 ? rand()%red : 0;
      float r_f = red / 100.0f;
      float g_f = green / 100.0f;
      float b_f = rand()%100 / 100.0f;
      float a_f = rand()%40 / 100.0f + 0.6f;
      float x_f = (float)(rand()%(int)size.x());
      float y_f = (float)(rand()%(int)size.y());
      mb.color(r_f, g_f, b_f, a_f);
      mb.dot(x_f, y_f, star_r, z_f);
      // Store stars for lensing
      if (i <= NUM_REAR_LAYERS) {
        rear_stars.push_back({x_f, y_f, z_f, r_f, g_f, b_f, a_f});
      } else {
        front_stars.push_back({x_f, y_f, z_f, r_f, g_f, b_f, a_f});
      }
    }
    mb.end();
    layer_meshes[i] = new Mesh();
    layer_meshes[i]->upload(mb);
  }
}

GLStarfield::~GLStarfield() {
  for (Mesh* m : layer_meshes) delete m;
}

void GLStarfield::draw_rear(Point const viewpoint) const {
  if (!parallax_) {
    layer_meshes[0]->draw();
    return;
  }
  for(int i = 0; i < NUM_REAR_LAYERS; i++) {
    layer_meshes[i]->draw();
  }
  layer_meshes[NUM_REAR_LAYERS]->draw();
}

void GLStarfield::draw_front(Point const viewpoint) const {
  if (!parallax_) return;
  for(int i = 0; i < NUM_FRONT_LAYERS; i++) {
    layer_meshes[NUM_REAR_LAYERS + 1 + i]->draw();
  }
}

static void build_lensed_mesh(MeshBuilder &mb,
                              std::vector<GLStarfield::StarPoint> const &stars,
                              float cx, float cy, float radius, float star_r) {
  float r2 = radius * radius;
  mb.begin(GL_TRIANGLES);
  for (const GLStarfield::StarPoint &s : stars) {
    float dx = s.x - cx;
    float dy = s.y - cy;
    float dist2 = dx * dx + dy * dy;
    if (dist2 >= r2) continue;
    float dist = sqrtf(dist2);
    float nx, ny, shift;
    if (dist > 0.001f) {
      nx = dx / dist;
      ny = dy / dist;
      float max_shift = radius - dist;
      shift = fminf(radius * 2.0f * (1.0f - dist / radius), max_shift);
    } else {
      nx = 1.0f; ny = 0.0f;
      shift = 0.0f;
    }
    mb.color(s.r, s.g, s.b, s.a);
    // Use z=0 so the shifted position projects at the same scale as the
    // void circle (which is also drawn at z=0).  Stars at positive z
    // would otherwise project further out on screen and escape the void.
    mb.dot(s.x + nx * shift, s.y + ny * shift, star_r, 0.0f);
  }
  mb.end();
}

void GLStarfield::rebuild_lens_cache(float cx, float cy, float radius) const {
  // Every lensed star draws at z=0 (see build_lensed_mesh), so one radius —
  // the z=0 plane's camera distance — sizes them all. Lensing only happens
  // in-game (camera_z 1000); a menu instance never gets here.
  float star_r = STAR_RADIUS_PER_DIST * camera_z_;
  MeshBuilder mb;
  build_lensed_mesh(mb, rear_stars, cx, cy, radius, star_r);
  lensed_rear_mesh_.upload(mb);
  mb.clear();
  build_lensed_mesh(mb, front_stars, cx, cy, radius, star_r);
  lensed_front_mesh_.upload(mb);
  lens_cx_ = cx; lens_cy_ = cy; lens_radius_ = radius;
}

void GLStarfield::draw_stars_near(float cx, float cy, float radius) const {
  if (cx != lens_cx_ || cy != lens_cy_ || radius != lens_radius_)
    rebuild_lens_cache(cx, cy, radius);
  lensed_rear_mesh_.draw();
}

void GLStarfield::draw_front_stars_near(float cx, float cy, float radius) const {
  if (cx != lens_cx_ || cy != lens_cy_ || radius != lens_radius_)
    rebuild_lens_cache(cx, cy, radius);
  lensed_front_mesh_.draw();
}
