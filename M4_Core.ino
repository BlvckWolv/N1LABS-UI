/*
 * M4 Core - Portenta H7
 * Handles:
 * - Heartbeat response (responds to M7 ping)
 * - SD card logging (receives data from M7, writes to SD)
 * - Temperature monitoring (reads CPU temp, tracks min/max)
 * - Daily/Weekly/Monthly stats persistence
 * - Config save/load
 * - Todo list save/load
 * - Graph data recovery from logs
 *
 * Upload this to: Arduino Portenta H7 (M4 core)
 */

#include "RPC.h"
#include <SDMMCBlockDevice.h>
#include <FATFileSystem.h>
#include <mbed.h>

// SD Card
SDMMCBlockDevice blockDevice;
mbed::FATFileSystem fs("sd");
bool sdMounted = false;

// LED for SD write indication (directly control, active LOW)
mbed::DigitalOut ledBlue(PK_7);

// Heartbeat tracking
volatile unsigned long lastPing = 0;
volatile int pingCount = 0;

// RPC call tracking
volatile int rpcCallCount = 0;

// SD write tracking
volatile int sdWriteCount = 0;
volatile unsigned long lastSdWrite = 0;

// === TEMPERATURE MONITORING ===
volatile int currentTemp = 0;
volatile int dailyMinTemp = 100;
volatile int dailyMaxTemp = 0;
unsigned long lastTempRead = 0;
const unsigned long TEMP_READ_INTERVAL = 1000;  // Read every second

// === DAILY/WEEKLY/MONTHLY STATS ===
volatile int dailySyncs = 0;
volatile int dailyWrites = 0;
volatile int dailyErrors = 0;
volatile int weeklySyncs = 0;
volatile int weeklyWrites = 0;
volatile int weeklyErrors = 0;
volatile int monthlySyncs = 0;
volatile int monthlyWrites = 0;
volatile int monthlyErrors = 0;

// Track current day/week/month for reset logic
int currentDay = -1;
int currentWeek = -1;
int currentMonth = -1;

// === CONFIG ===
int configSyncInterval = 15;  // minutes
int configUtcOffset = -6;
int configDstEnabled = 1;

// === TODO LIST ===
#define MAX_TODOS 10
#define TODO_TEXT_LEN 24
struct TodoItem {
  char text[TODO_TEXT_LEN];
  int completed;
  int active;
  int dueMonth;
  int dueDay;
  int priority;
};
TodoItem todos[MAX_TODOS];

// === GRAPH DATA ===
#define GRAPH_SLOTS 60
uint8_t wifiActivity[GRAPH_SLOTS];
uint8_t sdActivity[GRAPH_SLOTS];
int recoveredWifiCount = 0;
int recoveredSdCount = 0;

// === SD CARD FUNCTIONS ===

bool initSD() {
  int err = blockDevice.init();
  if (err != 0) {
    return false;
  }

  err = fs.mount(&blockDevice);
  if (err != 0) {
    blockDevice.deinit();
    return false;
  }

  sdMounted = true;
  return true;
}

// === TEMPERATURE FUNCTIONS ===

int readCpuTemp() {
  // Read internal temperature sensor (same as M7)
  // ADC channel for internal temp sensor
  analogReadResolution(12);
  int raw = analogRead(ADC_TEMP);
  // Convert to Celsius (approximate calibration for STM32H7)
  float voltage = (raw / 4095.0f) * 3.3f;
  float temp = ((voltage - 0.76f) / 0.0025f) + 25.0f;
  return (int)temp;
}

int getTemp() {
  rpcCallCount++;
  return currentTemp;
}

int getDailyMinTemp() {
  rpcCallCount++;
  return dailyMinTemp;
}

int getDailyMaxTemp() {
  rpcCallCount++;
  return dailyMaxTemp;
}

int resetDailyTemp() {
  rpcCallCount++;
  dailyMinTemp = 100;
  dailyMaxTemp = 0;
  return 1;
}

// === STATS FUNCTIONS ===

int incDailySyncs() {
  rpcCallCount++;
  dailySyncs++;
  weeklySyncs++;
  monthlySyncs++;
  return dailySyncs;
}

int incDailyWrites() {
  rpcCallCount++;
  dailyWrites++;
  weeklyWrites++;
  monthlyWrites++;
  sdWriteCount++;
  return dailyWrites;
}

int incDailyErrors() {
  rpcCallCount++;
  dailyErrors++;
  weeklyErrors++;
  monthlyErrors++;
  return dailyErrors;
}

