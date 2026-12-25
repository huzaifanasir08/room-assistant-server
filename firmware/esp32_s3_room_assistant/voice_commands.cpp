#include "voice_commands.h"

#include "prompts.h"
#include "relays.h"
#include "speaker.h"

namespace {

constexpr size_t MAX_COMMAND_WORDS = 10;

const char* const VERBS[] = {"turn", "switch", "put", "shut", "power", "set"};
// Negations and question words: "don't turn on the light", "is the light on?".
const char* const REJECT_WORDS[] = {"dont", "not", "never", "no", "cant", "wont", "doesnt",
                                    "didnt", "did", "is", "are", "was", "were", "why",
                                    "when", "if", "whether", "how", "what", "who"};
// Words a verb-less command ("light off", "lights on please") may consist of.
const char* const BARE_WORDS[] = {"the", "please", "light", "lights", "lamp", "bulb", "bulbs",
                                  "one", "1", "all", "everything", "fan", "on", "off"};
const char* const LIGHT_WORDS[] = {"light", "lights", "lamp", "bulb", "bulbs", "everything"};
// Devices people may ask for that are not connected yet.
const char* const MISSING_DEVICES[] = {"fan", "ac", "tv", "heater", "socket", "plug"};

template <size_t N>
bool contains(const char* const (&list)[N], const String& word) {
  for (const char* item : list) {
    if (word == item) {
      return true;
    }
  }
  return false;
}

// Lowercases, drops apostrophes ("don't" -> "dont") and splits on anything
// that is not a letter or digit. Returns the number of words (capped).
size_t tokenize(const String& text, String* words, size_t capacity, bool* tooLong) {
  size_t count = 0;
  String current;
  *tooLong = false;
  for (size_t i = 0; i <= text.length(); ++i) {
    const char c = i < text.length() ? tolower(text[i]) : ' ';
    if (c == '\'') {
      continue;
    }
    if (isalnum(static_cast<unsigned char>(c))) {
      current += c;
    } else if (current.length() > 0) {
      if (count < capacity) {
        words[count++] = current;
      } else {
        *tooLong = true;
      }
      current = "";
    }
  }
  return count;
}

struct Parsed {
  bool light = false;
  const char* missingDevice = nullptr;
  int onWords = 0;
  int offWords = 0;
  bool verb = false;
  bool rejectWord = false;
  bool onlyBareWords = true;
};

Parsed parse(const String* words, size_t count) {
  Parsed p;
  for (size_t i = 0; i < count; ++i) {
    const String& word = words[i];
    p.onWords += word == "on";
    p.offWords += word == "off";
    p.verb |= contains(VERBS, word);
    p.rejectWord |= contains(REJECT_WORDS, word);
    p.onlyBareWords &= contains(BARE_WORDS, word);
    p.light |= contains(LIGHT_WORDS, word);
    for (const char* device : MISSING_DEVICES) {
      if (word == device) {
        p.missingDevice = device;
      }
    }
  }
  return p;
}

VoiceCommandResult refuse(const String& reason) {
  Serial.printf("Ambiguous command: %s. Nothing was switched.\n", reason.c_str());
  speakerBeep(400, 120);
  delay(80);
  speakerBeep(400, 120);
  return VoiceCommandResult::Ambiguous;
}

VoiceCommandResult notACommand() {
  Serial.println("No voice command.");
  return VoiceCommandResult::None;
}

// True when the transcript ends with a question mark. Speech recognition can
// drop the question word ("is the light on?" heard as "the light on?") but
// usually keeps the mark, and a question must never switch anything.
bool isQuestion(const String& text) {
  for (int i = static_cast<int>(text.length()) - 1; i >= 0; --i) {
    const char c = text[i];
    if (c == '?') {
      return true;
    }
    if (!isspace(static_cast<unsigned char>(c)) && c != '"' && c != '\'' && c != ')') {
      return false;
    }
  }
  return false;
}

}  // namespace

VoiceCommandResult handleVoiceCommand(const String& text) {
  if (isQuestion(text)) {
    return notACommand();
  }
  String words[MAX_COMMAND_WORDS];
  bool tooLong = false;
  const size_t count = tokenize(text, words, MAX_COMMAND_WORDS, &tooLong);
  if (count == 0 || tooLong) {
    return notACommand();
  }

  const Parsed p = parse(words, count);
  const bool mentionsDevice = p.light || p.missingDevice != nullptr;
  const bool mentionsSwitch = p.onWords + p.offWords > 0;
  if (!mentionsDevice || !mentionsSwitch || p.rejectWord || (!p.verb && !p.onlyBareWords)) {
    return notACommand();
  }

  if (p.onWords > 0 && p.offWords > 0) {
    return refuse("both \"on\" and \"off\" were heard");
  }
  if (p.missingDevice != nullptr) {
    Serial.printf("Ambiguous command: no %s is connected, only the light. Nothing was switched.\n",
                  p.missingDevice);
    playPrompt(Prompt::NotConnected);
    return VoiceCommandResult::Ambiguous;
  }

  switchLight(p.onWords > 0);
  return VoiceCommandResult::Executed;
}

void switchLight(bool on) {
  relaySet(RELAY_LIGHT, on);
  Serial.printf("Command executed: %s %s\n", RELAYS[RELAY_LIGHT].label, on ? "ON" : "OFF");
  playPrompt(on ? Prompt::LightOn : Prompt::LightOff);
}

namespace {

constexpr size_t MAX_SLEEP_WORDS = 6;
const char* const SLEEP_PHRASES[][3] = {{"go", "to", "sleep"}, {"sleep", "now", nullptr},
                                        {"stop", "listening", nullptr}, {"good", "night", nullptr},
                                        {"good", "bye", nullptr}};
// A short utterance with one of these is enough: "goodbye", "sleep please".
const char* const SLEEP_WORDS[] = {"goodbye", "bye", "sleep", "goodnight"};
const char* const NOT_A_SLEEP_COMMAND[] = {"dont", "not", "never", "no", "cant", "wont",
                                           "is", "are", "did", "do", "does", "why", "when",
                                           "how", "what", "who", "if", "should", "can"};

bool phraseAt(const String* words, size_t count, size_t start, const char* const (&phrase)[3]) {
  for (size_t j = 0; j < 3 && phrase[j] != nullptr; ++j) {
    if (start + j >= count || words[start + j] != phrase[j]) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool isSleepCommand(const String& text) {
  String words[MAX_SLEEP_WORDS];
  bool tooLong = false;
  const size_t count = tokenize(text, words, MAX_SLEEP_WORDS, &tooLong);
  if (count == 0 || tooLong) {
    return false;
  }
  bool sleepWord = false;
  for (size_t i = 0; i < count; ++i) {
    if (contains(NOT_A_SLEEP_COMMAND, words[i])) {
      return false;
    }
    sleepWord |= contains(SLEEP_WORDS, words[i]);
  }
  for (size_t i = 0; i < count; ++i) {
    for (const auto& phrase : SLEEP_PHRASES) {
      if (phraseAt(words, count, i, phrase)) {
        return true;
      }
    }
  }
  return count <= 3 && sleepWord;
}
