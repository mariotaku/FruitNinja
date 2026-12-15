// test_gl_context.h -- bare current-GL-context fixture for logic tests.
//
// For tests that don't need TestHarness (no game.init, no frames) but whose
// code under test uploads textures (e.g. BonusManager::Init,
// PowerUpManager::Load -> Texture -> glGenTextures). Calling GL with no current
// context is UB: Mesa / Windows opengl32 silently no-op, macOS OpenGL.framework
// NULL-derefs. Context setup mirrors TestHarness::Init (test_harness.h):
// SDL_Init(VIDEO), hidden 2.1-compat window, SDL_GL_CreateContext,
// gl_load_functions.
//
// Usage -- call FIRST in main (the caller must declare
// `int main(int argc, char* argv[])`, since <SDL.h> renames main to SDL_main):
//
//   int main(int argc, char* argv[]) {
//       (void)argc; (void)argv;
//       if (!FnTestCreateGlContext("test_foo")) return 1;
//       ...
//   }
//
// Teardown is registered with atexit() before anything else in the test runs,
// so it executes AFTER every lazily-constructed static (TextureManager's cache
// etc.) is destroyed -- any glDeleteTextures during static teardown still has
// a live context. Tests using this must be registered WITHOUT NO_GL_CONTEXT in
// tests/CMakeLists.txt so ctest stamps the "gl" label (+ WIN32 Mesa env).

#ifndef FN_TESTS_TEST_GL_CONTEXT_H
#define FN_TESTS_TEST_GL_CONTEXT_H

#include <cstdio>
#include <cstdlib>
#include <SDL.h>
#include "render/gl_funcs.h"

static SDL_Window*   g_fnTestGlWindow  = NULL;
static SDL_GLContext g_fnTestGlContext = NULL;

static void FnTestDestroyGlContext() {
    if (g_fnTestGlContext) { SDL_GL_DeleteContext(g_fnTestGlContext); g_fnTestGlContext = NULL; }
    if (g_fnTestGlWindow)  { SDL_DestroyWindow(g_fnTestGlWindow); g_fnTestGlWindow = NULL; }
    SDL_Quit();
}

static bool FnTestCreateGlContext(const char* title) {
    if (SDL_Init(SDL_INIT_VIDEO) < 0) {
        std::fprintf(stderr, "SDL_Init(VIDEO) failed: %s\n", SDL_GetError());
        return false;
    }
    std::atexit(FnTestDestroyGlContext);

#if defined(FRUIT_GL_API_ES1)
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 1);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
#else
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
#endif
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE,   16);

    g_fnTestGlWindow = SDL_CreateWindow(title, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                        64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!g_fnTestGlWindow) {
        std::fprintf(stderr, "Window failed: %s\n", SDL_GetError());
        return false;
    }
    g_fnTestGlContext = SDL_GL_CreateContext(g_fnTestGlWindow);
    if (!g_fnTestGlContext) {
        std::fprintf(stderr, "GL ctx failed: %s\n", SDL_GetError());
        return false;
    }
    if (!gl_load_functions()) {
        std::fprintf(stderr, "gl_load_functions failed\n");
        return false;
    }
    return true;
}

#endif  // FN_TESTS_TEST_GL_CONTEXT_H
