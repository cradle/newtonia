// A Mesh that outlives its GL context must never write into, draw from or
// delete buffer names a NEW context has handed to other meshes.
//
// Android re-enters SDL_main in the same process after a quit (the car
// display's EXIT row): Typer's static animated-copyright mesh kept the buffer
// names of the first run's context, the second run's context gave the same
// names to the menu's high-score string, and every frame the copyright glyph's
// re-upload overwrote it — the menu showed a lone (c) where the high score
// belongs (field, Android Auto, 2026-12-04).
//
// This drives the real Mesh + gles2_compat over two SDL GL contexts in one
// process: mesh A is uploaded in context 1, the context is shut down and
// replaced, mesh B is uploaded in context 2, A re-uploads (as a static
// per-frame mesh would) and B's GPU buffer must still hold B's vertices.
#define GL_GLEXT_PROTOTYPES  // glGetBufferSubData for the read-back
#include "mesh.h"  // first: gl_compat.h sets up the GL headers
#include "gles2_compat.h"
#include <SDL.h>
#include <cstdio>
#include <vector>

static SDL_Window *s_win;

static SDL_GLContext make_context() {
  SDL_GLContext ctx = SDL_GL_CreateContext(s_win);
  if (!ctx) { fprintf(stderr, "context: %s\n", SDL_GetError()); exit(2); }
  SDL_GL_MakeCurrent(s_win, ctx);
  gles2_init();
  return ctx;
}

static void end_context(SDL_GLContext ctx) {
  gles2_shutdown();
  SDL_GL_DeleteContext(ctx);
}

static void line(MeshBuilder &mb, float x) {
  mb.begin(GL_LINES);
  mb.color(1, 1, 1);
  mb.vertex(x, 0);
  mb.vertex(x, 1);
  mb.end();
}

// Every buffer name the current context has given out, read back: true when
// some buffer holds a first vertex at x == want.
static bool any_buffer_starts_at(float want) {
  for (GLuint name = 1; name < 64; name++) {
    if (!glIsBuffer(name)) continue;
    GLint size = 0;
    glBindBuffer(GL_ARRAY_BUFFER, name);
    glGetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &size);
    if (size >= (GLint)(3 * sizeof(float))) {
      float v[3];
      glGetBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(v), v);
      if (v[0] == want) { glBindBuffer(GL_ARRAY_BUFFER, 0); return true; }
    }
  }
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  return false;
}

int main() {
  if (SDL_Init(SDL_INIT_VIDEO) != 0) {
    fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
    return 2;
  }
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
  s_win = SDL_CreateWindow("mesh", 0, 0, 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
  if (!s_win) { fprintf(stderr, "window: %s\n", SDL_GetError()); return 2; }

  // First run: the static mesh is made and uploaded.
  SDL_GLContext c1 = make_context();
  static Mesh a;  // outlives the context, like Typer's copyright mesh
  { MeshBuilder mb; line(mb, 7); a.upload(mb, GL_STREAM_DRAW); }
  end_context(c1);

  // Second run in the same process.
  SDL_GLContext c2 = make_context();
  int fails = 0;
  if (!a.stale()) { printf("FAIL: mesh A not stale after its context shut down\n"); fails++; }
  Mesh *b = new Mesh();
  { MeshBuilder mb; line(mb, 42); b->upload(mb); }
  { MeshBuilder mb; line(mb, 7); a.upload(mb, GL_STREAM_DRAW); }  // A's next frame
  if (!any_buffer_starts_at(42)) {
    printf("FAIL: mesh B's vertices were overwritten by the stale mesh A\n");
    fails++;
  }
  if (a.stale()) { printf("FAIL: mesh A still stale after re-upload\n"); fails++; }
  delete b;
  end_context(c2);
  SDL_DestroyWindow(s_win);
  SDL_Quit();
  if (!fails) printf("mesh_context_test: OK\n");
  return fails ? 1 : 0;
}
