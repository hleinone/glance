// Glance firmware: on every wake, read the battery, connect to Wi-Fi, fetch the
// image the server renders, draw it in the panel's 4 greys, then deep-sleep
// for as long as the server says (X-Glance-Sleep). Each wake starts from
// setup(). A press on any of the three buttons wakes it early: the two white
// ones on the left step through the server's deck of screens, the green one on
// the right asks for fresh data (?button=refresh). The device keeps track of
// the screen it shows, as the server's last image named it, and asks for it
// (?deck=&screen=) at every wake, or for the one a press leads to: presses
// made while it is already updating add up, so two quick presses go two
// screens on in one update. The battery voltage goes along with every request
// (?battery_mv=), and the server draws the level. A press is answered at once
// with a sound from the buzzer, since the new image takes 8 s or more to
// appear.
//
// The image comes as /glance.g2: the panel's own 4 greys at 2 bits per pixel
// (4 pixels per byte, first pixel in the top bits, 0 = black .. 3 = white =
// TFT_GRAY_0..3), 96,000 bytes. It is unpacked straight into the 4-bit frame
// buffer as it downloads: no PNG decoding (that took 2.2 s here) and no copy
// of the file in memory.
//
// Flashing works while it sleeps: the USB-serial bridge resets the chip into
// its bootloader.
//
// Wi-Fi and the server's URL come from include/secrets.h when it exists (a
// build of your own), otherwise from the `glance` settings partition, which
// install.sh writes beside the prebuilt firmware (see load_settings()).

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_partition.h>
#include <esp_sleep.h>
#include <esp_timer.h>
#include <soc/gpio_reg.h>
#include <soc/soc.h>
#include <sys/time.h>

#include "TFT_eSPI.h"
#if __has_include("secrets.h")
#include "secrets.h"
#endif

#ifndef EPAPER_ENABLE
#error "Seeed_GFX setup not selected: build with -DBOARD_SCREEN_COMBO=520 (see platformio.ini)"
#endif

// The library's panel sequences are macros that wait for the panel through
// CHECK_BUSY: a loop that keeps the chip awake. The sequences used in this
// file wait in light sleep instead (see wait_panel).
#undef CHECK_BUSY
static void wait_panel();
#define CHECK_BUSY() wait_panel()

// Logs go to UART1 (GPIO43 TX / GPIO44 RX), which the reTerminal's on-board
// USB-to-serial bridge exposes on the USB-C port.
#define LOG Serial1
static constexpr int PIN_LOG_RX = 44;
static constexpr int PIN_LOG_TX = 43;

static constexpr int WIDTH = 800;
static constexpr int HEIGHT = 480;
static constexpr size_t G2_BYTES = WIDTH * HEIGHT / 4;
// Kept short: a failed attempt is pure battery cost. A normal connect takes
// ~2 s, a download ~0.2 s.
static constexpr uint32_t WIFI_TIMEOUT_MS = 10000;
static constexpr uint32_t HTTP_CONNECT_TIMEOUT_MS = 4000;
static constexpr uint32_t HTTP_TIMEOUT_MS = 10000;
// Buttons: right = GPIO3 (green), middle = GPIO4, left = GPIO5 (both white;
// checked on the device). Any of them wakes it. Pressed = low.
static constexpr gpio_num_t BUTTONS[] = {GPIO_NUM_3, GPIO_NUM_4, GPIO_NUM_5};
enum Button : uint8_t { NO_BUTTON, REFRESH, NEXT, PREV };
static constexpr Button BUTTON_ACTION[] = {REFRESH, NEXT, PREV};  // by BUTTONS index
static const char *const BUTTON_NAME[] = {"none", "refresh", "next", "prev"};  // for the log
// Battery: GPIO21 switches on the voltage divider read on GPIO1 (half the
// battery voltage).
static constexpr int PIN_BATTERY_ADC = 1;
static constexpr int PIN_BATTERY_EN = 21;
// Buzzer: GPIO45 (Seeed's guides for the reTerminal E series), sounded with a
// square wave. Low when silent, and held low through deep sleep so it draws
// nothing. GPIO45 is also a strapping pin (it picks the flash voltage at
// reset, low being the default), so it is never left high.
static constexpr gpio_num_t PIN_BUZZER = GPIO_NUM_45;

