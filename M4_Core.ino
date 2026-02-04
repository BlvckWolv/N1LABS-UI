/*
 * M4 Core - Portenta H7
 * Handles:
 * - Heartbeat response (responds to M7 ping)
 * - SD card logging (receives data from M7, writes to SD)
 *
 * Upload this to: Arduino Portenta H7 (M4 core)
 */

#include "RPC.h"
#include <SDMMCBlockDevice.h>
#include <FATFileSystem.h>

// SD Card
SDMMCBlockDevice blockDevice;
mbed::FATFileSystem fs("sd");
bool sdMounted = false;

// LED for SD write indication (directly control, active LOW)
#include <mbed.h>
mbed::DigitalOut ledBlue(PK_7);

// Heartbeat tracking
volatile unsigned long lastPing = 0;
volatile int pingCount = 0;

// SD write tracking
volatile int sdWriteCount = 0;
volatile unsigned long lastSdWrite = 0;

// Log buffer (M7 sends data in chunks)
char logBuffer[4096];
int logBufferPos = 0;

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

// Write log entry to SD card
// Called by M7 via RPC with individual parameters (no String!)
int writeLogEntry(int year, int month, int day, int hour, int minute, int second,
                  int uptime, int temp, int wifiSyncs, int m4Pings, int logEntries) {
  if (!sdMounted) return 0;

  // Blue LED on during write
  ledBlue = 0;  // Active low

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

    // LED off
    ledBlue = 1;
    return 1;  // Success
  }

  ledBlue = 1;
  return 0;  // Failed
}

// Get SD write count (for M7 to update graph)
int getSdWriteCount() {
  return sdWriteCount;
}

// Get last SD write timestamp
int getLastSdWrite() {
  return lastSdWrite / 1000;  // Return in seconds
}

// === RPC FUNCTIONS (called by M7) ===

// Heartbeat ping - M7 calls this to check if M4 is alive
int heartbeatPing() {
  lastPing = millis();
  pingCount++;
  return 1;  // Return 1 = alive
}

// Get ping count
int getPingCount() {
  return pingCount;
}

// Get uptime in seconds
int getM4Uptime() {
  return millis() / 1000;
}

// Check if SD is ready
int isSdReady() {
  return sdMounted ? 1 : 0;
}

void setup() {
  // Initialize LED (off by default, active low)
  ledBlue = 1;

  // Initialize RPC
  RPC.begin();

  // Initialize SD card
  initSD();

  // Bind functions that M7 can call
  RPC.bind("ping", heartbeatPing);
  RPC.bind("getPings", getPingCount);
  RPC.bind("getUptime", getM4Uptime);
  RPC.bind("isSdReady", isSdReady);
  RPC.bind("writeLog", writeLogEntry);
  RPC.bind("getSdWrites", getSdWriteCount);
  RPC.bind("getLastSdWrite", getLastSdWrite);
}

void loop() {
  // M4 just waits for RPC calls from M7
  // Small delay to prevent busy-waiting
  delay(10);
}
