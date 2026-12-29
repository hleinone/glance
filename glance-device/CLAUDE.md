# glance-device

Arduino firmware for the reTerminal E1001, built with PlatformIO (`src/main.cpp`). On every wake it reads the battery, connects, fetches the image the server drew, refreshes the panel and deep-sleeps for as long as the server says. The architecture and the rules are in the root `CLAUDE.md`.

## Building and flashing

Users get the prebuilt firmware from a release through `../install.sh`, which flashes it with esptool (downloaded for the run) as one image at 0x0 (bootloader, partition table, `boot_app0` and the app, merged by `.github/workflows/release.yml`) together with the settings below.

**Settings** (2026-12-11): Wi-Fi and the server's URL come from `include/secrets.h` when the build has one (it wins), otherwise from the `glance` data partition (`partitions.csv`: default_8MB's layout with 4 KB at 0x670000 taken from the start of the unused spiffs, every offset written out because `install.sh` reads the offset from that file). `install.sh` writes it as text: `glance-settings 1`, then `ssid=`, `password=`, `url=` lines and `end`, ending in a NUL. `load_settings()` reads 1 KB at every wake (well under a millisecond), wants the first line, the `end` line, an SSID and an `http://` URL; without them it logs and sleeps an hour (or until a press) with neither the panel nor the radio on. The installer refuses an SSID over 32 bytes, a password not of 8–63 characters (or empty, for an open network), and newlines can't be typed into it.

mise tasks here: `mise run build`, `mise run upload` (reTerminal on USB-C; it works while the device sleeps, since the USB bridge resets it into the bootloader) and `mise run monitor`. `mise install` sets up Python, `uv` and PlatformIO. Wi-Fi and the server's URL are in `include/secrets.h` (git-ignored; its template is beside it). Give the server there by its `.local` name, unless the router keeps its IP address fixed: an address that changes (a router handing out leases afresh after a power cut, say) leaves the device asking the wrong one until it is flashed again. A lookup that is answered costs little: fetching the image by name took 210 ms, against 0.2 s by IP (one wake, 2026-12-01, so not a measure of its spread). One nobody answers costs more (below). A `.local` name is usually found only on the device's own network (unless the router passes it between networks), so a device on a guest or IoT network apart from the server needs the server's fixed IP. The name has to be the server's alone: a second machine with the same one (a second Pi left at the default `raspberrypi`) competes for it, and which wins can change at each start. The firmware's framework resolves `.local` names itself (`CONFIG_LWIP_DNS_SUPPORT_MDNS_QUERIES`), so the URL is all that changes.

- `platformio.ini` pins the platform (`espressif32@8.0.0`), Seeed_GFX by commit, and the serial port pattern (`/dev/cu.usbserial-*`, the CH340 bridge; without it PlatformIO picked another port).
- Opening the serial port resets the device, so a log starts with "power on / reset". Log everything, not only our `[...]` lines, or crash reports are hidden.
- For a scripted log, mise's PlatformIO venv has pyserial; its interpreter is in the first line of `$(mise which pio)`. To reset the device without entering the bootloader, open the port with DTR and RTS off, then pulse RTS for 0.15 s.

## Hardware facts

