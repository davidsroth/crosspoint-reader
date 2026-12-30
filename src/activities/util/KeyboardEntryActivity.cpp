#include "KeyboardEntryActivity.h"

#include <BidiUtils.h>
#include <BoardConfig.h>
#include <HalGPIO.h>
#include <I18n.h>
#ifndef SIMULATOR
#include <WiFi.h>
#endif

#include <algorithm>
#include <cstring>

#include "HapticFeedback.h"
#include "KeyboardLayoutSet.h"
#include "MappedInputManager.h"
#include "components/SeparateKey.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/BleCompanion.h"

namespace fui = freeink::ui;

namespace {

constexpr fui::ActionId ACTION_KEY = 1;
constexpr int KEYBOARD_MIN_GAP = 3;
constexpr int KEYBOARD_PANEL_PADDING = 2;
constexpr int BUTTON_KEY_HEIGHT = 42;
constexpr int BUTTON_KEYBOARD_HINT_GAP = 4;
constexpr uint32_t DICTATION_ACK_TIMEOUT_MS = 10000;            // an app without dictation never answers
constexpr uint32_t DICTATION_START_TIMEOUT_MS = 60000;          // permission prompts
constexpr uint32_t DICTATION_NOTIFICATION_TIMEOUT_MS = 300000;  // time to find and tap it
constexpr uint32_t DICTATION_LISTEN_TIMEOUT_MS = 120000;
constexpr uint32_t DICTATION_FINISH_TIMEOUT_MS = 30000;
constexpr uint32_t NOTICE_MS = 4000;

// Height the voice key takes above the keyboard, its gap included.
int voiceRowHeight(const int pageHeight, const bool offered) {
  if (!offered) return 0;
  return (pageHeight <= 520 ? separate_key::kLandscapeHeight : separate_key::kHeight) + separate_key::kGap;
}

int keyboardGap(const ThemeMetrics& metrics) { return std::max(metrics.keyboardKeySpacing, KEYBOARD_MIN_GAP); }

int keyboardInputStartY(const ThemeMetrics& metrics, const int pageHeight) {
  if (pageHeight <= 520) {
    // Landscape (e.g. Picco 800x480): place text field snugly below header so
    // multiple lines remain unobstructed above the touch keyboard.
    return metrics.topPadding + metrics.headerHeight + 8;
  }
  return metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing + metrics.verticalSpacing * 4 +
         metrics.keyboardVerticalOffset;
}

int effectiveKeyboardKeyHeight(const ThemeMetrics& metrics, const int rows, const int pageHeight, const bool hasTouch,
                               const int reserved) {
  if (!hasTouch) return BUTTON_KEY_HEIGHT;
  const int inputTop = keyboardInputStartY(metrics, pageHeight);
  // Reserve generous room above the keyboard for at least 3 visible lines of text + underline.
  const int minTextArea = (pageHeight <= 520) ? 108 : 168;
  const int bottomPad = 6;
  const int maxKeysTotal = std::max(rows * 38, pageHeight - inputTop - minTextArea - bottomPad - reserved);
  const int overhead = (rows > 1 ? (rows - 1) * keyboardGap(metrics) : 0) + KEYBOARD_PANEL_PADDING * 2;
  const int maxPerRow = (maxKeysTotal - overhead) / std::max(1, rows);
  return std::clamp(maxPerRow, 38, metrics.keyboardKeyHeight);
}

int keyboardKeysHeight(const ThemeMetrics& metrics, const int rows, const int pageHeight, const bool hasTouch,
                       const int reserved) {
  const int keyHeight = effectiveKeyboardKeyHeight(metrics, rows, pageHeight, hasTouch, reserved);
  return rows * keyHeight + (rows > 1 ? (rows - 1) * keyboardGap(metrics) : 0) + KEYBOARD_PANEL_PADDING * 2;
}

// ---------------------------------------------------------------------------
// URL layers. The SDK builtin layouts have no URL variant (":", "/", ".", the
// snippet panel), so these are app-defined tables over the same public
// KeyboardLayout structs. URLs are ASCII, so the letter rows are EN-arranged
// regardless of UI language.
// ---------------------------------------------------------------------------

constexpr uint8_t URL_KEY_WIDTH = 2;
constexpr uint8_t URL_WIDE_CONTROL_WIDTH = 3;

#define UK(label, output, value) \
  fui::KeyboardKey { label, output, fui::KeyKind::Normal, fui::StateNormal, value, URL_KEY_WIDTH, true, nullptr }
#define UKA(label, output, value, alt) \
  fui::KeyboardKey { label, output, fui::KeyKind::Normal, fui::StateNormal, value, URL_KEY_WIDTH, true, alt }
#define UKW(label, output, value, units) \
  fui::KeyboardKey { label, output, fui::KeyKind::Normal, fui::StateNormal, value, units *URL_KEY_WIDTH, true, nullptr }
#define UKS(label, kind, value, units) \
  fui::KeyboardKey { label, nullptr, kind, fui::StateNormal, value, units *URL_KEY_WIDTH, true, nullptr }
#define UK15(label, kind, value) \
  fui::KeyboardKey { label, nullptr, kind, fui::StateNormal, value, URL_WIDE_CONTROL_WIDTH, true, nullptr }

constexpr int16_t URL_PANEL_VALUE = -3;  // mirrors KeyboardEntryActivity::URL_PANEL_KEY

const fui::KeyboardKey URL_NUM_ROW[] = {UKA("1", "1", '1', "!"), UKA("2", "2", '2', "@"), UKA("3", "3", '3', "#"),
                                        UKA("4", "4", '4', "$"), UKA("5", "5", '5', "%"), UKA("6", "6", '6', "^"),
                                        UKA("7", "7", '7', "&"), UKA("8", "8", '8', "*"), UKA("9", "9", '9', "("),
                                        UKA("0", "0", '0', ")")};

const fui::KeyboardKey URL_ROW1[] = {UK("q", "q", 'q'), UK("w", "w", 'w'), UK("e", "e", 'e'), UK("r", "r", 'r'),
                                     UK("t", "t", 't'), UK("y", "y", 'y'), UK("u", "u", 'u'), UK("i", "i", 'i'),
                                     UK("o", "o", 'o'), UK("p", "p", 'p')};
const fui::KeyboardKey URL_ROW2[] = {UK("a", "a", 'a'), UK("s", "s", 's'), UK("d", "d", 'd'),
                                     UK("f", "f", 'f'), UK("g", "g", 'g'), UK("h", "h", 'h'),
                                     UK("j", "j", 'j'), UK("k", "k", 'k'), UK("l", "l", 'l')};
const fui::KeyboardKey URL_ROW3[] = {UK15(nullptr, fui::KeyKind::Shift, fui::QWERTY_KEY_SHIFT),
                                     UK("z", "z", 'z'),
                                     UK("x", "x", 'x'),
                                     UK("c", "c", 'c'),
                                     UK("v", "v", 'v'),
                                     UK("b", "b", 'b'),
                                     UK("n", "n", 'n'),
                                     UK("m", "m", 'm'),
                                     UK15("Del", fui::KeyKind::Delete, fui::QWERTY_KEY_BACKSPACE)};
// URLs have no spaces, so the URL bottom row spends the space slot on ":",
// "/", "." and the snippet-panel toggle instead (the legacy keyboard did the
// same with its "URL" key).
const fui::KeyboardKey URL_BOTTOM[] = {UKS("?123", fui::KeyKind::Mode, fui::QWERTY_KEY_MODE, 2),
                                       UK(":", ":", ':'),
                                       UK("/", "/", '/'),
                                       UK(".", ".", '.'),
                                       UKW("URL", nullptr, URL_PANEL_VALUE, 3),
                                       UKS("OK", fui::KeyKind::Ok, fui::QWERTY_KEY_ENTER, 2)};

const fui::KeyboardKey URL_SHIFT_ROW1[] = {UK("Q", "Q", 'Q'), UK("W", "W", 'W'), UK("E", "E", 'E'), UK("R", "R", 'R'),
                                           UK("T", "T", 'T'), UK("Y", "Y", 'Y'), UK("U", "U", 'U'), UK("I", "I", 'I'),
                                           UK("O", "O", 'O'), UK("P", "P", 'P')};
const fui::KeyboardKey URL_SHIFT_ROW2[] = {UK("A", "A", 'A'), UK("S", "S", 'S'), UK("D", "D", 'D'),
                                           UK("F", "F", 'F'), UK("G", "G", 'G'), UK("H", "H", 'H'),
                                           UK("J", "J", 'J'), UK("K", "K", 'K'), UK("L", "L", 'L')};
const fui::KeyboardKey URL_SHIFT_ROW3[] = {UK15(nullptr, fui::KeyKind::Shift, fui::QWERTY_KEY_SHIFT),
                                           UK("Z", "Z", 'Z'),
                                           UK("X", "X", 'X'),
                                           UK("C", "C", 'C'),
                                           UK("V", "V", 'V'),
                                           UK("B", "B", 'B'),
                                           UK("N", "N", 'N'),
                                           UK("M", "M", 'M'),
                                           UK15("Del", fui::KeyKind::Delete, fui::QWERTY_KEY_BACKSPACE)};

// Snippet keys: multi-character outputs, stable ids above the localized-key
// range so they never collide with layout key ids.
const fui::KeyboardKey URL_SNIP_ROW1[] = {UK("https://", "https://", 2001), UK("www.", "www.", 2002),
                                          UK(".com", ".com", 2003)};
const fui::KeyboardKey URL_SNIP_ROW2[] = {UK("http://", "http://", 2004), UK("192.168.", "192.168.", 2005),
                                          UK(".org", ".org", 2006)};
const fui::KeyboardKey URL_SNIP_ROW3[] = {UK("/opds", "/opds", 2007), UK(":8080", ":8080", 2008),
                                          UK(".net", ".net", 2009)};
const fui::KeyboardKey URL_SNIP_BOTTOM[] = {UKS("abc", fui::KeyKind::Mode, fui::QWERTY_KEY_MODE, 2),
                                            UKW("URL", nullptr, URL_PANEL_VALUE, 3),
                                            UK15("Del", fui::KeyKind::Delete, fui::QWERTY_KEY_BACKSPACE),
                                            UKS("OK", fui::KeyKind::Ok, fui::QWERTY_KEY_ENTER, 2)};

#undef UK
#undef UKA
#undef UKW
#undef UKS
#undef UK15

const fui::KeyboardRow URL_ROWS[] = {
    {URL_NUM_ROW, 10, 0}, {URL_ROW1, 10, 0}, {URL_ROW2, 9, 1}, {URL_ROW3, 9, 0}, {URL_BOTTOM, 6, 0}};
const fui::KeyboardRow URL_SHIFT_ROWS[] = {
    {URL_NUM_ROW, 10, 0}, {URL_SHIFT_ROW1, 10, 0}, {URL_SHIFT_ROW2, 9, 1}, {URL_SHIFT_ROW3, 9, 0}, {URL_BOTTOM, 6, 0}};
const fui::KeyboardRow URL_SNIP_ROWS[] = {
    {URL_SNIP_ROW1, 3, 0}, {URL_SNIP_ROW2, 3, 0}, {URL_SNIP_ROW3, 3, 0}, {URL_SNIP_BOTTOM, 4, 0}};

const fui::KeyboardLayout URL_LAYOUT{URL_ROWS, 5};
const fui::KeyboardLayout URL_SHIFT_LAYOUT{URL_SHIFT_ROWS, 5};
const fui::KeyboardLayout URL_SNIPPET_LAYOUT{URL_SNIP_ROWS, 4};

}  // namespace

