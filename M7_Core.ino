/*
 * ST7789 TFT Clock - Portenta H7
 * Landscape mode with ASCII-style dashboard
 *
 * Layout:
 * N1LABS          2/1      10:00AM
 * [====minute bar progress====    ]
 * [ SD: --/-- ] [ WIFI: OFF ]
 * [ BLE: OFF ] [ USB: READY ]
 * [ TEMP: 25C ] [ BAT: -- ]
 */

#include <mbed.h>
#include <mbed_mktime.h>
#include <cmath>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <SDMMCBlockDevice.h>
#include <FATFileSystem.h>
#include <mbed_rtc_time.h>
#include "stm32h7xx_hal.h"
#include "arduino_secrets.h"
#include "RPC.h"
#include "stm32h7xx_hal_iwdg.h"

// Hardware Watchdog
IWDG_HandleTypeDef hiwdg;
bool watchdogEnabled = false;

using namespace mbed;
using namespace rtos;
using namespace std::chrono;

// SPI - original working config
SPI spi(PC_3, PC_2, PI_1);
DigitalOut tft_cs(PI_0);

// GPIO-2 and GPIO-3 (since GPIO-0/GPIO-1 are damaged)
DigitalOut tft_rst(PD_4);   // GPIO-2
DigitalOut tft_dc(PD_5);    // GPIO-3

// Landscape mode
#define W 320
#define H 170

// Catppuccin Mocha colors
#define BASE     0x194A
#define SURFACE0 0x3170
#define TEXT     0xCF3C
#define SUBTEXT0 0x9D13
#define MAUVE    0xC4B9
#define GREEN    0x65CA
#define RED      0xF1A9
#define YELLOW   0xE6C9
#define BLUE     0x499F
#define PINK     0xF3B7
#define PEACH    0xFC10
#define TEAL     0x857A
#define CYAN     0x07FF
#define WHITE    0xFFFF
#define MAUVE_BRIGHT 0xD4BE  // Brighter mauve for logo

// N1 Logo breathing animation - Catppuccin color cycle
const uint16_t n1Colors[] = {CYAN, TEAL, GREEN, YELLOW, PEACH, RED, MAUVE_BRIGHT, BLUE};
const int n1ColorCount = 8;
int n1ColorIndex = 0;
unsigned long lastN1Update = 0;
#define N1_CYCLE_MS 2000  // Change color every 2 seconds

// SD Card
bool sdCardPresent = false;
uint64_t sdUsedBytes = 0;
uint64_t sdTotalBytes = 0;

// Time settings
int utcOffsetHours = -6;
bool dstEnabled = true;

// NTP
const char* ntpServer = "pool.ntp.org";
WiFiUDP udp;
unsigned int localPort = 2390;
const int NTP_PACKET_SIZE = 48;
byte packetBuffer[NTP_PACKET_SIZE];

// State
volatile bool wifiSynced = false;
volatile bool wifiSyncing = false;
volatile bool wifiConnected = false;

// WiFi sync tracking
unsigned long lastWifiSync = 0;
unsigned long wifiSyncInterval = 15 * 60 * 1000;  // Current active interval
unsigned long wifiSyncIntervalConfig = 15 * 60 * 1000;  // User-configured interval (saved to SD)
const unsigned long WIFI_SYNC_INTERVAL_RETRY = 2 * 60 * 1000;  // 2 minutes on failure
const unsigned long WIFI_SYNC_TIMEOUT = 45 * 1000;  // 45 second timeout for sync
unsigned long wifiSyncStartTime = 0;  // When sync started (for timeout)
int wifiSyncCount = 0;
int wifiFailCount = 0;  // Track consecutive failures
volatile int lastIpOctet = 0;  // Last octet of IP address (e.g., 105 from 10.0.0.105)
int lastSyncHour = -1;    // Hour of last successful sync
int lastSyncMinute = -1;  // Minute of last successful sync

// Activity graph (60 minute slots, tracks WiFi on/off events)
#define GRAPH_SLOTS 60
uint8_t wifiActivity[GRAPH_SLOTS] = {0};  // Count of syncs per minute slot
uint8_t sdActivity[GRAPH_SLOTS] = {0};    // Count of SD writes per minute slot
int currentGraphSlot = 0;
int lastGraphHour = -1;  // Track hour to reset graph each hour
bool bootRecoveryDone = false;  // Track if we've done boot recovery

// Graph display tracking (for flicker-free updates)
char lastWifiGraph[20] = "";
int lastWifiSyncCount = -1;
bool wifiGraphInitialized = false;
int lastWifiMarkerPos = -1;
char lastSdGraph[20] = "";
int lastSdWriteCount = -1;
bool sdGraphInitialized = false;
int lastSdMarkerPos = -1;

// M4 Core status
bool m4CoreOk = false;  // Will be set true after first successful ping
unsigned long lastM4Ping = 0;
const unsigned long M4_PING_INTERVAL = 5 * 60 * 1000;  // 5 minutes
int m4PingCount = 0;
int m4WriteCount = 0;  // Track M4 SD write count

// LED indicators (Portenta H7 built-in RGB LED)
// Use PinName cast for mbed compatibility
DigitalOut ledRed(PK_5);    // LEDR
DigitalOut ledGreen(PK_6);  // LEDG
DigitalOut ledBlue(PK_7);   // LEDB

// System logging
const unsigned long LOG_INTERVAL = 15 * 60 * 1000;  // 15 minutes
unsigned long lastLogWrite = 0;
char sysLogBuffer[4096];  // Buffer to accumulate logs
int sysLogPos = 0;
int logEntryCount = 0;
bool logStatusOk = false;  // Track if last log write succeeded
int totalLogWrites = 0;    // Total successful log writes

// Daily stats (reset at midnight)
int dailySyncs = 0;        // WiFi syncs today
int dailyWrites = 0;       // SD writes today
int dailyErrors = 0;       // Errors today
int dailyMaxTemp = 0;      // Max temp today
int dailyMinTemp = 100;    // Min temp today
int lastStatsDay = -1;     // Track day for reset

// Weekly stats (reset on Sunday)
int weeklySyncs = 0;
int weeklyWrites = 0;
int weeklyErrors = 0;
int lastStatsWeek = -1;    // Track week number

// Monthly stats (reset on 1st)
int monthlySyncs = 0;
int monthlyWrites = 0;
int monthlyErrors = 0;
int lastStatsMonth = -1;   // Track month

// === TODO LIST ===
#define MAX_TODOS 10
#define TODO_TEXT_LEN 24
struct TodoItem {
  char text[TODO_TEXT_LEN];
  bool completed;
  bool active;      // false = empty slot
  uint8_t dueMonth; // 0 = no due date, 1-12 = month
  uint8_t dueDay;   // 1-31 = day
  uint8_t priority; // 0=none, 1=green, 2=orange, 3=red
};
TodoItem todos[MAX_TODOS];

// === MENU SYSTEM ===
enum ScreenMode { SCREEN_DASHBOARD, SCREEN_MENU, SCREEN_TODO, SCREEN_BILLS, SCREEN_SYSTEM, SCREEN_SETTINGS };
ScreenMode currentScreen = SCREEN_DASHBOARD;
int menuSelection = 0;  // 0=Todo, 1=Bills, 2=System, 3=Settings
int lastMenuSelection = -1;  // For flicker-free menu updates
bool menuScreenDrawn = false;
bool menuAnimating = false;
#define MENU_ITEMS 4
const char* menuLabels[MENU_ITEMS] = {"To Do", "Bills", "System", "Settings"};

// Legacy compatibility
bool showTodoScreen = false;

// USB Connection tracking
unsigned long lastSerialCommand = 0;  // Last time we received a command from browser
const unsigned long USB_TIMEOUT = 30000;  // 30 seconds - very generous buffer
bool usbConnected = false;  // Current USB connection state

// === SPI COMMANDS ===
void cmd(uint8_t c) {
  tft_dc = 0;
  tft_cs = 0;
  spi.write(c);
  tft_cs = 1;
}

void dat(uint8_t d) {
  tft_dc = 1;
  tft_cs = 0;
  spi.write(d);
  tft_cs = 1;
}

void setWindow(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1) {
  uint16_t yS = y0 + 35, yE = y1 + 35;
  cmd(0x2A); dat(x0 >> 8); dat(x0); dat(x1 >> 8); dat(x1);
  cmd(0x2B); dat(yS >> 8); dat(yS); dat(yE >> 8); dat(yE);
  cmd(0x2C);
}

void fillRect(int x, int y, int w, int h, uint16_t c) {
  setWindow(x, y, x + w - 1, y + h - 1);
  tft_dc = 1;
  tft_cs = 0;
  for (int i = 0; i < w * h; i++) {
    spi.write(c >> 8);
    spi.write(c & 0xFF);
  }
  tft_cs = 1;
}

void fillScreen(uint16_t c) {
  fillRect(0, 0, W, H, c);
}

// Draw filled circle using horizontal scanlines
void fillCircle(int cx, int cy, int r, uint16_t c) {
  for (int y = -r; y <= r; y++) {
    int dx = (int)sqrt(r * r - y * y);
    fillRect(cx - dx, cy + y, dx * 2 + 1, 1, c);
  }
}

// Draw rounded rectangle - optimized to draw corners as quarter circles
void fillRoundRect(int x, int y, int w, int h, int r, uint16_t c) {
  if (r <= 0) {
    fillRect(x, y, w, h, c);
    return;
  }

  // Clamp radius
  if (r > w / 2) r = w / 2;
  if (r > h / 2) r = h / 2;

  // Draw center rectangle (full width, excluding corner rows)
  fillRect(x, y + r, w, h - 2 * r, c);

  // Draw top and bottom strips (between corners)
  fillRect(x + r, y, w - 2 * r, r, c);
  fillRect(x + r, y + h - r, w - 2 * r, r, c);

  // Draw four corner quarter-circles using scanlines
  for (int dy = 0; dy < r; dy++) {
    int dx = (int)sqrt(r * r - (r - dy) * (r - dy));
    // Top-left corner
    fillRect(x + r - dx, y + dy, dx, 1, c);
    // Top-right corner
    fillRect(x + w - r, y + dy, dx, 1, c);
    // Bottom-left corner
    fillRect(x + r - dx, y + h - 1 - dy, dx, 1, c);
    // Bottom-right corner
    fillRect(x + w - r, y + h - 1 - dy, dx, 1, c);
  }
}

// 5x7 font
static const uint8_t font5x7[] = {
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x5F,0x00,0x00,0x00,0x07,0x00,0x07,0x00,
  0x14,0x7F,0x14,0x7F,0x14,0x24,0x2A,0x7F,0x2A,0x12,0x23,0x13,0x08,0x64,0x62,
  0x36,0x49,0x56,0x20,0x50,0x00,0x08,0x07,0x03,0x00,0x00,0x1C,0x22,0x41,0x00,
  0x00,0x41,0x22,0x1C,0x00,0x2A,0x1C,0x7F,0x1C,0x2A,0x08,0x08,0x3E,0x08,0x08,
  0x00,0x80,0x70,0x30,0x00,0x08,0x08,0x08,0x08,0x08,0x00,0x00,0x60,0x60,0x00,
  0x20,0x10,0x08,0x04,0x02,0x3E,0x51,0x49,0x45,0x3E,0x00,0x42,0x7F,0x40,0x00,
  0x72,0x49,0x49,0x49,0x46,0x21,0x41,0x49,0x4D,0x33,0x18,0x14,0x12,0x7F,0x10,
  0x27,0x45,0x45,0x45,0x39,0x3C,0x4A,0x49,0x49,0x31,0x41,0x21,0x11,0x09,0x07,
  0x36,0x49,0x49,0x49,0x36,0x46,0x49,0x49,0x29,0x1E,0x00,0x00,0x14,0x00,0x00,
  0x00,0x40,0x34,0x00,0x00,0x00,0x08,0x14,0x22,0x41,0x14,0x14,0x14,0x14,0x14,
  0x00,0x41,0x22,0x14,0x08,0x02,0x01,0x59,0x09,0x06,0x3E,0x41,0x5D,0x59,0x4E,
  0x7C,0x12,0x11,0x12,0x7C,0x7F,0x49,0x49,0x49,0x36,0x3E,0x41,0x41,0x41,0x22,
  0x7F,0x41,0x41,0x41,0x3E,0x7F,0x49,0x49,0x49,0x41,0x7F,0x09,0x09,0x09,0x01,
  0x3E,0x41,0x41,0x51,0x73,0x7F,0x08,0x08,0x08,0x7F,0x00,0x41,0x7F,0x41,0x00,
  0x20,0x40,0x41,0x3F,0x01,0x7F,0x08,0x14,0x22,0x41,0x7F,0x40,0x40,0x40,0x40,
  0x7F,0x02,0x1C,0x02,0x7F,0x7F,0x04,0x08,0x10,0x7F,0x3E,0x41,0x41,0x41,0x3E,
  0x7F,0x09,0x09,0x09,0x06,0x3E,0x41,0x51,0x21,0x5E,0x7F,0x09,0x19,0x29,0x46,
  0x26,0x49,0x49,0x49,0x32,0x03,0x01,0x7F,0x01,0x03,0x3F,0x40,0x40,0x40,0x3F,
  0x1F,0x20,0x40,0x20,0x1F,0x3F,0x40,0x38,0x40,0x3F,0x63,0x14,0x08,0x14,0x63,
  0x03,0x04,0x78,0x04,0x03,0x61,0x59,0x49,0x4D,0x43,0x00,0x7F,0x41,0x41,0x41,
  0x02,0x04,0x08,0x10,0x20,0x00,0x41,0x41,0x41,0x7F,0x04,0x02,0x01,0x02,0x04,
  0x40,0x40,0x40,0x40,0x40,0x00,0x03,0x07,0x08,0x00,0x20,0x54,0x54,0x78,0x40,
  0x7F,0x28,0x44,0x44,0x38,0x38,0x44,0x44,0x44,0x28,0x38,0x44,0x44,0x28,0x7F,
  0x38,0x54,0x54,0x54,0x18,0x00,0x08,0x7E,0x09,0x02,0x18,0xA4,0xA4,0x9C,0x78,
  0x7F,0x08,0x04,0x04,0x78,0x00,0x44,0x7D,0x40,0x00,0x20,0x40,0x40,0x3D,0x00,
  0x7F,0x10,0x28,0x44,0x00,0x00,0x41,0x7F,0x40,0x00,0x7C,0x04,0x78,0x04,0x78,
  0x7C,0x08,0x04,0x04,0x78,0x38,0x44,0x44,0x44,0x38,0xFC,0x18,0x24,0x24,0x18,
  0x18,0x24,0x24,0x18,0xFC,0x7C,0x08,0x04,0x04,0x08,0x48,0x54,0x54,0x54,0x24,
  0x04,0x04,0x3F,0x44,0x24,0x3C,0x40,0x40,0x20,0x7C,0x1C,0x20,0x40,0x20,0x1C,
  0x3C,0x40,0x30,0x40,0x3C,0x44,0x28,0x10,0x28,0x44,0x4C,0x90,0x90,0x90,0x7C,
  0x44,0x64,0x54,0x4C,0x44,0x00,0x08,0x36,0x41,0x00,0x00,0x00,0x77,0x00,0x00,
  0x00,0x41,0x36,0x08,0x00,0x02,0x01,0x02,0x04,0x02
};

