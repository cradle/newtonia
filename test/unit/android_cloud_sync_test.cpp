// The Android cloud-save launch hold across relaunches (android_cloud_sync.cpp).
//
// Android runs SDL_main again in the same process after a quit, with every
// global intact. The hold (CloudSync::first_sync_pending) must be answered
// only by the launch that armed it (PR #652 review):
//   P1 — a copy from the last launch, still in flight at the quit, must not
//        release the new launch's hold or let it push;
//   P2 — the hold is armed BEFORE the pull that answers it is asked for, and
//        a failure of that pull releases it at once (no five-second wait),
//        while a failure belonging to the last launch (the resume pull that
//        starts before native init) does not.
//
// Built for the host with __ANDROID__ + PLAY_GAMES_BUILD against a fake
// JNIEnv: the Java side (PlayGamesSaves) is played by this test, which sees
// every init(activity, launch) and push(bytes) native makes and answers
// through the real JNI entry points.
#define SDL_MAIN_HANDLED  // __ANDROID__ would rename main to SDL_main
#include <jni.h>
#include <SDL.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "cloud_sync.h"
#include "cloud_sync_core.h"
#include "cloud_sync_merge.h"

extern "C" {
JNIEXPORT void JNICALL Java_org_newtonia_PlayGamesSaves_nativeCloudData(
    JNIEnv *, jclass, jbyteArray, jint);
JNIEXPORT void JNICALL Java_org_newtonia_PlayGamesSaves_nativeSyncFailed(
    JNIEnv *, jclass, jint);
}

// ---- clock ----
static Uint32 g_now = 1000;
extern "C" Uint32 __wrap_SDL_GetTicks(void) { return g_now; }

// ---- Stats (only flush/reload are reached) ----
namespace Stats {
void flush() {}
void reload() {}
}

// ---- the fake Java side ----
static int g_activity_obj, g_class_obj, g_init_id, g_push_id;
static std::vector<int> g_init_calls;   // launch passed to init()
static std::vector<bool> g_pending_at_init;  // hold armed when init() ran?
static int g_pushes = 0;

static jclass fake_FindClass(JNIEnv *, const char *) { return (jclass)&g_class_obj; }
static jboolean fake_ExceptionCheck(JNIEnv *) { return JNI_FALSE; }
static void fake_ExceptionDescribe(JNIEnv *) {}
static void fake_ExceptionClear(JNIEnv *) {}
static jobject fake_NewGlobalRef(JNIEnv *, jobject o) { return o; }
static void fake_DeleteLocalRef(JNIEnv *, jobject) {}
static jclass fake_GetObjectClass(JNIEnv *, jobject) { return (jclass)&g_class_obj; }
static jmethodID fake_GetStaticMethodID(JNIEnv *, jclass, const char *name,
                                        const char *sig) {
  if (!strcmp(name, "init")) {
    if (strcmp(sig, "(Landroid/app/Activity;I)V")) {
      printf("FAIL: init signature %s\n", sig);
      exit(1);
    }
    return (jmethodID)&g_init_id;
  }
  if (!strcmp(name, "push")) return (jmethodID)&g_push_id;
  return NULL;
}
static void fake_CallStaticVoidMethodV(JNIEnv *, jclass, jmethodID m,
                                       va_list ap) {
  if (m == (jmethodID)&g_init_id) {
    (void)va_arg(ap, jobject);
    g_init_calls.push_back((int)va_arg(ap, jint));
    g_pending_at_init.push_back(CloudSync::first_sync_pending());
  } else if (m == (jmethodID)&g_push_id) {
    g_pushes++;
  }
}
// Byte arrays are std::strings.
static jbyteArray fake_NewByteArray(JNIEnv *, jsize n) {
  return (jbyteArray)(new std::string((size_t)n, '\0'));
}
static void fake_SetByteArrayRegion(JNIEnv *, jbyteArray a, jsize s, jsize n,
                                    const jbyte *b) {
  ((std::string *)a)->replace((size_t)s, (size_t)n, (const char *)b, (size_t)n);
}
static jsize fake_GetArrayLength(JNIEnv *, jarray a) {
  return (jsize)((std::string *)a)->size();
}
static void fake_GetByteArrayRegion(JNIEnv *, jbyteArray a, jsize s, jsize n,
                                    jbyte *b) {
  memcpy(b, ((std::string *)a)->data() + s, (size_t)n);
}

static JNINativeInterface_ g_fns;
static JNIEnv g_env;

extern "C" void *SDL_AndroidGetJNIEnv(void) { return &g_env; }
extern "C" void *SDL_AndroidGetActivity(void) { return &g_activity_obj; }

// ---- helpers ----
static int g_fails = 0;
static void expect(bool ok, const char *what) {
  if (!ok) {
    printf("FAIL: %s\n", what);
    g_fails++;
  }
}

static void deliver_copy(int launch) {
  std::string v[CloudMerge::BUNDLE_FILES];
  bool has[CloudMerge::BUNDLE_FILES] = {false, false, false};
  std::string b = CloudMerge::bundle_bytes(v, has);
  std::string *arr = new std::string(b);
  Java_org_newtonia_PlayGamesSaves_nativeCloudData(&g_env, NULL,
                                                   (jbyteArray)arr, launch);
  delete arr;
}