void KeyboardEntryActivity::onEnter() {
  Activity::onEnter();
  cursorPos = text.length();
  // URL layers are EN-arranged app tables; everything else opens on the UI
  // language's layout, or on an enabled one if the user switched that off.
  layoutId = inputType == InputType::Url ? fui::KeyboardLayoutId::QwertyEn : keyboard_layouts::startingLayout();
  // The key only earns its slot in the bottom row with somewhere to go.
  const uint16_t enabledLayouts = keyboard_layouts::enabled();
  showLangKey = (enabledLayouts & (enabledLayouts - 1)) != 0;
  shifted = false;
  symbols = false;
  urlPanel = false;
  cursorMode = false;
  togglePos = false;
  passwordVisible = false;
  selRow = 0;
  selCol = 0;
  delPressCount = 0;
  hintVisible = false;
  hintShowTime = 0;
  rightHeld = false;
  rightLongHandled = false;
  savedCursorPos = 0;
  rightStartCursorPos = 0;
  touchRouter.reset();
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  touchRouter.holdMs = TOUCH_LONG_PRESS_MS - MappedInputManager::TOUCH_DOWN_SELECT_DELAY_MS;
  touchRouter.overrideHoldMs = TOUCH_DEL_LONG_PRESS_MS - MappedInputManager::TOUCH_DOWN_SELECT_DELAY_MS;
#else
  touchRouter.holdMs = 350;
  touchRouter.overrideHoldMs = 900;
#endif
  interactionsReady = false;
  dictation = Dictation::Off;
  notice.clear();
  keySelected = false;
  buttonCursor = false;
  startVoicePending = askByVoice;
  bleCompanion.setKeyboardOpen(true);
  bleCompanion.wake();
  requestUpdate();
}

bool KeyboardEntryActivity::takePhoneText() {
  BleKeyboardEvent event;
  if (!bleCompanion.popKeyboardEvent(event)) return false;
  for (char& c : event.text) {
    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
  }
  if (!event.id.empty()) {
    // Only the answer to the dictation that is running now.
    if (dictation == Dictation::Off || event.id != dictationId) return false;
    insertDictation(std::move(event.text));
    return true;
  }
  // Typed on the phone instead.
  askByVoice = false;
  if (dictation != Dictation::Off) cancelDictation();
  const size_t limit = maxLength != 0 ? maxLength : 2048;
  if (event.text.size() > limit) {
    size_t end = limit;
    while (end > 0 && (static_cast<uint8_t>(event.text[end]) & 0xC0) == 0x80) --end;
    event.text.resize(end);
  }
  {
    RenderLock lock;
    text = std::move(event.text);
    cursorPos = text.length();
    cursorMode = false;
    togglePos = false;
    hintVisible = false;
  }
  if (event.submit) {
    onComplete(text);
  } else {
    requestUpdate();
  }
  return true;
}

// Inserted at the cursor and left for the user to edit: never submitted.
void KeyboardEntryActivity::insertDictation(std::string spoken) {
  const size_t first = spoken.find_first_not_of(' ');
  if (first == std::string::npos) {
    askByVoice = false;
    return endDictation(nullptr);
  }
  spoken = spoken.substr(first, spoken.find_last_not_of(' ') - first + 1);
  bool full = false;
  {
    RenderLock lock;
    cursorPos = std::min(cursorPos, text.length());
    if (cursorPos > 0 && text[cursorPos - 1] != ' ') spoken.insert(0, 1, ' ');
    if (cursorPos < text.length() && text[cursorPos] != ' ') spoken += ' ';
    const size_t limit = maxLength != 0 ? maxLength : 2048;
    const size_t room = limit > text.length() ? limit - text.length() : 0;
    if (spoken.size() > room) {
      size_t end = room;
      while (end > 0 && (static_cast<uint8_t>(spoken[end]) & 0xC0) == 0x80) --end;
      spoken.resize(end);
      full = true;
    }
    text.insert(cursorPos, spoken);
    cursorPos += spoken.size();
    cursorMode = false;
    togglePos = false;
    hintVisible = false;
  }
  endDictation(full ? tr(STR_KB_VOICE_FULL) : nullptr);
  if (askByVoice && !full) onComplete(text);
}

bool KeyboardEntryActivity::offersDictation() const {
#ifdef SIMULATOR
  // No companion here; shown so the layout can be judged.
  return dictationAllowed && inputType == InputType::Text;
#else
  return BleCompanion::isSupported() && dictationAllowed && inputType == InputType::Text;
#endif
}

Rect KeyboardEntryActivity::voiceKeyRect() const {
  const Rect content = UITheme::getContentArea(renderer);
  const int height = voiceRowHeight(renderer.getScreenHeight(), true) - separate_key::kGap;
  return Rect{content.x + separate_key::kMargin, keyboardRect().y - separate_key::kGap - height,
              content.width - 2 * separate_key::kMargin, height};
}

void KeyboardEntryActivity::showNotice(const char* message) {
  {
    RenderLock lock;
    notice = message;
    noticeUntilMs = millis() + NOTICE_MS;
  }
  requestUpdate();
}