static constexpr int DEFAULT_SLEEP_S = 60;  // if the server doesn't say
// Presses during the download ask again for the screen they lead to, at most
// this many times in one update (each ~0.2 s over the Wi-Fi already up).
static constexpr int MAX_FETCHES_AGAIN = 2;
// The shortest sleeps the server may ask for repeatedly. One short sleep is
// normal (an update just before a wake minute), several in a row are not: a
// server fault that kept answering "1 s" would have the panel refreshing all
// the time until the battery was flat. After SHORT_SLEEPS_ALLOWED sleeps of
// SHORT_SLEEP_S or less in a row, the device sleeps DEFAULT_SLEEP_S instead.
static constexpr int SHORT_SLEEP_S = 10;
static constexpr uint8_t SHORT_SLEEPS_ALLOWED = 2;
RTC_DATA_ATTR static uint8_t short_sleeps = 0;  // in a row, kept across deep sleep
// The longest the device stays awake. A normal update takes ~9 s, the worst
// one (slow Wi-Fi, the offline mark) under a minute. Without a limit,
// anything that never returns keeps it awake until the battery is flat: the
// display library waits for the panel's BUSY line with no timeout (its
// CHECK_BUSY), so a panel that stopped answering would do that. At the limit
// the update counts as failed and the device sleeps (see on_awake_limit).
static constexpr uint64_t AWAKE_LIMIT_US = 90ULL * 1000 * 1000;
// Times in a row the limit ran out, kept across deep sleep; back to 0 when an
// update reaches its sleep by itself. It has its own count because `failures`
// is back at 0 once the image has arrived, before the panel refresh: a panel
// that hangs in the refresh would otherwise get the shortest retry every time
// (90 s awake, 30 s asleep, for ever).
RTC_DATA_ATTR static uint32_t awake_limit_hits = 0;
// Waiting for the panel in light sleep: the longest single sleep, so a missed
// wake-up costs little and the awake limit gets its turn, and how long one
// wait may use light sleep at all. The refresh takes ~6 s; a panel still busy
// after this long is not answering, and the wait goes on awake, until the
// awake limit ends it.
static constexpr uint32_t LIGHT_SLEEP_MAX_MS = 1000;
static constexpr uint32_t LIGHT_SLEEP_WAIT_MS = 15000;
// A battery reading below this means the cell is empty (the server's curve
// calls 3270 mV 0 %). Wi-Fi and a panel refresh would only pull it lower, so
// the device skips the update and looks again later; on the charger the
// reading rises and updates resume. A reading of 0 (implausible, e.g. no
// battery fitted) doesn't count.
static constexpr int BATTERY_EMPTY_MV = 3300;
static constexpr int BATTERY_EMPTY_SLEEP_S = 15 * 60;
// Without Wi-Fi settings (see load_settings) the device can do nothing.
static constexpr int SETTINGS_MISSING_SLEEP_S = 60 * 60;
// The longest sleep accepted from the server. Its schedule never asks for
// more than a day; a larger value (a bug, or something else answering at the
// server's address over plain HTTP) would leave the screen dead for weeks,
// and past 49 days would overflow the milliseconds below.
static constexpr int MAX_SLEEP_S = 25 * 60 * 60;
// After failures (Wi-Fi or server down), retry less and less often so a long
// outage doesn't drain the battery; back to normal on the first success. A
// button press always retries at once.
static constexpr int RETRY_SLEEP_S[] = {30, 60, 120, 300, 600, 900};
RTC_DATA_ATTR static uint32_t failures = 0;  // consecutive, kept across deep sleep
// From this many failures in a row, mark the screen as offline (once per outage).
static constexpr uint32_t OFFLINE_MARK_AFTER = 3;
RTC_DATA_ATTR static bool offline_mark_shown = false;
// The screen showing, as the server's last image named it: its deck
// (X-Glance-Deck, 8 hex digits; empty until the first image), its position in
// the deck (X-Glance-Position) and the deck's size (X-Glance-Deck-Size; 0 =
// not known yet). The device asks for that screen at every wake, or for the
// one presses lead to; the server answers with the deck's start if the
// schedule has switched decks since. On a deck of one, a white button has
// nothing to change, so a press is ignored without waking the radio.
RTC_DATA_ATTR static char deck_id[9] = "";
RTC_DATA_ATTR static uint8_t position = 0;
RTC_DATA_ATTR static uint8_t deck_size = 0;
// What presses ask for: screens to move (next +1, prev -1, added up; 0 when
// they cancel out) and fresh data (the green button).
struct Presses {
  int16_t steps;
  bool refresh;
};
// Presses made while awake that get an update of their own, or whose update
// failed: carried over sleep to the next update. Asking for a screen (not for
// a step) makes a retry safe: it can't step twice.
RTC_DATA_ATTR static Presses pending = {0, false};
// When the timer wake planned at the last sleep is due, in rtc_now_ms() terms:
// a press that is ignored goes back to sleep until then.
RTC_DATA_ATTR static int64_t wake_due_ms = 0;

// Milliseconds on the RTC timer, which keeps counting through deep sleep
// (millis() starts over at every wake).
static int64_t rtc_now_ms() {
  timeval tv;
  gettimeofday(&tv, nullptr);
  return int64_t(tv.tv_sec) * 1000 + tv.tv_usec / 1000;
}
EPaper epaper;

// --- battery ----------------------------------------------------------------------

// Battery voltage in mV, or 0 if the reading is implausible. Read before Wi-Fi
// starts, since the radio's current makes the voltage sag.
static int read_battery_mv() {
  pinMode(PIN_BATTERY_EN, OUTPUT);
  digitalWrite(PIN_BATTERY_EN, HIGH);
  delay(5);
  uint32_t sum = 0;
  for (int i = 0; i < 8; i++) sum += analogReadMilliVolts(PIN_BATTERY_ADC);
  digitalWrite(PIN_BATTERY_EN, LOW);
  const int mv = sum / 8 * 2;  // the divider halves it
  return (mv > 2500 && mv < 5000) ? mv : 0;
}

// --- sound ----------------------------------------------------------------------

// A press that will change the screen is answered at once with a sound, since
// the new image takes about 10 s to appear: one beep for the green button
// (fresh data), a shorter, higher tick for the white ones (another screen).
// Timed wakes, retries and presses with nothing to change are silent.
struct Sound {
  uint32_t hz;
  uint32_t ms;
};
static constexpr Sound REFRESH_SOUND = {2000, 70};
static constexpr Sound STEP_SOUND = {3000, 25};
// Of the 8-bit duty cycle: below half is quieter (a softer sound).
static constexpr uint32_t SOUND_DUTY = 128;

// The pin may still be held from the last deep sleep: release it, and keep it low.
static void buzzer_quiet() {
  gpio_hold_dis(PIN_BUZZER);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
}

// Keep the buzzer low through deep sleep (a digital pin would otherwise float).
static void buzzer_hold_for_sleep() {
  gpio_hold_en(PIN_BUZZER);
  gpio_deep_sleep_hold_en();
}

static void add_press(Presses &p, Button b) {
  if (b == REFRESH) p.refresh = true;
  else if (b == NEXT) p.steps++;
  else if (b == PREV) p.steps--;
}

static void add_presses(Presses &p, const Presses &more) {
  p.steps += more.steps;
  p.refresh = p.refresh || more.refresh;
}

// Whether presses have anything to change on a deck of `size` screens: fresh
// data, or a step that doesn't come back to the same screen (on a deck of
// one, or of unknown size, none do).
static bool worth_doing(const Presses &p, uint8_t size = deck_size) {
  return p.refresh || (size > 1 && p.steps % size != 0);
}

