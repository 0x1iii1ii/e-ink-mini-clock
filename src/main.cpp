/**
 *
 * ============================================================
 *  ESP8266 + Waveshare 2.66" e-Paper (G)  —  E-ink Mini Clock
 *
 *  Author: @liiseng
 *  Assisted by @claude
 *  Created: 8-05-2026
 *
 *  Panel:    360 x 184 px,  4-colour  Black / White / Yellow / Red (SSD1680)
 *  Driver:   Waveshare official epd2in66g library (included)
 *  MCU:      ESP32-C3
 *  RTC:      PCF8563T  (I²C)
 *  Sensor:   AHT20     (I²C)
 *
 *  FEATURES
 *  ─────────────────────────────────────────────────────────
 *  • Show time, date, weekday
 *  • Precise timekeeping with NTP sync + PCF8563 backup RTC
 *  • Measure temperature & humidity with AHT20 sensor
 *  • Wi-Fi connectivity for NTP sync and web config portal
 *  • Web config portal http://eink-clock.local
 *  • Rechargeable Li-Po Battery 1200mAh
 *  • USB-C port for charging and programming (HW CDC)
 *  • OTA firmware updates (future)
 *
 *  POWER STRATEGY
 *  ─────────────────────────────────────────────
 *  Deep sleep between display refreshes + optional web server shutdown for power saving
 *  Deep sleep during inavtive periods (e.g. night time)
 *  Active window  ≈  5–10 s  (draw + optional NTP + sensors)
 *  Sleep current  ≈  ~5 µA  (ESP32-C3 deep sleep)
 *  Display holds image with zero power after refresh.
 *
 *  WAKE SOURCES
 *  ────────────
 *  1. Timer  — fires every cfg.refreshMin minutes (primary)
 *  2. User Button  — held down -> clock wake -> web portal up for 1 min then deep sleep
 *
 *  NTP SYNC SCHEDULE
 *  ──────────────────
 *  Normal  : sync once per week
 *  On fail : retry every x-hour (user config) until success, then back to weekly
 *  Sync state persisted in RTC NVRAM (survives deep sleep, not power loss)
 *  Fallback: PCF8563 keeps time during WiFi-off wakes
 * ============================================================
 *
 */

#include "global.h"
#include "config.h"
#include "wifi.h"
#include "time_sync.h"
#include "display.h"
#include "sensors.h"
#include "web.h"
#include "battery.h"
#include "button.h"
#include "system.h"
#include "esp_system.h"
#include <Preferences.h>

#define PWR_CYCLE_WINDOW_S 5   // must re-power within this many seconds to count
#define PWR_CYCLE_TRIGGER  3

unsigned long lastRefresh = 0;
unsigned long lastSensorRead = 0;

uint8_t g_batteryPct = 0;
bool    g_isVbusConnected = false;
bool    g_powerSaveMode = true;

Preferences pwrPrefs;

bool checkPowerCycleSetupTrigger() {
  esp_reset_reason_t reason = esp_reset_reason();
  // Ignore resets caused by normal deep sleep.
  if (reason == ESP_RST_DEEPSLEEP) {
    Serial.println("[PWR] Deep-sleep wake — ignoring");
    return false;
  }

  // Ignore software/crash/watchdog resets.
  if (reason == ESP_RST_SW ||
    reason == ESP_RST_PANIC ||
    reason == ESP_RST_INT_WDT ||
    reason == ESP_RST_TASK_WDT ||
    reason == ESP_RST_WDT) {

    Serial.println("[PWR] Software/crash/watchdog reset — ignoring");
    return false;
  }

  pwrPrefs.begin("pwrcyc", false);
  uint32_t lastEpoch = pwrPrefs.getUInt("lastEpoch", 0);
  uint8_t  count = pwrPrefs.getUChar("count", 0);

  uint32_t nowEpoch = rtc.now().unixtime();  // PCF8563 — survives power loss

  bool withinWindow =
    lastEpoch != 0 &&
    nowEpoch >= lastEpoch &&
    (nowEpoch - lastEpoch) <= PWR_CYCLE_WINDOW_S;

  if (withinWindow) {
    count++;
  }
  else {
    count = 1;
  }

  pwrPrefs.putUInt("lastEpoch", nowEpoch);
  pwrPrefs.putUChar("count", count);
  Serial.printf("[PWR] power-on cycle #%u\n", count);

  bool trigger = count >= PWR_CYCLE_TRIGGER;
  if (trigger) {
    Serial.println("[PWR] *** 3x POWER CYCLE DETECTED ***");
    // Clear counter so the next sequence starts over.
    pwrPrefs.putUChar("count", 0);
  }

  pwrPrefs.end();
  return trigger;
}