void KeyboardEntryActivity::startDictation() {
  if (!bleCompanion.isConnected()) {
#ifndef SIMULATOR
    // A pre-warming Wi-Fi join holds the radio the phone link needs.
    if (speculativeWifi && WiFi.getMode() != WIFI_MODE_NULL) {
      WiFi.disconnect(true);
      WiFi.mode(WIFI_OFF);
    }
#endif
    bleCompanion.wake();
    bool wifiHoldsRadio = false;
#ifndef SIMULATOR
    // The link cannot start while Wi-Fi this screen does not own is on.
    wifiHoldsRadio = !bleCompanion.isActive() && WiFi.getMode() != WIFI_MODE_NULL;
#endif
    askByVoice = false;  // whatever is typed instead is the user's to submit
    showNotice(wifiHoldsRadio ? tr(STR_KB_VOICE_WIFI) : tr(STR_KB_VOICE_OPEN_APP));
    return;
  }
  dictationId = bleCompanion.nextRequestId('d');
  bleCompanion.clearAskEvents();
  {
    RenderLock lock;
    dictation = Dictation::Starting;
    dictationAcknowledged = false;
    dictationEventMs = millis();
    notice.clear();
    keySelected = false;
    cursorMode = false;
    togglePos = false;
    hintVisible = false;
  }
  touchRouter.reset();
  confirmHeld = upHeld = downHeld = rightHeld = false;
  requestUpdate(true);  // paint before the send below blocks
  if (!bleCompanion.sendDictateStart(dictationId)) endDictation(tr(STR_KB_VOICE_UNREACHABLE));
}

void KeyboardEntryActivity::finishDictation() {
  if (dictation != Dictation::Listening) return;
  {
    RenderLock lock;
    dictation = Dictation::Finishing;
    dictationEventMs = millis();
    keySelected = false;
  }
  requestUpdate();
  bleCompanion.sendVoiceStop(dictationId);
}

void KeyboardEntryActivity::cancelDictation() {
  bleCompanion.sendVoiceCancel(dictationId);
  endDictation(nullptr);
  if (askByVoice) onCancel();
}

void KeyboardEntryActivity::endDictation(const char* why) {
  if (why) askByVoice = false;  // dictation failed
  {
    RenderLock lock;
    dictation = Dictation::Off;
    dictationId.clear();
    heard.clear();
    heardDirty = false;
    keySelected = false;
  }
  touchRouter.reset();
  if (why) {
    showNotice(why);
  } else {
    requestUpdate();
  }
}

void KeyboardEntryActivity::loopDictation() {
  BleAskEvent event;
  while (bleCompanion.popAskEvent(event)) {
    if (event.id != dictationId) continue;
    if (event.type == BleAskEvent::Type::Error) {
      endDictation(event.text.empty() ? tr(STR_KB_VOICE_UNREACHABLE) : event.text.c_str());
      return;
    }
    Dictation next = dictation;
    if (event.type == BleAskEvent::Type::VoiceStatus) {
      if (event.text == "idle") {  // cancelled on the phone
        askByVoice = false;
        return endDictation(nullptr);
      }
      if (event.text == "waiting") next = Dictation::Waiting;
      if (event.text == "listening") next = Dictation::Listening;
      if (event.text == "transcribing") next = Dictation::Finishing;
    } else if (event.type == BleAskEvent::Type::VoiceTranscript) {
      next = event.isFinal ? Dictation::Finishing : Dictation::Listening;
      if (event.text != heard) {
        RenderLock lock;
        heard = event.text;
        heardDirty = true;
      }
    } else {
      continue;
    }
    dictationAcknowledged = true;
    dictationEventMs = millis();
    // "done" was tapped: interim messages still in flight must not reopen the mic.
    if (dictation == Dictation::Finishing || next == dictation) continue;
    {
      RenderLock lock;
      dictation = next;
      keySelected = next == Dictation::Listening;
    }
    requestUpdate();
  }

  // Paced for e-ink: the words arrive several times a second.
  if (heardDirty && millis() - heardPaintedMs >= 900) {
    heardDirty = false;
    heardPaintedMs = millis();
    requestUpdate();
  }

  const bool splitKeys = dictation == Dictation::Listening;
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) return cancelDictation();
  int tx = 0;
  int ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty)) {
    const Rect keys = voiceKeyRect();
    if (ty >= keys.y && ty < keys.y + keys.height && tx >= keys.x && tx < keys.x + keys.width) {
      haptic_feedback::touchAction();
      if (splitKeys && tx >= keys.x + keys.width / 2) return finishDictation();
      return cancelDictation();
    }
  }
  if (splitKeys && (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                    mappedInput.wasReleased(MappedInputManager::Button::Down) ||
                    mappedInput.wasReleased(MappedInputManager::Button::Left) ||
                    mappedInput.wasReleased(MappedInputManager::Button::Right))) {
    buttonCursor = true;
    keySelected = !keySelected;
    requestUpdate();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (splitKeys && keySelected) return finishDictation();
    return cancelDictation();
  }

  if (!bleCompanion.isConnected()) return endDictation(tr(STR_KB_VOICE_DISCONNECTED));
  uint32_t timeoutMs = dictationAcknowledged ? DICTATION_START_TIMEOUT_MS : DICTATION_ACK_TIMEOUT_MS;
  if (dictation == Dictation::Waiting) timeoutMs = DICTATION_NOTIFICATION_TIMEOUT_MS;
  if (dictation == Dictation::Listening) timeoutMs = DICTATION_LISTEN_TIMEOUT_MS;
  if (dictation == Dictation::Finishing) timeoutMs = DICTATION_FINISH_TIMEOUT_MS;
  if (millis() - dictationEventMs >= timeoutMs) {
    const bool silent = !dictationAcknowledged;
    bleCompanion.sendVoiceCancel(dictationId);
    endDictation(silent ? tr(STR_KB_VOICE_NO_REPLY) : tr(STR_KB_VOICE_UNREACHABLE));
  }
}

// The voice key sits above the keyboard: before the first key in the walk, after the last.
void KeyboardEntryActivity::moveByButtons(const int delta) {
  const bool grid = BoardConfig::hasHorizontalKeys();
  const fui::KeyboardLayout& layout = currentLayout();
  buttonCursor = true;
  if (offersDictation() && layout.rowCount > 0) {
    const int lastRow = layout.rowCount - 1;
    if (keySelected) {
      keySelected = false;
      selRow = delta > 0 ? 0 : lastRow;
      if (!grid) selCol = delta > 0 ? 0 : layout.rows[lastRow].count - 1;
      clampSelection();
      return;
    }
    const bool leavesTop = delta < 0 && selRow == 0 && (grid || selCol == 0);
    const bool leavesBottom = delta > 0 && selRow == lastRow && (grid || selCol == layout.rows[lastRow].count - 1);
    if (leavesTop || leavesBottom) {
      keySelected = true;
      return;
    }
  }
  grid ? moveSelectionRow(delta) : moveSelectionLinear(delta);
}

void KeyboardEntryActivity::onExit() {
  // No RenderLock here: onExit() already runs with it held.
  if (dictation != Dictation::Off) {
    bleCompanion.sendVoiceCancel(dictationId);
    dictation = Dictation::Off;
  }
  bleCompanion.setKeyboardOpen(false);
  Activity::onExit();
}

const fui::KeyboardLayout& KeyboardEntryActivity::currentLayout() const {
  if (symbols) return fui::builtinKeyboardLayout(layoutId, shifted, true);
  if (inputType == InputType::Url) {
    if (urlPanel) return URL_SNIPPET_LAYOUT;
    return shifted ? URL_SHIFT_LAYOUT : URL_LAYOUT;
  }
  return fui::builtinKeyboardLayout(layoutId, shifted, false, /*numberRow=*/true, showLangKey);
}

const fui::KeyboardKey* KeyboardEntryActivity::selectedKey() const {
  const fui::KeyboardLayout& layout = currentLayout();
  if (selRow < 0 || selRow >= layout.rowCount) return nullptr;
  const fui::KeyboardRow& row = layout.rows[selRow];
  if (selCol < 0 || selCol >= row.count) return nullptr;
  return &row.keys[selCol];
}

int KeyboardEntryActivity::selectedLogicalIndex() const {
  const fui::KeyboardLayout& layout = currentLayout();
  int index = 0;
  for (int r = 0; r < selRow && r < layout.rowCount; r++) {
    index += layout.rows[r].count;
  }
  return index + selCol;
}

void KeyboardEntryActivity::clampSelection() {
  const fui::KeyboardLayout& layout = currentLayout();
  if (layout.rowCount == 0) {
    selRow = 0;
    selCol = 0;
    return;
  }
  if (selRow < 0) selRow = 0;
  if (selRow >= layout.rowCount) selRow = layout.rowCount - 1;
  const int cols = layout.rows[selRow].count;
  if (selCol < 0) selCol = 0;
  if (selCol >= cols) selCol = cols > 0 ? cols - 1 : 0;
}