void drawChar(int x, int y, char c, uint16_t fg, uint16_t bg, int size) {
  if (c < 32 || c > 127) c = '?';
  int idx = (c - 32) * 5;
  int charW = 6 * size;
  int charH = 7 * size;

  // Draw entire character in one window for speed
  setWindow(x, y, x + charW - 1, y + charH - 1);
  tft_dc = 1;
  tft_cs = 0;

  for (int row = 0; row < 7; row++) {
    for (int sy = 0; sy < size; sy++) {
      for (int col = 0; col < 5; col++) {
        uint8_t line = font5x7[idx + col];
        uint16_t color = (line & (1 << row)) ? fg : bg;
        for (int sx = 0; sx < size; sx++) {
          spi.write(color >> 8);
          spi.write(color & 0xFF);
        }
      }
      // Gap column (space between chars)
      for (int sx = 0; sx < size; sx++) {
        spi.write(bg >> 8);
        spi.write(bg & 0xFF);
      }
    }
  }
  tft_cs = 1;
}

void drawText(int x, int y, const char* str, uint16_t fg, uint16_t bg, int size) {
  while (*str) {
    drawChar(x, y, *str++, fg, bg, size);
    x += 6 * size;
  }
}

int textWidth(const char* str, int size) {
  return strlen(str) * 6 * size;
}

// === BOOT SEQUENCE ===
// Forward declarations for variables used in boot sequence
extern unsigned long bootMillis;
extern time_t bootTime;
extern bool tempSensorInit;
extern float cachedTemp;
extern SDMMCBlockDevice blockDevice;
extern mbed::FATFileSystem fs;
extern bool sdCardPresent;
extern uint64_t sdUsedBytes;
extern uint64_t sdTotalBytes;
extern volatile bool wifiSyncing;
extern volatile bool wifiConnected;
extern bool m4CoreOk;
extern uint8_t wifiActivity[];
extern int currentGraphSlot;

// Forward function declarations
void updateWifiStatus();
void updateTempDisplayRow2();
void updateM4Status();
void updateIpDisplay();
void updateLogStatus();
void drawActivityGraph();
void updateActivityGraph(int slot);
void updateSdActivityGraph(int slot);
void checkGraphReset();
void drawUptime();
void drawUsbStatus();
void updateUsbConnection();
void startWifiSync();
void processWifiSync();
void setLedStatus(int r, int g, int b);
void addSysLog(const char* msg);
void writeSysLogToSD();
void drawSdGraph();
bool pingM4();
void recoverGraphFromLog();
void updateLastSyncDisplay();
void checkDailyStatsReset();
void updateDailyTemp();
void saveDailyStats();
void loadDailyStats();
void saveWeeklyMonthlyStats();
void loadWeeklyMonthlyStats();
void saveConfig();
void loadTodos();
void saveTodos();
void drawTodoScreen();
void drawMenuScreen();
void drawMenuAtOffset(int yOffset);
void drawMenuAnimated(float offset);
void drawMenuDots();
void animateMenuScroll(int direction);
void drawSystemScreen();
void sendTodosToSerial();
void loadConfig();
void sendConfigToSerial();
void sendLogToSerial();
void performReboot();

void drawBootScreen() {
  fillScreen(BASE);

  // N1LABS logo centered
  int totalW = textWidth("N1", 4) + textWidth("LABS", 4);
  int x = (W - totalW) / 2;
  int y = 50;  // Upper area for logo
  drawText(x, y, "N1", CYAN, BASE, 4);
  drawText(x + textWidth("N1", 4), y, "LABS", WHITE, BASE, 4);
}

// Previous boot state for flicker-free updates
char lastBootStatus[32] = "";
int lastBootPercent = -1;

void updateBootProgress(int percent, const char* status) {
  // Logo is "N1LABS" at size 4 = 6 chars * 6px * 4 = 144px wide
  // Bar at size 2: each char is 6*2=12px
  // [========] = 10 chars = 120px (close to logo width)
  int barChars = 8;
  int filled = (percent * barChars) / 100;

  // Build the progress bar string: [========]
  char barStr[16];
  barStr[0] = '[';
  for (int i = 0; i < barChars; i++) {
    barStr[i + 1] = (i < filled) ? '=' : '-';
  }
  barStr[barChars + 1] = ']';
  barStr[barChars + 2] = '\0';

  // Position for bar (centered under logo, size 2 font)
  int barY = 90;
  int barX = (W - textWidth(barStr, 2)) / 2;

  // Only redraw bar if percent changed
  if (percent != lastBootPercent) {
    drawText(barX, barY, barStr, WHITE, BASE, 2);
    lastBootPercent = percent;
  }

  // Status text below bar (size 2, same as dashboard)
  int statusY = 115;

  // Only redraw status if changed
  if (strcmp(status, lastBootStatus) != 0) {
    // Clear area for status text
    int clearW = textWidth("Initializing sensors...", 2) + 10;
    int clearX = (W - clearW) / 2;
    fillRect(clearX, statusY, clearW, 16, BASE);

    int statusX = (W - textWidth(status, 2)) / 2;
    drawText(statusX, statusY, status, WHITE, BASE, 2);
    strncpy(lastBootStatus, status, sizeof(lastBootStatus) - 1);
  }

  // Serial log
  Serial.print("[BOOT] ");
  Serial.print(percent);
  Serial.print("% - ");
  Serial.println(status);
}

bool initDisplay() {
  Serial.println("[INIT] Display...");

  spi.format(8, 0);
  spi.frequency(50000000);

  tft_cs = 1;
  tft_rst = 1; delay(5);
  tft_rst = 0; delay(5);
  tft_rst = 1; delay(10);

  cmd(0x01); delay(150);  // Software reset
  cmd(0x11); delay(120);  // Sleep out
  cmd(0x3A); dat(0x55);   // 16-bit color
  cmd(0x36); dat(0xA0);   // Landscape flipped
  cmd(0x21);              // Inversion on
  cmd(0x13);              // Normal mode
  cmd(0x29);              // Display on

  Serial.println("[INIT] Display OK");
  return true;
}

bool initRTCSystem() {
  Serial.println("[INIT] RTC...");

  // Enable backup domain access for RTC
  __HAL_RCC_PWR_CLK_ENABLE();
  HAL_PWR_EnableBkUpAccess();

  // Check if RTC is running with LSE
  if (!(RCC->BDCR & RCC_BDCR_LSEON)) {
    Serial.println("[INIT] Enabling LSE oscillator...");
    RCC->BDCR |= RCC_BDCR_LSEON;
    for (int i = 0; i < 100000 && !(RCC->BDCR & RCC_BDCR_LSERDY); i++);
    if (RCC->BDCR & RCC_BDCR_LSERDY) {
      Serial.println("[INIT] LSE ready");
    } else {
      Serial.println("[INIT] LSE timeout, using LSI");
    }
  }

  time_t now = time(NULL);
  Serial.print("[INIT] RTC time: ");
  Serial.println((unsigned long)now);

  if (now < 1700000000) {
    struct tm t;
    t.tm_year = 125;
    t.tm_mon = 1;
    t.tm_mday = 2;
    t.tm_hour = 12;
    t.tm_min = 0;
    t.tm_sec = 0;
    t.tm_isdst = 0;
    now = mktime(&t);
    set_time(now);
    Serial.println("[INIT] RTC set to default time");
  } else {
    Serial.println("[INIT] RTC has valid time");
  }

  bootTime = now;
  bootMillis = millis();

  Serial.println("[INIT] RTC OK");
  return true;
}

bool initTempSensorSystem() {
  Serial.println("[INIT] Temperature sensor...");

  // Configure ADC clock source
  RCC_PeriphCLKInitTypeDef PeriphClkInitStruct = {0};
  PeriphClkInitStruct.PeriphClockSelection = RCC_PERIPHCLK_ADC;
  PeriphClkInitStruct.AdcClockSelection = RCC_ADCCLKSOURCE_PLL2;
  if (HAL_RCCEx_PeriphCLKConfig(&PeriphClkInitStruct) != HAL_OK) {
    Serial.println("[INIT] ADC clock config failed");
    return false;
  }

  __HAL_RCC_ADC3_CLK_ENABLE();

  if (ADC3->CR & ADC_CR_ADEN) {
    ADC3->CR |= ADC_CR_ADDIS;
    while (ADC3->CR & ADC_CR_ADEN);
  }

  ADC3->CR &= ~ADC_CR_DEEPPWD;
  ADC3->CR |= ADC_CR_ADVREGEN;
  delay(10);

  ADC3_COMMON->CCR |= ADC_CCR_TSEN;
  delay(1);

  ADC3->ISR = ADC_ISR_ADRDY;
  ADC3->CR |= ADC_CR_ADEN;

  int timeout = 100;
  while (!(ADC3->ISR & ADC_ISR_ADRDY) && --timeout > 0) delay(1);

  if (timeout > 0) {
    tempSensorInit = true;
    Serial.println("[INIT] Temp sensor OK");
    return true;
  } else {
    Serial.println("[INIT] Temp sensor FAILED");
    return false;
  }
}

bool initSDCardSystem() {
  Serial.println("[INIT] SD card (SDMMC)...");

  int err = blockDevice.init();
  if (err != 0) {
    Serial.print("[INIT] SD block device failed: ");
    Serial.println(err);
    sdCardPresent = false;
    return false;
  }

  err = fs.mount(&blockDevice);
  if (err != 0) {
    Serial.print("[INIT] SD mount failed: ");
    Serial.println(err);
    sdCardPresent = false;
    blockDevice.deinit();
    return false;
  }

  sdCardPresent = true;
  sdTotalBytes = blockDevice.size();

  struct statvfs stat;
  if (statvfs("/sd", &stat) == 0) {
    uint64_t freeBytes = (uint64_t)stat.f_bfree * stat.f_bsize;
    sdUsedBytes = sdTotalBytes - freeBytes;
  } else {
    sdUsedBytes = 0;
  }

  Serial.print("[INIT] SD card OK - ");
  Serial.print(sdTotalBytes / (1024 * 1024));
  Serial.print("MB total, ");
  Serial.print(sdUsedBytes / (1024 * 1024));
  Serial.println("MB used");

  return true;
}

// === WATCHDOG TIMER ===
// Hardware watchdog - auto-reboot if system hangs for more than ~10 seconds
bool initWatchdog() {
  Serial.println("[INIT] Watchdog timer...");

  // Configure IWDG with ~10 second timeout
  // LSI clock is ~32kHz, prescaler 256 = 125Hz, reload 1250 = 10 seconds
  hiwdg.Instance = IWDG1;
  hiwdg.Init.Prescaler = IWDG_PRESCALER_256;
  hiwdg.Init.Reload = 1250;  // ~10 second timeout
  hiwdg.Init.Window = IWDG_WINDOW_DISABLE;

  if (HAL_IWDG_Init(&hiwdg) == HAL_OK) {
    watchdogEnabled = true;
    Serial.println("[INIT] Watchdog enabled (10s timeout)");
    return true;
  } else {
    Serial.println("[INIT] Watchdog init failed");
    return false;
  }
}

void kickWatchdog() {
  if (watchdogEnabled) {
    HAL_IWDG_Refresh(&hiwdg);
  }
}

// === SMART BOOT RECOVERY ===
// Check wifi_log.txt for activity within the current hour and restore graph
// Uses M4 when available (keeps 4KB buffer off M7 stack), falls back to local
void recoverGraphFromLog() {
  if (!sdCardPresent) return;

  time_t now = getSoftwareTime();
  struct tm* currentTime = localtime(&now);
  int currentHour = currentTime->tm_hour;
  int currentDay = currentTime->tm_mday;
  int currentMonth = currentTime->tm_mon + 1;
  int currentYear = currentTime->tm_year + 1900;

  Serial.println("[BOOT] Checking for recent activity to recover...");

  // Try M4 first - it handles the file parsing with its own memory
  if (m4CoreOk) {
    Serial.println("[BOOT] Using M4 for graph recovery...");
    auto result = RPC.call("recoverG", currentYear, currentMonth, currentDay, currentHour);
    int totalRecovered = result.as<int>();

    if (totalRecovered > 0) {
      // Fetch recovered data from M4
      for (int i = 0; i < GRAPH_SLOTS; i++) {
        auto wifiResult = RPC.call("getWifiA", i);
        wifiActivity[i] = wifiResult.as<int>();

        auto sdResult = RPC.call("getSdA", i);
        sdActivity[i] = sdResult.as<int>();
      }

      auto wifiCount = RPC.call("getRecW");
      auto sdCount = RPC.call("getRecS");

      Serial.print("[BOOT] M4 recovered: ");
      Serial.print(wifiCount.as<int>());
      Serial.print(" WiFi events, ");
      Serial.print(sdCount.as<int>());
      Serial.println(" SD events");

      // Update sync count and SD write count from recovered data
      for (int i = 0; i < GRAPH_SLOTS; i++) {
        wifiSyncCount += wifiActivity[i];
        totalLogWrites += sdActivity[i];
      }
      return;
    }
  }

  // Fallback to local recovery (uses 4KB stack buffer)
  Serial.println("[BOOT] Using local recovery...");

  FILE* f = fopen("/sd/wifi_log.txt", "r");
  if (!f) {
    Serial.println("[BOOT] No wifi_log.txt found, starting fresh");
    return;
  }

  char line[128];
  int recoveredWifi = 0;
  int recoveredSd = 0;

  while (fgets(line, sizeof(line), f)) {
    int year, month, day, hour, min, sec, slot, count;
    if (sscanf(line, "%d-%d-%d %d:%d:%d SYNC slot=%d count=%d",
               &year, &month, &day, &hour, &min, &sec, &slot, &count) == 8) {
      if (year == currentYear && month == currentMonth &&
          day == currentDay && hour == currentHour) {
        if (slot >= 0 && slot < GRAPH_SLOTS) {
          wifiActivity[slot] = count;
          recoveredWifi++;
        }
      }
    }
  }
  fclose(f);

  // Check syslog.txt for SD write events (smaller buffer to reduce stack usage)
  f = fopen("/sd/syslog.txt", "r");
  if (f) {
    fseek(f, 0, SEEK_END);
    long fileSize = ftell(f);
    long readStart = (fileSize > 2048) ? fileSize - 2048 : 0;
    fseek(f, readStart, SEEK_SET);

    char buffer[2048];  // Reduced from 4KB
    size_t bytesRead = fread(buffer, 1, sizeof(buffer) - 1, f);
    buffer[bytesRead] = '\0';
    fclose(f);

    char searchPattern[32];
    snprintf(searchPattern, sizeof(searchPattern), "LOG BATCH %04d-%02d-%02d %02d:",
             currentYear, currentMonth, currentDay, currentHour);

    char* pos = buffer;
    while ((pos = strstr(pos, searchPattern)) != NULL) {
      int batchMin = 0;
      if (sscanf(pos + strlen(searchPattern), "%d:", &batchMin) == 1) {
        if (batchMin >= 0 && batchMin < GRAPH_SLOTS) {
          sdActivity[batchMin]++;
          recoveredSd++;
        }
      }
      pos++;
    }
  }

  if (recoveredWifi > 0 || recoveredSd > 0) {
    Serial.print("[BOOT] Recovered: ");
    Serial.print(recoveredWifi);
    Serial.print(" WiFi, ");
    Serial.print(recoveredSd);
    Serial.println(" SD events");

    for (int i = 0; i < GRAPH_SLOTS; i++) {
      wifiSyncCount += wifiActivity[i];
      totalLogWrites += sdActivity[i];
    }
  } else {
    Serial.println("[BOOT] No activity from current hour, starting fresh");
  }
}