// The position `steps` screens on from `from`, wrapping around a deck of `size`.
static uint8_t moved(uint8_t from, int steps, uint8_t size = deck_size) {
  if (size < 2) return from;
  const int n = size;
  return uint8_t(((from + steps) % n + n) % n);
}

static void play_press_sound(Button button) {
  const Sound s = button == REFRESH ? REFRESH_SOUND : STEP_SOUND;
  const uint32_t at = millis();
  buzzer_quiet();
  if (!ledcAttach(PIN_BUZZER, s.hz, 8)) {
    LOG.println("[sound] could not drive the buzzer");
    return;
  }
  ledcWrite(PIN_BUZZER, SOUND_DUTY);
  delay(s.ms);
  ledcWrite(PIN_BUZZER, 0);
  ledcDetach(PIN_BUZZER);
  buzzer_quiet();
  // millis() counts from the firmware's start: the boot before it isn't included.
  LOG.printf("[sound] %s at %lu ms since boot\n", BUTTON_NAME[button], (unsigned long)at);
}

// --- settings ---------------------------------------------------------------------

// Wi-Fi and the server's URL. A build with include/secrets.h uses its values.
// The prebuilt firmware (built without one) reads them from the `glance` data
// partition (partitions.csv), which install.sh writes as text:
//
//   glance-settings 1
//   ssid=<network>
//   password=<password>
//   url=http://raspberrypi.local:8080/glance.g2
//   end
//
// ending in a NUL byte (or the erased flash's 0xFF). Read at every wake: 1 KB
// from flash takes well under a millisecond.
static constexpr size_t SETTINGS_MAX = 1024;
static constexpr const char *SETTINGS_MAGIC = "glance-settings 1\n";
static char settings_buf[SETTINGS_MAX + 1];
static const char *wifi_ssid = nullptr;
static const char *wifi_password = nullptr;
static const char *glance_url = nullptr;

static bool load_settings() {
#if defined(WIFI_SSID) && defined(WIFI_PASSWORD) && defined(GLANCE_URL)
  wifi_ssid = WIFI_SSID;
  wifi_password = WIFI_PASSWORD;
  glance_url = GLANCE_URL;
  return true;
#else
  const esp_partition_t *part =
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "glance");
  if (!part) {
    LOG.println("[settings] no glance partition: flash with install.sh");
    return false;
  }
  const size_t n = min(SETTINGS_MAX, (size_t)part->size);
  if (esp_partition_read(part, 0, settings_buf, n) != ESP_OK) {
    LOG.println("[settings] could not read the glance partition");
    return false;
  }
  settings_buf[n] = 0;
  for (size_t i = 0; i < n; i++)
    if (settings_buf[i] == 0 || (uint8_t)settings_buf[i] == 0xFF) {
      settings_buf[i] = 0;
      break;
    }
  if (strncmp(settings_buf, SETTINGS_MAGIC, strlen(SETTINGS_MAGIC)) != 0) {
    LOG.println("[settings] none written: flash with install.sh");
    return false;
  }
  // Split into lines in place; every line before "end" is key=value.
  bool ended = false;
  char *line = settings_buf + strlen(SETTINGS_MAGIC);
  while (*line && !ended) {
    char *nl = strchr(line, '\n');
    if (!nl) break;  // cut short: no "end" line
    *nl = 0;
    if (strcmp(line, "end") == 0) {
      ended = true;
    } else if (char *eq = strchr(line, '=')) {
      *eq = 0;
      const char *value = eq + 1;
      if (strcmp(line, "ssid") == 0) wifi_ssid = value;
      else if (strcmp(line, "password") == 0) wifi_password = value;
      else if (strcmp(line, "url") == 0) glance_url = value;
    }
    line = nl + 1;
  }
  if (!ended || !wifi_ssid || !*wifi_ssid || !glance_url || strncmp(glance_url, "http://", 7) != 0) {
    LOG.println("[settings] incomplete: flash again with install.sh");
    return false;
  }
  if (!wifi_password) wifi_password = "";  // an open network
  return true;
#endif
}

// --- network --------------------------------------------------------------------

// The access point found last time, kept across deep sleep: connecting to a
// known channel and BSSID skips the scan. Cleared if that fails.
RTC_DATA_ATTR static bool have_ap = false;
RTC_DATA_ATTR static int32_t ap_channel = 0;
RTC_DATA_ATTR static uint8_t ap_bssid[6] = {};

static uint32_t wifi_start = 0;

// Start connecting. It carries on in the background while the frame buffer
// is set up; connect_wifi() waits for the result.
static void start_wifi() {
  wifi_start = millis();
  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);  // don't write credentials to flash on every wake
  if (have_ap) WiFi.begin(wifi_ssid, wifi_password, ap_channel, ap_bssid, true);
  else WiFi.begin(wifi_ssid, wifi_password);
}

static void sound_new_presses();

static bool wait_connected(uint32_t start, uint32_t timeout_ms) {
  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - start > timeout_ms) return false;
    sound_new_presses();  // a press while connecting: its sound now, not after the refresh
    delay(20);
  }
  return true;
}

// Wait for the connection start_wifi() began.
static bool connect_wifi() {
  const uint32_t start = wifi_start;
  uint32_t scan_start = wifi_start;
  bool fast = have_ap;
  if (fast && !wait_connected(start, 5000)) {
    LOG.println("[wifi] known AP failed, scanning");
    have_ap = false;
    fast = false;
    WiFi.disconnect();
    scan_start = millis();
    WiFi.begin(wifi_ssid, wifi_password);
  }
  if (!fast) {
    if (!wait_connected(scan_start, WIFI_TIMEOUT_MS)) {
      LOG.println("[wifi] timeout");
      return false;
    }
    ap_channel = WiFi.channel();
    memcpy(ap_bssid, WiFi.BSSID(), sizeof(ap_bssid));
    have_ap = true;
  }
  LOG.printf("[wifi] connected in %lu ms (%s), ip %s, rssi %d\n", millis() - start,
             fast ? "known AP" : "scan", WiFi.localIP().toString().c_str(), WiFi.RSSI());
  return true;
}