void KeyboardEntryActivity::moveSelectionRow(const int delta) {
  const fui::KeyboardLayout& layout = currentLayout();
  if (layout.rowCount == 0) return;
  const int oldCols = selRow < layout.rowCount ? layout.rows[selRow].count : 1;
  selRow = (selRow + delta + layout.rowCount) % layout.rowCount;
  const int newCols = layout.rows[selRow].count;
  // Proportional column mapping keeps vertical travel intuitive between rows
  // of different key counts (e.g. a 10-key letter row over a 6-key bottom row).
  if (oldCols > 0 && newCols > 0 && oldCols != newCols) {
    selCol = selCol * newCols / oldCols;
  }
  clampSelection();
}

void KeyboardEntryActivity::moveSelectionCol(const int delta) {
  const fui::KeyboardLayout& layout = currentLayout();
  if (selRow < 0 || selRow >= layout.rowCount) return;
  const int cols = layout.rows[selRow].count;
  if (cols <= 0) return;
  selCol = (selCol + delta + cols) % cols;
}

// Walk the whole grid in reading order: step along the row, and roll into the
// neighbouring row's near edge at either end. Keeps every key reachable from one
// button pair. Traversal is linear, so a far key costs proportionally many
// presses — add auto-repeat here if that becomes the complaint.
void KeyboardEntryActivity::moveSelectionLinear(const int delta) {
  const fui::KeyboardLayout& layout = currentLayout();
  if (layout.rowCount == 0 || selRow < 0 || selRow >= layout.rowCount) return;
  const int cols = layout.rows[selRow].count;
  if (cols <= 0) return;
  const int next = selCol + delta;
  if (next >= 0 && next < cols) {
    selCol = next;
    return;
  }
  selRow = (selRow + delta + layout.rowCount) % layout.rowCount;
  const int newCols = layout.rows[selRow].count;
  selCol = delta > 0 ? 0 : (newCols > 0 ? newCols - 1 : 0);
  clampSelection();
}

bool KeyboardEntryActivity::syncSelectionToValue(const int16_t value) {
  const fui::KeyboardLayout& layout = currentLayout();
  for (int r = 0; r < layout.rowCount; r++) {
    for (int c = 0; c < layout.rows[r].count; c++) {
      if (layout.rows[r].keys[c].value == value) {
        selRow = r;
        selCol = c;
        return true;
      }
    }
  }
  return false;
}

size_t KeyboardEntryActivity::utf8Prev(const std::string& s, size_t pos) {
  if (pos == 0) return 0;
  pos--;
  while (pos > 0 && (static_cast<uint8_t>(s[pos]) & 0xC0) == 0x80) pos--;
  return pos;
}

size_t KeyboardEntryActivity::utf8Next(const std::string& s, size_t pos) {
  if (pos >= s.length()) return s.length();
  pos++;
  while (pos < s.length() && (static_cast<uint8_t>(s[pos]) & 0xC0) == 0x80) pos++;
  return pos;
}

void KeyboardEntryActivity::insertUtf8(const char* out) {
  askByVoice = false;  // edited by hand: never discard or submit it for the user
  if (!out || !*out) return;
  const size_t n = strlen(out);
  if (maxLength != 0 && text.length() + n > maxLength) return;
  if (cursorPos > text.length()) cursorPos = text.length();
  text.insert(cursorPos, out, n);
  cursorPos += n;
}

bool KeyboardEntryActivity::backspaceUtf8() {
  askByVoice = false;  // edited by hand: never discard or submit it for the user
  if (text.empty() || cursorPos == 0) return false;
  const size_t prev = utf8Prev(text, cursorPos);
  text.erase(prev, cursorPos - prev);
  cursorPos = prev;
  return true;
}

bool KeyboardEntryActivity::activateValue(const int16_t value, const bool longPress) {
  switch (value) {
    case fui::QWERTY_KEY_SHIFT:
      delPressCount = 0;
      hintVisible = false;
      // Letters: case toggle. Symbols: pages between "?123" and "#+=".
      shifted = !shifted;
      clampSelection();
      return true;
    case fui::QWERTY_KEY_MODE:
      delPressCount = 0;
      hintVisible = false;
      if (urlPanel) {
        urlPanel = false;
      } else {
        symbols = !symbols;
        shifted = false;
      }
      clampSelection();
      return true;
    case fui::QWERTY_KEY_LANG: {
      delPressCount = 0;
      hintVisible = false;
      const fui::KeyboardLayoutId nextId = keyboard_layouts::next(layoutId);
      // The non-Latin tables draw the key even with one layout enabled; a
      // full-screen e-ink repaint for an unchanged keyboard costs a second.
      if (nextId == layoutId) return false;
      layoutId = nextId;
      // Shift is per-layer: carrying it across would strand the new layout in
      // upper case. Row widths differ between scripts (Cyrillic runs 12/11/11
      // against Latin's 10/9/9), so the selection has to be re-clamped.
      shifted = false;
      clampSelection();
      return true;
    }
    case URL_PANEL_KEY:
      delPressCount = 0;
      hintVisible = false;
      urlPanel = !urlPanel;
      symbols = false;
      shifted = false;
      clampSelection();
      return true;
    case fui::QWERTY_KEY_ENTER:
      onComplete(text);
      return false;
    case fui::QWERTY_KEY_BACKSPACE:
      if (longPress) {
        askByVoice = false;
        text.clear();
        cursorPos = 0;
        return true;
      }
      delPressCount++;
      if (delPressCount >= 2) {
        hintVisible = true;
        hintShowTime = millis();
      }
      backspaceUtf8();
      return true;
    default: {
      delPressCount = 0;
      hintVisible = false;
      const fui::KeyboardLayout& layer = currentLayout();
      // keyboardAltOutputFor covers explicit alts and the letter case-flip.
      const char* out = longPress ? fui::keyboardAltOutputFor(layer, value) : nullptr;
      if (!out) out = fui::keyboardOutputFor(layer, value);
      if (!out) return false;
      insertUtf8(out);
      if (shifted && !symbols) {
        shifted = false;  // shift auto-releases after one character
        clampSelection();
      }
      return true;
    }
  }
}

bool KeyboardEntryActivity::clearAllOrAltOnSelected() {
  const fui::KeyboardKey* key = selectedKey();
  if (!key) return false;
  if (key->value == fui::QWERTY_KEY_BACKSPACE) {
    askByVoice = false;
    text.clear();
    cursorPos = 0;
    return true;
  }
  // Explicit alts and the letter case-flip, same as touch long-press.
  const char* alt = fui::keyboardAltOutputFor(currentLayout(), key->value);
  if (alt) {
    insertUtf8(alt);
    return true;
  }
  return false;
}

std::string KeyboardEntryActivity::displayTextForCurrentState() const {
  std::string displayText = text;
  if (inputType != InputType::Password || passwordVisible) {
    return displayText;
  }

  // Keep byte offsets aligned with text, but never reveal a lone UTF-8 byte.
  const size_t revealEnd = cursorMode ? 0 : std::min(cursorPos, text.length());
  const size_t revealStart = utf8Prev(text, revealEnd);
  for (size_t i = 0; i < displayText.length(); i++) {
    if (i < revealStart || i >= revealEnd) {
      displayText[i] = '*';
    }
  }
  return displayText;
}

int KeyboardEntryActivity::measureRange(std::string& s, const int start, const int end) const {
  if (end <= start) return 0;
  // s[end] is writable even at s.length() (the terminator slot); only '\0' may
  // be written there, which is exactly what the measurement needs.
  const char saved = s[end];
  s[end] = '\0';
  const int width = renderer.getTextAdvanceX(UI_12_FONT_ID, s.c_str() + start, EpdFontFamily::REGULAR);
  s[end] = saved;
  return width;
}

bool KeyboardEntryActivity::rangeIsRtl(std::string& s, const int start, const int end) const {
  if (end <= start) return false;
  const char saved = s[end];
  s[end] = '\0';
  const bool isRtl = BidiUtils::detectParagraphLevel(s.c_str() + start, 0, end - start) != 0;
  s[end] = saved;
  return isRtl;
}