- A XIAO ESP32-S3 with PSRAM and a UC8179 7.5" panel. Display SPI: SCK 7, MOSI 9, CS 10, DC 11, RST 12, BUSY 13.
- Logs and flashing go through an on-board USB-to-serial bridge on UART1 (GPIO43 TX, GPIO44 RX): `Serial1`, not USB CDC.
- Battery: drive GPIO21 high, read the ADC on GPIO1, double it.
- Buttons, pressed = low (checked on the device; Seeed's ESPHome page has them wrong): left white GPIO5, middle white GPIO4, right green GPIO3.
- Buzzer: GPIO45, sounded with a square wave from LEDC (checked on the device). GPIO45 is a strapping pin (flash voltage, low by default), so it is driven low when silent and held low through deep sleep (`gpio_hold_en` and `gpio_deep_sleep_hold_en`; released at boot). Wakes after a held sleep were seen to boot normally; the sleep current with the hold has not been measured.

## Drawing

Seeed_GFX (Seeed's TFT_eSPI fork), selected with `-DBOARD_SCREEN_COMBO=520`. Four greys come with `epaper.initGrayMode(GRAY_LEVEL4)`: a 4-bit frame buffer, `TFT_GRAY_0` (black) to `TFT_GRAY_3` (white). A full refresh is `refresh_panel()`: the library's `epaper.update()` step for step, written out in `main.cpp` so that its wait for the panel is ours (below); raising the library's version means comparing the two again.

The server's `.g2` (2 bits per pixel, first pixel in the top bits, 0 = black) is unpacked straight into that buffer (2 pixels per byte, left pixel in the high nibble) as it downloads. Decoding a PNG took 2.2 s; this takes 0.2 s including the download.

Panel power: `begin()` switches the panel on, and the library switches it off only at the end of a refresh. When there is nothing to draw, `panel_off()` does it (`wake()`, then `sleep()`: the library's `sleep()` does nothing until the panel has been woken once). It takes about 1 s.

## An update, and what it costs

Wi-Fi 1.9 s (WPA2 and DHCP; the remembered channel and BSSID barely help), download 0.2 s, the full 4-grey refresh 6.2 s (the panel's time; the chip only waits), about 8.7 s in all. Wi-Fi is off during the refresh. Afterwards the device sleeps for `X-Glance-Sleep` less the time since the answer arrived, and wakes on time to the second.

**Light sleep while the panel works** (2026-12-29, to save battery without fewer wakes; how much is not measured). `main.cpp` replaces the library's `CHECK_BUSY` (a loop with `delay(10)`) for the sequences it runs itself with `wait_panel()`, which light-sleeps until BUSY goes high, a button changes, or 1 s is over. The library's own `wake()` and `sleep()` still wait awake. The log says how much of each refresh was light sleep. What it has to respect:

- A pin has one setting for its wake-up and its interrupt, and light sleep wakes only on levels. Left on a level with its interrupt on, a button would call the handler without end. So the buttons' edge interrupts are swapped for level wake-ups around each sleep, and the change that woke the chip is counted by calling the handler afterwards. For 50 ms after an edge it stays awake, for the bounce.
- The awake limit's timer doesn't wake the chip from light sleep, hence the 1 s at most per sleep. A wait longer than 15 s goes on awake, as the library's would.
- Its wake-up sources are cleared after each sleep, or the deep sleep would inherit them.

The battery is read before Wi-Fi starts, since the radio makes the voltage sag (8 samples), and sent with every request.

## Buttons

- Any button wakes the device (ext1, any-low, internal RTC pull-ups with the RTC peripheral domain kept on; a button that is already down is left out of the mask). The button pins need `rtc_gpio_deinit` at boot after such a wake.
- The device keeps the screen it shows (2026-12-18): the deck, position and deck size of the last image drawn (`deck_id`, `position`, `deck_size` in RTC memory, from `X-Glance-Deck`, `X-Glance-Position`, `X-Glance-Deck-Size`, checked as they arrive; anything odd leaves the deck unnamed, and the server then sends its start). Each request asks for that screen (`?deck=&screen=`), or for the one presses lead to: left white is one back, middle white one on, wrapping around. Green adds `?button=refresh`.
- Presses add up (`Presses`: screens to move and whether to refresh). The wake's press, presses while Wi-Fi connects and presses carried over all go into the first request. Presses during the download ask again over the Wi-Fi already up, for the screen they lead to from the one just fetched (at most twice, `MAX_FETCHES_AGAIN`), so a screen already behind isn't drawn. Presses during the panel refresh get one update right after it (`pending` in RTC memory, a 0.5 s sleep), for all of them together.
- Presses that change nothing are dropped: a white one on a deck of one (or before the deck is known), or white ones that cancel out or go all the way round. On a wake from such a press the device goes straight back to sleep until the planned wake (`wake_due_ms`, on the RTC clock, which keeps counting through deep sleep).
- A failed update carries all its presses to the retry. They lead from the screen still showing, whatever the server answered, so a retry can't step twice.
- Counting a press (`on_button_edge`): interrupts on both edges, the level read from the GPIO register in the handler. A low after 50 ms without edges is a press, the edges within 50 ms after an edge are bounce. The handler can run late (below): a high with no low seen before it is then a whole press, and several presses inside one blocked stretch count as one. The button that woke the device is down at boot or already up, so its release counts as nothing; this replaced ignoring it for its first second, which would drop a quick second tap of the same button.
- A press that will change the screen gets a sound at once, since the new image takes about 10 s: one beep for the green button (2 kHz, 70 ms), a shorter, higher tick for the white ones (3 kHz, 25 ms), both at half duty. On a button wake it plays after the battery reading and before the panel and Wi-Fi start, about 50 ms after the firmware starts (the log's "since boot"; the boot before it, from the press, isn't counted and hasn't been measured). A press while Wi-Fi connects gets its sound at once (the wait polls for it), one during the download just before the request it joins, and one during the refresh when the refresh ends (`setup()` is waiting in it until then); the update after it is silent. Silent: timed wakes, retries, a white press on a deck of one, an empty battery. The same sound at all hours, since a press is always someone's own (the founder's choice, GL-3).

Lessons:

- The interrupt handler must be IRAM-safe: no `digitalRead()`, `millis()` or tables in flash (it reads its own copies in `DRAM_ATTR`). That crashed the chip when a press met Wi-Fi's flash access.
- Don't trust the pin's level alone: the display driver blocks interrupts for long stretches, so the handler can run after the button is released.

## The offline mark

The device draws one mark itself, as a white badge at the right end of the status bar (x 704–800, over the battery level), with a black-and-white partial refresh (~1.1 s) that leaves the rest of the image alone: **offline** (a crossed-out cloud), from the third failed update in a row, and at once when a press fails, since the press's sound promised a change; once per outage. The next full refresh replaces it. There is no text because the built-in fonts have no ä or ö.

A press draws no mark of its own: its sound says it was heard (GL-3), which costs no partial refresh and doesn't flash the corner at every press.

Partial refresh works only in 1-bit mode (`deinitGrayMode()`). `push_mark()` runs the library's own sequence and also sends the inverse of the new image as the "old" one: the controller drives only the pixels that differ between the two, and what it held as "old" after a 4-grey refresh left smoothed edges undriven, which made the mark smudgy. It bypasses the library's sleep flag on purpose.

## When things go wrong

- Failed updates (Wi-Fi or server) are counted in RTC memory. Retries back off 30 s, then 1, 2, 5, 10 and 15 minutes, and return to normal on the first success. A button press retries at once. A failed attempt costs about 2 s awake, plus 1 s to power the panel down, with the server given by its IP; by its `.local` name, a lookup nobody answers adds its own wait (not measured; lwIP's retries suggest several seconds).
- Timeouts: Wi-Fi 10 s (after 5 s at the remembered access point), HTTP connect 4 s (looking up a `.local` name comes before it and isn't covered by it), HTTP 10 s. The HTTP client's 10 s limits each wait for more of the headers, not the whole of them: a server sending its headers a byte every 4 s held the device until the awake limit ended it. Once the headers are in, the image must arrive within what is left of 10 s from the start of the request, looking up the name and connecting included.
- `X-Glance-Sleep` is capped at 25 hours (`MAX_SLEEP_S`). After two sleeps of 10 s or less in a row the device sleeps 60 s instead: a server fault answering "1 s" each time would refresh the panel until the battery was flat.
- Awake limit: a one-shot timer started first thing in `setup()` (90 s; the worst normal update is under a minute) forces deep sleep with the backoff, counting its own hits in a row. Without it, anything that never returns keeps the device awake, and the waits for the panel's BUSY line (the library's and `wait_panel()`) have no timeout. Its callback runs in the esp_timer task beside the stuck `setup()`, so it only sets the wake-ups and sleeps.
- Empty battery: a reading under 3300 mV (and over 0) skips the update before the panel and radio are powered, and looks again in 15 minutes. The threshold is a guess from the server's curve; whether the board protects the cell itself is unknown.
- If the frame buffer wasn't allocated, the update counts as failed.
- To try these paths again after a change: a throwaway server that answers as needed (on the server's port with the real service stopped, or anywhere else with a test build whose `GLANCE_URL` points at it, which leaves the real service running), slow headers for the awake limit, a short or a too-long `X-Glance-Sleep`, `X-Glance-Deck-Size: 1`, a missing or malformed `X-Glance-Deck`; nothing listening, for a press whose first attempt fails; and a test build with the threshold raised for the empty battery. Watch the serial log on USB.

## Not yet tried on the device

- The settings partition and the prebuilt firmware: neither built nor run yet beyond the CI build. `install.sh`'s flashing was run only against a stand-in esptool: the merged image written at 0x0 with the settings beside it, the device then reading them, and a device with no settings sleeping an hour.

- The server given by its `.local` name, after the server's IP address changes: the device should find it at the new address on its next wake.
- A `.local` name nobody answers (the server off): how long the lookup holds the device awake.
- The device keeping its screen (2026-12-18): compiled by CI, not yet run. To see on the device: a white press steps; two quick presses of the same white button (inside a second) go two screens on in one update with no screen between; a press during the download asks again ("asking again" in the log); a press during the refresh gets one update after it with the count of all presses then; next and prev that cancel out change nothing; a deck switch starts over; a press whose image failed after the server answered retries to the same screen, not one further; a server answering without `X-Glance-Deck` (the old server) leaves the white buttons doing nothing. And the press counting: the "edges, presses" log lines for single taps, long holds and fast double taps (bounce counted as a second press would show there), and presses during the refresh.
- Light sleep during the refresh (2026-12-29): compiled by CI, not yet run. To see on the device: "refreshed in … ms, … ms of it in light sleep" with the refresh still about 6.2 s and most of it slept, no "a light sleep failed"; the image as clean as before; one press, two quick presses and a long hold during the refresh counted right ("edges, presses"; edges are fewer than before) and followed by one update; the offline mark, which waits the same way; the next timed wake still on time. The gain shows in the discharge log (`cache/battery.csv` on the Pi), against about a month per charge before.
- A frame buffer that wasn't allocated (it needs a test build).
- The awake limit's sleep with the buzzer hold.
- The deep-sleep current with GPIO45 held low: GL-9's logged discharge is what would show a drain.
