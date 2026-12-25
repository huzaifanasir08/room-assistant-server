#include "prompts.h"

#include "speaker.h"
#include "voice_clips.h"

namespace {

constexpr uint32_t CLIP_RATE_HZ = 16000;

template <size_t N>
void play(const int16_t (&clip)[N]) {
  speakerPlay(clip, N, CLIP_RATE_HZ);
}

}  // namespace

void playPrompt(Prompt prompt) {
  switch (prompt) {
    case Prompt::LightOn: play(CLIP_LIGHTON); break;
    case Prompt::LightOff: play(CLIP_LIGHTOFF); break;
    case Prompt::Offline: play(CLIP_OFFLINE); break;
    case Prompt::Sleep: play(CLIP_SLEEP); break;
    case Prompt::NotConnected: play(CLIP_NOTCONNECTED); break;
    case Prompt::ServerUnreachable: play(CLIP_SERVERUNREACHABLE); break;
  }
}