int KeyboardEntryActivity::lineBreakEnd(std::string& s, const int start, const int maxWidth) const {
  const int len = static_cast<int>(s.length());
  if (measureRange(s, start, len) <= maxWidth) return len;
  int lo = start + 1;
  int hi = len - 1;
  int best = start + 1;
  while (lo <= hi) {
    const int mid = lo + (hi - lo) / 2;
    if (measureRange(s, start, mid) <= maxWidth) {
      best = mid;
      lo = mid + 1;
    } else {
      hi = mid - 1;
    }
  }

  // The byte-index search can stop inside a character; snap back to a boundary,
  // keeping one whole character so the wrap loop always advances.
  const int firstCharEnd = static_cast<int>(utf8Next(s, static_cast<size_t>(start)));
  while (best > start && (static_cast<uint8_t>(s[best]) & 0xC0) == 0x80) best--;
  // Widths measured mid-character are unreliable, so the search can overshoot.
  while (best > firstCharEnd && measureRange(s, start, best) > maxWidth) {
    best = static_cast<int>(utf8Prev(s, static_cast<size_t>(best)));
  }
  return best < firstCharEnd ? firstCharEnd : best;
}

bool KeyboardEntryActivity::cursorPositionFromPoint(const int x, const int y, size_t& position) const {
  // Key taps are the overwhelmingly common case; they land on the keyboard,
  // never the text field, so skip the wrap/measure work entirely.
  if (y >= keyboardRect().y) return false;

  const auto& metrics = UITheme::getInstance().getMetrics();
  // Text and cursor hit-testing live in the same bezel-safe content box the
  // field underline (drawTextField) and keyboard use; deriving the margin from
  // getScreenWidth() instead offset taps from the glyphs by content.x on
  // inset panels (EEGO A4).
  const Rect content = UITheme::getContentArea(renderer);

  const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID);
  const int inputStartY = keyboardInputStartY(metrics, renderer.getScreenHeight());

  int availableWidth = content.width;
  if (gpio.deviceIsX3()) {
    availableWidth -= 2 * metrics.sideButtonHintsWidth;
  }
  const int effectiveMargin = (content.width - availableWidth * metrics.keyboardTextFieldWidthPercent / 100) / 2;
  const int textLeft = content.x + effectiveMargin;
  const int toggleGap = inputType == InputType::Password ? 4 : 0;
  const int toggleReserve = inputType == InputType::Password ? std::max(renderer.getTextWidth(UI_12_FONT_ID, "[abc]"),
                                                                        renderer.getTextWidth(UI_12_FONT_ID, "[***]")) +
                                                                   toggleGap
                                                             : 0;
  const int textAreaWidth = content.width - 2 * effectiveMargin - toggleReserve;
  const int maxLineWidth = textAreaWidth;
  const bool centerText = metrics.keyboardCenteredText;
  std::string displayText = displayTextForCurrentState();

  int lineStartIdx = 0;
  int lineY = inputStartY;

  while (true) {
    const int lineEndIdx = lineBreakEnd(displayText, lineStartIdx, maxLineWidth);
    const int textWidth = measureRange(displayText, lineStartIdx, lineEndIdx);
    const int lineStartX = centerText ? textLeft + (maxLineWidth - textWidth) / 2 : textLeft;
    const bool isRtl = rangeIsRtl(displayText, lineStartIdx, lineEndIdx);

    if (y >= lineY - metrics.verticalSpacing && y < lineY + lineHeight + metrics.verticalSpacing) {
      if (x <= lineStartX) {
        position = static_cast<size_t>(isRtl ? lineEndIdx : lineStartIdx);
        return true;
      }
      if (x >= lineStartX + textWidth) {
        position = static_cast<size_t>(isRtl ? lineStartIdx : lineEndIdx);
        return true;
      }

      int previousWidth = 0;
      for (int i = lineStartIdx; i < lineEndIdx;) {
        const int next = static_cast<int>(utf8Next(displayText, static_cast<size_t>(i)));
        const int nextWidth = measureRange(displayText, lineStartIdx, next);
        const int halfAdvance = (nextWidth - previousWidth) / 2;
        const int midpoint =
            isRtl ? lineStartX + textWidth - previousWidth - halfAdvance : lineStartX + previousWidth + halfAdvance;
        if ((isRtl && x >= midpoint) || (!isRtl && x < midpoint)) {
          position = static_cast<size_t>(i);
          return true;
        }
        previousWidth = nextWidth;
        i = next;
      }
      position = static_cast<size_t>(lineEndIdx);
      return true;
    }

    if (lineEndIdx == static_cast<int>(displayText.length())) {
      const int underlineBottom = lineY + lineHeight + metrics.verticalSpacing + 8;
      if (y >= inputStartY - metrics.verticalSpacing && y < underlineBottom && x >= textLeft &&
          x < textLeft + maxLineWidth + toggleReserve) {
        const bool insideText = x < lineStartX + textWidth;
        position = static_cast<size_t>(insideText == isRtl ? lineEndIdx : lineStartIdx);
        return true;
      }
      return false;
    }

    lineY += lineHeight;
    lineStartIdx = lineEndIdx;
  }
}

fui::Rect KeyboardEntryActivity::keyboardRect() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect content = UITheme::getContentArea(renderer);  // clear the bezel on rounded panels
  const int pageHeight = renderer.getScreenHeight();
  const int rows = currentLayout().rowCount;
  const bool hasTouch = mappedInput.hasTouch();
  const int height =
      keyboardKeysHeight(metrics, rows, pageHeight, hasTouch, voiceRowHeight(pageHeight, offersDictation()));
  // Touch screens do not render bottom button hints; anchor the keyboard flush
  // to the bottom edge (6 px margin) so it never encroaches on the text box.
  const int y = hasTouch ? (pageHeight - height - 6)
                         : (pageHeight - metrics.buttonHintsHeight - height - BUTTON_KEYBOARD_HINT_GAP);
  return fui::Rect{static_cast<int16_t>(content.x), static_cast<int16_t>(y), static_cast<int16_t>(content.width),
                   static_cast<int16_t>(hasTouch ? pageHeight - y : height)};
}

