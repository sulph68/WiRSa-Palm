// ntp_time.h - WiRSa's own clock, from NTP (lwIP SNTP through the Arduino core's configTime, UTC).
// It syncs every time WiFi connects (wifiOnConnected), from the saved server (ntpServer, settings.h; pool.ntp.org when blank), and SNTP
// then refreshes it about once an hour. WiRSaCtl sets the Palm's clock from it (control link SYSINFO op 1 TIME, Protocol-wire.md 12)
// and shows it (STATUS utc / ntpAge). time(nullptr) is UTC once synced.
#pragma once
#include <Arduino.h>

// Start (or restart) SNTP with the saved server. Needs WiFi; does not wait.
void ntpTimeStart();
// Set the server (saved if it changed) and sync now, waiting up to waitMs for the answer. True when the clock synced within the wait.
bool ntpTimeSyncNow(const String &server, uint32_t waitMs);
// The clock has synced at least once since boot.
bool ntpTimeSynced();
// UTC seconds since 1970, 0 while not synced.
uint32_t ntpTimeUtc();
// Seconds since the last successful sync; 0xFFFFFFFF when never.
uint32_t ntpTimeAgeSec();