struct Fetch {
  bool ok = false;
  int sleep_s = DEFAULT_SLEEP_S;  // as the server said when it answered
  uint32_t answered_at = 0;       // millis() when the response arrived
  char deck[9] = "";              // the screen it sent (empty if the server didn't say)
  uint8_t position = 0;
  uint8_t deck_size = 0;
};

static bool is_number(const String &s) {
  if (s.length() == 0 || s.length() > 2) return false;
  for (char c : s)
    if (c < '0' || c > '9') return false;
  return true;
}

static bool is_deck_id(const String &s) {
  if (s.length() != 8) return false;
  for (char c : s)
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  return true;
}

// Fetch the image of the screen at `screen` of `deck` (empty: the server's
// choice, the start of its deck) into the
// frame buffer, with fresh data if `refresh`. On failure the frame buffer may
// be partly overwritten, but the panel keeps showing the previous image,
// since it only changes on update().
static Fetch fetch_and_draw(int battery_mv, const char *deck, uint8_t screen, bool refresh) {
  Fetch result;
  String url = glance_url;
  url += "?battery_mv=" + String(battery_mv);
  if (deck[0]) url += String("&deck=") + deck + "&screen=" + String(screen);
  if (refresh) url += "&button=refresh";
  if (deck[0]) LOG.printf("[http] asking for screen %u%s\n", screen + 1, refresh ? ", with fresh data" : "");
  HTTPClient http;
  http.setConnectTimeout(HTTP_CONNECT_TIMEOUT_MS);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.begin(url);
  // The server acts on the battery report and the refresh only in requests
  // with this header: a web page can make a browser at home send a plain GET
  // to the server, but not one with a header of its own.
  http.addHeader("X-Glance-Client", "device");
  const char *headers[] = {"X-Glance-Sleep", "X-Glance-Deck-Size", "X-Glance-Deck", "X-Glance-Position"};
  http.collectHeaders(headers, 4);

  const uint32_t start = millis();
  const int code = http.GET();
  result.answered_at = millis();
  if (code != HTTP_CODE_OK) {
    LOG.printf("[http] GET failed: %d %s\n", code, http.errorToString(code).c_str());
    http.end();
    return result;
  }
  const int sleep_s = http.header("X-Glance-Sleep").toInt();
  if (sleep_s > MAX_SLEEP_S) {
    LOG.printf("[http] X-Glance-Sleep %d s is too long, sleeping %d s\n", sleep_s, MAX_SLEEP_S);
    result.sleep_s = MAX_SLEEP_S;
  } else if (sleep_s > 0) {
    result.sleep_s = sleep_s;
  }
  // Which screen this is. Anything odd leaves the deck unnamed: the next
  // request then gets the deck's start, and presses wait for a good answer.
  const String got_deck = http.header("X-Glance-Deck");
  const int size = http.header("X-Glance-Deck-Size").toInt();
  const String pos = http.header("X-Glance-Position");
  const int p = pos.toInt();
  if (is_deck_id(got_deck) && size > 0 && size <= 99 && is_number(pos) && p < size) {
    memcpy(result.deck, got_deck.c_str(), sizeof(result.deck));
    result.position = p;
    result.deck_size = size;
  } else {
    LOG.printf("[http] no usable screen: deck '%s', position '%s' of %d\n", got_deck.c_str(), pos.c_str(), size);
  }
  if (http.getSize() != (int)G2_BYTES) {
    LOG.printf("[http] unexpected size %d (want %u)\n", http.getSize(), G2_BYTES);
    http.end();
    return result;
  }

  // 4-bit frame buffer: 2 pixels per byte, left pixel in the high nibble.
  auto *fb = static_cast<uint8_t *>(epaper.getPointer());
  if (!fb) {  // the frame buffer wasn't allocated: a failed update, retried with backoff
    LOG.println("[epd] no frame buffer");
    http.end();
    return result;
  }
  WiFiClient *stream = http.getStreamPtr();
  static uint8_t buf[1024];
  size_t got = 0;
  while (got < G2_BYTES) {
    if (millis() - start > HTTP_TIMEOUT_MS) {
      LOG.printf("[http] read timeout after %u bytes\n", got);
      http.end();
      return result;
    }
    const size_t avail = stream->available();
    if (!avail) {
      if (!http.connected()) break;
      delay(1);
      continue;
    }
    const size_t n = stream->readBytes(buf, min(min(avail, sizeof(buf)), G2_BYTES - got));
    for (size_t i = 0; i < n; i++) {
      const uint8_t b = buf[i];  // 4 pixels: bits 7-6, 5-4, 3-2, 1-0
      uint8_t *out = fb + (got + i) * 2;
      out[0] = ((b >> 6) & 3) << 4 | ((b >> 4) & 3);
      out[1] = ((b >> 2) & 3) << 4 | (b & 3);
    }
    got += n;
  }
  http.end();
  if (got != G2_BYTES) {
    LOG.printf("[http] short read: %u of %u bytes\n", got, G2_BYTES);
    return result;
  }
  result.ok = true;
  LOG.printf("[http] image fetched in %lu ms: screen %u of %u, sleep %d s\n", millis() - start,
             result.position + 1, result.deck_size, result.sleep_s);
  return result;
}

// --- the offline mark -----------------------------------------------------------------

// The offline mark is drawn by the device itself, as a white badge at the
// right end of the status bar (black on the server's image, where the battery
// level is), with a partial refresh that leaves the rest of the screen as it
// is: a crossed-out cloud, after failed updates. Partial refresh works only in
// black and white on this panel, so it is drawn in a 1-bit frame buffer. The
// next successful update redraws everything.
static constexpr int MARK_X = 704, MARK_W = 96, MARK_H = 30;  // x and width multiples of 8

static void thick_line(int x0, int y0, int x1, int y1, float w, uint32_t color) {
  const float dx = x1 - x0, dy = y1 - y0, len = sqrtf(dx * dx + dy * dy);
  const float nx = -dy / len * w / 2, ny = dx / len * w / 2;
  epaper.fillTriangle(x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, color);
  epaper.fillTriangle(x0 + nx, y0 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny, color);
}