// ════════════════════════════════════════════════════════════
//  Setup
// ════════════════════════════════════════════════════════════
void setup() {
  Serial.begin(115200);
  // Short delay only on first boot; skip on subsequent wakes to save time
  // if (rtcNvBootCount == 0) delay(2000);
  delay(1000);  // wait for serial monitor

  // ── Load config from LittleFS ─────────────────────────
  init_fs();
  rtcNvBootCount++;

  Serial.println("\n=== e-ink Mini Clock booting... ===");
  Serial.printf("Firmware version: %s\n", FW_VERSION);
  Serial.printf("build: %s %s\n", __DATE__, __TIME__);
  Serial.printf("\n=== ePaper Clock  wake #%u ===\n", rtcNvBootCount);

  // ── I2C initialization ────────────────────────────────
  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(400000);
  Serial.println("I2C initialized.");
  delay(100);

#ifdef DEBUG
  // Optional I2C scan (debug)
  Serial.println("Scanning I2C sensor devices...");
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0)
      Serial.printf("Found: 0x%02X\n", addr);
  }
#endif

  // ── Periperial initialization ───────────────────────────────
  aht20_init();
  delay(100);
  rtc_init();
  delay(100);
  if (!epd_init()) {
    Serial.println("e-Paper init failed — going to sleep");
    goToDeepSleep();
  }
  if (checkPowerCycleSetupTrigger()) {
    Serial.println("3x power-cycle detected — forcing setup/portal mode");
    enterPortalMode(true);
  }
  // ── GPIO (charger / VBUS sense) ──────────────────────
  pinMode(USER_BUTTON, INPUT);
  pinMode(VBUS_PIN, INPUT);

  // ── Optional boot splash screen ───────────────────────
  // if (g_enSplash) boot_splash();

  // ── Read sensors (fast, no WiFi needed) ──────────────
  g_batteryPct = readBattery();
  g_isVbusConnected = isVbusConnected();

  // ── First boot / factory state ────────────────────────
  if (strlen(cfg.wifi->ssid) == 0 || strlen(cfg.wifi->password) == 0) {
    Serial.println("No WiFi configured — entering portal mode");
    enterPortalMode(true);
  }

  // ── Power saving mode ───────────────────────────────────
  if (!cfg.clockCfg.powerSave) {
    Serial.println("Power save mode: OFF — full features enabled");
    g_powerSaveMode = false;
    // ── WiFi initialization ──────────────────────────────
    if (wifi_init()) web_init(); // start web server only if WiFi connected
    // ── First draw ────────────────────────────────────────
    drawDisplay();
  }
  else {
    // ── Portal mode check (GPIO0/BOOT held LOW) ───────────
    // if (WakeButtonHeld()) {
    //   Serial.println("Portal button held — entering setup mode");
    //   enterPortalMode();
    // }
    // ── NTP sync (WiFi only when needed) ─────────────────
    if (shouldSyncNtp()) {
      doNtpSync();
    }
    else {
      // // Restore system clock from RTC (no WiFi needed)
      // restore_rtc();
      Serial.println("Clock from RTC — skipped sync");
    }
    // ── Draw display ─────────────────────────────────────
    drawDisplay();
    // ── spawn the web for the first power on ───────────────
    if (rtcNvBootCount == 1) {
      Serial.println("First boot — entering portal mode");
      enterPortalMode();   // blocks for 60 s then sleeps
    }
    else {
      Serial.println("going to sleep");
      goToDeepSleep();
    }
    // // ── Go back to sleep ─────────────────────────────────
    // goToDeepSleep();
  }
}

// ════════════════════════════════════════════════════════════
//  Loop
// ════════════════════════════════════════════════════════════
void loop() {
  if (!g_powerSaveMode) {
    maintainWifi();
    web_loop();
    unsigned long ms = millis();
    // Read sensors every second for smooth display updates
    if (ms - lastSensorRead >= 10000UL) {
      lastSensorRead = ms;
      aht20_read();
      g_batteryPct = readBattery();
      g_isVbusConnected = isVbusConnected();
      Serial.println("\nUpdated Sensor Values: \n");
      Serial.printf("AHT20: %.1f °C, %.1f %%RH\n", g_temperature, g_humidity);
      Serial.printf("Battery: %d%%  VBUS: %d\n", g_batteryPct, g_isVbusConnected);
    }

    // Refresh display on schedule
    if (ms - lastRefresh >= static_cast<unsigned long>(cfg.clockCfg.refreshMin) * 60000UL) {
      lastRefresh = ms;
      // sync_time();
      DateTime d = rtc.now();
      lastRefreshEpoch = d.unixtime();
      drawDisplay();
    }

    if (!isVbusConnected() && cfg.clockCfg.powerSave) {
      Serial.println("USB power lost — entering power save mode");
      g_powerSaveMode = true;
      goToDeepSleep();
    }

    delay(10);
  }
}