int getDailySyncs() { rpcCallCount++; return dailySyncs; }
int getDailyWrites() { rpcCallCount++; return dailyWrites; }
int getDailyErrors() { rpcCallCount++; return dailyErrors; }
int getWeeklySyncs() { rpcCallCount++; return weeklySyncs; }
int getWeeklyWrites() { rpcCallCount++; return weeklyWrites; }
int getWeeklyErrors() { rpcCallCount++; return weeklyErrors; }
int getMonthlySyncs() { rpcCallCount++; return monthlySyncs; }
int getMonthlyWrites() { rpcCallCount++; return monthlyWrites; }
int getMonthlyErrors() { rpcCallCount++; return monthlyErrors; }

int resetDailyStats() {
  rpcCallCount++;
  dailySyncs = 0;
  dailyWrites = 0;
  dailyErrors = 0;
  return 1;
}

int resetWeeklyStats() {
  rpcCallCount++;
  weeklySyncs = 0;
  weeklyWrites = 0;
  weeklyErrors = 0;
  return 1;
}

int resetMonthlyStats() {
  rpcCallCount++;
  monthlySyncs = 0;
  monthlyWrites = 0;
  monthlyErrors = 0;
  return 1;
}

// Set current date info (called by M7 after time sync)
int setCurrentDate(int day, int weekNum, int month) {
  rpcCallCount++;
  // Check for day rollover
  if (currentDay != -1 && currentDay != day) {
    resetDailyStats();
    resetDailyTemp();
  }
  // Check for week rollover (Sunday = 0)
  if (currentWeek != -1 && currentWeek != weekNum) {
    resetWeeklyStats();
  }
  // Check for month rollover
  if (currentMonth != -1 && currentMonth != month) {
    resetMonthlyStats();
  }

  currentDay = day;
  currentWeek = weekNum;
  currentMonth = month;
  return 1;
}

// Save stats to SD
int saveStats() {
  rpcCallCount++;
  if (!sdMounted) return 0;

  ledBlue = 0;
  FILE* f = fopen("/sd/stats.dat", "w");
  if (f) {
    fprintf(f, "%d,%d,%d\n", dailySyncs, dailyWrites, dailyErrors);
    fprintf(f, "%d,%d,%d\n", weeklySyncs, weeklyWrites, weeklyErrors);
    fprintf(f, "%d,%d,%d\n", monthlySyncs, monthlyWrites, monthlyErrors);
    fprintf(f, "%d,%d\n", dailyMinTemp, dailyMaxTemp);
    fprintf(f, "%d,%d,%d\n", currentDay, currentWeek, currentMonth);
    fclose(f);
    ledBlue = 1;
    return 1;
  }
  ledBlue = 1;
  return 0;
}

// Load stats from SD
int loadStats() {
  rpcCallCount++;
  if (!sdMounted) return 0;

  FILE* f = fopen("/sd/stats.dat", "r");
  if (f) {
    fscanf(f, "%d,%d,%d\n", &dailySyncs, &dailyWrites, &dailyErrors);
    fscanf(f, "%d,%d,%d\n", &weeklySyncs, &weeklyWrites, &weeklyErrors);
    fscanf(f, "%d,%d,%d\n", &monthlySyncs, &monthlyWrites, &monthlyErrors);
    fscanf(f, "%d,%d\n", &dailyMinTemp, &dailyMaxTemp);
    fscanf(f, "%d,%d,%d\n", &currentDay, &currentWeek, &currentMonth);
    fclose(f);
    return 1;
  }
  return 0;
}

// === CONFIG FUNCTIONS ===

int saveConfig(int syncInterval, int utcOffset, int dstEnabled) {
  rpcCallCount++;
  if (!sdMounted) return 0;

  configSyncInterval = syncInterval;
  configUtcOffset = utcOffset;
  configDstEnabled = dstEnabled;

  ledBlue = 0;
  FILE* f = fopen("/sd/config.dat", "w");
  if (f) {
    fprintf(f, "%d\n%d\n%d\n", syncInterval, utcOffset, dstEnabled);
    fclose(f);
    ledBlue = 1;
    return 1;
  }
  ledBlue = 1;
  return 0;
}

int loadConfig() {
  rpcCallCount++;
  if (!sdMounted) return 0;

  FILE* f = fopen("/sd/config.dat", "r");
  if (f) {
    fscanf(f, "%d\n%d\n%d\n", &configSyncInterval, &configUtcOffset, &configDstEnabled);
    fclose(f);
    return 1;
  }
  return 0;
}

int getConfigSyncInterval() { rpcCallCount++; return configSyncInterval; }
int getConfigUtcOffset() { rpcCallCount++; return configUtcOffset; }
int getConfigDstEnabled() { rpcCallCount++; return configDstEnabled; }