// Cloud: three bumps on a flat base, centred at about (770, 15), with a slash
// through it (white-edged so it reads against the black cloud).
static void draw_offline_icon() {
  epaper.fillCircle(762, 17, 5, TFT_BLACK);
  epaper.fillCircle(770, 13, 7, TFT_BLACK);
  epaper.fillCircle(778, 17, 5, TFT_BLACK);
  epaper.fillRect(762, 17, 16, 6, TFT_BLACK);
  thick_line(758, 24, 782, 6, 6, TFT_WHITE);
  thick_line(758, 24, 782, 6, 2.5, TFT_BLACK);
}

// The library's panel sequences are macros written for its own member
// functions; these let them be used here.
static inline void writecommand(uint8_t c) { epaper.writecommand(c); }
static inline void writedata(uint8_t d) { epaper.writedata(d); }

// Partial refresh of the mark's part of the status bar from the 1-bit frame
// buffer. Same sequence as the library's updataPartial(), plus one step: the
// panel's controller picks each pixel's drive from two images, the one it
// believes is showing ("old") and the new one, and leaves a pixel alone where
// they agree. The library sends only the new one, so "old" was whatever the
// controller's memory held: after a 4-grey refresh, half of that image's
// data, in which dark grey counts as white and light grey as black. Such
// pixels (the smoothed edges of the battery level) were left as they were,
// which made the mark smudgy. Sending the inverse of the new image as "old"
// makes the controller drive every pixel, whatever is on the panel.
//
// Leaves the panel asleep. The library isn't told about any of this: it still
// takes the panel to be asleep, as it has since begin(), so its next update()
// wakes it as usual.
static void push_mark(const uint8_t *fb) {
  static constexpr int ROW_BYTES = MARK_W / 8;
  static uint8_t now[ROW_BYTES * MARK_H], before[sizeof(now)];
  for (int row = 0; row < MARK_H; row++)
    memcpy(now + row * ROW_BYTES, fb + row * (WIDTH / 8) + MARK_X / 8, ROW_BYTES);
  for (size_t i = 0; i < sizeof(now); i++) before[i] = ~now[i];
  const int x0 = MARK_X, y0 = 0, x1 = MARK_X + MARK_W - 1, y1 = MARK_H - 1;
  EPD_WAKEUP_PARTIAL();
  EPD_SET_WINDOW(x0, y0, x1, y1);
  EPD_PUSH_OLD_COLORS(MARK_W, MARK_H, before);
  EPD_PUSH_NEW_COLORS(MARK_W, MARK_H, now);
  EPD_UPDATE_PARTIAL();
  EPD_SLEEP();
}

// Draw the offline mark on the panel. Ends with the panel asleep and the frame
// buffer in 1-bit mode.
static void show_offline_mark() {
  epaper.deinitGrayMode();  // 1-bit frame buffer
  const auto *fb = static_cast<const uint8_t *>(epaper.getPointer());
  if (!fb) {
    LOG.println("[epd] no frame buffer for the offline mark");
    return;
  }
  epaper.fillRect(MARK_X, 0, MARK_W, MARK_H, TFT_BLACK);
  epaper.fillRoundRect(744, 4, 52, 22, 4, TFT_WHITE);
  draw_offline_icon();
  const uint32_t start = millis();
  push_mark(fb);
  LOG.printf("[epd] offline mark drawn in %lu ms\n", millis() - start);
}

// Full 4-grey refresh from the frame buffer: the library's update(), step for
// step, written out here so that its wait for the panel is ours (wait_panel).
// The library's own wake() and sleep() still wait awake; those waits are short.
static void refresh_panel() {
  const auto *fb = static_cast<const uint8_t *>(epaper.getPointer());
  epaper.wake();
  EPD_SET_WINDOW(0, 0, (WIDTH - 1), (HEIGHT - 1));
  EPD_PUSH_NEW_GRAY_COLORS(WIDTH, HEIGHT, fb);
  EPD_UPDATE_GRAY();
  epaper.sleep();
}

// Power the panel down when there is nothing to draw. begin() switches the
// panel's power on, and the library switches it off only at the end of a
// refresh, so after a failed update it would stay powered through the sleep
// before the retry (up to 15 minutes at a time in an outage). The library's
// sleep() does nothing until the panel has been woken once, hence wake()
// first: a reset and re-init, which changes nothing on the screen.
static void panel_off() {
  const uint32_t start = millis();
  epaper.wake();
  epaper.sleep();
  LOG.printf("[epd] panel powered down in %lu ms\n", millis() - start);
}

// --- main -------------------------------------------------------------------------

// --- buttons while awake -------------------------------------------------------------

// A press while awake (during an update) can't wake us, so catch it with an
// interrupt. Presses while connecting or downloading join the update under
// way (they change the screen it asks for); presses during the panel refresh
// get one more update right after, for all of them together.
//
// Each press is counted once, on any edge (CHANGE) with the pin's level read
// in the handler: a low after DEBOUNCE_US without edges is a press; the edges
// that follow within it are its bounce. The handler may run late: the display
// driver keeps interrupts blocked for long stretches of the refresh, and the
// edges in between come as one call. A high with no low seen before it is
// then a whole press (pressed and released while blocked) and counts; more
// presses inside one such stretch count as one. The button that woke us is
// down at boot or already released: either way its release is no new press.
static constexpr int NUM_BUTTONS = sizeof(BUTTONS) / sizeof(BUTTONS[0]);
static constexpr int64_t DEBOUNCE_US = 50 * 1000;
// Copies in internal RAM for the handler, which may run while flash is busy
// (Wi-Fi does that): no flash-resident tables, no digitalRead() or millis().
static constexpr int8_t step_of(Button b) { return b == NEXT ? 1 : b == PREV ? -1 : 0; }
static_assert(NUM_BUTTONS == 3, "ISR_PIN and ISR_STEP list three buttons");
static DRAM_ATTR const uint8_t ISR_PIN[] = {BUTTONS[0], BUTTONS[1], BUTTONS[2]};
static DRAM_ATTR const int8_t ISR_STEP[] = {step_of(BUTTON_ACTION[0]), step_of(BUTTON_ACTION[1]),
                                            step_of(BUTTON_ACTION[2])};  // 0: the green one