void KeyboardEntryActivity::loop() {
  if (startVoicePending) {
    startVoicePending = false;
    startDictation();
    return;
  }
  if (takePhoneText()) return;

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  if (flashArmed && millis() - flashArmedAt > FLASH_HOLD_MS) {
    interactions.clearFlash();
    flashArmed = false;
    requestUpdate();
  }

#endif
  int tx = 0;
  int ty = 0;

  if (dictation != Dictation::Off) return loopDictation();
  if (!notice.empty() && static_cast<int32_t>(millis() - noticeUntilMs) >= 0) {
    {
      RenderLock lock;
      notice.clear();
    }
    requestUpdate();
  }
  if (offersDictation() && mappedInput.wasScreenTapped(tx, ty)) {
    const Rect key = voiceKeyRect();
    if (ty >= key.y && ty < key.y + key.height && tx >= key.x && tx < key.x + key.width) {
      haptic_feedback::touchAction();
      buttonCursor = false;
      startDictation();
      return;
    }
    if (buttonCursor) {
      buttonCursor = keySelected = false;
      requestUpdate();
    }
  }

  size_t touchedCursorPos = 0;
  if (mappedInput.wasScreenTapped(tx, ty) && cursorPositionFromPoint(tx, ty, touchedCursorPos)) {
    haptic_feedback::touchAction();
    cursorPos = std::min(touchedCursorPos, text.length());
    // The masked text field maps taps per byte; snap back to a boundary so
    // the cursor never lands inside a multi-byte character.
    while (cursorPos > 0 && cursorPos < text.length() && (static_cast<uint8_t>(text[cursorPos]) & 0xC0) == 0x80) {
      cursorPos--;
    }
    cursorMode = false;
    togglePos = false;
    hintVisible = false;
    touchRouter.reset();
    requestUpdate();
    return;
  }

  if (!cursorMode && interactionsReady) {
    const bool pressedDown = mappedInput.wasScreenTouchDown(tx, ty);
    int tapX = 0;
    int tapY = 0;
    const bool tapped = mappedInput.wasScreenTapped(tapX, tapY);
    int hx = 0;
    int hy = 0;
    const bool inContact = mappedInput.isScreenTouchHeld(hx, hy);

    const fui::TouchHoldRouter::Result result =
        touchRouter.update(interactions, pressedDown, static_cast<int16_t>(tx), static_cast<int16_t>(ty), tapped,
                           static_cast<int16_t>(tapX), static_cast<int16_t>(tapY), inContact, millis());
    if (result.event) {
      syncSelectionToValue(result.event.value);
      if (activateValue(result.event.value, result.event.longPress)) {
        haptic_feedback::touchAction(result.event.longPress);
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
        // Arm the buffer's tap flash so the full repaint showing the typed
        // character also flashes the key it came from. A frame countdown
        // would clear it before a fast second tap's repaint ever paints (see
        // the header note); the hold is on a wall clock, cleared in loop().
        syncSelectionToValue(result.event.value);
        // Shift may have released, which gives the same key its lowercase value.
        const fui::KeyboardKey* key = selectedKey();
        interactions.setFlash(result.event.action, key ? key->value : result.event.value);
        flashArmed = true;
        flashArmedAt = millis();
#endif
        requestUpdate();
      }
      return;
    }
    // Skip repainting on touch-down (`result.activeChanged`) for touch typing:
    // flashing the full e-ink panel on both finger-down AND finger-up doubles
    // per-keystroke latency and drops fast consecutive taps; haptic feedback
    // already confirms key activation on release.
    if (pressedDown || tapped) {
      return;
    }
  }

  if (!cursorMode && mappedInput.wasPressed(MappedInputManager::Button::Up)) {
    upHeld = true;
    upLongHandled = false;
  }

  if (upHeld && !upLongHandled && mappedInput.isPressed(MappedInputManager::Button::Up) &&
      mappedInput.getHeldTime() > LONG_PRESS_MS) {
    cursorMode = true;
    upLongHandled = true;
    hintVisible = true;
    hintShowTime = millis();
    requestUpdate();
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
    if (upHeld && !upLongHandled && !cursorMode) {
      moveByButtons(-1);
      requestUpdate();
    }
    upHeld = false;
    upLongHandled = false;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Down)) {
    downHeld = true;
    if (cursorMode) {
      togglePos = false;
      passwordVisible = false;
      cursorMode = false;
      hintVisible = false;
      downLongHandled = true;
      requestUpdate();
    } else {
      downLongHandled = false;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    if (downHeld && !downLongHandled && !cursorMode) {
      moveByButtons(1);
      requestUpdate();
    }
    downHeld = false;
    downLongHandled = false;
  }

  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Left}, [this] {
    if (cursorMode || keySelected) return;
    buttonCursor = true;
    moveSelectionCol(-1);
    requestUpdate();
  });

  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    if (cursorMode) {
      if (togglePos) {
        cursorPos = savedCursorPos;
        togglePos = false;
        requestUpdate();
      } else if (cursorPos > 0) {
        cursorPos = utf8Prev(text, cursorPos);
        requestUpdate();
      }
    }
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Right)) {
    if (cursorMode && inputType == InputType::Password && !togglePos) {
      rightHeld = true;
      rightLongHandled = false;
      rightStartCursorPos = cursorPos;
    }
  }

  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Right}, [this] {
    if (cursorMode || keySelected) return;
    buttonCursor = true;
    moveSelectionCol(1);
    requestUpdate();
  });

  if (rightHeld && !rightLongHandled && mappedInput.isPressed(MappedInputManager::Button::Right) &&
      mappedInput.getHeldTime() > LONG_PRESS_MS) {
    if (cursorMode && inputType == InputType::Password && !togglePos) {
      savedCursorPos = rightStartCursorPos;
      togglePos = true;
      rightLongHandled = true;
      requestUpdate();
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    if (cursorMode && inputType == InputType::Password) {
      rightHeld = false;
      rightLongHandled = false;
    }
    if (cursorMode && !togglePos && cursorPos < text.length()) {
      cursorPos = utf8Next(text, cursorPos);
      requestUpdate();
    }
    if (cursorMode) return;
    rightHeld = false;
    rightLongHandled = false;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    confirmHeld = true;
    confirmLongHandled = false;
  }

  const fui::KeyboardKey* selKey = keySelected ? nullptr : selectedKey();
  const bool selectedDel = selKey && selKey->value == fui::QWERTY_KEY_BACKSPACE;

  if (confirmHeld && !confirmLongHandled && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      mappedInput.getHeldTime() > DEL_LONG_PRESS_MS && selectedDel) {
    clearAllOrAltOnSelected();
    confirmLongHandled = true;
    requestUpdate();
  }

  if (confirmHeld && !confirmLongHandled && !keySelected &&
      mappedInput.isPressed(MappedInputManager::Button::Confirm) && mappedInput.getHeldTime() > LONG_PRESS_MS) {
    if (!selectedDel && clearAllOrAltOnSelected()) {
      requestUpdate();
      confirmLongHandled = true;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (confirmHeld && !confirmLongHandled && !cursorMode && keySelected) {
      confirmHeld = false;
      startDictation();
      return;
    } else if (confirmHeld && !confirmLongHandled && !cursorMode) {
      if (selKey && activateValue(selKey->value, false)) {
        requestUpdate();
      }
    } else if (confirmHeld && !confirmLongHandled && cursorMode && inputType == InputType::Password && togglePos) {
      passwordVisible = !passwordVisible;
      requestUpdate();
    }
    confirmHeld = false;
    confirmLongHandled = false;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    onCancel();
  }

  if (hintVisible && !cursorMode && millis() - hintShowTime > 4000) {
    hintVisible = false;
    requestUpdate();
  }
}

void KeyboardEntryActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto pageWidth = renderer.getScreenWidth();
  const Rect content = UITheme::getContentArea(renderer);  // bezel-safe content bounds
  const auto& metrics = UITheme::getInstance().getMetrics();

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, title.c_str());

  const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID);
  const fui::Rect kbRect = keyboardRect();
  const int inputStartY = keyboardInputStartY(metrics, renderer.getScreenHeight());
  // Reserve space above the keyboard so long multi-line input scrolls cleanly
  // instead of ever drawing behind the keyboard panel.
  // Everything below the field: the voice key, then the keyboard. A notice sits on the key.
  const bool voiceKey = offersDictation();
  const int controlsTop = voiceKey ? voiceKeyRect().y : kbRect.y;
  const int noticeHeight = notice.empty() ? 0 : renderer.getLineHeight(UI_10_FONT_ID) + separate_key::kGap;
  const int maxInputBottom = controlsTop - noticeHeight - metrics.verticalSpacing - 8;
  const int maxVisibleLines = std::max(1, (maxInputBottom - inputStartY) / std::max(1, lineHeight));
  int inputHeight = 0;

  std::string displayText = displayTextForCurrentState();

  const bool isPassword = (inputType == InputType::Password);
  // Field text/cursor share the bezel-safe content box the underline and
  // keyboard use (matches cursorPositionFromPoint); content.x offsets them past
  // the bezel on inset panels (EEGO A4).
  int availableWidth = content.width;
  if (gpio.deviceIsX3()) {
    availableWidth -= 2 * metrics.sideButtonHintsWidth;
  }
  const int effectiveMargin = (content.width - availableWidth * metrics.keyboardTextFieldWidthPercent / 100) / 2;
  const int textLeft = content.x + effectiveMargin;
  const int toggleGap = isPassword ? 4 : 0;
  const int toggleReserve = isPassword ? std::max(renderer.getTextWidth(UI_12_FONT_ID, "[abc]"),
                                                  renderer.getTextWidth(UI_12_FONT_ID, "[***]")) +
                                             toggleGap
                                       : 0;
  const int textAreaWidth = content.width - 2 * effectiveMargin - toggleReserve;
  const int maxLineWidth = textAreaWidth;
  const bool centerText = metrics.keyboardCenteredText;

  // The cursor spans a whole code point: a lone byte of it renders as a replacement glyph.
  // Masking is per byte, so displayText keeps text's length and the same span applies to both.
  const size_t cursorCharBytes = (cursorPos < text.length()) ? utf8Next(text, cursorPos) - cursorPos : 0;
  char cursorChar[8] = {};         // the character under the cursor
  char displayCursorChar[8] = {};  // same span of displayText, masked for passwords
  if (cursorCharBytes > 0) {
    const size_t n = std::min(cursorCharBytes, sizeof(cursorChar) - 1);
    memcpy(cursorChar, text.data() + cursorPos, n);
    memcpy(displayCursorChar, displayText.data() + cursorPos, n);
  }

  int cursorCharWidth = 6;
  if (cursorCharBytes > 0) {
    int w = renderer.getTextWidth(UI_12_FONT_ID, cursorChar);
    if (w > cursorCharWidth) cursorCharWidth = w;
  }

  // Pre-wrap lines so we can scroll the visible window to keep the cursor line
  // unobstructed above kbRect.y whenever multi-line input exceeds the box height.
  struct WrappedLine {
    int start;
    int end;
  };
  std::vector<WrappedLine> wrappedLines;
  int cursorLineIdx = 0;
  {
    int idx = 0;
    while (true) {
      const int end = lineBreakEnd(displayText, idx, maxLineWidth);
      const bool isLast = (end == static_cast<int>(displayText.length()));
      const int lineIdx = static_cast<int>(wrappedLines.size());
      if (static_cast<int>(cursorPos) >= idx &&
          (isLast ? static_cast<int>(cursorPos) <= end : static_cast<int>(cursorPos) < end)) {
        cursorLineIdx = lineIdx;
      }
      wrappedLines.push_back({idx, end});
      if (isLast) break;
      idx = end;
    }
  }
  const int totalLines = static_cast<int>(wrappedLines.size());
  int firstVisibleLine = 0;
  if (totalLines > maxVisibleLines) {
    firstVisibleLine = std::clamp(cursorLineIdx - maxVisibleLines + 1, 0, totalLines - maxVisibleLines);
  }
  const int lastVisibleLine = std::min(totalLines, firstVisibleLine + maxVisibleLines);

  int textWidth = 0;
  int cursorPixelX = textLeft;
  int cursorLineY = inputStartY;
  bool cursorDrawn = false;

  for (int li = firstVisibleLine; li < lastVisibleLine; ++li) {
    const int lineStartIdx = wrappedLines[li].start;
    const int lineEndIdx = wrappedLines[li].end;
    const std::string lineText = displayText.substr(lineStartIdx, lineEndIdx - lineStartIdx);
    textWidth = renderer.getTextAdvanceX(UI_12_FONT_ID, lineText.c_str(), EpdFontFamily::REGULAR);
    {
      const bool isRtl = rangeIsRtl(displayText, lineStartIdx, lineEndIdx);
      const int lineStartX = centerText ? textLeft + (maxLineWidth - textWidth) / 2 : textLeft;
      const bool isLastLine = (lineEndIdx == static_cast<int>(displayText.length()));
      bool isCursorLine = false;
      if (!cursorDrawn && cursorPos >= lineStartIdx &&
          (isLastLine ? cursorPos <= lineEndIdx : cursorPos < lineEndIdx)) {
        std::string beforeCursor;
        if (isPassword && !passwordVisible && cursorMode) {
          beforeCursor = std::string(cursorPos - lineStartIdx, '*');
        } else {
          beforeCursor = displayText.substr(lineStartIdx, cursorPos - lineStartIdx);
        }
        int beforeWidth = renderer.getTextAdvanceX(UI_12_FONT_ID, beforeCursor.c_str(), EpdFontFamily::REGULAR);
        int throughCursorWidth = beforeWidth;
        int kernOffset = 0;
        if (cursorCharBytes > 0) {
          std::string beforeAndCursor = beforeCursor + displayCursorChar;
          throughCursorWidth = renderer.getTextAdvanceX(UI_12_FONT_ID, beforeAndCursor.c_str(), EpdFontFamily::REGULAR);
          int charAdvance = renderer.getTextAdvanceX(UI_12_FONT_ID, displayCursorChar, EpdFontFamily::REGULAR);
          kernOffset = throughCursorWidth - beforeWidth - charAdvance;
        }
        if (isRtl) {
          const int logicalWidth = cursorMode && cursorCharBytes > 0 ? throughCursorWidth : beforeWidth;
          cursorPixelX = lineStartX + textWidth - logicalWidth;
        } else {
          cursorPixelX = lineStartX + beforeWidth + kernOffset;
        }
        cursorLineY = inputStartY + inputHeight;
        cursorDrawn = true;
        isCursorLine = true;
      }

      if (isCursorLine && cursorMode && isPassword && !passwordVisible && !togglePos) {
        const std::string part1 = displayText.substr(lineStartIdx, cursorPos - lineStartIdx);
        renderer.drawText(UI_12_FONT_ID, lineStartX, inputStartY + inputHeight, part1.c_str());
        const int afterStart = static_cast<int>(cursorPos + cursorCharBytes);
        const int afterEnd = lineEndIdx;
        if (afterStart < afterEnd) {
          const std::string part3 = displayText.substr(afterStart, afterEnd - afterStart);
          renderer.drawText(UI_12_FONT_ID, cursorPixelX + cursorCharWidth, inputStartY + inputHeight, part3.c_str());
        }
      } else {
        renderer.drawText(UI_12_FONT_ID, lineStartX, inputStartY + inputHeight, lineText.c_str());
      }
      if (li + 1 < lastVisibleLine) {
        inputHeight += lineHeight;
      }
    }
  }

  const int fieldWidth = (inputHeight > 0) ? maxLineWidth : textWidth;
  const int lineMargin = effectiveMargin;
  GUI.drawTextField(renderer, Rect{content.x, inputStartY, content.width, inputHeight}, fieldWidth, cursorMode,
                    lineMargin, content.width - 2 * lineMargin);

  if (cursorMode && !togglePos && cursorPos <= displayText.length()) {
    static constexpr int blockPadding = 1;
    renderer.fillRect(cursorPixelX - blockPadding, cursorLineY, cursorCharWidth + blockPadding * 2, lineHeight, true);
    if (cursorCharBytes > 0) {
      renderer.drawText(UI_12_FONT_ID, cursorPixelX, cursorLineY, cursorChar, false);
    }
  } else if (cursorPos <= displayText.length()) {
    static constexpr int serifW = 3;
    const int cX = cursorPixelX;
    const int cY = cursorLineY;
    const int cBottom = cursorLineY + lineHeight - 1;
    renderer.fillRect(cX, cY, 2, lineHeight, true);
    renderer.drawLine(cX - serifW, cY, cX - 1, cY, 2, true);
    renderer.drawLine(cX + 1, cY, cX + serifW, cY, 2, true);
    renderer.drawLine(cX - serifW, cBottom, cX - 1, cBottom, 2, true);
    renderer.drawLine(cX + 1, cBottom, cX + serifW, cBottom, 2, true);
  }

  if (isPassword) {
    const char* toggleLabel = passwordVisible ? "[***]" : "[abc]";
    const int toggleWidth = renderer.getTextWidth(UI_12_FONT_ID, toggleLabel);
    const int toggleX = content.x + content.width - effectiveMargin - toggleWidth;
    const int toggleY = inputStartY + inputHeight;
    const bool toggleSelected = cursorMode && togglePos;

    if (toggleSelected) {
      renderer.fillRect(toggleX - 2, toggleY, toggleWidth + 5, lineHeight + 3, true);
      renderer.drawText(UI_12_FONT_ID, toggleX, toggleY, toggleLabel, false);
    } else {
      renderer.drawText(UI_12_FONT_ID, toggleX, toggleY, toggleLabel, true);
    }
  }

  if (hintVisible && cursorMode && !text.empty()) {
    const int hintLh = renderer.getLineHeight(SMALL_FONT_ID);
    const int underlineY = inputStartY + inputHeight + lineHeight + metrics.verticalSpacing;
    const int hintY = underlineY + 4;
    int hintLineY = hintY;
    if (inputType == InputType::Password && togglePos) {
      renderer.drawCenteredText(
          SMALL_FONT_ID, hintLineY,
          passwordVisible ? tr(STR_KB_HINT_TOGGLE_HIDE_PASSWORD) : tr(STR_KB_HINT_TOGGLE_SHOW_PASSWORD), true);
      hintLineY += hintLh;
      renderer.drawCenteredText(SMALL_FONT_ID, hintLineY, tr(STR_KB_HINT_RETURN_CURSOR), true);
    } else {
      renderer.drawCenteredText(SMALL_FONT_ID, hintLineY, tr(STR_KB_HINT_MOVE_CURSOR), true);
      hintLineY += hintLh;
      if (inputType == InputType::Password) {
        const char* passTip = passwordVisible ? tr(STR_KB_HINT_HIDE_PASSWORD) : tr(STR_KB_HINT_SHOW_PASSWORD);
        renderer.drawCenteredText(SMALL_FONT_ID, hintLineY, passTip, true);
      }
    }
  }

  const int keysHeight =
      keyboardKeysHeight(metrics, currentLayout().rowCount, renderer.getScreenHeight(), mappedInput.hasTouch(),
                         voiceRowHeight(renderer.getScreenHeight(), offersDictation()));
  const fui::Rect keysRect{kbRect.x, static_cast<int16_t>(kbRect.y + (kbRect.height - keysHeight) / 2), kbRect.width,
                           static_cast<int16_t>(keysHeight)};

  const int tipsLh = renderer.getLineHeight(SMALL_FONT_ID);
  const int underlineBottom = inputStartY + inputHeight + lineHeight + metrics.verticalSpacing + 4;
  auto drawTip = [&](const char* tip, int y) { renderer.drawCenteredText(SMALL_FONT_ID, y, tip, true); };

  // Reserve the Clear Text row even when the entry is empty.
  const int tipCount = cursorMode ? 1 : urlPanel ? 3 : symbols ? 2 : 3 + (inputType == InputType::Url ? 1 : 0);
  const int tipsHeight = (tipCount + 1) * tipsLh;
  // Reserve cursor instructions even for an empty field; passwords need a second row.
  const int tipsTop = underlineBottom + (cursorMode ? (isPassword ? 2 : 1) * tipsLh : 0);

  const int tipsBottom = controlsTop - noticeHeight;
  if (dictation == Dictation::Off && tipsBottom - tipsTop >= tipsHeight) {
    int y = tipsTop + (tipsBottom - tipsTop - tipsHeight) / 2;
    drawTip(tr(STR_KB_TIPS), y);
    y += tipsLh;
    if (!cursorMode) {
      drawTip(tr(STR_KB_HINT_EDIT_ENTRY), y);
      y += tipsLh;
    }
    if (cursorMode) {
      drawTip(tr(STR_KB_HINT_RETURN_KEYBOARD), y);
    } else if (urlPanel) {
      drawTip(tr(STR_KB_HINT_EXIT_URL_MODE), y);
      y += tipsLh;
      if (!text.empty()) {
        drawTip(tr(STR_KB_HINT_CLEAR_TEXT), y);
      }
    } else if (symbols) {
      if (!text.empty()) {
        drawTip(tr(STR_KB_HINT_CLEAR_TEXT), y);
      }
    } else {
      const char* altCharTip;
      if (inputType == InputType::Url) {
        altCharTip = tr(STR_KB_HINT_SECONDARY_CHAR);
      } else if (shifted) {
        altCharTip = tr(STR_KB_HINT_LOWER_SECONDARY);
      } else {
        altCharTip = tr(STR_KB_HINT_UPPER_SECONDARY);
      }
      drawTip(altCharTip, y);
      y += tipsLh;
      if (inputType == InputType::Url) {
        drawTip(tr(STR_KB_HINT_URL_SNIPPETS), y);
        y += tipsLh;
      }
      if (!text.empty()) {
        drawTip(tr(STR_KB_HINT_CLEAR_TEXT), y);
      }
    }
  }

  if (!notice.empty()) {
    renderer.drawCenteredText(UI_10_FONT_ID, controlsTop - noticeHeight, notice.c_str(), true);
  }
  if (voiceKey) renderVoiceKeys(voiceKeyRect());
  if (dictation != Dictation::Off) {
    // The status takes the keyboard's place; typing is off until dictation ends.
    renderDictationStatus(kbRect.y);
    const auto hints = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), "", "");
    GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
    renderer.displayBuffer();
    return;
  }

  // The FreeInkUI keyboard draws the keys and registers their hit rects into
  // `interactions`; loop() (the main task) routes touch snapshots against
  // that table via TouchHoldRouter, which reads the published generation
  // (routePublished()/publishedData()) — beginPublishCycle() here makes this
  // render build into the OTHER generation, so loop() never sees a
  // half-rebuilt table no matter when it runs relative to this.
  interactions.beginPublishCycle();
  fui::GfxRendererTarget target(renderer);
  target.setFont(fui::GfxRendererTarget::FONT_SMALL, SMALL_FONT_ID);
  target.setFont(fui::GfxRendererTarget::FONT_BODY, UI_12_FONT_ID);
  const fui::DeviceContext device = target.deviceContext();
  const fui::InputSnapshot noInput{};
  fui::Frame<56> frame(target, device, noInput, interactions);

  fui::KeyboardProps props;
  const fui::KeyboardLayout& layout = currentLayout();
  props.layout = &layout;
  props.keyAction = ACTION_KEY;  // one action id; loop() dispatches on key value
  props.okLabel = tr(STR_OK_BUTTON);
  // Match the label to the layer the mode key leads back from: the symbols
  // layer and the URL snippet panel both label it "abc" in the static tables.
  props.modeLabel =
      (symbols || (inputType == InputType::Url && urlPanel)) ? tr(STR_KEY_MODE_ABC) : tr(STR_KEY_MODE_SYMBOLS);
  props.inputMask = static_cast<uint16_t>(fui::InputTouch | fui::InputLongPress);
  const bool showKeyCursor = !mappedInput.hasTouch() || (voiceKey && buttonCursor);
  props.selectedIndex =
      (cursorMode || keySelected || !showKeyCursor) ? -1 : static_cast<int16_t>(selectedLogicalIndex());
  // The 12-column Arabic rows need the smaller font for wide isolated letters.
  props.labelText.font = layoutId == fui::KeyboardLayoutId::ArabicAr && !symbols ? fui::GfxRendererTarget::FONT_SMALL
                                                                                 : fui::GfxRendererTarget::FONT_BODY;
  props.altText.font = fui::GfxRendererTarget::FONT_SMALL;
  props.gap = props.rowGap = static_cast<int16_t>(keyboardGap(metrics));
  if (urlPanel) props.uniformKeyWidth = false;  // Shortcut rows stretch independently.
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  // Solid black and white let DU clear the flashed key completely.
  props.background = fui::Paint::none();
