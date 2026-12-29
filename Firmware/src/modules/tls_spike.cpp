// tls_spike.cpp - throwaway measurement (build flag WIRSA_TLS_SPIKE): how much internal RAM do 1, 2 and 4 TLS client sessions cost with mbedTLS's own allocator,
// and with an allocator that puts mbedTLS's memory in PSRAM (mbedtls_platform_set_calloc_free)? Runs once, 25 s after boot, when WiFi is up. Results go to the log (LOGW).
#ifdef WIRSA_TLS_SPIKE
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include "mbedtls/platform.h"
#include "esp_heap_caps.h"
#include "log.h"

#ifndef WIRSA_TLS_SPIKE_HOST
#define WIRSA_TLS_SPIKE_HOST "192.168.1.10"
#endif

static void* psramCalloc(size_t n, size_t s) {
  void* p = heap_caps_calloc(n, s, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = heap_caps_calloc(n, s, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  return p;
}
static void psramFree(void* p) { heap_caps_free(p); }

static void mem(const char* tag) {
  LOGW("SPIKE %-28s internal free %6u (largest %6u, min ever %6u)  psram free %7u", tag,
       (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT), (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
       (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT), (unsigned) heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void runCase(const char* label, int n) {
  WiFiClientSecure* c[4] = {};
  char tag[40];
  snprintf(tag, sizeof tag, "%s: before %d", label, n); mem(tag);
  int up = 0;
  for (int i = 0; i < n; i++) {
    c[i] = new WiFiClientSecure(); c[i]->setInsecure();
    uint32_t t0 = millis();
    bool ok = c[i]->connect(WIRSA_TLS_SPIKE_HOST, 5600, 8000);
    LOGW("SPIKE %s: session %d connect %s in %u ms", label, i + 1, ok ? "ok" : "FAILED", (unsigned) (millis() - t0));
    if (ok) up++;
  }
  snprintf(tag, sizeof tag, "%s: %d up", label, up); mem(tag);
  int echoed = 0;
  for (int i = 0; i < n; i++) if (c[i] && c[i]->connected()) {
    c[i]->write((const uint8_t*) "ping", 4); uint32_t t0 = millis(); while (!c[i]->available() && millis() - t0 < 3000) delay(5);
    uint8_t b[8]; if (c[i]->available() && c[i]->read(b, 4) == 4 && !memcmp(b, "ping", 4)) echoed++;
  }
  LOGW("SPIKE %s: %d of %d echoed", label, echoed, up);
  for (int i = 0; i < n; i++) if (c[i]) { c[i]->stop(); delete c[i]; }
  delay(500); snprintf(tag, sizeof tag, "%s: after close", label); mem(tag);
}

#include "tls_tunnel.h"
#include <lwip/sockets.h>
static const uint8_t kReq[] = { 0x3a, 0x00, 0x09, 0xff, 0xff, 0xff, 0xff, 0xe9, 0x00, 0x62, 0x64, 0x6e, 0x5c, 0x60, 0x5c, 0x60, 0x5c, 0x62, 0x74, 0x70, 0x60, 0x72, 0x72, 0x5e, 0xd8, 0xc2, 0xc4, 0x5c, 0xd0, 0xe8, 0xda, 0xd8, 0x00, 0x00, 0x00 };
// One CTP request through the loopback listener, as the NAT would send it: preamble (destination), then the Palm's bytes. Returns the reply length.
static int tunnelOnce(const char* host, int* ms) {
  uint32_t t0 = millis(); IPAddress ip; ip.fromString(host);
  int s = socket(AF_INET, SOCK_STREAM, 0); sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons(TUN_LOCAL_PORT);
  if (connect(s, (sockaddr*) &a, sizeof a) < 0) { close(s); return -1; }
  uint8_t pre[6] = { ip[0], ip[1], ip[2], ip[3], (uint8_t) (TUN_PALM_PORT >> 8), (uint8_t) TUN_PALM_PORT };
  send(s, pre, 6, 0); send(s, kReq, sizeof kReq, 0);
  static uint8_t keep[1500]; int total = 0; uint8_t b[512]; uint32_t last = millis();
  while (millis() - last < 20000) { fd_set rs; FD_ZERO(&rs); FD_SET(s, &rs); timeval tv = { 0, 200000 }; if (select(s + 1, &rs, nullptr, nullptr, &tv) > 0) { int r = recv(s, b, sizeof b, 0); if (r <= 0) break; if (total + r <= (int) sizeof keep) memcpy(keep + total, b, r); total += r; last = millis(); } }
  close(s); *ms = millis() - t0;
  if (false && total > 0 && total < (int) sizeof keep) for (int o = 0; o < total; o += 40) { char h[96]; int n = 0; for (int i = o; i < o + 40 && i < total; i++) n += snprintf(h + n, sizeof h - n, "%02x", keep[i]); LOGW("SPIKE reply %d: %s", o, h); }
  return total;
}
static volatile int gDone = 0, gOk = 0, gMsMax = 0;
static void parTask(void* a) {
  for (int k = 0; k < 3; k++) { int ms = 0; int n = tunnelOnce(WIRSA_TLS_SPIKE_HOST, &ms); if (n > 7000) gOk++; if (ms > gMsMax) gMsMax = ms; LOGW("SPIKE par %d.%d: %d bytes %d ms", (int) (intptr_t) a, k + 1, n, ms); }
  gDone++; vTaskDelete(nullptr);
}
#ifndef WIRSA_TLS_SPIKE_MODE
#define WIRSA_TLS_SPIKE_MODE 1      // 1: bare IP (no DNS name known), 2: a DNS answer names the proxy proxy.test first
#endif
void tlsSpikePoll() {
  static int phase = 0;
  if (phase || millis() < 25000 || WiFi.status() != WL_CONNECTED) return;
  phase = 1;
  LOGW("SPIKE cert test mode %d", WIRSA_TLS_SPIKE_MODE);
  tunnelStart(); delay(6000);                         // the trusted certificates load in the background
#if WIRSA_TLS_SPIKE_MODE == 2
  { IPAddress ip; ip.fromString(WIRSA_TLS_SPIKE_HOST);
    uint8_t d[] = { 0x12, 0x34, 0x81, 0x80, 0, 1, 0, 1, 0, 0, 0, 0, 5, 'p', 'r', 'o', 'x', 'y', 4, 't', 'e', 's', 't', 0, 0, 1, 0, 1,
                    0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, ip[0], ip[1], ip[2], ip[3] };
    tunnelLearnDns(d, sizeof d); LOGW("SPIKE injected DNS answer proxy.test -> %s", WIRSA_TLS_SPIKE_HOST); }
#endif
  for (int i = 1; i <= 4; i++) { int ms = 0; int n = tunnelOnce(WIRSA_TLS_SPIKE_HOST, &ms); LOGW("SPIKE request %d: %d bytes in %d ms (7315 = the page, ~236 = the Trust page)", i, n, ms); }
  LOGW("SPIKE cert test done");
}
#endif