static portMUX_TYPE presses_mux = portMUX_INITIALIZER_UNLOCKED;
// All below under presses_mux.
static int64_t last_edge_us[NUM_BUTTONS];
static bool down[NUM_BUTTONS];
static uint32_t edges[NUM_BUTTONS];         // for the log
static uint32_t counted[NUM_BUTTONS];       // presses, for the log
static Presses awake = {0, false};          // presses not yet taken
static uint32_t heard = 0;                  // presses in all, for their sound
static int last_heard = -1;                 // BUTTONS index of the latest
static uint32_t sounded = 0;                // presses whose sound has played (main task only)

static void IRAM_ATTR on_button_edge(void *arg) {
  const int i = (int)(intptr_t)arg;
  const int64_t now = esp_timer_get_time();
  const bool low = !((REG_READ(GPIO_IN_REG) >> ISR_PIN[i]) & 1);
  portENTER_CRITICAL_ISR(&presses_mux);
  edges[i] = edges[i] + 1;
  const bool quiet = now - last_edge_us[i] >= DEBOUNCE_US;
  last_edge_us[i] = now;
  if (!down[i] && quiet) {
    counted[i] = counted[i] + 1;
    if (ISR_STEP[i]) awake.steps += ISR_STEP[i];
    else awake.refresh = true;
    heard = heard + 1;
    last_heard = i;
  }
  down[i] = low;
  portEXIT_CRITICAL_ISR(&presses_mux);
}

static void watch_buttons() {
  LOG.print("[button] at boot:");
  const int64_t now = esp_timer_get_time();
  for (int i = 0; i < NUM_BUTTONS; i++) {
    const bool is_down = digitalRead(BUTTONS[i]) == LOW;
    LOG.printf(" GPIO%d=%s", BUTTONS[i], is_down ? "DOWN" : "up");
    down[i] = is_down;
    last_edge_us[i] = now;  // a bounce just as we start is no press
    edges[i] = counted[i] = 0;
    attachInterruptArg(BUTTONS[i], on_button_edge, (void *)(intptr_t)i, CHANGE);
  }
  LOG.println();
}

// The presses made while awake since the last call.
static Presses take_presses() {
  portENTER_CRITICAL(&presses_mux);
  const Presses p = awake;
  awake = {0, false};
  portEXIT_CRITICAL(&presses_mux);
  return p;
}

// The sound for presses heard since the last one played (one sound for
// several, of the latest press's kind). Silent for a white press on a deck of
// one, which changes nothing.
static void sound_new_presses() {
  portENTER_CRITICAL(&presses_mux);
  const uint32_t n = heard;
  const int i = last_heard;
  portEXIT_CRITICAL(&presses_mux);
  if (n == sounded || i < 0) return;
  sounded = n;
  const Button b = BUTTON_ACTION[i];
  if (b == REFRESH || deck_size > 1) play_press_sound(b);
}

// --- waiting for the panel -----------------------------------------------------------

static uint32_t light_slept_ms = 0;  // in this update, for the log
static esp_err_t light_sleep_error = ESP_OK;

// One light sleep, until the panel is ready (BUSY high), a button changes or
// LIGHT_SLEEP_MAX_MS is over. Memory, pin levels and millis() carry on.
//
// Light sleep can wake on a pin's level but not on an edge, and a pin has one
// setting for both its wake-up and its interrupt. So for the sleep each button
// swaps its interrupt for a wake-up on the level it doesn't have now (`down`,
// as last counted: a change just before the sleep ends it at once), and gets
// the interrupt back after it. The change that woke us is counted by calling
// the handler; if the interrupt sees the same edge, that is bounce to it.
static void light_sleep() {
  bool was_down[NUM_BUTTONS];
  bool bouncing = false;
  portENTER_CRITICAL(&presses_mux);
  const int64_t now = esp_timer_get_time();
  for (int i = 0; i < NUM_BUTTONS; i++) {
    was_down[i] = down[i];
    bouncing = bouncing || now - last_edge_us[i] < DEBOUNCE_US;
  }
  portEXIT_CRITICAL(&presses_mux);
  if (bouncing) return;  // stay awake for the interrupts until the contact settles

  LOG.flush();  // the UART stops in light sleep
  // Pins keep their level in light sleep in this Arduino core; other builds of
  // ESP-IDF let them float unless told not to, which would reset the panel.
  for (int pin : {TFT_RST, TFT_CS, TFT_DC, TFT_SCLK, TFT_MOSI, (int)PIN_BUZZER, PIN_BATTERY_EN, PIN_LOG_TX})
    gpio_sleep_sel_dis((gpio_num_t)pin);
  for (int i = 0; i < NUM_BUTTONS; i++) {
    gpio_intr_disable(BUTTONS[i]);
    gpio_wakeup_enable(BUTTONS[i], was_down[i] ? GPIO_INTR_HIGH_LEVEL : GPIO_INTR_LOW_LEVEL);
  }
  gpio_wakeup_enable((gpio_num_t)TFT_BUSY, GPIO_INTR_HIGH_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  esp_sleep_enable_timer_wakeup(LIGHT_SLEEP_MAX_MS * 1000ULL);
  const int64_t start = esp_timer_get_time();
  const esp_err_t err = esp_light_sleep_start();
  if (err == ESP_OK) light_slept_ms += (esp_timer_get_time() - start) / 1000;
  else light_sleep_error = err;

  // Leave nothing behind for the deep sleep to come: it sets its own wake-ups.
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  gpio_wakeup_disable((gpio_num_t)TFT_BUSY);
  gpio_set_intr_type((gpio_num_t)TFT_BUSY, GPIO_INTR_DISABLE);
  for (int i = 0; i < NUM_BUTTONS; i++) {
    gpio_wakeup_disable(BUTTONS[i]);
    gpio_set_intr_type(BUTTONS[i], GPIO_INTR_ANYEDGE);
    gpio_intr_enable(BUTTONS[i]);
    // After the interrupt is back, so no edge falls between the two.
    portENTER_CRITICAL(&presses_mux);
    const bool counted_down = down[i];
    portEXIT_CRITICAL(&presses_mux);
    if ((digitalRead(BUTTONS[i]) == LOW) != counted_down) on_button_edge((void *)(intptr_t)i);
  }
}

// Wait until the panel is ready, in light sleep: the chip has nothing else to
// do, with Wi-Fi off by now. The library's CHECK_BUSY otherwise: a look every
// 10 ms, the first after 10 ms, and no timeout (the awake limit is that). The
// 10 ms awake after each sleep also let the awake limit's callback run.
static void wait_panel() {
  const uint32_t start = millis();
  while (true) {
    delay(10);
    if (digitalRead(TFT_BUSY)) return;
    if (millis() - start < LIGHT_SLEEP_WAIT_MS) light_sleep();
  }
}

static void log_presses() {
  for (int i = 0; i < NUM_BUTTONS; i++)
    if (edges[i]) LOG.printf("[button] GPIO%d: %lu edges, %lu presses while awake\n", BUTTONS[i],
                             (unsigned long)edges[i], (unsigned long)counted[i]);
}

// Wake from deep sleep on any button (pressed = low). The RTC domain stays
// powered so the internal pull-ups hold the pins high while asleep. A button
// that is already down (held, or stuck) is left out, or it would wake us at
// once.
static void wake_on_buttons() {
  uint64_t mask = 0;
  for (gpio_num_t pin : BUTTONS) {
    rtc_gpio_pullup_en(pin);
    rtc_gpio_pulldown_dis(pin);
    if (digitalRead(pin) == HIGH) mask |= 1ULL << pin;
  }
  if (mask) {
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
    esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ANY_LOW);
  }
}