// === MINUTE PROGRESS BAR ===
// Small bar just under the time text, spans only the time width
void drawMinuteBar(int minute, int timeX, int timeW) {
  int barX = timeX;
  int barY = 18;  // Just under the time text (y=2 + 14px = 16, plus gap)
  int barW = timeW;
  int barH = 2;

  // Background (empty bar)
  fillRect(barX, barY, barW, barH, SURFACE0);

  // Filled portion based on minute (0-59)
  if (minute > 0) {
    int fillW = (minute * barW) / 59;
    fillRect(barX, barY, fillW, barH, CYAN);
  }
}

// === TEMPERATURE SENSOR ===
// Uses M4 core for temperature reading when available, falls back to local ADC
float cachedTemp = 35.0f;
bool tempSensorInit = false;

float readCpuTemp() {
  // Try M4 first (non-blocking, already cached by M4's loop)
  if (m4CoreOk) {
    auto result = RPC.call("getTemp");
    int temp = result.as<int>();
    if (temp > 15 && temp < 105) {
      cachedTemp = (float)temp;
      return cachedTemp;
    }
  }

  // Fallback to local ADC read
  if (!tempSensorInit) {
    return cachedTemp;
  }

  // Configure for 12-bit resolution
  ADC3->CFGR = 0;

  // Channel 18 (temp sensor), 1 conversion
  ADC3->SQR1 = (18 << ADC_SQR1_SQ1_Pos);

  // Max sample time for temp sensor
  ADC3->SMPR2 = (7 << ADC_SMPR2_SMP18_Pos);

  // Clear EOC and start conversion
  ADC3->ISR = ADC_ISR_EOC;
  ADC3->CR |= ADC_CR_ADSTART;

  // Wait for conversion
  int timeout = 50;
  while (!(ADC3->ISR & ADC_ISR_EOC) && --timeout > 0) delay(1);

  if (timeout == 0) return cachedTemp;

  uint32_t raw = ADC3->DR;

  // Factory calibration values are for 16-bit resolution at 3.3V
  uint16_t ts_cal1 = *((uint16_t*)0x1FF1E820);  // 30C
  uint16_t ts_cal2 = *((uint16_t*)0x1FF1E840);  // 110C

  if (ts_cal2 > ts_cal1 && raw > 0) {
    float temp = 30.0f + 80.0f * (float)(raw - ts_cal1) / (float)(ts_cal2 - ts_cal1);
    if (temp > 15 && temp < 105) {
      cachedTemp = temp;
    }
  }

  return cachedTemp;
}

// === SD CARD (SDMMC for Portenta Breakout) ===
SDMMCBlockDevice blockDevice;
mbed::FATFileSystem fs("sd");

void formatSize(uint64_t bytes, char* buf, int bufSize) {
  if (bytes >= 1073741824ULL) {  // >= 1GB
    snprintf(buf, bufSize, "%lluG", bytes / 1073741824ULL);
  } else {
    snprintf(buf, bufSize, "%lluM", bytes / (1024 * 1024));
  }
}

// === DASHBOARD - ASCII STYLE ===
// Draw label:value with white label and colored value
void drawLabelValue(int x, int y, const char* label, const char* value, uint16_t valueColor, int size, int maxLen) {
  drawText(x, y, "[", WHITE, BASE, size);
  x += 6 * size;
  drawText(x, y, label, WHITE, BASE, size);
  x += textWidth(label, size);
  drawText(x, y, value, valueColor, BASE, size);
  x = 5 + 6 * size + maxLen * 6 * size;  // Fixed position for ]
  drawText(x, y, "]", WHITE, BASE, size);
}

void drawLabelValueR(int x, int y, const char* label, const char* value, uint16_t valueColor, int size, int maxLen) {
  drawText(x, y, "[", WHITE, BASE, size);
  x += 6 * size;
  drawText(x, y, label, WHITE, BASE, size);
  x += textWidth(label, size);
  drawText(x, y, value, valueColor, BASE, size);
  x = 165 + 6 * size + maxLen * 6 * size;  // Fixed position for ] on right col
  drawText(x, y, "]", WHITE, BASE, size);
}

void drawDashboard() {
  // Screen is 170px tall
  // Header uses y=0-22
  int row1Y = 30;
  int row2Y = 48;
  int row3Y = 66;
  int col1 = 5;
  int col2 = 165;
  int maxL = 10;
  int maxR = 9;

  // Row 1: SD and WIFI
  if (sdCardPresent) {
    char sizeStr[12];
    char usedStr[10], totalStr[10];
    formatSize(sdUsedBytes, usedStr, sizeof(usedStr));
    formatSize(sdTotalBytes, totalStr, sizeof(totalStr));
    snprintf(sizeStr, sizeof(sizeStr), "%s/%s", usedStr, totalStr);
    drawLabelValue(col1, row1Y, "SD:", sizeStr, GREEN, 2, maxL);
  } else {
    drawLabelValue(col1, row1Y, "SD:", "NONE", SUBTEXT0, 2, maxL);
  }
  updateWifiStatus();

  // Row 2: M4 and TEMP
  if (m4CoreOk) {
    drawLabelValue(col1, row2Y, "M4:", "OK", GREEN, 2, maxL);
  } else {
    drawLabelValue(col1, row2Y, "M4:", "ERR", RED, 2, maxL);
  }
  updateTempDisplayRow2();

  // Row 3: IP and LOG status
  updateIpDisplay();
  updateLogStatus();

  // Draw activity graphs
  drawActivityGraph();
  drawSdGraph();

  // Draw uptime (bottom right)
  drawUptime();

  // Draw last sync time (bottom left)
  updateLastSyncDisplay();
}

void updateWifiStatus() {
  int row1Y = 30;
  int col2 = 165;
  int maxR = 9;

  // Clear the value area first to prevent leftover characters
  int clearX = col2 + 6*2 + textWidth("WIFI:", 2);
  fillRect(clearX, row1Y, 50, 14, BASE);

  if (wifiSyncing) {
    drawLabelValueR(col2, row1Y, "WIFI:", "SYNC", YELLOW, 2, maxR);
  } else if (wifiConnected) {
    drawLabelValueR(col2, row1Y, "WIFI:", "ON", GREEN, 2, maxR);
  } else {
    drawLabelValueR(col2, row1Y, "WIFI:", "OFF", SUBTEXT0, 2, maxR);
  }
}

void updateTempDisplayRow2() {
  int row2Y = 48;
  int col2 = 165;
  int maxR = 9;

  // Clear the TEMP value area before redraw to prevent ghosting
  // [TEMP: at col2, value starts after label
  int valueStartX = col2 + 6*2 + textWidth("TEMP:", 2);
  fillRect(valueStartX, row2Y, 50, 16, BASE);

  float temp = readCpuTemp();
  char tempStr[6];

  if (temp > 15 && temp < 105) {
    int tempInt = (int)temp;
    snprintf(tempStr, sizeof(tempStr), "%dC", tempInt);
    drawLabelValueR(col2, row2Y, "TEMP:", tempStr, PEACH, 2, maxR);
  } else {
    drawLabelValueR(col2, row2Y, "TEMP:", "--", SUBTEXT0, 2, maxR);
  }
}

// IP address display - shows last octet as [IP: 0.XX]
void updateIpDisplay() {
  int row3Y = 66;
  int col1 = 5;
  int maxL = 10;

  // Clear the IP value area before redraw
  int valueStartX = col1 + 6*2 + textWidth("IP:", 2);
  fillRect(valueStartX, row3Y, 60, 16, BASE);

  char ipStr[8];
  if (lastIpOctet > 0) {
    snprintf(ipStr, sizeof(ipStr), "0.%d", lastIpOctet);
    drawLabelValue(col1, row3Y, "IP:", ipStr, GREEN, 2, maxL);
  } else {
    drawLabelValue(col1, row3Y, "IP:", "-.--", SUBTEXT0, 2, maxL);
  }
}

// Log status display - shows [LOG: OK] or [LOG: ERR] with write count
void updateLogStatus() {
  int row3Y = 66;
  int col2 = 165;
  int maxR = 9;

  // Clear the LOG value area before redraw
  int clearX = col2 + 6*2 + textWidth("LOG:", 2);
  fillRect(clearX, row3Y, 50, 16, BASE);

  if (totalLogWrites > 0) {
    // Show count of successful writes
    char logStr[8];
    snprintf(logStr, sizeof(logStr), "x%d", totalLogWrites);
    drawLabelValueR(col2, row3Y, "LOG:", logStr, logStatusOk ? GREEN : YELLOW, 2, maxR);
  } else if (logStatusOk) {
    drawLabelValueR(col2, row3Y, "LOG:", "OK", GREEN, 2, maxR);
  } else {
    drawLabelValueR(col2, row3Y, "LOG:", "--", SUBTEXT0, 2, maxR);
  }
}

// WiFi activity display - Compact single line: [WS:------#----]
void drawActivityGraph() {
  int startY = 95;  // Moved down for separation from dashboard
  int barX = 5;
  int charW = 12;  // Size 2 font width
  int graphChars = 18;

  // Get current LOCAL minute for position marker (must match how we store activity)
  time_t now = getLocalTime();
  struct tm* t = localtime(&now);
  int currentMin = t->tm_min;
  int markerPos = (currentMin * graphChars) / 60;

  // Build current graph string
  char currentGraph[20];
  for (int i = 0; i < graphChars; i++) {
    int minStart = (i * 60) / graphChars;
    int minEnd = ((i + 1) * 60) / graphChars - 1;

    bool hasActivity = false;
    for (int m = minStart; m <= minEnd && m < GRAPH_SLOTS; m++) {
      if (wifiActivity[m] > 0) {
        hasActivity = true;
        break;
      }
    }
    currentGraph[i] = hasActivity ? '#' : '-';
  }
  currentGraph[graphChars] = '\0';

  // Draw static parts only once
  if (!wifiGraphInitialized) {
    drawText(barX, startY, "[WS:", WHITE, BASE, 2);
    int bracketX = barX + (4 + graphChars) * charW;
    drawText(bracketX, startY, "]", WHITE, BASE, 2);

    // Time labels below graph
    int labelY = startY + 16;
    drawText(barX + (4 * charW), labelY, "0", WHITE, BASE, 1);
    drawText(barX + (4 + graphChars/2) * charW - 6, labelY, "30", WHITE, BASE, 1);
    drawText(barX + (4 + graphChars) * charW - 18, labelY, "60m", WHITE, BASE, 1);

    wifiGraphInitialized = true;
  }

  // Redraw graph chars that changed OR marker position changed
  int charX = barX + (4 * charW);
  for (int i = 0; i < graphChars; i++) {
    bool needsRedraw = (currentGraph[i] != lastWifiGraph[i]);
    bool isCurrentMarker = (i == markerPos);
    bool wasMarker = (i == lastWifiMarkerPos);

    // Redraw if content changed, or marker moved to/from this position
    if (needsRedraw || isCurrentMarker || wasMarker) {
      int minStart = (i * 60) / graphChars;
      int minEnd = ((i + 1) * 60) / graphChars - 1;

      int maxAct = 0;
      for (int m = minStart; m <= minEnd && m < GRAPH_SLOTS; m++) {
        if (wifiActivity[m] > maxAct) maxAct = wifiActivity[m];
      }

      char c[2] = {currentGraph[i], '\0'};
      uint16_t color;
      if (currentGraph[i] == '#') {
        if (maxAct >= 3) color = 0xFFE0;       // Bright yellow
        else if (maxAct >= 2) color = YELLOW;  // Medium yellow
        else color = 0xC600;                   // Dim yellow
      } else if (isCurrentMarker) {
        color = WHITE;  // Current position marker
      } else {
        color = SURFACE0;
      }

      // Clear just this character area and redraw
      fillRect(charX, startY, charW, 16, BASE);
      drawText(charX, startY, c, color, BASE, 2);
    }
    charX += charW;
  }
  strcpy(lastWifiGraph, currentGraph);
  lastWifiMarkerPos = markerPos;

  // Only redraw count if changed
  if (wifiSyncCount != lastWifiSyncCount) {
    int countX = barX + (4 + graphChars + 1) * charW + 4;
    fillRect(countX, startY, 50, 16, BASE);  // Clear count area (wider for 2+ digits)
    char syncStr[8];
    snprintf(syncStr, sizeof(syncStr), "x%d", wifiSyncCount);
    drawText(countX, startY, syncStr, YELLOW, BASE, 2);
    lastWifiSyncCount = wifiSyncCount;
  }
}

void updateActivityGraph(int slot) {
  if (slot >= 0 && slot < GRAPH_SLOTS) {
    wifiActivity[slot]++;
    if (currentScreen == SCREEN_DASHBOARD) {
      drawActivityGraph();
    }

    // Log to SD card if available
    if (sdCardPresent) {
      FILE* f = fopen("/sd/wifi_log.txt", "a");
      if (f) {
        time_t now = getSoftwareTime();
        struct tm* t = localtime(&now);
        fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d SYNC slot=%d count=%d\n",
                t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
                t->tm_hour, t->tm_min, t->tm_sec,
                slot, wifiActivity[slot]);
        fclose(f);
        Serial.println("[LOG] WiFi sync logged to SD");
      }
    }
  }
}

// Reset graph at the start of each hour
// Reset graph display state (call before clearing graph data)
void resetGraphDisplayState() {
  // Reset tracking variables to force full redraw
  memset(lastWifiGraph, 0, sizeof(lastWifiGraph));
  lastWifiSyncCount = -1;
  wifiGraphInitialized = false;
  lastWifiMarkerPos = -1;
  memset(lastSdGraph, 0, sizeof(lastSdGraph));
  lastSdWriteCount = -1;
  sdGraphInitialized = false;
  lastSdMarkerPos = -1;

  // Clear the graph areas (graph + labels)
  fillRect(0, 95, W, 27, BASE);   // WiFi graph area (95-121)
  fillRect(0, 122, W, 27, BASE);  // SD graph area (122-148)
}

void checkGraphReset() {
  // Use LOCAL time for hour check (must match how activity is stored)
  time_t now = getLocalTime();
  struct tm* t = localtime(&now);

  if (lastGraphHour != t->tm_hour) {
    // New hour - reset the graph
    if (lastGraphHour != -1) {  // Don't reset on first boot
      Serial.println("[GRAPH] New hour, resetting activity graphs");
      memset(wifiActivity, 0, sizeof(wifiActivity));
      memset(sdActivity, 0, sizeof(sdActivity));
      wifiSyncCount = 0;  // Reset sync count for new hour

      // Force full redraw only if on dashboard
      resetGraphDisplayState();
      if (currentScreen == SCREEN_DASHBOARD) {
        drawActivityGraph();
        drawSdGraph();
      }
    }
    lastGraphHour = t->tm_hour;
  }
}

// === LED STATUS INDICATORS ===
// Portenta LEDs are active LOW (0 = ON, 1 = OFF)
void setLedStatus(int r, int g, int b) {
  ledRed = !r;    // Invert for active-low
  ledGreen = !g;
  ledBlue = !b;
}

void setLedRunning() {
  setLedStatus(0, 1, 0);  // Green = system running
}

void setLedWriting() {
  setLedStatus(0, 0, 1);  // Blue = SD card writing
}

void setLedSyncing() {
  setLedStatus(1, 1, 0);  // Yellow = WiFi syncing
}

void setLedError() {
  setLedStatus(1, 0, 0);  // Red = error
}