// === TODO FUNCTIONS ===

// Save single todo item (called by M7)
int saveTodo(int idx, int active, int completed, int priority, int dueMonth, int dueDay) {
  rpcCallCount++;
  if (idx < 0 || idx >= MAX_TODOS) return 0;
  todos[idx].active = active;
  todos[idx].completed = completed;
  todos[idx].priority = priority;
  todos[idx].dueMonth = dueMonth;
  todos[idx].dueDay = dueDay;
  return 1;
}

// Set todo text separately (RPC doesn't handle strings well with other params)
int setTodoText(int idx, int c0, int c1, int c2, int c3, int c4, int c5, int c6, int c7) {
  rpcCallCount++;
  if (idx < 0 || idx >= MAX_TODOS) return 0;
  todos[idx].text[0] = c0;
  todos[idx].text[1] = c1;
  todos[idx].text[2] = c2;
  todos[idx].text[3] = c3;
  todos[idx].text[4] = c4;
  todos[idx].text[5] = c5;
  todos[idx].text[6] = c6;
  todos[idx].text[7] = c7;
  return 1;
}

int setTodoText2(int idx, int c8, int c9, int c10, int c11, int c12, int c13, int c14, int c15) {
  rpcCallCount++;
  if (idx < 0 || idx >= MAX_TODOS) return 0;
  todos[idx].text[8] = c8;
  todos[idx].text[9] = c9;
  todos[idx].text[10] = c10;
  todos[idx].text[11] = c11;
  todos[idx].text[12] = c12;
  todos[idx].text[13] = c13;
  todos[idx].text[14] = c14;
  todos[idx].text[15] = c15;
  return 1;
}

int setTodoText3(int idx, int c16, int c17, int c18, int c19, int c20, int c21, int c22, int c23) {
  rpcCallCount++;
  if (idx < 0 || idx >= MAX_TODOS) return 0;
  todos[idx].text[16] = c16;
  todos[idx].text[17] = c17;
  todos[idx].text[18] = c18;
  todos[idx].text[19] = c19;
  todos[idx].text[20] = c20;
  todos[idx].text[21] = c21;
  todos[idx].text[22] = c22;
  todos[idx].text[23] = c23;
  return 1;
}

// Save all todos to SD
int saveTodos() {
  rpcCallCount++;
  if (!sdMounted) return 0;

  ledBlue = 0;
  FILE* f = fopen("/sd/todos.dat", "w");
  if (f) {
    for (int i = 0; i < MAX_TODOS; i++) {
      fprintf(f, "%d,%d,%d,%d,%d,%s\n",
              todos[i].active, todos[i].completed, todos[i].priority,
              todos[i].dueMonth, todos[i].dueDay, todos[i].text);
    }
    fclose(f);
    ledBlue = 1;
    return 1;
  }
  ledBlue = 1;
  return 0;
}

// Load todos from SD
int loadTodos() {
  rpcCallCount++;
  if (!sdMounted) return 0;

  FILE* f = fopen("/sd/todos.dat", "r");
  if (f) {
    for (int i = 0; i < MAX_TODOS; i++) {
      int active, completed, priority, dueMonth, dueDay;
      char text[TODO_TEXT_LEN + 1];
      if (fscanf(f, "%d,%d,%d,%d,%d,%[^\n]\n",
                 &active, &completed, &priority, &dueMonth, &dueDay, text) >= 5) {
        todos[i].active = active;
        todos[i].completed = completed;
        todos[i].priority = priority;
        todos[i].dueMonth = dueMonth;
        todos[i].dueDay = dueDay;
        strncpy(todos[i].text, text, TODO_TEXT_LEN);
        todos[i].text[TODO_TEXT_LEN - 1] = '\0';
      }
    }
    fclose(f);
    return 1;
  }
  return 0;
}

// Get todo data (M7 calls these to retrieve)
int getTodoActive(int idx) { rpcCallCount++; return (idx >= 0 && idx < MAX_TODOS) ? todos[idx].active : 0; }
int getTodoCompleted(int idx) { rpcCallCount++; return (idx >= 0 && idx < MAX_TODOS) ? todos[idx].completed : 0; }
int getTodoPriority(int idx) { rpcCallCount++; return (idx >= 0 && idx < MAX_TODOS) ? todos[idx].priority : 0; }
int getTodoDueMonth(int idx) { rpcCallCount++; return (idx >= 0 && idx < MAX_TODOS) ? todos[idx].dueMonth : 0; }
int getTodoDueDay(int idx) { rpcCallCount++; return (idx >= 0 && idx < MAX_TODOS) ? todos[idx].dueDay : 0; }