// Seconds to the retry after a failed update: longer the more have gone wrong
// in a row (failed updates, or updates that ran into the awake limit).
static int retry_sleep_s() {
  const size_t n = sizeof(RETRY_SLEEP_S) / sizeof(RETRY_SLEEP_S[0]);
  const uint32_t in_a_row = max<uint32_t>(max<uint32_t>(failures, awake_limit_hits), 1);
  return RETRY_SLEEP_S[min<size_t>(in_a_row, n) - 1];
}

// The awake limit ran out: setup() is stuck somewhere (see AWAKE_LIMIT_US).
// Runs in the esp_timer task, beside the stuck setup(), so it does the least
// it can: count a failed update, set the wake-ups, sleep. Deep sleep powers
// the radio down whatever state Wi-Fi was in.
static void on_awake_limit(void *) {
  failures = failures + 1;
  awake_limit_hits = awake_limit_hits + 1;
  const int retry_s = retry_sleep_s();
  LOG.println("[glance] still awake at the limit: giving up on this update");
  LOG.flush();
  wake_due_ms = rtc_now_ms() + retry_s * 1000LL;
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);  // any left by an unfinished light sleep
  esp_sleep_enable_timer_wakeup(uint64_t(retry_s) * 1000000ULL);
  wake_on_buttons();
  buzzer_hold_for_sleep();
  esp_deep_sleep_start();
}

static void start_awake_limit() {
  esp_timer_create_args_t args = {};
  args.callback = on_awake_limit;
  args.name = "awake_limit";
  esp_timer_handle_t timer = nullptr;
  if (esp_timer_create(&args, &timer) != ESP_OK || esp_timer_start_once(timer, AWAKE_LIMIT_US) != ESP_OK)
    LOG.println("[glance] could not start the awake limit");
}

static void deep_sleep(uint32_t ms) {
  awake_limit_hits = 0;  // got here by itself: nothing hung
  for (gpio_num_t pin : BUTTONS) detachInterrupt(pin);
  log_presses();
  // Presses not taken by the update (made during the panel's refresh, or
  // after a failure): their sound now, as soon as they are noticed (setup()
  // was waiting in the refresh), and one more update for them together.
  sound_new_presses();
  const Presses more = take_presses();
  add_presses(pending, more);
  if ((more.steps || more.refresh) && worth_doing(pending)) {
    ms = 500;  // come straight back for the update the presses asked for
  } else if (more.steps || more.refresh) {
    LOG.println("[button] presses while awake change nothing");
    pending = {0, false};
  }
  wake_due_ms = rtc_now_ms() + ms;
  for (gpio_num_t pin : BUTTONS)
    if (digitalRead(pin) == LOW) LOG.printf("[button] GPIO%d is low, not waking on it\n", pin);
  LOG.printf("[glance] deep sleep %lu ms\n", ms);
  LOG.flush();
  if (WiFi.getMode() != WIFI_OFF) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }
  esp_sleep_enable_timer_wakeup(uint64_t(ms) * 1000ULL);
  wake_on_buttons();
  buzzer_hold_for_sleep();
  esp_deep_sleep_start();
}

// How long to sleep after an update the server answered: what it said, less
// what has passed since its answer arrived (download, refresh), so wakes
// don't drift later. Not short sleeps over and over, though (SHORT_SLEEP_S).
static uint32_t sleep_ms_after(const Fetch &fetch) {
  int sleep_s = fetch.sleep_s;
  if (sleep_s > SHORT_SLEEP_S) {
    short_sleeps = 0;
  } else if (short_sleeps < SHORT_SLEEPS_ALLOWED) {
    short_sleeps++;
  } else {
    LOG.printf("[glance] the server keeps asking for short sleeps (%d s): sleeping %d s\n", sleep_s, DEFAULT_SLEEP_S);
    sleep_s = DEFAULT_SLEEP_S;
  }
  const uint32_t elapsed = millis() - fetch.answered_at;
  const uint32_t want = sleep_s * 1000UL;
  return want > elapsed + 1000 ? want - elapsed : 1000;
}