// === SYSTEM LOGGING ===
void addSysLog(const char* msg) {
  time_t now = getSoftwareTime();
  struct tm* t = localtime(&now);

  char timestamp[32];
  snprintf(timestamp, sizeof(timestamp), "%02d:%02d:%02d", t->tm_hour, t->tm_min, t->tm_sec);

  // Add to buffer if space available
  int msgLen = strlen(msg) + strlen(timestamp) + 4;  // timestamp + space + msg + newline + null
  if (sysLogPos + msgLen < sizeof(sysLogBuffer) - 1) {
    sysLogPos += snprintf(sysLogBuffer + sysLogPos, sizeof(sysLogBuffer) - sysLogPos,
                          "%s %s\n", timestamp, msg);
    logEntryCount++;
  }

  // Also print to serial
  Serial.print("[LOG] ");
  Serial.print(timestamp);
  Serial.print(" ");
  Serial.println(msg);
}

void writeSysLogToSD() {
  if (sysLogPos == 0) return;

  time_t now = getSoftwareTime();
  struct tm* t = localtime(&now);

  bool writeSuccess = false;

  // Blue LED during any SD write operation
  setLedWriting();

  // Try to use M4 for SD writing if available
  if (m4CoreOk) {
    Serial.println("[SYSLOG] Sending to M4 for SD write...");

    // Call M4's writeLog function with int parameters only
    auto result = RPC.call("writeLog",
                           t->tm_year + 1900,  // year
                           t->tm_mon + 1,      // month
                           t->tm_mday,         // day
                           t->tm_hour,         // hour
                           t->tm_min,          // minute
                           t->tm_sec,          // second
                           (int)(millis() / 1000),  // uptime
                           (int)readCpuTemp(),      // temp
                           wifiSyncCount,           // wifi syncs
                           m4PingCount,             // m4 pings
                           logEntryCount);          // log entries

    int success = result.as<int>();
    if (success == 1) {
      Serial.println("[SYSLOG] M4 wrote to SD card");
      writeSuccess = true;
      m4WriteCount++;  // Increment local count
      if (currentScreen == SCREEN_DASHBOARD) {
        updateM4Status();  // Update display with new count
      }
    } else {
      Serial.println("[SYSLOG] M4 write failed, falling back to M7");
    }
  }

  // Fallback to M7 direct write if M4 not available or failed
  if (!writeSuccess && sdCardPresent) {
    FILE* f = fopen("/sd/syslog.txt", "a");
    if (f) {
      fprintf(f, "\n=== LOG BATCH %04d-%02d-%02d %02d:%02d:%02d ===\n",
              t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
              t->tm_hour, t->tm_min, t->tm_sec);

      fprintf(f, "UPTIME: %lu seconds\n", millis() / 1000);
      fprintf(f, "TEMP: %.1fC\n", readCpuTemp());
      fprintf(f, "WIFI_SYNCS: %d\n", wifiSyncCount);
      fprintf(f, "M4_PINGS: %d\n", m4PingCount);
      fprintf(f, "LOG_ENTRIES: %d\n", logEntryCount);
      fprintf(f, "---\n");
      fprintf(f, "%s", sysLogBuffer);
      fprintf(f, "=== END BATCH ===\n");

      fclose(f);
      Serial.println("[SYSLOG] M7 wrote to SD card");
      writeSuccess = true;
    } else {
      Serial.println("[SYSLOG] Failed to open file");
    }
  }

  // Update status and graph
  if (writeSuccess) {
    logStatusOk = true;
    totalLogWrites++;
    dailyWrites++;  // Update daily stats
    updateSdActivityGraph(t->tm_min);

    // Clear buffer after successful write
    sysLogPos = 0;
    sysLogBuffer[0] = '\0';
    logEntryCount = 0;

    // Save updated daily stats to SD
    saveDailyStats();
  } else {
    logStatusOk = false;
    dailyErrors++;  // Track errors
    // Don't clear buffer - will retry next interval
    Serial.println("[SYSLOG] Write failed, will retry next interval");
  }

  // Update the LOG status display
  if (currentScreen == SCREEN_DASHBOARD) {
    updateLogStatus();
  }

  // Return LED to green (running) state
  setLedRunning();
}

void updateSdActivityGraph(int slot) {
  if (slot >= 0 && slot < GRAPH_SLOTS) {
    sdActivity[slot]++;  // Always track data
    if (currentScreen == SCREEN_DASHBOARD) {
      drawSdGraph();  // Only draw if on dashboard
    }
  }
}

// === M4 CORE COMMUNICATION ===
bool pingM4() {
  Serial.println("[M4] Pinging M4 core...");
  auto result = RPC.call("ping");
  int response = result.as<int>();

  if (response == 1) {
    m4CoreOk = true;
    m4PingCount++;

    // Get M4 SD write count
    auto writeResult = RPC.call("getSdWrites");
    m4WriteCount = writeResult.as<int>();

    Serial.print("[M4] M4 responded OK, writes: ");
    Serial.println(m4WriteCount);
    addSysLog("M4 heartbeat OK");
    return true;
  } else {
    m4CoreOk = false;
    Serial.println("[M4] M4 not responding");
    addSysLog("M4 heartbeat FAILED");
    return false;
  }
}

void updateM4Status() {
  int row2Y = 48;
  int col1 = 5;
  int maxL = 10;

  // Clear the M4 value area
  int clearX = col1 + 6*2 + textWidth("M4:", 2);
  fillRect(clearX, row2Y, 80, 14, BASE);

  if (m4CoreOk) {
    // Show "OK x5" format with SD write count
    char m4Str[12];
    snprintf(m4Str, sizeof(m4Str), "OK x%d", m4WriteCount);
    drawLabelValue(col1, row2Y, "M4:", m4Str, GREEN, 2, maxL);
  } else {
    drawLabelValue(col1, row2Y, "M4:", "ERR", RED, 2, maxL);
  }
}


// SD Write activity graph - Compact single line: [SD:------#----]
void drawSdGraph() {
  int startY = 122;  // Below WiFi graph, moved up to not clip uptime
  int barX = 5;
  int charW = 12;  // Size 2 font width
  int graphChars = 18;

  // Get current LOCAL minute for position marker (must match how we store activity)
  time_t now = getLocalTime();
  struct tm* t = localtime(&now);
  int currentMin = t->tm_min;
  int markerPos = (currentMin * graphChars) / 60;

  // Build current graph string and count total writes
  char currentGraph[20];
  int totalWrites = 0;
  for (int i = 0; i < graphChars; i++) {
    int minStart = (i * 60) / graphChars;
    int minEnd = ((i + 1) * 60) / graphChars - 1;

    bool hasActivity = false;
    for (int m = minStart; m <= minEnd && m < GRAPH_SLOTS; m++) {
      if (sdActivity[m] > 0) {
        hasActivity = true;
        totalWrites += sdActivity[m];
      }
    }
    currentGraph[i] = hasActivity ? '#' : '-';
  }
  currentGraph[graphChars] = '\0';

  // Draw static parts only once
  if (!sdGraphInitialized) {
    drawText(barX, startY, "[SD:", WHITE, BASE, 2);
    int bracketX = barX + (4 + graphChars) * charW;
    drawText(bracketX, startY, "]", WHITE, BASE, 2);

    // Time labels below graph
    int labelY = startY + 16;
    drawText(barX + (4 * charW), labelY, "0", WHITE, BASE, 1);
    drawText(barX + (4 + graphChars/2) * charW - 6, labelY, "30", WHITE, BASE, 1);
    drawText(barX + (4 + graphChars) * charW - 18, labelY, "60m", WHITE, BASE, 1);

    sdGraphInitialized = true;
  }

  // Redraw graph chars that changed OR marker position changed
  int charX = barX + (4 * charW);
  for (int i = 0; i < graphChars; i++) {
    bool needsRedraw = (currentGraph[i] != lastSdGraph[i]);
    bool isCurrentMarker = (i == markerPos);
    bool wasMarker = (i == lastSdMarkerPos);

    // Redraw if content changed, or marker moved to/from this position
    if (needsRedraw || isCurrentMarker || wasMarker) {
      int minStart = (i * 60) / graphChars;
      int minEnd = ((i + 1) * 60) / graphChars - 1;

      int maxAct = 0;
      for (int m = minStart; m <= minEnd && m < GRAPH_SLOTS; m++) {
        if (sdActivity[m] > maxAct) maxAct = sdActivity[m];
      }

      char c[2] = {currentGraph[i], '\0'};
      uint16_t color;
      if (currentGraph[i] == '#') {
        color = (maxAct >= 2) ? 0x001F : BLUE;
      } else if (isCurrentMarker) {
        color = WHITE;  // Current position marker
      } else {
        color = SURFACE0;
      }

      // Clear just this character area and redraw
      fillRect(charX, startY, charW, 16, BASE);
      drawText(charX, startY, c, color, BASE, 2);
    }
    charX += charW;
  }
  strcpy(lastSdGraph, currentGraph);
  lastSdMarkerPos = markerPos;

  // Only redraw count if changed
  if (totalWrites != lastSdWriteCount) {
    int countX = barX + (4 + graphChars + 1) * charW + 4;
    fillRect(countX, startY, 50, 16, BASE);  // Clear count area (wider for 2+ digits)
    char countStr[8];
    snprintf(countStr, sizeof(countStr), "x%d", totalWrites);
    drawText(countX, startY, countStr, BLUE, BASE, 2);
    lastSdWriteCount = totalWrites;
  }
}

void drawUptime() {
  unsigned long uptimeMs = millis();
  unsigned long uptimeSec = uptimeMs / 1000;
  unsigned long uptimeMin = uptimeSec / 60;
  unsigned long uptimeHrs = uptimeMin / 60;
  unsigned long mins = uptimeMin % 60;

  char uptimeStr[16];
  snprintf(uptimeStr, sizeof(uptimeStr), "%luh%02lum", uptimeHrs, mins);

  // Position at bottom right
  int y = 152;
  int totalW = textWidth("[UP:", 2) + textWidth(uptimeStr, 2) + textWidth("]", 2);
  int x = W - totalW - 5;

  // Clear and redraw
  fillRect(x - 5, y, W - x + 5, 16, BASE);
  drawText(x, y, "[UP:", WHITE, BASE, 2);
  drawText(x + textWidth("[UP:", 2), y, uptimeStr, CYAN, BASE, 2);
  drawText(x + textWidth("[UP:", 2) + textWidth(uptimeStr, 2), y, "]", WHITE, BASE, 2);
}

// Last sync time display - bottom left
void updateLastSyncDisplay() {
  int y = 152;
  int x = 5;

  // Clear the area first
  fillRect(x, y, 120, 16, BASE);

  char syncStr[12];
  if (lastSyncHour >= 0 && lastSyncMinute >= 0) {
    // Format as 12-hour time
    int h = lastSyncHour % 12;
    if (h == 0) h = 12;
    const char* ampm = (lastSyncHour >= 12) ? "PM" : "AM";
    snprintf(syncStr, sizeof(syncStr), "%d:%02d%s", h, lastSyncMinute, ampm);
    drawText(x, y, "[SYNC:", WHITE, BASE, 2);
    drawText(x + textWidth("[SYNC:", 2), y, syncStr, GREEN, BASE, 2);
    drawText(x + textWidth("[SYNC:", 2) + textWidth(syncStr, 2), y, "]", WHITE, BASE, 2);
  } else {
    drawText(x, y, "[SYNC:", WHITE, BASE, 2);
    drawText(x + textWidth("[SYNC:", 2), y, "--", SUBTEXT0, BASE, 2);
    drawText(x + textWidth("[SYNC:", 2) + textWidth("--", 2), y, "]", WHITE, BASE, 2);
  }
}

// USB status text - bottom left, only on menu screen
// Shows [USB: *] with * in green when connected, red when not
void drawUsbStatus() {
  int x = 5;
  int y = 154;

  // Clear area
  fillRect(x, y, 75, 14, BASE);

  uint16_t statusColor = usbConnected ? GREEN : RED;

  drawText(x, y, "[USB:", WHITE, BASE, 2);
  int afterLabel = x + textWidth("[USB:", 2);
  drawText(afterLabel, y, "*", statusColor, BASE, 2);
  drawText(afterLabel + textWidth("*", 2), y, "]", WHITE, BASE, 2);
}

// Check and update USB connection state
void updateUsbConnection() {
  bool wasConnected = usbConnected;

  // Consider connected if we received a command within the last USB_TIMEOUT ms
  usbConnected = (lastSerialCommand > 0 && (millis() - lastSerialCommand) < USB_TIMEOUT);

  // Redraw if state changed - only on menu screen
  if (wasConnected != usbConnected) {
    if (currentScreen == SCREEN_MENU) {
      drawUsbStatus();
    }
  }
}

// === DAILY/WEEKLY/MONTHLY STATS ===
void checkDailyStatsReset() {
  time_t now = getLocalTime();
  struct tm* t = localtime(&now);

  // Check for new day
  if (lastStatsDay != t->tm_mday && lastStatsDay != -1) {
    Serial.println("[STATS] New day - resetting daily stats");
    addSysLog("Daily stats reset");

    // Log previous day's stats before reset
    char statsMsg[80];
    snprintf(statsMsg, sizeof(statsMsg), "Yesterday: syncs=%d writes=%d errs=%d temp=%d-%dC",
             dailySyncs, dailyWrites, dailyErrors, dailyMinTemp, dailyMaxTemp);
    addSysLog(statsMsg);

    // Add daily to weekly/monthly before reset
    weeklySyncs += dailySyncs;
    weeklyWrites += dailyWrites;
    weeklyErrors += dailyErrors;
    monthlySyncs += dailySyncs;
    monthlyWrites += dailyWrites;
    monthlyErrors += dailyErrors;

    dailySyncs = 0;
    dailyWrites = 0;
    dailyErrors = 0;
    dailyMaxTemp = 0;
    dailyMinTemp = 100;

    saveDailyStats();
  }
  lastStatsDay = t->tm_mday;

  // Check for new week (Sunday = 0)
  int weekNum = (t->tm_yday / 7);
  if (lastStatsWeek != weekNum && lastStatsWeek != -1 && t->tm_wday == 0) {
    Serial.println("[STATS] New week - resetting weekly stats");
    char statsMsg[64];
    snprintf(statsMsg, sizeof(statsMsg), "Last week: syncs=%d writes=%d errs=%d",
             weeklySyncs, weeklyWrites, weeklyErrors);
    addSysLog(statsMsg);

    weeklySyncs = 0;
    weeklyWrites = 0;
    weeklyErrors = 0;
    saveWeeklyMonthlyStats();
  }
  lastStatsWeek = weekNum;

  // Check for new month
  if (lastStatsMonth != t->tm_mon && lastStatsMonth != -1) {
    Serial.println("[STATS] New month - resetting monthly stats");
    char statsMsg[64];
    snprintf(statsMsg, sizeof(statsMsg), "Last month: syncs=%d writes=%d errs=%d",
             monthlySyncs, monthlyWrites, monthlyErrors);
    addSysLog(statsMsg);

    monthlySyncs = 0;
    monthlyWrites = 0;
    monthlyErrors = 0;
    saveWeeklyMonthlyStats();
  }
  lastStatsMonth = t->tm_mon;
}

void updateDailyTemp() {
  int temp = (int)readCpuTemp();
  if (temp > dailyMaxTemp) dailyMaxTemp = temp;
  if (temp < dailyMinTemp && temp > 0) dailyMinTemp = temp;
}

