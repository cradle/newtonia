#include "audio_volume.h"

#include <SDL_mixer.h>

#include "preferences.h"

namespace AudioVolume {

// Global headroom: the game mixed hot enough that the menu music clipped
// audibly at the sliders' FULL on a field machine (2026-09-09), so EVERY
// level — channels and the music stream alike — sits at this fraction of
// the user's setting. A fixed scale under the sliders, so FULL still
// means the top of the user's range and saved prefs are untouched. It
// reaches the channels through the channel master volume (2.6+, like
// the master slider itself); the music stream carries it explicitly
// because Mix_MasterVolume does not scale that stream.
static const float HEADROOM = 0.75f;

// Audio focus (audio_volume.h): 1 unless the platform says another app
// owns the output. Game thread only, like apply().
static float s_focus_scale = 1.0f;

void set_focus_scale(float scale) {
  s_focus_scale = scale < 0.0f ? 0.0f : (scale > 1.0f ? 1.0f : scale);
}

void apply() {
  const float master = HEADROOM * g_prefs.master_volume * s_focus_scale;
#if SDL_MIXER_VERSION_ATLEAST(2, 6, 0)
  Mix_MasterVolume((int)(MIX_MAX_VOLUME * master + 0.5f));
#endif
  Mix_VolumeMusic((int)(MIX_MAX_VOLUME * master * g_prefs.music_volume + 0.5f));
}

float music_scale() { return g_prefs.music_volume; }

}  // namespace AudioVolume