// Get todo text char by char (RPC limitation)
int getTodoChar(int idx, int charIdx) {
  rpcCallCount++;
  if (idx < 0 || idx >= MAX_TODOS || charIdx < 0 || charIdx >= TODO_TEXT_LEN) return 0;
  return todos[idx].text[charIdx];
}

// === GRAPH RECOVERY FUNCTIONS ===

// Recover graph data from wifi_log.txt and syslog.txt
// Called by M7 at boot with current time info
int recoverGraphs(int year, int month, int day, int hour) {
  rpcCallCount++;
  if (!sdMounted) return 0;

  // Clear arrays
  memset(wifiActivity, 0, sizeof(wifiActivity));
  memset(sdActivity, 0, sizeof(sdActivity));
  recoveredWifiCount = 0;
  recoveredSdCount = 0;

  // Recover WiFi activity from wifi_log.txt
  FILE* f = fopen("/sd/wifi_log.txt", "r");
  if (f) {
    char line[128];
    while (fgets(line, sizeof(line), f)) {
      int y, m, d, h, min, sec, slot, count;
      if (sscanf(line, "%d-%d-%d %d:%d:%d SYNC slot=%d count=%d",
                 &y, &m, &d, &h, &min, &sec, &slot, &count) == 8) {
        if (y == year && m == month && d == day && h == hour) {
          if (slot >= 0 && slot < GRAPH_SLOTS) {
            wifiActivity[slot] = count;
            recoveredWifiCount++;
          }
        }
      }
    }
    fclose(f);
  }

  // Recover SD activity from syslog.txt (last 4KB)
  f = fopen("/sd/syslog.txt", "r");
  if (f) {
    fseek(f, 0, SEEK_END);
    long fileSize = ftell(f);
    long readStart = (fileSize > 4096) ? fileSize - 4096 : 0;
    fseek(f, readStart, SEEK_SET);

    char buffer[4096];
    size_t bytesRead = fread(buffer, 1, sizeof(buffer) - 1, f);
    buffer[bytesRead] = '\0';
    fclose(f);

    // Build search pattern for current hour
    char pattern[32];
    snprintf(pattern, sizeof(pattern), "LOG BATCH %04d-%02d-%02d %02d:", year, month, day, hour);

    char* pos = buffer;
    while ((pos = strstr(pos, pattern)) != NULL) {
      int batchMin = 0;
      if (sscanf(pos + strlen(pattern), "%d:", &batchMin) == 1) {
        if (batchMin >= 0 && batchMin < GRAPH_SLOTS) {
          sdActivity[batchMin]++;
          recoveredSdCount++;
        }
      }
      pos++;
    }
  }

  return recoveredWifiCount + recoveredSdCount;
}

// Get recovered graph data
int getWifiActivity(int slot) {
  rpcCallCount++;
  return (slot >= 0 && slot < GRAPH_SLOTS) ? wifiActivity[slot] : 0;
}

int getSdActivity(int slot) {
  rpcCallCount++;
  return (slot >= 0 && slot < GRAPH_SLOTS) ? sdActivity[slot] : 0;
}

int getRecoveredWifiCount() { rpcCallCount++; return recoveredWifiCount; }
int getRecoveredSdCount() { rpcCallCount++; return recoveredSdCount; }

// === LOG WRITING ===

int writeLogEntry(int year, int month, int day, int hour, int minute, int second,
                  int uptime, int temp, int wifiSyncs, int m4Pings, int logEntries) {
  rpcCallCount++;
  if (!sdMounted) return 0;

  ledBlue = 0;

  FILE* f = fopen("/sd/syslog.txt", "a");
  if (f) {
    fprintf(f, "\n=== LOG BATCH %04d-%02d-%02d %02d:%02d:%02d ===\n",
            year, month, day, hour, minute, second);
    fprintf(f, "UPTIME: %d seconds\n", uptime);
    fprintf(f, "TEMP: %dC\n", temp);
    fprintf(f, "WIFI_SYNCS: %d\n", wifiSyncs);
    fprintf(f, "M4_PINGS: %d\n", m4Pings);
    fprintf(f, "LOG_ENTRIES: %d\n", logEntries);
    fprintf(f, "=== END BATCH ===\n");
    fclose(f);

    sdWriteCount++;
    lastSdWrite = millis();

    ledBlue = 1;
    return 1;
  }

  ledBlue = 1;
  return 0;
}

// === EXISTING RPC FUNCTIONS ===

int getSdWriteCount() {
  rpcCallCount++;
  return sdWriteCount;
}

int getLastSdWrite() {
  rpcCallCount++;
  return lastSdWrite / 1000;
}