// Save daily stats to SD card (survives reboot)
void saveDailyStats() {
  if (!sdCardPresent) return;

  FILE* f = fopen("/sd/daily_stats.txt", "w");
  if (f) {
    fprintf(f, "DAY=%d\n", lastStatsDay);
    fprintf(f, "SYNCS=%d\n", dailySyncs);
    fprintf(f, "WRITES=%d\n", dailyWrites);
    fprintf(f, "ERRORS=%d\n", dailyErrors);
    fprintf(f, "MAXTEMP=%d\n", dailyMaxTemp);
    fprintf(f, "MINTEMP=%d\n", dailyMinTemp);
    fclose(f);
    Serial.println("[STATS] Daily stats saved to SD");
  }
}

// Load daily stats from SD card (on boot)
void loadDailyStats() {
  if (!sdCardPresent) return;

  FILE* f = fopen("/sd/daily_stats.txt", "r");
  if (!f) {
    Serial.println("[STATS] No saved daily stats found");
    return;
  }

  char line[32];
  int savedDay = -1;

  while (fgets(line, sizeof(line), f)) {
    int value;
    if (sscanf(line, "DAY=%d", &value) == 1) savedDay = value;
    else if (sscanf(line, "SYNCS=%d", &value) == 1) dailySyncs = value;
    else if (sscanf(line, "WRITES=%d", &value) == 1) dailyWrites = value;
    else if (sscanf(line, "ERRORS=%d", &value) == 1) dailyErrors = value;
    else if (sscanf(line, "MAXTEMP=%d", &value) == 1) dailyMaxTemp = value;
    else if (sscanf(line, "MINTEMP=%d", &value) == 1) dailyMinTemp = value;
  }
  fclose(f);

  // Check if saved stats are from today
  time_t now = getLocalTime();
  struct tm* t = localtime(&now);

  if (savedDay == t->tm_mday) {
    lastStatsDay = savedDay;
    Serial.print("[STATS] Restored daily stats: syncs=");
    Serial.print(dailySyncs);
    Serial.print(" writes=");
    Serial.print(dailyWrites);
    Serial.print(" errors=");
    Serial.println(dailyErrors);
  } else {
    // Stats are from yesterday, reset them
    Serial.println("[STATS] Saved stats from different day, starting fresh");
    dailySyncs = 0;
    dailyWrites = 0;
    dailyErrors = 0;
    dailyMaxTemp = 0;
    dailyMinTemp = 100;
    lastStatsDay = t->tm_mday;
  }

  // Also load weekly/monthly stats
  loadWeeklyMonthlyStats();
}

void saveWeeklyMonthlyStats() {
  if (!sdCardPresent) return;

  FILE* f = fopen("/sd/stats_wm.txt", "w");
  if (f) {
    time_t now = getLocalTime();
    struct tm* t = localtime(&now);
    fprintf(f, "WEEK=%d\n", t->tm_yday / 7);
    fprintf(f, "MONTH=%d\n", t->tm_mon);
    fprintf(f, "WSYNCS=%d\n", weeklySyncs);
    fprintf(f, "WWRITES=%d\n", weeklyWrites);
    fprintf(f, "WERRORS=%d\n", weeklyErrors);
    fprintf(f, "MSYNCS=%d\n", monthlySyncs);
    fprintf(f, "MWRITES=%d\n", monthlyWrites);
    fprintf(f, "MERRORS=%d\n", monthlyErrors);
    fclose(f);
    Serial.println("[STATS] Weekly/monthly stats saved");
  }
}

void loadWeeklyMonthlyStats() {
  if (!sdCardPresent) return;

  FILE* f = fopen("/sd/stats_wm.txt", "r");
  if (!f) return;

  time_t now = getLocalTime();
  struct tm* t = localtime(&now);
  int currentWeek = t->tm_yday / 7;
  int savedWeek = -1, savedMonth = -1;

  char line[32];
  while (fgets(line, sizeof(line), f)) {
    int value;
    if (sscanf(line, "WEEK=%d", &value) == 1) savedWeek = value;
    else if (sscanf(line, "MONTH=%d", &value) == 1) savedMonth = value;
    else if (sscanf(line, "WSYNCS=%d", &value) == 1) weeklySyncs = value;
    else if (sscanf(line, "WWRITES=%d", &value) == 1) weeklyWrites = value;
    else if (sscanf(line, "WERRORS=%d", &value) == 1) weeklyErrors = value;
    else if (sscanf(line, "MSYNCS=%d", &value) == 1) monthlySyncs = value;
    else if (sscanf(line, "MWRITES=%d", &value) == 1) monthlyWrites = value;
    else if (sscanf(line, "MERRORS=%d", &value) == 1) monthlyErrors = value;
  }
  fclose(f);

  // Reset if week/month changed
  if (savedWeek != currentWeek) {
    weeklySyncs = 0; weeklyWrites = 0; weeklyErrors = 0;
  }
  if (savedMonth != t->tm_mon) {
    monthlySyncs = 0; monthlyWrites = 0; monthlyErrors = 0;
  }

  lastStatsWeek = currentWeek;
  lastStatsMonth = t->tm_mon;

  Serial.print("[STATS] Weekly: s="); Serial.print(weeklySyncs);
  Serial.print(" w="); Serial.print(weeklyWrites);
  Serial.print(" Monthly: s="); Serial.print(monthlySyncs);
  Serial.print(" w="); Serial.println(monthlyWrites);
}

// === REBOOT ===
void performReboot() {
  Serial.println("[SYSTEM] Rebooting in 2 seconds...");
  addSysLog("System reboot requested");

  // Flash red LED to indicate reboot
  setLedError();
  delay(500);
  setLedStatus(0, 0, 0);
  delay(500);
  setLedError();
  delay(500);
  setLedStatus(0, 0, 0);
  delay(500);

  // Perform software reset
  NVIC_SystemReset();
}

// === RTC / TIME ===
// Track time using millis() since hardware RTC may not tick
unsigned long bootMillis = 0;
time_t bootTime = 0;

// Get time using millis() offset from boot time (software RTC fallback)
time_t getSoftwareTime() {
  unsigned long elapsed = (millis() - bootMillis) / 1000;
  return bootTime + elapsed;
}

time_t getLocalTime() {
  // Use software time (millis-based) - it's synced to RTC at boot
  time_t utc = getSoftwareTime();
  int offset = utcOffsetHours * 3600;
  if (dstEnabled) {
    struct tm* t = gmtime(&utc);
    int month = t->tm_mon + 1;
    int day = t->tm_mday;
    int dow = t->tm_wday;
    int hour = t->tm_hour;
    bool isDST = false;
    if (month > 3 && month < 11) isDST = true;
    else if (month == 3) {
      int secondSun = 14 - ((1 + (utc / 86400) - day + dow) % 7);
      if (day > secondSun || (day == secondSun && hour >= 2)) isDST = true;
    } else if (month == 11) {
      int firstSun = 7 - ((1 + (utc / 86400) - day + dow) % 7);
      if (day < firstSun || (day == firstSun && hour < 1)) isDST = true;
    }
    if (isDST) offset += 3600;
  }
  return utc + offset;
}

// === NTP ===
void sendNTPpacket() {
  memset(packetBuffer, 0, NTP_PACKET_SIZE);
  packetBuffer[0] = 0b11100011;
  packetBuffer[1] = 0;
  packetBuffer[2] = 6;
  packetBuffer[3] = 0xEC;
  packetBuffer[12] = 49;
  packetBuffer[13] = 0x4E;
  packetBuffer[14] = 49;
  packetBuffer[15] = 52;
  udp.beginPacket(ntpServer, 123);
  udp.write(packetBuffer, NTP_PACKET_SIZE);
  udp.endPacket();
}

// Track if we're still in boot mode
bool bootMode = true;

// WiFi sync runs in a separate thread to avoid blocking
Thread* wifiSyncThread = nullptr;
volatile bool wifiThreadRunning = false;
volatile bool wifiSyncSuccess = false;
volatile unsigned long wifiSyncEpoch = 0;

// WiFi sync thread function
void wifiSyncThreadFunc() {
  Serial.println("[WIFI-THREAD] Starting sync...");

  bool success = false;

  for (int attempt = 1; attempt <= 3; attempt++) {
    Serial.print("[WIFI-THREAD] Attempt ");
    Serial.println(attempt);

    // Clean disconnect before each attempt
    WiFi.disconnect();
    ThisThread::sleep_for(200ms);

    int wifiStatus = WiFi.begin(SECRET_SSID, SECRET_PASS);
    Serial.print("[WIFI-THREAD] WiFi.begin returned: ");
    Serial.println(wifiStatus);

    int timeout = 0;
    while (WiFi.status() != WL_CONNECTED && timeout < 20) {
      ThisThread::sleep_for(500ms);
      timeout++;
      Serial.print(".");
    }
    Serial.println();

    Serial.print("[WIFI-THREAD] WiFi status: ");
    Serial.println(WiFi.status());

    if (WiFi.status() == WL_CONNECTED) {
      wifiConnected = true;
      Serial.println("[WIFI-THREAD] Connected!");

      // Capture last octet of IP address
      IPAddress ip = WiFi.localIP();
      lastIpOctet = ip[3];
      Serial.print("[WIFI-THREAD] IP: ");
      Serial.println(ip);

      // NTP request
      udp.begin(localPort);
      sendNTPpacket();
      ThisThread::sleep_for(1500ms);

      if (udp.parsePacket()) {
        udp.read(packetBuffer, NTP_PACKET_SIZE);
        unsigned long hi = word(packetBuffer[40], packetBuffer[41]);
        unsigned long lo = word(packetBuffer[42], packetBuffer[43]);
        wifiSyncEpoch = (hi << 16 | lo) - 2208988800UL;
        udp.stop();

        Serial.print("[WIFI-THREAD] NTP epoch: ");
        Serial.println(wifiSyncEpoch);

        success = true;
        wifiSyncSuccess = true;
      } else {
        Serial.println("[WIFI-THREAD] NTP timeout");
        udp.stop();
      }

      WiFi.disconnect();
      WiFi.end();
      wifiConnected = false;
      break;
    }

    Serial.println("[WIFI-THREAD] Connection failed, retrying...");
    WiFi.disconnect();
    WiFi.end();
    ThisThread::sleep_for(1000ms);
  }

  // Final cleanup
  WiFi.disconnect();
  WiFi.end();
  wifiConnected = false;

  wifiThreadRunning = false;
  Serial.println("[WIFI-THREAD] Done");
}

// Start WiFi sync in background thread
void startWifiSync() {
  if (wifiThreadRunning) return;  // Already running

  addSysLog("WiFi sync starting");

  // Clean up previous thread if exists
  if (wifiSyncThread != nullptr) {
    delete wifiSyncThread;
    wifiSyncThread = nullptr;
  }

  // Reset WiFi module before starting (ensure clean state)
  WiFi.disconnect();
  WiFi.end();
  delay(100);  // Brief delay for WiFi module to reset

  wifiSyncing = true;
  wifiSyncSuccess = false;
  wifiThreadRunning = true;
  wifiSyncStartTime = millis();  // Record start time for timeout

  setLedSyncing();  // Yellow LED during sync
  if (currentScreen == SCREEN_DASHBOARD) {
    updateWifiStatus();
  }

  // Create and start a new thread
  wifiSyncThread = new Thread();
  wifiSyncThread->start(wifiSyncThreadFunc);
}

// Check if WiFi sync thread completed (call from loop)
void processWifiSync() {
  if (!wifiSyncing) return;

  // Check for timeout - force end if stuck
  if (millis() - wifiSyncStartTime > WIFI_SYNC_TIMEOUT) {
    Serial.println("[WIFI] Sync timeout - forcing end");
    addSysLog("WiFi sync timeout");
    wifiThreadRunning = false;
    wifiSyncSuccess = false;
    if (wifiSyncThread != nullptr) {
      wifiSyncThread->terminate();
    }
  }

  // Check if thread finished
  if (!wifiThreadRunning) {
    // Thread completed - process results
    if (wifiSyncSuccess) {
      // Update time from the epoch we got
      bootTime = wifiSyncEpoch;
      bootMillis = millis();
      set_time(wifiSyncEpoch);

      wifiSynced = true;

      // On first successful sync, try to recover graph and daily stats from SD
      if (!bootRecoveryDone) {
        bootRecoveryDone = true;
        recoverGraphFromLog();
        loadDailyStats();  // Restore daily stats from SD
      }

      // Get LOCAL time for graph and display
      time_t localNow = getLocalTime();
      struct tm* lt = localtime(&localNow);

      // ALWAYS update lastGraphHour after time sync to prevent checkGraphReset from clearing
      // Use LOCAL hour, not UTC
      lastGraphHour = lt->tm_hour;

      wifiSyncCount++;
      dailySyncs++;  // Update daily stats
      lastSyncHour = lt->tm_hour;
      lastSyncMinute = lt->tm_min;

      // Update activity graph with current LOCAL minute slot
      currentGraphSlot = lt->tm_min;
      updateActivityGraph(currentGraphSlot);  // Data always updated, display check inside function

      // Update displays only if on dashboard
      if (currentScreen == SCREEN_DASHBOARD) {
        updateIpDisplay();
        updateLastSyncDisplay();
      }

      addSysLog("WiFi sync success - time updated");
      wifiFailCount = 0;  // Reset failure counter
      wifiSyncInterval = wifiSyncIntervalConfig;  // Back to user-configured interval

      // Save updated daily stats to SD
      saveDailyStats();
    } else {
      wifiFailCount++;
      addSysLog("WiFi sync failed");

      // On failure, retry sooner (2 min instead of configured interval)
      if (wifiFailCount <= 3) {
        wifiSyncInterval = WIFI_SYNC_INTERVAL_RETRY;
        Serial.print("[WIFI] Retry scheduled in ");
        Serial.print(WIFI_SYNC_INTERVAL_RETRY / 1000);
        Serial.println(" seconds");
      } else {
        // After 3 failures, go back to user-configured interval
        wifiSyncInterval = wifiSyncIntervalConfig;
        Serial.println("[WIFI] Too many failures, backing off to configured interval");
      }
    }

    wifiSyncing = false;
    wifiConnected = false;
    wifiThreadRunning = false;  // Ensure this is reset
    setLedRunning();  // Back to green
    if (currentScreen == SCREEN_DASHBOARD) {
      updateWifiStatus();
    }
    // Note: Don't call drawActivityGraph() here - it's already updated in updateActivityGraph()
    // Calling it again causes flicker

    // Clean up thread (will be recreated on next sync)
    if (wifiSyncThread != nullptr) {
      wifiSyncThread->terminate();
      delete wifiSyncThread;
      wifiSyncThread = nullptr;
    }

    Serial.print("[WIFI] Sync complete, next sync in ");
    Serial.print(wifiSyncInterval / 1000);
    Serial.println(" seconds");
  }
}

// === CLOCK DISPLAY ===
// Layout: N1LABS          2/1      10:00AM
bool headerDrawn = false;
char lastTimeStr[12] = "";
int lastTimeX = 0;

