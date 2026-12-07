// ntp_time.cpp - see include/ntp_time.h.

#include "ntp_time.h"
#include "log.h"
#include "settings.h"
#include <WiFi.h>
#include <time.h>
#include <esp_sntp.h>
#include <esp_system.h>
#include <esp_attr.h>

namespace {

char gServer[NTP_SERVER_MAX + 1] = "pool.ntp.org";   // lwIP keeps the pointer: it must stay alive
volatile bool gSynced = false;
volatile uint32_t gSyncMs = 0;     // millis() of the last sync (this boot)
// The last sync's UTC, kept across deep sleep (the RTC keeps the clock running there): after a wake the clock still counts as
// synced, with its real age, until the next sync (wifiOnConnected starts one as soon as WiFi is back).
RTC_DATA_ATTR uint32_t gLastSyncUtc = 0;
bool gRestored = false;

void onSync(struct timeval *) {
  gSynced = true;
  gSyncMs = millis();
  gLastSyncUtc = (uint32_t) time(nullptr);
}

// Once, on first use: a wake from deep sleep keeps the last sync (a cold boot has no clock to keep).
void restore() {
  if (gRestored) return;
  gRestored = true;
  if (esp_reset_reason() != ESP_RST_DEEPSLEEP) { gLastSyncUtc = 0; return; }
  time_t t = time(nullptr);
  if (gLastSyncUtc && t >= (time_t) gLastSyncUtc) gSynced = true;
}

void useServer(const String &s) {
  String v = s.length() ? s : String("pool.ntp.org");
  strncpy(gServer, v.c_str(), sizeof(gServer) - 1);
  gServer[sizeof(gServer) - 1] = 0;
}

void startSntp() {
  sntp_set_time_sync_notification_cb(onSync);
  configTime(0, 0, gServer);   // UTC; restarts SNTP if it runs
}

}  // namespace

void ntpTimeStart() {
  restore();
  if (WiFi.status() != WL_CONNECTED) return;   // no WiFi: no NTP (without internet SNTP simply gets no answer: the clock is left as it is)
  useServer(ntpServer);
  startSntp();
  LOGI("Time: NTP from %s\r\n", gServer);
}

bool ntpTimeSyncNow(const String &server, uint32_t waitMs) {
  restore();
  if (server.length() && server != ntpServer) {
    ntpServer = server.substring(0, NTP_SERVER_MAX);
    writeSettings();
  }
  if (WiFi.status() != WL_CONNECTED) return false;
  useServer(ntpServer);
  uint32_t before = gSyncMs;
  bool was = gSynced;
  startSntp();
  uint32_t t0 = millis();
  while (millis() - t0 < waitMs) {
    if (gSynced && (!was || gSyncMs != before)) {
      LOGI("Time: synced from %s, %lu\r\n", gServer, (unsigned long) time(nullptr));
      return true;
    }
    delay(10);
  }
  LOGW("Time: no answer from %s\r\n", gServer);
  return false;
}

bool ntpTimeSynced() { restore(); return gSynced; }

uint32_t ntpTimeUtc() {
  restore();
  if (!gSynced) return 0;
  time_t t = time(nullptr);
  return t > 1700000000 ? (uint32_t) t : 0;
}

uint32_t ntpTimeAgeSec() {
  restore();
  if (!gSynced) return 0xFFFFFFFFu;
  time_t t = time(nullptr);
  return (gLastSyncUtc && t >= (time_t) gLastSyncUtc) ? (uint32_t) (t - gLastSyncUtc) : (millis() - gSyncMs) / 1000;
}