static void sync_failed(int launch) {
  Java_org_newtonia_PlayGamesSaves_nativeSyncFailed(&g_env, NULL, launch);
}

int main() {
  g_fns.FindClass = fake_FindClass;
  g_fns.ExceptionCheck = fake_ExceptionCheck;
  g_fns.ExceptionDescribe = fake_ExceptionDescribe;
  g_fns.ExceptionClear = fake_ExceptionClear;
  g_fns.NewGlobalRef = fake_NewGlobalRef;
  g_fns.DeleteLocalRef = fake_DeleteLocalRef;
  g_fns.GetObjectClass = fake_GetObjectClass;
  g_fns.GetStaticMethodID = fake_GetStaticMethodID;
  g_fns.CallStaticVoidMethodV = fake_CallStaticVoidMethodV;
  g_fns.NewByteArray = fake_NewByteArray;
  g_fns.SetByteArrayRegion = fake_SetByteArrayRegion;
  g_fns.GetArrayLength = fake_GetArrayLength;
  g_fns.GetByteArrayRegion = fake_GetByteArrayRegion;
  g_env.functions = &g_fns;

  char tmpl[] = "/tmp/newtonia-acs.XXXXXX";
  const char *dir = mkdtemp(tmpl);
  if (!dir) return 2;
  setenv("XDG_DATA_HOME", dir, 1);  // the stamp file's pref path
  CloudCore::set_local_dir_for_test(std::string(dir) + "/");

  // ---- launch A (cold) ----
  CloudSync::init();
  expect(g_init_calls.size() == 1 && g_init_calls[0] == 0,
         "cold launch asks Java for launch 0's pull");
  expect(g_pending_at_init.size() == 1 && g_pending_at_init[0],
         "cold launch: hold armed before the pull is asked for");
  expect(CloudSync::first_sync_pending(), "cold launch holds the menu");
  deliver_copy(0);  // the startup pull (the resume pull also tags 0)
  CloudSync::poll();
  expect(!CloudSync::first_sync_pending(), "launch A's own copy releases its hold");

  // A local write pushes once a copy has arrived.
  int before = g_pushes;
  {
    FILE *fp = fopen((std::string(dir) + "/highscore.dat").c_str(), "wb");
    unsigned score = 1234;
    fwrite(&score, sizeof(score), 1, fp);
    fclose(fp);
  }
  CloudSync::local_written(CloudSync::HIGHSCORE);
  expect(g_pushes == before + 1, "launch A pushes a local write after its copy");

  // ---- P1: a copy of launch A lands after the quit, then launch B ----
  deliver_copy(0);  // A's push completion, delivered after A's final poll
  g_now += 60000;
  CloudSync::init();  // launch B: SDL_main again, same process
  expect(g_init_calls.size() == 2 && g_init_calls[1] == 1,
         "relaunch asks Java for launch 1's pull");
  expect(g_pending_at_init.size() == 2 && g_pending_at_init[1],
         "relaunch: hold armed before the pull is asked for");
  CloudSync::poll();  // drains A's late copy
  expect(CloudSync::first_sync_pending(),
         "P1: a copy from the last launch does not release the new hold");
  before = g_pushes;
  CloudSync::local_written(CloudSync::HIGHSCORE);
  {
    FILE *fp = fopen((std::string(dir) + "/highscore.dat").c_str(), "wb");
    unsigned score = 5678;
    fwrite(&score, sizeof(score), 1, fp);
    fclose(fp);
  }
  CloudSync::local_written(CloudSync::HIGHSCORE);
  expect(g_pushes == before,
         "P1: no push before this launch's own copy has arrived");
  deliver_copy(1);
  CloudSync::poll();
  expect(!CloudSync::first_sync_pending(), "launch B's own copy releases its hold");
  expect(g_pushes == before + 1, "launch B pushes what waited once its copy lands");

  // ---- P2: the resume pull (last launch's tag) fails before native init ----
  sync_failed(1);     // NewtoniaActivity.onResume's pull, started before init
  g_now += 60000;
  CloudSync::init();  // launch C
  expect(g_init_calls.size() == 3 && g_init_calls[2] == 2,
         "second relaunch asks Java for launch 2's pull");
  expect(CloudSync::first_sync_pending(),
         "P2: a failure from the last launch does not release the new hold");
  g_now += 50;
  sync_failed(2);     // launch C's own pull: no Saved Games access, parked
  expect(!CloudSync::first_sync_pending(),
         "P2: this launch's failure releases the hold at once");

  // ---- the cap still bounds a launch whose pull never answers ----
  g_now += 60000;
  CloudSync::init();  // launch D
  expect(CloudSync::first_sync_pending(), "launch D holds");
  g_now += CloudSync::CLOUD_HOLD_MS - 1;
  expect(CloudSync::first_sync_pending(), "launch D still holds just inside the cap");
  g_now += 1;
  expect(!CloudSync::first_sync_pending(), "launch D's hold times out at the cap");

  if (!g_fails) printf("android_cloud_sync_test: OK\n");
  return g_fails ? 1 : 0;
}