void drawClockFace() {
  time_t now = getLocalTime();
  struct tm* lt = localtime(&now);

  int y = 2;  // Top row - start near top

  // Only draw static elements once (except N1 which animates)
  if (!headerDrawn) {
    // Clear header area
    fillRect(0, 0, W, 22, BASE);

    // LABS in white (static)
    drawText(5 + textWidth("N1", 2), y, "LABS", WHITE, BASE, 2);

    // Date in middle (e.g., "2/1")
    char dateStr[10];
    snprintf(dateStr, sizeof(dateStr), "%d/%d", lt->tm_mon + 1, lt->tm_mday);
    int dateX = (W - textWidth(dateStr, 2)) / 2;
    drawText(dateX, y, dateStr, WHITE, BASE, 2);

    headerDrawn = true;
    lastN1Update = 0;  // Force initial N1 draw
  }

  // N1 breathing color animation - update every 2 seconds
  if (millis() - lastN1Update >= N1_CYCLE_MS) {
    lastN1Update = millis();
    uint16_t n1Color = n1Colors[n1ColorIndex];
    drawText(5, y, "N1", n1Color, BASE, 2);
    n1ColorIndex = (n1ColorIndex + 1) % n1ColorCount;
  }

  // Time on right (e.g., "10:00:30AM")
  int h = lt->tm_hour % 12;
  if (h == 0) h = 12;
  const char* ampm = (lt->tm_hour >= 12) ? "PM" : "AM";
  char timeStr[12];
  snprintf(timeStr, sizeof(timeStr), "%d:%02d:%02d%s", h, lt->tm_min, lt->tm_sec, ampm);

  // Only redraw if time string changed
  if (strcmp(timeStr, lastTimeStr) != 0) {
    int timeW = textWidth(timeStr, 2);
    int timeX = W - timeW - 5;

    // Clear old time area if position changed
    if (lastTimeX != 0 && lastTimeX != timeX) {
      fillRect(lastTimeX - 2, y, W - lastTimeX + 2, 14, BASE);
    }

    // Draw time directly over old (background color in font handles clearing)
    drawText(timeX, y, timeStr, TEXT, BASE, 2);

    // Update minute bar
    drawMinuteBar(lt->tm_min, timeX, timeW);

    strcpy(lastTimeStr, timeStr);
    lastTimeX = timeX;
  }
}

// === MAIN ===
void setup() {
  Serial.begin(115200);
  delay(500);

  // Initialize RPC for M4 communication
  RPC.begin();

  // Initialize LEDs (active LOW, so start all OFF)
  ledRed = 1;
  ledGreen = 1;
  ledBlue = 1;

  Serial.println("========================================");
  Serial.println("  N1LABS Core - Portenta H7 (M7)");
  Serial.println("  Firmware v1.0");
  Serial.println("========================================");
  Serial.println();

  // Initialize display first (needed for boot screen)
  initDisplay();
  drawBootScreen();
  delay(300);

  // Boot sequence with progress updates
  updateBootProgress(10, "Initializing RTC...");
  delay(200);
  bool rtcOk = initRTCSystem();
  updateBootProgress(30, rtcOk ? "RTC OK" : "RTC FAILED");
  delay(300);

  updateBootProgress(40, "Initializing SD card...");
  delay(200);
  bool sdOk = initSDCardSystem();
  if (sdOk) {
    loadConfig();  // Load saved configuration from SD
    loadTodos();   // Load saved todos from SD
  }
  updateBootProgress(60, sdOk ? "SD card OK" : "SD card not found");
  delay(300);

  updateBootProgress(70, "Initializing sensors...");
  delay(200);
  bool tempOk = initTempSensorSystem();
  updateBootProgress(85, tempOk ? "Sensors OK" : "Sensor warning");
  delay(300);

  updateBootProgress(95, "Starting watchdog...");
  delay(200);
  bool wdtOk = initWatchdog();
  updateBootProgress(100, "Ready!");
  delay(400);

  // Summary
  Serial.println();
  Serial.println("========================================");
  Serial.println("  Boot Summary:");
  Serial.print("  - RTC:    "); Serial.println(rtcOk ? "OK" : "FAILED");
  Serial.print("  - SD:     "); Serial.println(sdOk ? "OK" : "NOT FOUND");
  Serial.print("  - TEMP:   "); Serial.println(tempOk ? "OK" : "FAILED");
  Serial.print("  - WDT:    "); Serial.println(wdtOk ? "OK" : "DISABLED");
  Serial.println("========================================");
  Serial.println();

  // Switch to menu screen (default on boot)
  bootMode = false;
  fillScreen(BASE);
  drawClockFace();
  currentScreen = SCREEN_MENU;
  menuScreenDrawn = false;
  lastMenuSelection = -1;
  drawMenuScreen();

  // Set LED to running (green)
  setLedRunning();

  Serial.println("[MAIN] Menu screen active");
  addSysLog("System boot complete");

  // Do first WiFi sync immediately after dashboard shows (non-blocking)
  // WiFi status will show "SYNC" during this
  Serial.println("[MAIN] Starting initial WiFi sync...");
  startWifiSync();
  lastWifiSync = millis();
  lastLogWrite = millis();  // Start log timer

  // Initial M4 ping (data only, no display update since we're on menu screen)
  Serial.println("[MAIN] Pinging M4 core...");
  delay(500);  // Give M4 time to initialize
  pingM4();
  // Don't call updateM4Status() here - we're on menu screen, not dashboard
  lastM4Ping = millis();
}

unsigned long lastRtcSync = 0;
unsigned long lastTempUpdate = 0;
unsigned long lastUptimeUpdate = 0;
unsigned long lastSecondLog = 0;
int lastDisplayedSec = -1;
bool firstTempDone = false;

void loop() {
  // Kick the watchdog to prevent auto-reboot
  kickWatchdog();

  // Get current time
  time_t now = getSoftwareTime();
  struct tm* lt = localtime(&now);

  // Only redraw clock when second changes
  if (lt->tm_sec != lastDisplayedSec) {
    lastDisplayedSec = lt->tm_sec;
    drawClockFace();  // Always update time in header

    // Update dashboard or todo screen based on mode
    // (No need to redraw every second - todo screen is static)
  }

  // Log system status every second
  if (millis() - lastSecondLog >= 1000) {
    lastSecondLog = millis();

    // Build status log entry
    char logMsg[128];
    unsigned long nextSync = (lastWifiSync + wifiSyncInterval - millis()) / 1000;
    snprintf(logMsg, sizeof(logMsg), "T=%dC UP=%lus WIFI=%s SD=%s M4=%s NEXTSYNC=%lus",
             (int)readCpuTemp(),
             millis() / 1000,
             wifiSyncing ? "SYNC" : (wifiConnected ? "ON" : "OFF"),
             sdCardPresent ? "OK" : "NO",
             m4CoreOk ? "OK" : "ERR",
             wifiSyncing ? 0 : nextSync);
    addSysLog(logMsg);
  }

  // Update temperature every 5 seconds
  if (!firstTempDone || (millis() - lastTempUpdate > 5000)) {
    lastTempUpdate = millis();
    firstTempDone = true;
    if (currentScreen == SCREEN_DASHBOARD) {
      updateTempDisplayRow2();
    }
    updateDailyTemp();  // Track min/max for daily stats
  }

  // Check for daily stats reset (at midnight)
  checkDailyStatsReset();

  // Update uptime and graphs every minute (for marker position)
  if (millis() - lastUptimeUpdate > 60000) {
    lastUptimeUpdate = millis();
    if (currentScreen == SCREEN_DASHBOARD) {
      drawUptime();
      drawActivityGraph();  // Update marker position
      drawSdGraph();        // Update marker position
    }
  }

  // Process non-blocking WiFi sync state machine
  processWifiSync();

  // Check if we need to reset the graph (new hour)
  checkGraphReset();

  // WiFi sync every 15 minutes (only start if not already syncing)
  if (!wifiThreadRunning && !wifiSyncing && millis() - lastWifiSync > wifiSyncInterval) {
    Serial.print("[WIFI] Periodic sync triggered, last sync was ");
    Serial.print((millis() - lastWifiSync) / 1000);
    Serial.println(" seconds ago");
    addSysLog("Starting periodic WiFi sync");
    startWifiSync();
    lastWifiSync = millis();
  }

  // Write logs to SD every 15 minutes (via M4 if available)
  if (millis() - lastLogWrite > LOG_INTERVAL) {
    lastLogWrite = millis();
    writeSysLogToSD();
  }

  // Ping M4 every 5 minutes
  if (millis() - lastM4Ping > M4_PING_INTERVAL) {
    lastM4Ping = millis();
    pingM4();
    if (currentScreen == SCREEN_DASHBOARD) {
      updateM4Status();
    }
  }

  // Save time to hardware RTC every 30 seconds
  if (millis() - lastRtcSync > 30000) {
    lastRtcSync = millis();
    set_time(now);
  }

  // Process serial commands from web dashboard
  processSerialCommands();

  // Update USB connection state (check every loop)
  updateUsbConnection();

  // Short delay - keep responsive for WiFi state machine
  delay(10);
}

// === SERIAL COMMAND HANDLER FOR WEB DASHBOARD ===
char serialCmdBuffer[64];
int serialCmdPos = 0;

void processSerialCommands() {
  while (Serial.available()) {
    char c = Serial.read();

    if (c == '\n' || c == '\r') {
      if (serialCmdPos > 0) {
        serialCmdBuffer[serialCmdPos] = '\0';
        handleSerialCommand(serialCmdBuffer);
        serialCmdPos = 0;
      }
    } else if (serialCmdPos < sizeof(serialCmdBuffer) - 1) {
      serialCmdBuffer[serialCmdPos++] = c;
    }
  }
}

void handleSerialCommand(const char* cmd) {
  // Debug: echo received command
  Serial.print("RECV:");
  Serial.println(cmd);

  // Track USB connection - browser is actively communicating
  lastSerialCommand = millis();

  if (strcmp(cmd, "CMD:STATUS") == 0) {
    sendStatusToSerial();
  }
  else if (strcmp(cmd, "CMD:WIFI_SYNC") == 0) {
    if (!wifiThreadRunning) {
      startWifiSync();
      lastWifiSync = millis();
      Serial.println("NOTIFY:WiFi sync started");
    } else {
      Serial.println("NOTIFY:WiFi sync already in progress");
    }
  }
  else if (strcmp(cmd, "CMD:LOG_WRITE") == 0) {
    writeSysLogToSD();
    Serial.println("NOTIFY:Log write triggered");
  }
  else if (strcmp(cmd, "CMD:M4_PING") == 0) {
    pingM4();
    if (currentScreen == SCREEN_DASHBOARD) {
      updateM4Status();
    }
    Serial.println(m4CoreOk ? "NOTIFY:M4 responded OK" : "NOTIFY:M4 not responding");
  }
  else if (strcmp(cmd, "CMD:GRAPH_RESET") == 0) {
    memset(wifiActivity, 0, sizeof(wifiActivity));
    memset(sdActivity, 0, sizeof(sdActivity));
    wifiSyncCount = 0;
    totalLogWrites = 0;  // Also reset SD write count
    resetGraphDisplayState();
    if (currentScreen == SCREEN_DASHBOARD) {
      drawActivityGraph();
      drawSdGraph();
    }
    sendGraphToSerial();  // Send cleared graph data to browser
    sendStatusToSerial(); // Send updated status with reset counts (WS=x0, SDWR=x0)
    Serial.println("NOTIFY:Graphs reset");
  }
  else if (strcmp(cmd, "CMD:LED_GREEN") == 0) {
    setLedRunning();
    Serial.println("LED:GREEN");
  }
  else if (strcmp(cmd, "CMD:LED_BLUE") == 0) {
    setLedWriting();
    Serial.println("LED:BLUE");
  }
  else if (strcmp(cmd, "CMD:LED_YELLOW") == 0) {
    setLedSyncing();
    Serial.println("LED:YELLOW");
  }
  else if (strcmp(cmd, "CMD:REBOOT") == 0) {
    Serial.println("NOTIFY:Rebooting in 2 seconds...");
    performReboot();
  }
  else if (strcmp(cmd, "CMD:GET_CONFIG") == 0) {
    sendConfigToSerial();
  }
  else if (strncmp(cmd, "CMD:SET_INTERVAL=", 17) == 0) {
    int minutes = atoi(cmd + 17);
    if (minutes >= 1 && minutes <= 60) {
      wifiSyncIntervalConfig = minutes * 60 * 1000UL;  // Save user config
      wifiSyncInterval = wifiSyncIntervalConfig;       // Apply immediately
      Serial.print("NOTIFY:Sync interval set to ");
      Serial.print(minutes);
      Serial.println(" minutes");
      saveConfig();
    } else {
      Serial.println("NOTIFY:Invalid interval (1-60 minutes)");
    }
  }
  else if (strncmp(cmd, "CMD:SET_TIMEZONE=", 17) == 0) {
    int tz = atoi(cmd + 17);
    if (tz >= -12 && tz <= 14) {
      utcOffsetHours = tz;
      Serial.print("NOTIFY:Timezone set to UTC");
      Serial.println(tz >= 0 ? "+" : "");
      Serial.println(tz);
      saveConfig();
    } else {
      Serial.println("NOTIFY:Invalid timezone (-12 to +14)");
    }
  }
  else if (strcmp(cmd, "CMD:DST_ON") == 0) {
    dstEnabled = true;
    Serial.println("NOTIFY:DST enabled");
    saveConfig();
  }
  else if (strcmp(cmd, "CMD:DST_OFF") == 0) {
    dstEnabled = false;
    Serial.println("NOTIFY:DST disabled");
    saveConfig();
  }
  else if (strcmp(cmd, "CMD:READ_LOG") == 0) {
    sendLogToSerial();
  }
  // Todo commands
  else if (strcmp(cmd, "CMD:GET_TODOS") == 0) {
    sendTodosToSerial();
  }
  else if (strncmp(cmd, "CMD:ADD_TODO=", 13) == 0) {
    const char* todoText = cmd + 13;
    int idx = addTodo(todoText);
    if (idx >= 0) {
      Serial.print("NOTIFY:Todo added (#");
      Serial.print(idx);
      Serial.println(")");
      if (showTodoScreen) drawTodoScreen();
      sendTodosToSerial();
    } else {
      Serial.println("NOTIFY:Todo list full!");
    }
  }
  else if (strncmp(cmd, "CMD:TOGGLE_TODO=", 16) == 0) {
    int idx = atoi(cmd + 16);
    if (toggleTodo(idx)) {
      Serial.print("NOTIFY:Todo #");
      Serial.print(idx);
      Serial.println(" toggled");
      if (showTodoScreen) drawTodoScreen();
      sendTodosToSerial();
    } else {
      Serial.println("NOTIFY:Invalid todo index");
    }
  }
  else if (strncmp(cmd, "CMD:DELETE_TODO=", 16) == 0) {
    int idx = atoi(cmd + 16);
    if (deleteTodo(idx)) {
      Serial.print("NOTIFY:Todo #");
      Serial.print(idx);
      Serial.println(" deleted");
      if (showTodoScreen) drawTodoScreen();
      sendTodosToSerial();
    } else {
      Serial.println("NOTIFY:Invalid todo index");
    }
  }
  else if (strcmp(cmd, "CMD:SHOW_TODO") == 0) {
    currentScreen = SCREEN_TODO;
    showTodoScreen = true;
    drawTodoScreen();
    Serial.println("NOTIFY:Todo screen shown");
  }
  else if (strcmp(cmd, "CMD:SHOW_DASHBOARD") == 0) {
    currentScreen = SCREEN_DASHBOARD;
    showTodoScreen = false;
    headerDrawn = false;  // Force header redraw
    resetGraphDisplayState();  // Force full graph redraw (labels, chars, counts)
    fillScreen(BASE);
    drawClockFace();
    drawDashboard();
    Serial.println("NOTIFY:Dashboard shown");
  }
  else if (strcmp(cmd, "CMD:SHOW_MENU") == 0) {
    currentScreen = SCREEN_MENU;
    showTodoScreen = false;
    menuScreenDrawn = false;  // Force full redraw
    lastMenuSelection = -1;
    drawMenuScreen();
    Serial.println("NOTIFY:Menu shown");
    Serial.print("MENU_SEL:");
    Serial.println(menuSelection);
  }
  else if (strcmp(cmd, "CMD:MENU_UP") == 0) {
    if (currentScreen == SCREEN_MENU && !menuAnimating) {
      animateMenuScroll(-1);  // Animate up (to previous item)
      Serial.print("MENU_SEL:");
      Serial.println(menuSelection);
    }
  }
  else if (strcmp(cmd, "CMD:MENU_DOWN") == 0) {
    if (currentScreen == SCREEN_MENU && !menuAnimating) {
      animateMenuScroll(1);  // Animate down (to next item)
      Serial.print("MENU_SEL:");
      Serial.println(menuSelection);
    }
  }
  else if (strcmp(cmd, "CMD:MENU_SELECT") == 0) {
    if (currentScreen == SCREEN_MENU) {
      switch (menuSelection) {
        case 0:  // To Do
          currentScreen = SCREEN_TODO;
          showTodoScreen = true;
          drawTodoScreen();
          sendTodosToSerial();
          Serial.println("NOTIFY:Todo screen shown");
          break;
        case 1:  // Bills (placeholder)
          currentScreen = SCREEN_BILLS;
          fillRect(0, 22, W, H - 22, BASE);
          drawText(5, 27, "[Bills]", WHITE, BASE, 2);
          drawText(5, 55, "Coming soon...", SUBTEXT0, BASE, 2);
          Serial.println("NOTIFY:Bills screen shown");
          break;
        case 2:  // System
          currentScreen = SCREEN_SYSTEM;
          drawSystemScreen();
          Serial.println("NOTIFY:System screen shown");
          break;
        case 3:  // Settings (placeholder)
          currentScreen = SCREEN_SETTINGS;
          fillRect(0, 22, W, H - 22, BASE);
          drawText(5, 27, "[Settings]", WHITE, BASE, 2);
          drawText(5, 55, "Coming soon...", SUBTEXT0, BASE, 2);
          Serial.println("NOTIFY:Settings screen shown");
          break;
      }
    }
  }
  else if (strncmp(cmd, "CMD:MENU_GOTO=", 14) == 0) {
    int sel = atoi(cmd + 14);
    if (sel >= 0 && sel < MENU_ITEMS) {
      menuSelection = sel;
      // Simulate select
      switch (menuSelection) {
        case 0:  // To Do
          currentScreen = SCREEN_TODO;
          showTodoScreen = true;
          drawTodoScreen();
          sendTodosToSerial();
          break;
        case 1:  // Bills
          currentScreen = SCREEN_BILLS;
          fillRect(0, 22, W, H - 22, BASE);
          drawText(5, 27, "[Bills]", WHITE, BASE, 2);
          drawText(5, 55, "Coming soon...", SUBTEXT0, BASE, 2);
          break;
        case 2:  // System
          currentScreen = SCREEN_SYSTEM;
          drawSystemScreen();
          break;
        case 3:  // Settings
          currentScreen = SCREEN_SETTINGS;
          fillRect(0, 22, W, H - 22, BASE);
          drawText(5, 27, "[Settings]", WHITE, BASE, 2);
          drawText(5, 55, "Coming soon...", SUBTEXT0, BASE, 2);
          break;
      }
    }
  }
}