#else
  if (!mappedInput.hasTouch()) props.background = fui::Paint::none();
  frame.target().fill(kbRect, props.background);
#endif
  const int bottomEdge =
      mappedInput.hasTouch() ? renderer.getScreenHeight() : renderer.getScreenHeight() - metrics.buttonHintsHeight;
  props.bottomHitOverflow = static_cast<int16_t>(std::max(0, bottomEdge - keysRect.bottom()));
  fui::keyboard(frame, keysRect, props, std::integral_constant<bool, FREEINK_DEVICE_METALIO_EINK4_PLUS>{});
  interactions.publish();
  interactionsReady = true;

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  GUI.drawSideButtonHints(renderer, ">", "<");

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  renderer.displayBufferAsync();
#else
  renderer.displayBuffer();
#endif
}

void KeyboardEntryActivity::renderVoiceKeys(const Rect& keys) {
  const auto key = [this](const Rect& r, const char* label, const KeyMark mark, const bool selected) {
    separate_key::drawOutline(renderer, r, selected);
    separate_key::drawMark(renderer, r, mark);
    separate_key::drawLabel(renderer, r, label);
  };
  const bool cursor = buttonCursor || !mappedInput.hasTouch();
  if (dictation == Dictation::Off) {
    separate_key::drawOutline(renderer, keys, cursor && keySelected);
    separate_key::drawMicrophone(renderer, keys);
    return;
  }
  if (dictation != Dictation::Listening) {
    key(keys, tr(STR_CANCEL), KeyMark::Bar, cursor);
    return;
  }
  const int half = (keys.width - separate_key::kGap) / 2;
  key(Rect{keys.x, keys.y, half, keys.height}, tr(STR_CANCEL), KeyMark::Bar, cursor && !keySelected);
  key(Rect{keys.x + keys.width - half, keys.y, half, keys.height}, tr(STR_DONE), KeyMark::Square,
      cursor && keySelected);
}

