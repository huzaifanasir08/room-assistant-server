#include "voice_commands.h"

#include "prompts.h"
#include "relays.h"
#include "speaker.h"

namespace {

constexpr size_t MAX_COMMAND_WORDS = 20;

const char* const VERBS[] = {"turn", "switch", "put", "shut", "power", "set"};
// Negations, question words and exceptions: "don't turn on the fan", "is the
// light on", "everything except the fan". A partly understood sentence must
// never switch the wrong thing.
const char* const REJECT_WORDS[] = {"dont", "not", "never", "no", "cant", "wont", "doesnt",
                                    "didnt", "did", "is", "are", "was", "were", "why",
                                    "when", "if", "whether", "how", "what", "who",
                                    "except", "but", "besides", "without", "unless"};
// Words that split a sentence into clauses: "turn on the fan and turn off the socket".
const char* const CLAUSE_WORDS[] = {"and", "then", "also", "plus"};
// Words a verb-less command ("lights off", "fan and socket on please") may consist of.
const char* const BARE_WORDS[] = {"the", "please", "light", "lights", "lamp", "lamps", "bulb",
                                  "bulbs", "wall", "roof", "ceiling", "main", "top", "fan",
                                  "socket", "plug", "both", "all", "everything", "on", "off",
                                  "and", "then", "too", "now"};
const char* const LIGHT_WORDS[] = {"light", "lights", "lamp", "lamps", "bulb", "bulbs"};
const char* const ALL_WORDS[] = {"everything", "all", "both"};
// Devices people may ask for that are not connected.
const char* const MISSING_DEVICES[] = {"ac", "aircon", "conditioner", "tv", "television",
                                       "heater", "geyser", "cooler"};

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

// The relay a single word names on its own, or 0.
uint8_t deviceWord(const String& word) {
  if (word == "fan" || word == "fans") {
    return relayBit(RELAY_FAN);
  }
  if (word == "socket" || word == "sockets" || word == "plug" || word == "plugs" ||
      word == "outlet") {
    return relayBit(RELAY_SOCKET);
  }
  // "wall" or "roof" alone is no device ("the fan on the wall"): only with
  // "light", or run together as speech recognition sometimes writes it.
  if (word == "walllight" || word == "walllights") {
    return relayBit(RELAY_WALL);
  }
  if (word == "rooflight" || word == "rooflights" || word == "ceilinglight") {
    return relayBit(RELAY_ROOF);
  }
  return 0;
}

// The light a modifier before "light" names: "wall light", "roof light".
uint8_t lightModifier(const String& word) {
  if (word == "wall") {
    return relayBit(RELAY_WALL);
  }
  if (word == "roof" || word == "ceiling" || word == "main" || word == "top") {
    return relayBit(RELAY_ROOF);
  }
  return 0;
}

enum State : uint8_t { NO_STATE = 0, STATE_ON = 1, STATE_OFF = 2 };

struct Clause {
  uint8_t devices = 0;
  uint8_t states = NO_STATE;  // STATE_ON | STATE_OFF bits heard in it
  bool all = false;           // "everything", "all", "both" heard in it
};

struct Sentence {
  static constexpr size_t MAX_CLAUSES = MAX_COMMAND_WORDS / 2 + 1;
  Clause clauses[MAX_CLAUSES];
  size_t count = 0;
  bool verb = false;
  bool rejectWord = false;
  bool onlyBareWords = true;
  const char* missingDevice = nullptr;
};

Sentence parse(const String* words, size_t count) {
  Sentence s;
  s.count = 1;
  for (size_t i = 0; i < count; ++i) {
    const String& word = words[i];
    s.verb |= contains(VERBS, word);
    s.rejectWord |= contains(REJECT_WORDS, word);
    s.onlyBareWords &= contains(BARE_WORDS, word);
    for (const char* device : MISSING_DEVICES) {
      if (word == device) {
        s.missingDevice = device;
      }
    }
    if (contains(CLAUSE_WORDS, word)) {
      if (s.count < Sentence::MAX_CLAUSES) {
        s.count++;
      }
      continue;
    }
    Clause& clause = s.clauses[s.count - 1];
    if (word == "on") {
      clause.states |= STATE_ON;
    } else if (word == "off") {
      clause.states |= STATE_OFF;
    } else if (contains(ALL_WORDS, word)) {
      clause.all = true;
    } else if (contains(LIGHT_WORDS, word)) {
      const uint8_t named = i > 0 ? lightModifier(words[i - 1]) : 0;
      clause.devices |= named != 0 ? named : RELAYS_LIGHTS;
    } else if (lightModifier(word) != 0 && i + 1 < count && contains(LIGHT_WORDS, words[i + 1])) {
      // "wall" in "wall light": the light word that follows adds it.
    } else {
      clause.devices |= deviceWord(word);
    }
  }
  return s;
}

VoiceCommandResult refuse(const char* reason) {
  Serial.printf("Ambiguous command: %s. Nothing was switched.\n", reason);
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

void appendNames(String* out, uint8_t mask, const char* state) {
  for (size_t i = 0; i < RELAY_COUNT; ++i) {
    if (mask & relayBit(i)) {
      if (out->length() > 0) {
        *out += ", ";
      }
      *out += RELAYS[i].label;
      *out += ' ';
      *out += state;
    }
  }
}

}  // namespace

CommandPlan planVoiceCommand(const String& text) {
  CommandPlan plan;
  if (isQuestion(text)) {
    plan.rejected = true;
    return plan;
  }
  String words[MAX_COMMAND_WORDS];
  bool tooLong = false;
  const size_t count = tokenize(text, words, MAX_COMMAND_WORDS, &tooLong);
  if (count == 0 || tooLong) {
    return plan;
  }
  Sentence s = parse(words, count);
  if (s.rejectWord) {
    plan.rejected = true;
    return plan;
  }
  if (!s.verb && !s.onlyBareWords) {
    return plan;
  }

  // "everything" / "all" / "both" alone means all four; with a device word
  // ("all the lights", "both the fan and ...") the device words decide.
  bool anyDevice = false;
  bool anyState = false;
  for (size_t i = 0; i < s.count; ++i) {
    Clause& clause = s.clauses[i];
    if (clause.all && clause.devices == 0) {
      clause.devices = RELAYS_ALL;
    }
    anyDevice |= clause.devices != 0;
    anyState |= clause.states != NO_STATE;
  }
  if (!anyState || (!anyDevice && s.missingDevice == nullptr)) {
    return plan;
  }
  if (s.missingDevice != nullptr) {
    plan.kind = CommandPlan::NotConnected;
    plan.reason = s.missingDevice;
    return plan;
  }

  // A clause without "on"/"off" takes the state of the clause before it, or
  // else the one after: "turn on the fan and the socket", "turn the fan and
  // the socket on".
  for (size_t i = 0; i < s.count; ++i) {
    const Clause& clause = s.clauses[i];
    if (clause.states == (STATE_ON | STATE_OFF)) {
      plan.kind = CommandPlan::Refused;
      plan.reason = "both \"on\" and \"off\" were heard together";
      return plan;
    }
    if (clause.states != NO_STATE && clause.devices == 0) {
      plan.kind = CommandPlan::Refused;
      plan.reason = "an \"on\" or \"off\" without a device";
      return plan;
    }
  }
  for (size_t i = 0; i < s.count; ++i) {
    const Clause& clause = s.clauses[i];
    if (clause.devices == 0) {
      continue;
    }
    uint8_t state = clause.states;
    for (size_t j = i; state == NO_STATE && j-- > 0;) {
      state = s.clauses[j].states;
    }
    for (size_t j = i + 1; state == NO_STATE && j < s.count; ++j) {
      state = s.clauses[j].states;
    }
    if (state == STATE_ON) {
      plan.onMask |= clause.devices;
    } else {
      plan.offMask |= clause.devices;
    }
  }
  if (plan.onMask & plan.offMask) {
    plan.kind = CommandPlan::Refused;
    plan.reason = "a device was asked to be both on and off";
    return plan;
  }
  plan.kind = CommandPlan::Switch;
  return plan;
}

VoiceCommandResult handleVoiceCommand(const String& text) {
  const CommandPlan plan = planVoiceCommand(text);
  switch (plan.kind) {
    case CommandPlan::None:
      return notACommand();
    case CommandPlan::Refused:
      return refuse(plan.reason);
    case CommandPlan::NotConnected:
      Serial.printf("Ambiguous command: no %s is connected. Nothing was switched.\n", plan.reason);
      playPrompt(Prompt::NotConnected);
      return VoiceCommandResult::Ambiguous;
    case CommandPlan::Switch:
      break;
  }
  switchDevices(plan.onMask, plan.offMask);
  return VoiceCommandResult::Executed;
}

void switchDevices(uint8_t onMask, uint8_t offMask) {
  relaysApply(onMask, true);
  if (onMask != 0 && offMask != 0) {
    delay(30);
  }
  relaysApply(offMask, false);
  String names;
  appendNames(&names, onMask, "ON");
  appendNames(&names, offMask, "OFF");
  Serial.printf("Command executed: %s\n", names.c_str());
  sayDevices(onMask, true);
  sayDevices(offMask, false);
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