void sendConfigToSerial() {
  Serial.print("CONFIG:");
  Serial.print("INTERVAL="); Serial.print(wifiSyncIntervalConfig / 60000);
  Serial.print(",TIMEZONE="); Serial.print(utcOffsetHours);
  Serial.print(",DST="); Serial.println(dstEnabled ? "ON" : "OFF");
}

void saveConfig() {
  if (!sdCardPresent) return;

  FILE* f = fopen("/sd/config.txt", "w");
  if (f) {
    fprintf(f, "INTERVAL=%lu\n", wifiSyncIntervalConfig / 60000);
    fprintf(f, "TIMEZONE=%d\n", utcOffsetHours);
    fprintf(f, "DST=%d\n", dstEnabled ? 1 : 0);
    fclose(f);
    Serial.println("[CONFIG] Saved to SD");
  }
}

void loadConfig() {
  if (!sdCardPresent) return;

  FILE* f = fopen("/sd/config.txt", "r");
  if (!f) {
    Serial.println("[CONFIG] No config file, using defaults");
    return;
  }

  char line[32];
  while (fgets(line, sizeof(line), f)) {
    int value;
    if (sscanf(line, "INTERVAL=%d", &value) == 1) {
      if (value >= 1 && value <= 60) {
        wifiSyncIntervalConfig = value * 60 * 1000UL;
        wifiSyncInterval = wifiSyncIntervalConfig;  // Also set active interval
      }
    }
    else if (sscanf(line, "TIMEZONE=%d", &value) == 1) {
      if (value >= -12 && value <= 14) {
        utcOffsetHours = value;
      }
    }
    else if (sscanf(line, "DST=%d", &value) == 1) {
      dstEnabled = (value == 1);
    }
  }
  fclose(f);

  Serial.print("[CONFIG] Loaded: interval=");
  Serial.print(wifiSyncInterval / 60000);
  Serial.print("min, tz=");
  Serial.print(utcOffsetHours);
  Serial.print(", dst=");
  Serial.println(dstEnabled ? "ON" : "OFF");
}

void sendLogToSerial() {
  if (!sdCardPresent) {
    Serial.println("LOG:ERROR=No SD card");
    return;
  }

  FILE* f = fopen("/sd/syslog.txt", "r");
  if (!f) {
    Serial.println("LOG:ERROR=No log file");
    return;
  }

  // Read last 4KB of log
  fseek(f, 0, SEEK_END);
  long fileSize = ftell(f);
  long readStart = (fileSize > 4096) ? fileSize - 4096 : 0;
  fseek(f, readStart, SEEK_SET);

  Serial.println("LOG:START");
  char buffer[256];
  while (fgets(buffer, sizeof(buffer), f)) {
    Serial.print("LOG:");
    Serial.print(buffer);
  }
  Serial.println("LOG:END");
  fclose(f);
}

// === TODO LIST FUNCTIONS ===
void initTodos() {
  for (int i = 0; i < MAX_TODOS; i++) {
    todos[i].text[0] = '\0';
    todos[i].completed = false;
    todos[i].active = false;
    todos[i].dueMonth = 0;
    todos[i].dueDay = 0;
    todos[i].priority = 0;
  }
}

void loadTodos() {
  if (!sdCardPresent) return;

  initTodos();

  FILE* f = fopen("/sd/todos.txt", "r");
  if (!f) {
    Serial.println("[TODO] No todo file found");
    return;
  }

  char line[64];
  int idx = 0;
  while (fgets(line, sizeof(line), f) && idx < MAX_TODOS) {
    // Format: "completed|month|day|priority|text"
    // Example: "0|2|14|3|Buy groceries" or "1|0|0|0|Done task"
    char* nl = strchr(line, '\n');
    if (nl) *nl = '\0';

    // Parse with strtok
    char* token = strtok(line, "|");
    if (!token) continue;
    todos[idx].completed = (token[0] == '1');

    token = strtok(NULL, "|");
    if (!token) continue;
    todos[idx].dueMonth = atoi(token);

    token = strtok(NULL, "|");
    if (!token) continue;
    todos[idx].dueDay = atoi(token);

    token = strtok(NULL, "|");
    if (!token) continue;
    todos[idx].priority = atoi(token);

    token = strtok(NULL, "");  // Get rest of string as text
    if (!token) continue;
    strncpy(todos[idx].text, token, TODO_TEXT_LEN - 1);
    todos[idx].text[TODO_TEXT_LEN - 1] = '\0';

    todos[idx].active = true;
    idx++;
  }
  fclose(f);

  Serial.print("[TODO] Loaded ");
  Serial.print(idx);
  Serial.println(" todos");
}

void saveTodos() {
  if (!sdCardPresent) return;

  FILE* f = fopen("/sd/todos.txt", "w");
  if (!f) {
    Serial.println("[TODO] Failed to save todos");
    return;
  }

  for (int i = 0; i < MAX_TODOS; i++) {
    if (todos[i].active) {
      // Format: "completed|month|day|priority|text"
      fprintf(f, "%d|%d|%d|%d|%s\n",
        todos[i].completed ? 1 : 0,
        todos[i].dueMonth,
        todos[i].dueDay,
        todos[i].priority,
        todos[i].text);
    }
  }
  fclose(f);
  Serial.println("[TODO] Saved todos");
}

// Parse todo from command: "text" or "text|month/day|priority"
int addTodo(const char* input) {
  for (int i = 0; i < MAX_TODOS; i++) {
    if (!todos[i].active) {
      // Reset fields
      todos[i].dueMonth = 0;
      todos[i].dueDay = 0;
      todos[i].priority = 0;
      todos[i].completed = false;
      todos[i].active = true;

      // Make a copy to parse
      char buf[64];
      strncpy(buf, input, sizeof(buf) - 1);
      buf[sizeof(buf) - 1] = '\0';

      // Check for | separator for extended format: "text|M/D|P"
      char* pipe1 = strchr(buf, '|');
      if (pipe1) {
        *pipe1 = '\0';
        char* dateStr = pipe1 + 1;

        // Parse date (M/D format)
        char* pipe2 = strchr(dateStr, '|');
        if (pipe2) {
          *pipe2 = '\0';
          todos[i].priority = atoi(pipe2 + 1);
        }

        // Parse M/D
        char* slash = strchr(dateStr, '/');
        if (slash) {
          *slash = '\0';
          todos[i].dueMonth = atoi(dateStr);
          todos[i].dueDay = atoi(slash + 1);
        }
      }

      // Copy text
      strncpy(todos[i].text, buf, TODO_TEXT_LEN - 1);
      todos[i].text[TODO_TEXT_LEN - 1] = '\0';

      saveTodos();
      return i;
    }
  }
  return -1;  // No space
}

bool toggleTodo(int index) {
  if (index >= 0 && index < MAX_TODOS && todos[index].active) {
    todos[index].completed = !todos[index].completed;
    saveTodos();
    return true;
  }
  return false;
}

bool deleteTodo(int index) {
  if (index >= 0 && index < MAX_TODOS && todos[index].active) {
    todos[index].active = false;
    todos[index].text[0] = '\0';
    todos[index].completed = false;
    todos[index].dueMonth = 0;
    todos[index].dueDay = 0;
    todos[index].priority = 0;
    saveTodos();
    return true;
  }
  return false;
}

void sendTodosToSerial() {
  Serial.println("TODOS:START");
  for (int i = 0; i < MAX_TODOS; i++) {
    if (todos[i].active) {
      // Format: TODO:index|completed|month|day|priority|text
      Serial.print("TODO:");
      Serial.print(i);
      Serial.print("|");
      Serial.print(todos[i].completed ? "1" : "0");
      Serial.print("|");
      Serial.print(todos[i].dueMonth);
      Serial.print("|");
      Serial.print(todos[i].dueDay);
      Serial.print("|");
      Serial.print(todos[i].priority);
      Serial.print("|");
      Serial.println(todos[i].text);
    }
  }
  Serial.println("TODOS:END");
}

void drawTodoScreen() {
  // Keep header (time/date) but replace ALL dashboard content
  int startY = 22;  // Below the minute bar

  // Clear ENTIRE area below header (full width, full remaining height)
  fillRect(0, startY, W, H - startY, BASE);

  // Title (WHITE instead of CYAN)
  drawText(5, startY + 5, "[To Do]", WHITE, BASE, 2);

  // Draw todos
  int y = startY + 28;
  int todoCount = 0;

  for (int i = 0; i < MAX_TODOS && y < H - 5; i++) {
    if (todos[i].active) {
      int x = 5;

      // Checkbox
      char checkbox[5];
      snprintf(checkbox, sizeof(checkbox), "[%s]", todos[i].completed ? "X" : " ");
      drawText(x, y, checkbox, todos[i].completed ? GREEN : WHITE, BASE, 2);
      x += 36;  // Move past checkbox

      // Truncate text to fit (shorter to make room for date & priority)
      char displayText[16];
      strncpy(displayText, todos[i].text, 15);
      displayText[15] = '\0';

      // Text color: WHITE for active, SUBTEXT0 (grey) for completed
      uint16_t textColor = todos[i].completed ? SUBTEXT0 : WHITE;
      drawText(x, y, displayText, textColor, BASE, 2);

      // Draw strikethrough line for completed items
      if (todos[i].completed) {
        int textLen = strlen(displayText);
        int lineWidth = textLen * 12;  // Approximate width at size 2
        int lineY = y + 7;  // Middle of text
        fillRect(x, lineY, lineWidth, 2, SUBTEXT0);
      }

      // Due date and priority at end of line
      int endX = W - 5;  // Start from right edge

      // Priority colored box at far right
      if (todos[i].priority > 0) {
        uint16_t prioColor = SURFACE0;
        if (todos[i].priority == 1) prioColor = GREEN;
        else if (todos[i].priority == 2) prioColor = PEACH;
        else if (todos[i].priority == 3) prioColor = RED;

        // Draw filled square
        endX -= 14;
        fillRect(endX, y + 2, 10, 10, prioColor);
      }

      // Due date [M/D] before priority
      if (todos[i].dueMonth > 0 && todos[i].dueDay > 0) {
        char dateStr[10];
        snprintf(dateStr, sizeof(dateStr), "[%d/%d]", todos[i].dueMonth, todos[i].dueDay);
        int dateWidth = strlen(dateStr) * 12;
        endX -= dateWidth + 4;
        uint16_t dateColor = todos[i].completed ? SUBTEXT0 : SUBTEXT0;
        drawText(endX, y, dateStr, dateColor, BASE, 2);
      }

      y += 18;
      todoCount++;
    }
  }

  if (todoCount == 0) {
    drawText(5, y, "No todos yet!", SUBTEXT0, BASE, 2);
  }
}

// Draw menu items at given Y offset (for animation)
void drawMenuAtOffset(int yOffset) {
  int centerY = 75 + yOffset;
  int itemSpacing = 32;

  int prevIdx = (menuSelection - 1 + MENU_ITEMS) % MENU_ITEMS;
  int nextIdx = (menuSelection + 1) % MENU_ITEMS;

  int prevY = centerY - itemSpacing;
  int currY = centerY;
  int nextY = centerY + itemSpacing;

  // Clear all menu rows at once
  fillRect(0, 38, W, 100, BASE);

  // Draw prev item (dimmed)
  if (prevY >= 38 && prevY < 130) {
    int labelW = textWidth(menuLabels[prevIdx], 2);
    int startX = (W - labelW) / 2;
    drawText(startX, prevY, menuLabels[prevIdx], SURFACE0, BASE, 2);
  }

  // Draw current item with asterisk selector and brackets: [* Text *]
  if (currY >= 38 && currY < 130) {
    int labelW = textWidth(menuLabels[menuSelection], 2);
    int bracketW = 12;  // "[" or "]"
    int asteriskW = 12; // "*"
    int spaceW = 8;     // space between elements
    int totalW = bracketW + asteriskW + spaceW + labelW + spaceW + asteriskW + bracketW;
    int boxW = totalW + 24;  // Padding
    int boxH = 28;
    int boxX = (W - boxW) / 2;
    int boxY = currY - 6;

    // Draw the box
    fillRoundRect(boxX, boxY, boxW, boxH, 5, SURFACE0);

    // Draw centered text with brackets: [* Text *]
    int startX = (W - totalW) / 2;
    int x = startX;

    drawText(x, currY, "[", WHITE, SURFACE0, 2);
    x += bracketW;
    drawText(x, currY, "*", TEAL, SURFACE0, 2);
    x += asteriskW + spaceW;
    drawText(x, currY, menuLabels[menuSelection], WHITE, SURFACE0, 2);
    x += labelW + spaceW;
    drawText(x, currY, "*", TEAL, SURFACE0, 2);
    x += asteriskW;
    drawText(x, currY, "]", WHITE, SURFACE0, 2);
  }

  // Draw next item (dimmed)
  if (nextY >= 38 && nextY < 130) {
    int labelW = textWidth(menuLabels[nextIdx], 2);
    int startX = (W - labelW) / 2;
    drawText(startX, nextY, menuLabels[nextIdx], SURFACE0, BASE, 2);
  }
}