int heartbeatPing() {
  rpcCallCount++;
  lastPing = millis();
  pingCount++;
  return 1;
}

int getPingCount() {
  rpcCallCount++;
  return pingCount;
}

int getM4Uptime() {
  rpcCallCount++;
  return millis() / 1000;
}

int isSdReady() {
  rpcCallCount++;
  return sdMounted ? 1 : 0;
}

int getRpcCallCount() {
  rpcCallCount++;
  return rpcCallCount;
}

// === SETUP ===

void setup() {
  // Initialize LED (off by default, active low)
  ledBlue = 1;

  // Initialize RPC
  RPC.begin();

  // Initialize SD card
  initSD();

  // Load saved data
  if (sdMounted) {
    loadConfig();
    loadStats();
    loadTodos();
  }

  // Initialize todos
  for (int i = 0; i < MAX_TODOS; i++) {
    memset(todos[i].text, 0, TODO_TEXT_LEN);
  }

  // Bind RPC functions - Heartbeat & System
  RPC.bind("ping", heartbeatPing);
  RPC.bind("getPings", getPingCount);
  RPC.bind("getUptime", getM4Uptime);
  RPC.bind("isSdReady", isSdReady);
  RPC.bind("getRpcCnt", getRpcCallCount);

  // Bind RPC functions - Temperature
  RPC.bind("getTemp", getTemp);
  RPC.bind("getMinTemp", getDailyMinTemp);
  RPC.bind("getMaxTemp", getDailyMaxTemp);
  RPC.bind("resetTemp", resetDailyTemp);

  // Bind RPC functions - Stats
  RPC.bind("incSyncs", incDailySyncs);
  RPC.bind("incWrites", incDailyWrites);
  RPC.bind("incErrors", incDailyErrors);
  RPC.bind("getDSyncs", getDailySyncs);
  RPC.bind("getDWrites", getDailyWrites);
  RPC.bind("getDErrors", getDailyErrors);
  RPC.bind("getWSyncs", getWeeklySyncs);
  RPC.bind("getWWrites", getWeeklyWrites);
  RPC.bind("getWErrors", getWeeklyErrors);
  RPC.bind("getMSyncs", getMonthlySyncs);
  RPC.bind("getMWrites", getMonthlyWrites);
  RPC.bind("getMErrors", getMonthlyErrors);
  RPC.bind("setDate", setCurrentDate);
  RPC.bind("saveStats", saveStats);
  RPC.bind("loadStats", loadStats);

  // Bind RPC functions - Config
  RPC.bind("saveCfg", saveConfig);
  RPC.bind("loadCfg", loadConfig);
  RPC.bind("getCfgSync", getConfigSyncInterval);
  RPC.bind("getCfgUtc", getConfigUtcOffset);
  RPC.bind("getCfgDst", getConfigDstEnabled);

  // Bind RPC functions - Todos
  RPC.bind("setTodo", saveTodo);
  RPC.bind("setTodoT1", setTodoText);
  RPC.bind("setTodoT2", setTodoText2);
  RPC.bind("setTodoT3", setTodoText3);
  RPC.bind("saveTodos", saveTodos);
  RPC.bind("loadTodos", loadTodos);
  RPC.bind("getTodoA", getTodoActive);
  RPC.bind("getTodoC", getTodoCompleted);
  RPC.bind("getTodoP", getTodoPriority);
  RPC.bind("getTodoDM", getTodoDueMonth);
  RPC.bind("getTodoDD", getTodoDueDay);
  RPC.bind("getTodoCh", getTodoChar);

  // Bind RPC functions - Graph Recovery
  RPC.bind("recoverG", recoverGraphs);
  RPC.bind("getWifiA", getWifiActivity);
  RPC.bind("getSdA", getSdActivity);
  RPC.bind("getRecW", getRecoveredWifiCount);
  RPC.bind("getRecS", getRecoveredSdCount);

  // Bind RPC functions - Logging
  RPC.bind("writeLog", writeLogEntry);
  RPC.bind("getSdWrites", getSdWriteCount);
  RPC.bind("getLastSdWrite", getLastSdWrite);
}

// === MAIN LOOP ===

void loop() {
  // Read temperature periodically
  if (millis() - lastTempRead >= TEMP_READ_INTERVAL) {
    lastTempRead = millis();
    currentTemp = readCpuTemp();

    // Update min/max
    if (currentTemp < dailyMinTemp) dailyMinTemp = currentTemp;
    if (currentTemp > dailyMaxTemp) dailyMaxTemp = currentTemp;
  }

  // Small delay to prevent busy-waiting
  delay(10);
}