void KeyboardEntryActivity::renderDictationStatus(const int top) {
  const char* title = tr(STR_KB_VOICE_STARTING);
  if (dictation == Dictation::Waiting) title = tr(STR_KB_VOICE_TAP_NOTIFICATION);
  if (dictation == Dictation::Listening) title = tr(STR_KB_VOICE_LISTENING);
  if (dictation == Dictation::Finishing) title = tr(STR_KB_VOICE_TRANSCRIBING);
  int y = top + 48;
  renderer.drawCenteredText(UI_12_FONT_ID, y, title, true, EpdFontFamily::BOLD);
  y += renderer.getLineHeight(UI_12_FONT_ID) + separate_key::kGap;
  if (dictation == Dictation::Listening && heard.empty()) {
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_KB_VOICE_TAP_DONE), true);
  }
  if (heard.empty()) return;
  // The latest words, so it is plain the phone is hearing you.
  constexpr size_t kShownLines = 6;
  y += 16;
  const auto lines =
      renderer.wrappedText(UI_12_FONT_ID, heard.c_str(), renderer.getScreenWidth() - 2 * separate_key::kMargin, 64);
  for (size_t i = lines.size() > kShownLines ? lines.size() - kShownLines : 0; i < lines.size(); ++i) {
    renderer.drawCenteredText(UI_12_FONT_ID, y, lines[i].c_str(), true);
    y += renderer.getLineHeight(UI_12_FONT_ID) + 4;
  }
}

void KeyboardEntryActivity::onComplete(std::string text) {
  setResult(KeyboardResult{std::move(text)});
  finish();
}

void KeyboardEntryActivity::onCancel() {
  ActivityResult result;
  result.isCancelled = true;
  setResult(std::move(result));
  finish();
}