// Wrapper for static draw
void drawMenuAnimated(float offset) {
  drawMenuAtOffset(0);
}

// Draw dot indicators separately (called once after animation)
void drawMenuDots() {
  int dotY = H - 14;
  int dotSpacing = 16;
  int dotsWidth = (MENU_ITEMS - 1) * dotSpacing;
  int dotStartX = (W - dotsWidth) / 2;

  fillRect(dotStartX - 8, dotY - 6, dotsWidth + 16, 14, BASE);

  for (int i = 0; i < MENU_ITEMS; i++) {
    int dotCenterX = dotStartX + i * dotSpacing;
    if (i == menuSelection) {
      fillCircle(dotCenterX, dotY, 4, TEAL);
    } else {
      fillCircle(dotCenterX, dotY, 3, SURFACE0);
    }
  }
}

// Menu scroll - instant, no animation (clean and fast)
void animateMenuScroll(int direction) {
  menuAnimating = true;

  // Update selection
  if (direction < 0) {
    menuSelection = (menuSelection - 1 + MENU_ITEMS) % MENU_ITEMS;
  } else {
    menuSelection = (menuSelection + 1) % MENU_ITEMS;
  }

  // Draw final state directly
  drawMenuAtOffset(0);
  drawMenuDots();

  lastMenuSelection = menuSelection;
  menuAnimating = false;
}

void drawMenuScreen() {
  // Only do full redraw if first time
  if (!menuScreenDrawn) {
    fillRect(0, 22, W, H - 22, BASE);
    menuScreenDrawn = true;
    lastMenuSelection = -1;
    // Draw USB status on menu screen
    drawUsbStatus();
  }

  // Draw static menu (no animation)
  if (menuSelection != lastMenuSelection || lastMenuSelection == -1) {
    drawMenuAnimated(0);
    drawMenuDots();
    lastMenuSelection = menuSelection;
  }
}

void drawSystemScreen() {
  // Keep header but replace content - this is now the main system info screen
  int startY = 22;

  // Clear area below header
  fillRect(0, startY, W, H - startY, BASE);

  // Title
  drawText(5, startY + 3, "[System]", WHITE, BASE, 2);

  int y = startY + 22;
  char buf[32];
  int col1 = 5;
  int col2 = 165;
  int maxL = 10;
  int maxR = 9;

  // Row 1: SD and WiFi
  if (sdCardPresent) {
    char usedStr[10], totalStr[10];
    formatSize(sdUsedBytes, usedStr, sizeof(usedStr));
    formatSize(sdTotalBytes, totalStr, sizeof(totalStr));
    snprintf(buf, sizeof(buf), "%s/%s", usedStr, totalStr);
    drawLabelValue(col1, y, "SD:", buf, GREEN, 2, maxL);
  } else {
    drawLabelValue(col1, y, "SD:", "NONE", SUBTEXT0, 2, maxL);
  }

  if (wifiConnected) {
    drawLabelValueR(col2, y, "WIFI:", "ON", GREEN, 2, maxR);
  } else {
    drawLabelValueR(col2, y, "WIFI:", "OFF", SUBTEXT0, 2, maxR);
  }
  y += 16;

  // Row 2: M4 and Temp
  if (m4CoreOk) {
    snprintf(buf, sizeof(buf), "OK x%d", m4WriteCount);
    drawLabelValue(col1, y, "M4:", buf, GREEN, 2, maxL);
  } else {
    drawLabelValue(col1, y, "M4:", "ERR", RED, 2, maxL);
  }

  float temp = readCpuTemp();
  if (temp > 15 && temp < 105) {
    snprintf(buf, sizeof(buf), "%dC", (int)temp);
    drawLabelValueR(col2, y, "TEMP:", buf, PEACH, 2, maxR);
  } else {
    drawLabelValueR(col2, y, "TEMP:", "--", SUBTEXT0, 2, maxR);
  }
  y += 16;

  // Row 3: IP and LOG
  if (wifiConnected && lastIpOctet > 0) {
    snprintf(buf, sizeof(buf), ".%d", lastIpOctet);
    drawLabelValue(col1, y, "IP:", buf, GREEN, 2, maxL);
  } else {
    drawLabelValue(col1, y, "IP:", "-.--", SUBTEXT0, 2, maxL);
  }

  snprintf(buf, sizeof(buf), "x%d", dailyWrites);
  drawLabelValueR(col2, y, "LOG:", buf, GREEN, 2, maxR);
  y += 20;

  // Divider
  fillRect(5, y, W - 10, 1, SURFACE0);
  y += 6;

  // Stats header row
  int sc1 = 5, sc2 = 90, sc3 = 175, sc4 = 260;
  drawText(sc2, y, "Day", CYAN, BASE, 1);
  drawText(sc3, y, "Week", CYAN, BASE, 1);
  drawText(sc4, y, "Month", CYAN, BASE, 1);
  y += 12;

  // Syncs row
  drawText(sc1, y, "Sync", YELLOW, BASE, 1);
  snprintf(buf, sizeof(buf), "%d", dailySyncs);
  drawText(sc2, y, buf, YELLOW, BASE, 1);
  snprintf(buf, sizeof(buf), "%d", weeklySyncs);
  drawText(sc3, y, buf, YELLOW, BASE, 1);
  snprintf(buf, sizeof(buf), "%d", monthlySyncs);
  drawText(sc4, y, buf, YELLOW, BASE, 1);
  y += 10;

  // Writes row
  drawText(sc1, y, "Write", BLUE, BASE, 1);
  snprintf(buf, sizeof(buf), "%d", dailyWrites);
  drawText(sc2, y, buf, BLUE, BASE, 1);
  snprintf(buf, sizeof(buf), "%d", weeklyWrites);
  drawText(sc3, y, buf, BLUE, BASE, 1);
  snprintf(buf, sizeof(buf), "%d", monthlyWrites);
  drawText(sc4, y, buf, BLUE, BASE, 1);
  y += 10;

  // Errors row
  drawText(sc1, y, "Error", dailyErrors > 0 ? RED : GREEN, BASE, 1);
  snprintf(buf, sizeof(buf), "%d", dailyErrors);
  drawText(sc2, y, buf, dailyErrors > 0 ? RED : GREEN, BASE, 1);
  snprintf(buf, sizeof(buf), "%d", weeklyErrors);
  drawText(sc3, y, buf, weeklyErrors > 0 ? RED : GREEN, BASE, 1);
  snprintf(buf, sizeof(buf), "%d", monthlyErrors);
  drawText(sc4, y, buf, monthlyErrors > 0 ? RED : GREEN, BASE, 1);
  y += 14;

  // Uptime at bottom
  unsigned long uptimeSec = millis() / 1000;
  unsigned long hours = uptimeSec / 3600;
  unsigned long mins = (uptimeSec % 3600) / 60;
  snprintf(buf, sizeof(buf), "%luh%02lum", hours, mins);
  drawLabelValue(col1, y, "UP:", buf, CYAN, BASE, 2);

  // Last sync
  if (lastSyncHour >= 0) {
    int h = lastSyncHour;
    const char* ap = h >= 12 ? "PM" : "AM";
    h = h % 12;
    if (h == 0) h = 12;
    snprintf(buf, sizeof(buf), "%d:%02d%s", h, lastSyncMinute, ap);
    drawLabelValueR(col2, y, "SYNC:", buf, GREEN, 2, maxR);
  } else {
    drawLabelValueR(col2, y, "SYNC:", "--", SUBTEXT0, 2, maxR);
  }
}

void sendStatusToSerial() {
  // Use getLocalTime() to match what's shown on physical display (with timezone offset)
  time_t now = getLocalTime();
  struct tm* t = localtime(&now);

  // Time string - include seconds to match physical display
  char timeStr[16];
  int hour = t->tm_hour;
  const char* ampm = hour >= 12 ? "PM" : "AM";
  hour = hour % 12;
  if (hour == 0) hour = 12;
  snprintf(timeStr, sizeof(timeStr), "%d:%02d:%02d%s", hour, t->tm_min, t->tm_sec, ampm);

  // Date string
  char dateStr[8];
  snprintf(dateStr, sizeof(dateStr), "%d/%d", t->tm_mon + 1, t->tm_mday);

  // SD string - show used/total with appropriate units
  char sdStr[16];
  if (sdCardPresent) {
    uint64_t usedMB = sdUsedBytes / (1024*1024);
    uint64_t totalMB = sdTotalBytes / (1024*1024);
    // Format: show MB for used if < 1GB, always show total in GB if >= 1GB
    if (totalMB >= 1024) {
      // Total is in GB range
      if (usedMB >= 1024) {
        // Both in GB
        snprintf(sdStr, sizeof(sdStr), "%lluG/%lluG", usedMB / 1024, totalMB / 1024);
      } else {
        // Used in MB, total in GB
        snprintf(sdStr, sizeof(sdStr), "%lluM/%lluG", usedMB, totalMB / 1024);
      }
    } else {
      // Both in MB
      snprintf(sdStr, sizeof(sdStr), "%lluM/%lluM", usedMB, totalMB);
    }
  } else {
    strcpy(sdStr, "NONE");
  }

  // WiFi string - use wifiConnected for current state, not wifiSynced (which stays true after first sync)
  const char* wifiStr = wifiSyncing ? "SYNC" : (wifiConnected ? "ON" : "OFF");

  // M4 string - include SD write count
  char m4Str[12];
  if (m4CoreOk) {
    snprintf(m4Str, sizeof(m4Str), "OK x%d", m4WriteCount);
  } else {
    strcpy(m4Str, "ERR");
  }

  // Temp string
  char tempStr[8];
  snprintf(tempStr, sizeof(tempStr), "%dC", (int)readCpuTemp());

  // IP string
  char ipStr[8];
  if (lastIpOctet > 0) {
    snprintf(ipStr, sizeof(ipStr), "0.%d", lastIpOctet);
  } else {
    strcpy(ipStr, "-.--");
  }

  // Log string
  char logStr[8];
  snprintf(logStr, sizeof(logStr), "x%d", totalLogWrites);

  // Uptime string
  unsigned long uptimeMin = millis() / 60000;
  unsigned long uptimeHrs = uptimeMin / 60;
  unsigned long mins = uptimeMin % 60;
  char upStr[12];
  snprintf(upStr, sizeof(upStr), "%luh%02lum", uptimeHrs, mins);

  // Last sync string
  char lastSyncStr[12];
  if (lastSyncHour >= 0 && lastSyncMinute >= 0) {
    int h = lastSyncHour % 12;
    if (h == 0) h = 12;
    const char* ampm = (lastSyncHour >= 12) ? "PM" : "AM";
    snprintf(lastSyncStr, sizeof(lastSyncStr), "%d:%02d%s", h, lastSyncMinute, ampm);
  } else {
    strcpy(lastSyncStr, "--");
  }

  // Daily temp string
  char dailyTempStr[12];
  if (dailyMinTemp < 100 && dailyMaxTemp > 0) {
    snprintf(dailyTempStr, sizeof(dailyTempStr), "%d-%dC", dailyMinTemp, dailyMaxTemp);
  } else {
    strcpy(dailyTempStr, "--");
  }

  // Send status line
  Serial.print("STATUS:");
  Serial.print("TIME="); Serial.print(timeStr);
  Serial.print(",DATE="); Serial.print(dateStr);
  Serial.print(",SD="); Serial.print(sdStr);
  Serial.print(",WIFI="); Serial.print(wifiStr);
  Serial.print(",M4="); Serial.print(m4Str);
  Serial.print(",TEMP="); Serial.print(tempStr);
  Serial.print(",IP="); Serial.print(ipStr);
  Serial.print(",LOG="); Serial.print(logStr);
  Serial.print(",UP="); Serial.print(upStr);
  Serial.print(",LSYNC="); Serial.print(lastSyncStr);
  Serial.print(",WS=x"); Serial.print(wifiSyncCount);
  Serial.print(",SDWR=x"); Serial.print(totalLogWrites);
  Serial.print(",MIN="); Serial.print(t->tm_min);
  Serial.print(",SEC="); Serial.print(t->tm_sec);
  Serial.print(",DSYNC="); Serial.print(dailySyncs);
  Serial.print(",DWRITES="); Serial.print(dailyWrites);
  Serial.print(",DERR="); Serial.print(dailyErrors);
  Serial.print(",DTEMP="); Serial.print(dailyTempStr);
  Serial.print(",WSYNC="); Serial.print(weeklySyncs);
  Serial.print(",WWRITES="); Serial.print(weeklyWrites);
  Serial.print(",WERR="); Serial.print(weeklyErrors);
  Serial.print(",MSYNC="); Serial.print(monthlySyncs);
  Serial.print(",MWRITES="); Serial.print(monthlyWrites);
  Serial.print(",MERR="); Serial.println(monthlyErrors);

  // Send graph data
  sendGraphToSerial();

  // Send LED status
  Serial.println("LED:GREEN");
}

void sendGraphToSerial() {
  int graphChars = 18;
  // Use LOCAL time to match how activity is stored
  time_t now = getLocalTime();
  struct tm* t = localtime(&now);
  int currentMin = t->tm_min;
  int markerPos = (currentMin * graphChars) / 60;

  Serial.print("GRAPH:WS=");
  for (int i = 0; i < graphChars; i++) {
    int minStart = (i * 60) / graphChars;
    int minEnd = ((i + 1) * 60) / graphChars - 1;

    bool hasActivity = false;
    for (int m = minStart; m <= minEnd && m < GRAPH_SLOTS; m++) {
      if (wifiActivity[m] > 0) {
        hasActivity = true;
        break;
      }
    }

    if (hasActivity) {
      Serial.print('#');
    } else if (i == markerPos) {
      Serial.print('|');  // Marker
    } else {
      Serial.print('-');
    }
  }

  Serial.print(",SD=");
  for (int i = 0; i < graphChars; i++) {
    int minStart = (i * 60) / graphChars;
    int minEnd = ((i + 1) * 60) / graphChars - 1;

    bool hasActivity = false;
    for (int m = minStart; m <= minEnd && m < GRAPH_SLOTS; m++) {
      if (sdActivity[m] > 0) {
        hasActivity = true;
        break;
      }
    }

    if (hasActivity) {
      Serial.print('#');
    } else if (i == markerPos) {
      Serial.print('|');  // Marker
    } else {
      Serial.print('-');
    }
  }
  Serial.println();
}
