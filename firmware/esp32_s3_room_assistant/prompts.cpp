#include "prompts.h"

#include "adpcm.h"
#include "relays.h"
#include "speaker.h"
#include "voice_clips.h"

namespace {

constexpr uint32_t CLIP_RATE_HZ = 16000;

void play(const VoiceClip& clip) {
  if (!speakerStreamBegin(CLIP_RATE_HZ)) {
    return;
  }
  int16_t pcm[ADPCM_SAMPLES_PER_BLOCK];
  uint32_t left = clip.samples;
  for (size_t offset = 0; offset < clip.bytes && left > 0; offset += ADPCM_BLOCK_BYTES) {
    const size_t bytes = min(ADPCM_BLOCK_BYTES, clip.bytes - offset);
    const size_t decoded = adpcmDecodeBlock(clip.data + offset, bytes, pcm);
    if (decoded == 0) {
      break;
    }
    const size_t count = min<size_t>(decoded, left);  // the last block may be padded
    speakerStreamWrite(pcm, count);
    left -= count;
  }
  speakerStreamEnd();
}

const VoiceClip& clipFor(Prompt prompt) {
  switch (prompt) {
    case Prompt::WallOn: return CLIP_WALLON;
    case Prompt::WallOff: return CLIP_WALLOFF;
    case Prompt::RoofOn: return CLIP_ROOFON;
    case Prompt::RoofOff: return CLIP_ROOFOFF;
    case Prompt::FanOn: return CLIP_FANON;
    case Prompt::FanOff: return CLIP_FANOFF;
    case Prompt::SocketOn: return CLIP_SOCKETON;
    case Prompt::SocketOff: return CLIP_SOCKETOFF;
    case Prompt::LightsOn: return CLIP_LIGHTSON;
    case Prompt::LightsOff: return CLIP_LIGHTSOFF;
    case Prompt::EverythingOn: return CLIP_EVERYTHINGON;
    case Prompt::EverythingOff: return CLIP_EVERYTHINGOFF;
    case Prompt::Offline: return CLIP_OFFLINE;
    case Prompt::Sleep: return CLIP_SLEEP;
    case Prompt::NotConnected: return CLIP_NOTCONNECTED;
    case Prompt::ServerUnreachable: return CLIP_SERVERUNREACHABLE;
  }
  return CLIP_NOTCONNECTED;
}

// The "on" and "off" clip of each relay, in RELAYS order.
const Prompt RELAY_PROMPTS[RELAY_COUNT][2] = {
    {Prompt::WallOff, Prompt::WallOn},
    {Prompt::RoofOff, Prompt::RoofOn},
    {Prompt::FanOff, Prompt::FanOn},
    {Prompt::SocketOff, Prompt::SocketOn},
};

}  // namespace

void playPrompt(Prompt prompt) {
  play(clipFor(prompt));
}

void sayDevices(uint8_t relayMask, bool on) {
  if (relayMask == RELAYS_ALL) {
    playPrompt(on ? Prompt::EverythingOn : Prompt::EverythingOff);
    return;
  }
  if ((relayMask & RELAYS_LIGHTS) == RELAYS_LIGHTS) {
    playPrompt(on ? Prompt::LightsOn : Prompt::LightsOff);
    relayMask &= ~RELAYS_LIGHTS;
  }
  for (size_t i = 0; i < RELAY_COUNT; ++i) {
    if (relayMask & relayBit(i)) {
      playPrompt(RELAY_PROMPTS[i][on ? 1 : 0]);
    }
  }
}