void setup() {
  const uint32_t boot = millis();
  LOG.begin(115200, SERIAL_8N1, PIN_LOG_RX, PIN_LOG_TX);
  start_awake_limit();
  buzzer_quiet();  // held low through the sleep just ended
  // Hand the button pins back from the RTC (sleep-time) domain to normal GPIO.
  for (gpio_num_t pin : BUTTONS) {
    rtc_gpio_deinit(pin);
    pinMode(pin, INPUT_PULLUP);
  }
  const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  watch_buttons();
  Presses want = pending;  // carried over: presses during the last update, or a failed one's
  pending = {0, false};
  Button woke = NO_BUTTON;  // a press that woke us and has something to do: it gets its sound
  if (cause == ESP_SLEEP_WAKEUP_EXT1) {
    const uint64_t pins = esp_sleep_get_ext1_wakeup_status();
    for (int i = 0; i < NUM_BUTTONS; i++)
      if (pins & (1ULL << BUTTONS[i])) woke = BUTTON_ACTION[i];
    LOG.printf("\n[glance] button wake: %s\n", BUTTON_NAME[woke]);
    add_press(want, woke);
    if (!worth_doing(want)) {
      // A white button on a deck of one: nothing to change, so no radio and
      // no panel. Back to sleep until the planned wake.
      const int64_t left = wake_due_ms - rtc_now_ms();
      LOG.printf("[button] nothing to change; %lld ms to the planned wake\n", (long long)left);
      want = {0, false};
      if (left > 1000) deep_sleep(left);
      woke = NO_BUTTON;  // the planned wake is due anyway: a normal update
    }
  } else {
    LOG.printf("\n[glance] %s", cause == ESP_SLEEP_WAKEUP_TIMER ? "timer wake" : "power on / reset");
    if (want.steps || want.refresh) LOG.printf(", for presses: %+d screens%s", want.steps, want.refresh ? ", fresh data" : "");
    LOG.println();
  }
  if (!load_settings()) {
    // Nothing to connect to: no radio, no panel. Look again in an hour (or
    // at a press), in case the settings are written meanwhile.
    deep_sleep(SETTINGS_MISSING_SLEEP_S * 1000UL);
  }
  const int battery_mv = read_battery_mv();
  LOG.printf("[battery] %d mV\n", battery_mv);
  if (battery_mv > 0 && battery_mv < BATTERY_EMPTY_MV) {
    // Before the panel and the radio are powered: see BATTERY_EMPTY_MV.
    LOG.printf("[battery] empty: no update, looking again in %d s\n", BATTERY_EMPTY_SLEEP_S);
    deep_sleep(BATTERY_EMPTY_SLEEP_S * 1000UL);
  }
  // After the battery reading (nothing else drawing current while it is read),
  // before the panel and the radio start.
  if (woke != NO_BUTTON) play_press_sound(woke);
  epaper.begin();
  start_wifi();
  epaper.initGrayMode(GRAY_LEVEL4);

  Fetch fetch;
  if (connect_wifi()) {
    // Presses while connecting join this update.
    sound_new_presses();
    add_presses(want, take_presses());
    fetch = fetch_and_draw(battery_mv, deck_id, moved(position, want.steps), want.refresh);
    // Presses during the download: ask again, over the same connection, for
    // the screen they lead to from the one just fetched, rather than draw one
    // that is already behind. A few times at most; later ones wait for the
    // update after this one.
    for (int again = 0; fetch.ok && again < MAX_FETCHES_AGAIN; again++) {
      sound_new_presses();
      const Presses more = take_presses();
      add_presses(want, more);  // for a retry if this fails: from the screen showing
      if (!worth_doing(more, fetch.deck_size)) break;
      LOG.println("[button] pressed during the download: asking again");
      fetch = fetch_and_draw(battery_mv, fetch.deck, moved(fetch.position, more.steps, fetch.deck_size),
                             more.refresh);
    }
  }
  if (!fetch.ok) {
    // Presses that didn't get through still want doing: the retry is a timer
    // wake, so carry them over. They lead from the screen still showing,
    // whatever the server answered, so a retry can't step twice.
    if (worth_doing(want)) add_presses(pending, want);
    failures++;
    const int retry_s = retry_sleep_s();
    LOG.printf("[glance] update failed (%lu in a row), retrying in %d s\n", (unsigned long)failures, retry_s);
    if (WiFi.getMode() != WIFI_OFF) {
      WiFi.disconnect(true);
      WiFi.mode(WIFI_OFF);
    }
    // A press heard its sound and waits for the screen to change, so a failed
    // one shows the offline mark at once; otherwise from the third failure in
    // a row. Once per outage: it stays up until a full refresh replaces it.
    if (!offline_mark_shown && (worth_doing(want) || failures >= OFFLINE_MARK_AFTER)) {
      show_offline_mark();  // ends with the panel asleep
      offline_mark_shown = true;
    } else {
      panel_off();
    }
    deep_sleep(retry_s * 1000UL);
  }
  if (failures) LOG.printf("[glance] back online after %lu failed updates\n", (unsigned long)failures);
  failures = 0;
  offline_mark_shown = false;  // the full refresh below replaces the mark
  // The screen the panel is about to show: asked for at the next wake.
  memcpy(deck_id, fetch.deck, sizeof(deck_id));
  position = fetch.position;
  deck_size = fetch.deck_size;

  // Wi-Fi is only needed for the download: switch it off for the ~6 s refresh.
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  const uint32_t refresh_start = millis();
  refresh_panel();  // full 4-grey refresh; wakes and re-sleeps the panel itself
  LOG.printf("[epd] refreshed in %lu ms, %lu ms of it in light sleep; %lu ms since boot\n",
             millis() - refresh_start, (unsigned long)light_slept_ms, millis() - boot);
  if (light_sleep_error != ESP_OK) LOG.printf("[epd] a light sleep failed: %s\n", esp_err_to_name(light_sleep_error));
  deep_sleep(sleep_ms_after(fetch));
}

void loop() {}  // never reached: setup() always ends in deep sleep
