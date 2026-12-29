// tls_tunnel.cpp - transparent TLS forwarder for the Palm Clipper's proxy connection (see include/tls_tunnel.h).
// One task per session (max TUN_MAX_SESSIONS); a session owns its SSL object, so it is never read and written from two threads. mbedTLS memory is placed in PSRAM
// (mbedtls_platform_set_calloc_free): a stock session costs ~39 KB of internal RAM, a PSRAM one ~3 KB (measured on the T7-S3, see the project notes).
#include "tls_tunnel.h"
#if WIRSA_FEATURE_TLSTUNNEL
#include <WiFi.h>
#include <Preferences.h>
#include <lwip/sockets.h>
#include <errno.h>
#include "esp_heap_caps.h"
#include "mbedtls/platform.h"
#include "mbedtls/ssl.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/pk.h"
#include "mbedtls/ecp.h"
#include "mbedtls/sha256.h"
#include "mbedtls/x509_crt.h"
#include "esp_system.h"
#include "sd_mount.h"
#include "vdfs.h"
#include "vdisk.h"
#include "log.h"

static volatile bool gRun = false;
static volatile int gSessions = 0;
static const uint32_t REQ_WAIT_MS = 20000;     // how long a session waits for the Palm's request after the connection was made
static int gListen = -1;
static TaskHandle_t gListenTask = nullptr;
static SemaphoreHandle_t gKeyLock = nullptr;      // one session at a time advances the device key chain
static bool gAllocSet = false;
// The last TLS session with a proxy, kept so the next connection resumes it (a ticket: no key exchange, no certificate) and a page does not wait for a full handshake.
static mbedtls_ssl_session gSess; static bool gSessHave = false; static uint32_t gSessIp = 0, gSessAt = 0; static uint16_t gSessPort = 0;
static SemaphoreHandle_t gSessLock = nullptr;
#define SESSION_KEEP_MS 1200000UL        // the proxy decides how long it honours a ticket; a session older than this is not even offered

static void* psCalloc(size_t n, size_t s) {
  void* p = heap_caps_calloc(n, s, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = heap_caps_calloc(n, s, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  return p;
}
static void psFree(void* p) { heap_caps_free(p); }

bool tunnelWants(uint16_t dstPort) { return gRun && dstPort == TUN_PALM_PORT; }

// ---- small helpers ----
static bool waitFd(int fd, bool wr, uint32_t ms) {
  fd_set s; FD_ZERO(&s); FD_SET(fd, &s); timeval tv = { (time_t) (ms / 1000), (suseconds_t) ((ms % 1000) * 1000) };
  return select(fd + 1, wr ? nullptr : &s, wr ? &s : nullptr, nullptr, &tv) > 0;
}
static int sockSend(void* ctx, const unsigned char* b, size_t n) {
  int r = send(*(int*) ctx, b, n, MSG_DONTWAIT);
  if (r < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
  return r;
}
static int sockRecv(void* ctx, unsigned char* b, size_t n) {
  int r = recv(*(int*) ctx, b, n, MSG_DONTWAIT);
  if (r < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_NET_RECV_FAILED;
  if (r == 0) return MBEDTLS_ERR_NET_CONN_RESET;
  return r;
}

// blocking read/write of exactly n bytes through TLS with a deadline
static bool tlsWriteAll(mbedtls_ssl_context* ssl, int fd, const uint8_t* b, size_t n, uint32_t ms) {
  uint32_t t0 = millis();
  while (n) {
    int r = mbedtls_ssl_write(ssl, b, n);
    if (r > 0) { b += r; n -= r; continue; }
    if (r == MBEDTLS_ERR_SSL_WANT_WRITE) { if (!waitFd(fd, true, 200) && millis() - t0 > ms) return false; }
    else if (r == MBEDTLS_ERR_SSL_WANT_READ) { if (!waitFd(fd, false, 200) && millis() - t0 > ms) return false; }
    else return false;
    if (millis() - t0 > ms) return false;
  }
  return true;
}
static bool tlsReadAll(mbedtls_ssl_context* ssl, int fd, uint8_t* b, size_t n, uint32_t ms) {
  uint32_t t0 = millis();
  while (n) {
    int r = mbedtls_ssl_read(ssl, b, n);
    if (r > 0) { b += r; n -= r; continue; }
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) waitFd(fd, r == MBEDTLS_ERR_SSL_WANT_WRITE, 200);
    else return false;
    if (millis() - t0 > ms) return false;
  }
  return true;
}

// ---- device key and pins in NVS ----
static bool keyToSpki(mbedtls_pk_context* pk, uint8_t* out, size_t* n) {          // SubjectPublicKeyInfo DER, as wire.py's spki()
  uint8_t tmp[128]; int r = mbedtls_pk_write_pubkey_der(pk, tmp, sizeof tmp);
  if (r <= 0) return false;
  memcpy(out, tmp + sizeof tmp - r, r); *n = r; return true;
}
static bool genKey(mbedtls_pk_context* pk, mbedtls_ctr_drbg_context* drbg) {
  mbedtls_pk_init(pk);
  if (mbedtls_pk_setup(pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) != 0) return false;
  return mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(*pk), mbedtls_ctr_drbg_random, drbg) == 0;
}
static String pinName(uint32_t ip, uint16_t port) {
  char k[16]; uint32_t h = 2166136261u; uint8_t b[6] = { (uint8_t) (ip >> 24), (uint8_t) (ip >> 16), (uint8_t) (ip >> 8), (uint8_t) ip, (uint8_t) (port >> 8), (uint8_t) port };
  for (int i = 0; i < 6; i++) { h ^= b[i]; h *= 16777619u; }
  snprintf(k, sizeof k, "p%08x", (unsigned) h); return String(k);
}



// ---- names the Palm resolved (from the DNS answers the NAT forwards), so a CA-signed certificate can be checked against the name ----
struct DnsName { uint32_t ip; char name[64]; };
static DnsName gDns[8]; static uint8_t gDnsNext = 0; static portMUX_TYPE gDnsMux = portMUX_INITIALIZER_UNLOCKED;
static size_t dnsSkipName(const uint8_t* m, size_t len, size_t o, char* out, size_t cap) {      // returns the offset after the name; out gets it dotted (no compression in questions)
  size_t w = 0;
  while (o < len) {
    uint8_t l = m[o];
    if (l == 0) return o + 1;
    if ((l & 0xC0) == 0xC0) return o + 2;
    o++; if (o + l > len) return len;
    if (out) { if (w && w + 1 < cap) out[w++] = '.'; for (uint8_t i = 0; i < l && w + 1 < cap; i++) out[w++] = (char) m[o + i]; out[w] = 0; }
    o += l;
  }
  return len;
}
void tunnelLearnDns(const uint8_t* m, size_t len) {
  if (len < 12 || !(m[2] & 0x80)) return;                                  // a response
  uint16_t qd = (m[4] << 8) | m[5], an = (m[6] << 8) | m[7]; if (qd != 1 || an == 0) return;
  char name[64] = ""; size_t o = dnsSkipName(m, len, 12, name, sizeof name) + 4; if (!name[0]) return;
  for (uint16_t i = 0; i < an && o + 10 <= len; i++) {
    o = dnsSkipName(m, len, o, nullptr, 0); if (o + 10 > len) return;
    uint16_t type = (m[o] << 8) | m[o + 1], rd = (m[o + 8] << 8) | m[o + 9]; o += 10;
    if (type == 1 && rd == 4 && o + 4 <= len) {
      uint32_t ip = ((uint32_t) m[o] << 24) | (m[o + 1] << 16) | (m[o + 2] << 8) | m[o + 3];
      portENTER_CRITICAL(&gDnsMux); gDns[gDnsNext].ip = ip; strlcpy(gDns[gDnsNext].name, name, sizeof gDns[0].name); gDnsNext = (gDnsNext + 1) % 8; portEXIT_CRITICAL(&gDnsMux);
    }
    o += rd;
  }
}
static bool nameFor(uint32_t ip, char* out, size_t cap) {
  bool f = false; portENTER_CRITICAL(&gDnsMux);
  for (int i = 0; i < 8; i++) if (gDns[i].ip == ip && gDns[i].name[0]) { strlcpy(out, gDns[i].name, cap); f = true; }
  portEXIT_CRITICAL(&gDnsMux); return f;
}

// ---- trusted certificates: every .pem in /WebClip/certs on the SD card and on the virtual card (CA.pem is the root bundle kept on the virtual card; the user adds
// their own roots or a self-signed proxy certificate beside it). Read once per SLIP session. ----
static mbedtls_x509_crt gCa; static bool gCaInit = false, gCaTried = false, gCaHave = false;
static SemaphoreHandle_t gCaLock = nullptr;
static int loadPemDir(fs::FS& fsys, const char* dir, const char* label) {
  File d = fsys.open(dir); if (!d || !d.isDirectory()) return 0;
  int files = 0;
  for (File f = d.openNextFile(); f; f = d.openNextFile()) {
    String nm = f.name(); nm.toLowerCase();
    if (f.isDirectory() || !nm.endsWith(".pem")) { f.close(); continue; }
    size_t n = f.size();
    if (n < 100 || n > 600000) { LOGW("Tunnel: certs: %s skipped (size %u)", f.name(), (unsigned) n); f.close(); continue; }
    uint8_t* b = (uint8_t*) heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM);
    if (b) {
      size_t r = f.read(b, n); b[r] = 0;
      int rc = mbedtls_x509_crt_parse(&gCa, b, r + 1);     // > 0: that many certificates in the file were unusable (expired roots etc.), the rest is loaded
      LOGI("Tunnel: certs: %s %s (%d unusable)", label, f.name(), rc < 0 ? -1 : rc);
      if (rc >= 0) files++;
      free(b);
    }
    f.close();
  }
  d.close(); return files;
}
static bool caReady() {
  if (!gCaLock) return false;
  xSemaphoreTake(gCaLock, portMAX_DELAY);
  if (!gCaTried) {
    gCaTried = true;
    if (gCaInit) mbedtls_x509_crt_free(&gCa);
    mbedtls_x509_crt_init(&gCa); gCaInit = true;
    uint32_t t0 = millis(); int files = 0;
    if (sdMount()) files += loadPemDir(SD, "/WebClip/certs", "SD");
    if (vdiskPresent() && vdfsMount()) { files += loadPemDir(vdfs(), "/WebClip/certs", "ESP32"); vdfsUnmount(); }     // mounting is counted: safe beside the FTP server or HotSync
    gCaHave = files > 0 && gCa.version != 0;
    LOGW(gCaHave ? "Tunnel: trusted certificates loaded (%d file(s), %u ms)" : "Tunnel: no certificates in /WebClip/certs (%d) - proxies are trusted by pin", files, (unsigned) (millis() - t0));
  }
  bool h = gCaHave; xSemaphoreGive(gCaLock); return h;
}
// Is this certificate itself one of the trusted ones (a self-signed proxy certificate the user installed)?
static bool isTrustedLeaf(const mbedtls_x509_crt* c) {
  for (const mbedtls_x509_crt* t = &gCa; t && t->version; t = t->next)
    if (t->raw.len == c->raw.len && memcmp(t->raw.p, c->raw.p, c->raw.len) == 0) return true;
  return false;
}

// ---- the Trust pages: CML built here, answered to the Clipper in place of the proxy ----
// Bit writer and the few CML tags needed (encoding as apps/webclip/lib/cml.py).
template <int N> struct BwT {
  uint8_t b[N]; uint32_t n; bool ovf;
  BwT() : n(0), ovf(false) { memset(b, 0, sizeof b); }
  void put(uint32_t v, int k) { for (int i = k - 1; i >= 0; i--) { if (n >= sizeof b * 8) { ovf = true; return; } if ((v >> i) & 1) b[n >> 3] |= 0x80 >> (n & 7); n++; } }
  void uintv(uint32_t v) { if (v == 0) put(0, 1); else if (v < 8) { put(2, 2); put(v, 3); } else if (v < 64) { put(6, 3); put(v, 6); } else if (v < 65536) { put(14, 4); put(v, 16); } else { put(15, 4); put(v, 32); } }
  void text(const char* t) { for (; *t; t++) { unsigned char c = *t; if (c >= 'a' && c <= 'z') put(c - 'a' + 6, 5); else if (c == ' ') put(5, 5); else if (c == '\n') put(4, 5); else { put(2, 5); put(c, 8); } } }
  void textz(const char* t) { text(t); put(0, 5); }
  void tag(int id) { put(1, 5); put(id, 8); }
  void heading(const char* t) { tag(0x0A); put(0, 1); text(t); put(0, 5); }
  void button(const char* href, const char* label) { tag(0x11); put(0, 2); put(0x21, 8); textz(href); text(label); put(0, 5); }
  void linkText(const char* href, const char* label) { tag(0x11); put(0, 2); put(0x20, 8); textz(href); text(label); put(0, 5); }
};
typedef BwT<1400> Bw;     // a page; built on the heap (a task stack is only 12 KB)
static bool sendPage(int fd, Bw& page) {                    // CTP response: [A total length][B result 0][hasURL 0][hasExt 1][ext 133 = 0][end], then the content
  if (page.ovf) return false;
  uint32_t cl = (page.n + 7) / 8;
  for (uint32_t guess = cl + 1; guess <= cl + 8; guess++) {
    BwT<24> h; h.uintv(guess); h.uintv(0); h.put(0, 1); h.put(1, 1); h.put(133, 8); h.put(1, 8); h.put(0, 8); h.put(0, 8);
    uint32_t hb = (h.n + 7) / 8;
    if (hb + cl == guess) {
      uint8_t* out = (uint8_t*) malloc(hb + cl); if (!out) return false; memcpy(out, h.b, hb); memcpy(out + hb, page.b, cl);
      size_t off = 0, tot = hb + cl; uint32_t t0 = millis();
      while (off < tot && millis() - t0 < 5000) { int r = send(fd, out + off, tot - off, MSG_DONTWAIT); if (r > 0) off += r; else if (errno == EAGAIN || errno == EWOULDBLOCK) delay(10); else { free(out); return false; } }
      free(out); return off == tot;
    }
  }
  return false;
}
static void fp8(const uint8_t* hash, char* out) {            // first 16 bytes as 8 groups of 4 hex digits, two lines (the proxy prints the same)
  static const char* hx = "0123456789ABCDEF"; int o = 0;
  for (int i = 0; i < 16; i++) { out[o++] = hx[hash[i] >> 4]; out[o++] = hx[hash[i] & 15]; if (i % 2 == 1 && i != 15) out[o++] = (i == 7) ? '\n' : ' '; }
  out[o] = 0;
}

struct Pending { bool used, changed; uint32_t ip; uint16_t port; uint8_t hash[32], old[32]; char url[320]; uint32_t t; };
static Pending gPend;
static SemaphoreHandle_t gPendLock = nullptr;
#define PEND_MS 600000UL


static void pageTrust(int fd, const Pending& p) {
  Bw& w = *new Bw(); char k[48], a[24]; fp8(p.hash, k); snprintf(a, sizeof a, "%u.%u.%u.%u", (unsigned) (p.ip >> 24), (unsigned) ((p.ip >> 16) & 255), (unsigned) ((p.ip >> 8) & 255), (unsigned) (p.ip & 255));
  w.textz("Trust this proxy?"); w.heading("Trust this proxy?");
  w.text("\nFirst connection to\n"); w.text(a); w.text(" port "); char pt[8]; snprintf(pt, sizeof pt, "%u", p.port); w.text(pt);
  w.text("\n\nKey:\n"); w.text(k); w.text("\n\nCompare with the key your proxy shows when it starts.\n\n");
  w.button("http://wirsa.trust/y", "Trust"); w.text(" "); w.button("http://wirsa.trust/n", "Cancel"); w.tag(0x71); sendPage(fd, w); delete &w;
}
static void pageChanged(int fd, const Pending& p) {
  Bw& w = *new Bw(); char k[48], o[48], a[24]; fp8(p.hash, k); fp8(p.old, o); snprintf(a, sizeof a, "%u.%u.%u.%u", (unsigned) (p.ip >> 24), (unsigned) ((p.ip >> 16) & 255), (unsigned) ((p.ip >> 8) & 255), (unsigned) (p.ip & 255));
  w.textz("Proxy key changed"); w.heading("Proxy key changed");
  w.text("\n"); w.text(a); w.text(" now shows a different key.\n\nPinned:\n"); w.text(o); w.text("\n\nNow:\n"); w.text(k); w.text("\n\nNothing was sent.\n\n");
  w.button("http://wirsa.trust/r", "Replace key"); w.text(" "); w.button("http://wirsa.trust/n", "Cancel"); w.tag(0x71); sendPage(fd, w); delete &w;
}
static void pageNote(int fd, const char* title, const char* body, const char* contUrl) {
  Bw& w = *new Bw(); w.textz(title); w.heading(title); w.text("\n"); w.text(body); w.text("\n");
  if (contUrl && *contUrl) { char href[340]; snprintf(href, sizeof href, "http://%s", contUrl); w.linkText(href, "Continue"); }
  w.tag(0x71); sendPage(fd, w); delete &w;
}
static void pageReplaceAsk(int fd) {
  Bw& w = *new Bw(); w.textz("Replace the key?"); w.heading("Replace the key?");
  w.text("\nThe pinned key of this proxy will be replaced by the new one. Do this only if you changed the proxy's key yourself.\n\n");
  w.button("http://wirsa.trust/ry", "Yes, replace"); w.text(" "); w.button("http://wirsa.trust/rn", "No"); w.tag(0x71); sendPage(fd, w); delete &w;
}

// The Clipper's request: 71 fixed bits, then the URL as 5-bit CTP symbols (bit 70 set) or 8-bit characters. Returns the URL without a scheme.
static inline uint32_t reqBit(const uint8_t* r, size_t i) { return (r[i >> 3] >> (7 - (i & 7))) & 1; }
static uint32_t reqBits(const uint8_t* r, size_t i, int k) { uint32_t v = 0; for (int q = 0; q < k; q++) v = (v << 1) | reqBit(r, i + q); return v; }
static void urlAdd(char* out, size_t cap, size_t* o, const char* t) { while (*t && *o + 1 < cap) out[(*o)++] = *t++; }
// One UIntV of the request header (0: 1 bit; 10+3, 110+6, 1110+16, 1111+32 bits). False when the request ends first.
static bool reqUintV(const uint8_t* r, size_t nb, size_t* j, uint32_t* v) {
  static const uint8_t pre[5] = { 0, 2, 3, 4, 4 }, val[5] = { 0, 3, 6, 16, 32 };
  if (*j >= nb) return false;
  int k = 0; while (k < 4 && reqBit(r, *j + k)) k++;                     // the number of leading 1 bits (at most 4) picks the form
  size_t used = k == 0 ? 1 : pre[k];
  if (*j + used + val[k] > nb) return false;
  *v = val[k] ? reqBits(r, *j + used, val[k]) : 0; *j += used + val[k]; return true;
}
// The Clipper's header holds its Graphics setting (0 No Images, 1 Fastest, 2 Standard, 3 Best) as a UIntV, so the address-encoding flag is bit 66 with No Images and bit 70 otherwise.
static size_t reqEncPos(const uint8_t* r, size_t nb) {
  size_t j = 0; uint32_t v[5], z, q;
  for (int i = 0; i < 5; i++) if (!reqUintV(r, nb, &j, &v[i])) return 70;
  if (v[0] != 0 || v[1] != 0 || v[2] != 0x8002) return 70;
  if (!reqUintV(r, nb, &j, &z) || !reqUintV(r, nb, &j, &q) || q > 3 || j + 6 > nb) return 70;
  return j + 5;
}
static bool parseUrl(const uint8_t* r, size_t n, char* out, size_t cap) {
  size_t nb = n * 8, o = 0; if (nb < 80) return false;
  size_t enc = reqEncPos(r, nb), j = enc + 1;
  if (reqBit(r, enc)) {
    while (j + 5 <= nb) {
      uint32_t v = reqBits(r, j, 5); j += 5;
      if (v == 0) break;
      else if (v == 1) { if (j + 8 > nb) break; char c[2]; c[0] = (char) reqBits(r, j, 8); c[1] = 0; j += 8; urlAdd(out, cap, &o, c); }
      else if (v == 2) urlAdd(out, cap, &o, ".com");
      else if (v == 3) urlAdd(out, cap, &o, "www.");
      else if (v == 4) urlAdd(out, cap, &o, "/");
      else if (v == 5) urlAdd(out, cap, &o, ".");
      else { char c[2]; c[0] = (char) (0x61 + (int) v - 6); c[1] = 0; urlAdd(out, cap, &o, c); }
    }
  } else {
    while (j + 8 <= nb) { uint32_t v = reqBits(r, j, 8); j += 8; if (!v) break; char c[2]; c[0] = (char) v; c[1] = 0; urlAdd(out, cap, &o, c); }
  }
  out[o] = 0; return o > 0;
}

// ---- the session ----
static void sessionTask(void* arg) {
  int local = (int) (intptr_t) arg, up = -1;
  mbedtls_ssl_context ssl; mbedtls_ssl_config conf; mbedtls_entropy_context ent; mbedtls_ctr_drbg_context drbg;
  mbedtls_ssl_init(&ssl); mbedtls_ssl_config_init(&conf); mbedtls_entropy_init(&ent); mbedtls_ctr_drbg_init(&drbg);
  bool tlsUp = false, locked = false;
  uint8_t* req = nullptr; size_t reqLen = 0;
  mbedtls_pk_context nxt; mbedtls_pk_init(&nxt);
  do {
    uint8_t pre[6];
    int got = 0; uint32_t t0 = millis();
    while (got < 6 && millis() - t0 < 5000) { if (!waitFd(local, false, 500)) continue; int r = recv(local, pre + got, 6 - got, 0); if (r <= 0) break; got += r; }
    if (got < 6) { LOGW("Tunnel: no preamble"); break; }
    uint32_t ip = ((uint32_t) pre[0] << 24) | (pre[1] << 16) | (pre[2] << 8) | pre[3]; uint16_t port = (pre[4] << 8) | pre[5];
    IPAddress dip(pre[0], pre[1], pre[2], pre[3]);
    LOGI("Tunnel: %s:%u", dip.toString().c_str(), port);

    // The Palm's request, read whole (it is small): its URL decides whether this is one of our own Trust links. It is sent upstream after the exchange.
    req = (uint8_t*) heap_caps_malloc(1024, MALLOC_CAP_SPIRAM); if (!req) break;
    uint32_t tq0 = millis();
    // The preamble is read the moment WiRSa connects to this task, before the Palm has even been sent its SYN-ACK. The request follows only after that SYN-ACK got through the
    // serial line and the Palm answered; one lost SYN-ACK costs the Palm's SYN retransmit (a few seconds), so a short wait here dropped the session and the Clipper saw a dead proxy.
    { uint32_t tq = millis(), lastRx = 0;
      while (millis() - tq < REQ_WAIT_MS && reqLen < 1024) {
        if (!waitFd(local, false, lastRx ? 120 : 300)) { if (lastRx) break; continue; }
        int r = recv(local, req + reqLen, 1024 - reqLen, 0); if (r <= 0) break; reqLen += r; lastRx = millis();
      } }
    if (reqLen == 0) { LOGW("Tunnel: no request from the Palm within %u ms", (unsigned) (millis() - tq0)); break; }
    char url[320]; bool haveUrl = parseUrl(req, reqLen, url, sizeof url);
    LOGV("Tunnel: request %u bytes, url \"%s\"", (unsigned) reqLen, haveUrl ? url : "(none)");
    if (haveUrl && strncmp(url, "wirsa.trust/", 12) == 0) {
      const char* act = url + 12; bool ok = false;
      xSemaphoreTake(gPendLock, portMAX_DELAY);
      Pending pd = gPend; bool fresh = pd.used && millis() - pd.t < PEND_MS;
      if (!strcmp(act, "y") && fresh && !pd.changed) {
        Preferences nv2; nv2.begin("wtunp", false); nv2.putBytes(pinName(pd.ip, pd.port).c_str(), pd.hash, 32); nv2.end(); gPend.used = false; ok = true;
        LOGW("Tunnel: pinned %u.%u.%u.%u:%u (trusted on the Palm)", (unsigned) (pd.ip >> 24), (unsigned) ((pd.ip >> 16) & 255), (unsigned) ((pd.ip >> 8) & 255), (unsigned) (pd.ip & 255), pd.port);
        xSemaphoreGive(gPendLock); pageNote(local, "Pinned", "The key is trusted. Tap Continue to load the page.", pd.url);
      } else if (!strcmp(act, "r") && fresh && pd.changed) { xSemaphoreGive(gPendLock); pageReplaceAsk(local); ok = true; }
      else if (!strcmp(act, "ry") && fresh && pd.changed) {
        Preferences nv2; nv2.begin("wtunp", false); nv2.putBytes(pinName(pd.ip, pd.port).c_str(), pd.hash, 32); nv2.end(); gPend.used = false; ok = true;
        LOGW("Tunnel: pin REPLACED for %u.%u.%u.%u:%u (confirmed on the Palm)", (unsigned) (pd.ip >> 24), (unsigned) ((pd.ip >> 16) & 255), (unsigned) ((pd.ip >> 8) & 255), (unsigned) (pd.ip & 255), pd.port);
        xSemaphoreGive(gPendLock); pageNote(local, "Key replaced", "The new key is pinned. Tap Continue to load the page.", pd.url);
      } else if (!strcmp(act, "n") || !strcmp(act, "rn")) { gPend.used = false; xSemaphoreGive(gPendLock); pageNote(local, "Not trusted", "Nothing was sent.", nullptr); ok = true; }
      else { xSemaphoreGive(gPendLock); pageNote(local, "Nothing to confirm", "This request has expired. Load the page again.", nullptr); ok = true; }
      (void) ok; break;
    }

    if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent, (const uint8_t*) "wirsa-tun", 9) != 0) break;
    up = socket(AF_INET, SOCK_STREAM, 0); if (up < 0) break;
    fcntl(up, F_SETFL, fcntl(up, F_GETFL, 0) | O_NONBLOCK);
    sockaddr_in sa = {}; sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(ip); sa.sin_port = htons(port);
    int cr = connect(up, (sockaddr*) &sa, sizeof sa);
    if (cr < 0 && errno != EINPROGRESS) { LOGW("Tunnel: connect failed %d", errno); break; }
    if (cr < 0) {
      if (!waitFd(up, true, 6000)) { LOGW("Tunnel: connect timed out"); break; }
      int se = 0; socklen_t sl = sizeof se; getsockopt(up, SOL_SOCKET, SO_ERROR, &se, &sl); if (se) { LOGW("Tunnel: connect error %d", se); break; }
    }
    int one = 1; setsockopt(up, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

    mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    char host[64] = ""; bool haveName = nameFor(ip, host, sizeof host);
    bool useCa = caReady();                                                     // trusted certificates exist: check the proxy's certificate against them
    if (useCa) { mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_OPTIONAL); mbedtls_ssl_conf_ca_chain(&conf, &gCa, nullptr); }
    else mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);            // otherwise trust is by the pinned key, checked below
    mbedtls_ssl_conf_min_version(&conf, MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3);
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
    if (mbedtls_ssl_setup(&ssl, &conf) != 0) break;
    if (useCa && haveName) mbedtls_ssl_set_hostname(&ssl, host);       // with a name the certificate must match it
    mbedtls_ssl_set_bio(&ssl, &up, sockSend, sockRecv, nullptr);
    bool offered = false;
    xSemaphoreTake(gSessLock, portMAX_DELAY);
    if (gSessHave && gSessIp == ip && gSessPort == port && millis() - gSessAt < SESSION_KEEP_MS && mbedtls_ssl_set_session(&ssl, &gSess) == 0) offered = true;
    xSemaphoreGive(gSessLock);
    uint32_t h0 = millis(); int hr;
    while ((hr = mbedtls_ssl_handshake(&ssl)) != 0) {
      if (hr == MBEDTLS_ERR_SSL_WANT_READ) waitFd(up, false, 200); else if (hr == MBEDTLS_ERR_SSL_WANT_WRITE) waitFd(up, true, 200);
      else { LOGW("Tunnel: TLS handshake failed -0x%04x", -hr); break; }
      if (millis() - h0 > 10000) { hr = -1; LOGW("Tunnel: TLS handshake timed out"); break; }
    }
    if (hr != 0) break;
    tlsUp = true;
#ifdef WIRSA_TLS_SPIKE
    LOGW("Tunnel: TLS %s, handshake %u ms", offered ? "resume offered" : "full", (unsigned) (millis() - h0));
#endif
    LOGV("Tunnel: TLS %s, handshake %u ms", offered ? "resume offered" : "full", (unsigned) (millis() - h0));
    { mbedtls_ssl_session ns; mbedtls_ssl_session_init(&ns);
      if (mbedtls_ssl_get_session(&ssl, &ns) == 0) {
        xSemaphoreTake(gSessLock, portMAX_DELAY);
        if (gSessHave) mbedtls_ssl_session_free(&gSess);
        gSess = ns; gSessHave = true; gSessIp = ip; gSessPort = port; gSessAt = millis();      // ns now belongs to gSess
        xSemaphoreGive(gSessLock);
      } else mbedtls_ssl_session_free(&ns); }

    // No name (the Palm gave an IP): a chain check alone would accept any certificate a CA signed, so only a certificate the user installed itself counts.
    bool caOk = false;
    if (useCa && mbedtls_ssl_get_verify_result(&ssl) == 0) { const mbedtls_x509_crt* lf = mbedtls_ssl_get_peer_cert(&ssl); caOk = haveName || (lf && isTrustedLeaf(lf)); }
    if (caOk) LOGI("Tunnel: certificate verified by the trusted certificates%s%s", haveName ? " for " : "", haveName ? host : "");
    else if (useCa) LOGW("Tunnel: certificate not accepted by the trusted certificates (0x%x) - using the pin", (unsigned) mbedtls_ssl_get_verify_result(&ssl));
    // pin: SHA-256 of the server's SubjectPublicKeyInfo (survives certificate renewals with the same key)
    const mbedtls_x509_crt* pc = mbedtls_ssl_get_peer_cert(&ssl); if (!pc) break;
    uint8_t spkiBuf[160], hash[32]; size_t sl2 = 0;
    { mbedtls_pk_context* pp = (mbedtls_pk_context*) &pc->pk; if (!keyToSpki(pp, spkiBuf, &sl2)) break; }
    mbedtls_sha256(spkiBuf, sl2, hash, 0);
    Preferences nv; nv.begin("wtunp", false);
    String pk = pinName(ip, port); uint8_t stored[32];
    bool known = nv.getBytesLength(pk.c_str()) == 32; if (known) nv.getBytes(pk.c_str(), stored, 32);
    nv.end();
    if (!caOk && (!known || memcmp(stored, hash, 32) != 0)) {                // ask on the Palm: a first-seen key, or one that changed (never forwarded)
      Pending np = {}; np.used = true; np.changed = known; np.ip = ip; np.port = port; memcpy(np.hash, hash, 32); if (known) memcpy(np.old, stored, 32);
      np.t = millis(); strlcpy(np.url, haveUrl ? url : "", sizeof np.url);
      xSemaphoreTake(gPendLock, portMAX_DELAY); gPend = np; xSemaphoreGive(gPendLock);
      LOGW("Tunnel: %s key for %s:%u - asking on the Palm", known ? "CHANGED" : "new", dip.toString().c_str(), port);
      if (known) pageChanged(local, np); else pageTrust(local, np);
      break;
    }

    // admission exchange (wire.py): hello with the current and the next device key, nonce, signature, status
    xSemaphoreTake(gKeyLock, portMAX_DELAY); locked = true;
    mbedtls_pk_context cur; mbedtls_pk_init(&cur);
    nv.begin("wtun", false);
    bool haveCur = false;
    size_t kl = nv.getBytesLength("cur");
    if (kl > 0 && kl < 200) { uint8_t kb[200]; nv.getBytes("cur", kb, kl); haveCur = mbedtls_pk_parse_key(&cur, kb, kl, nullptr, 0) == 0; }
    if (!haveCur) {
      mbedtls_pk_free(&cur); if (!genKey(&cur, &drbg)) { nv.end(); break; }
      uint8_t kb[200]; int n = mbedtls_pk_write_key_der(&cur, kb, sizeof kb); nv.putBytes("cur", kb + sizeof kb - n, n); LOGW("Tunnel: device key created");
    }
    if (!genKey(&nxt, &drbg)) { mbedtls_pk_free(&cur); nv.end(); break; }
    uint8_t cs[128], ns[128]; size_t cl = 0, nl = 0;
    keyToSpki(&cur, cs, &cl); keyToSpki(&nxt, ns, &nl);
    uint8_t hello[4 + 2 + 128 + 2 + 128]; size_t hp = 0;
    memcpy(hello, "WRS1", 4); hp = 4;
    hello[hp++] = cl >> 8; hello[hp++] = cl; memcpy(hello + hp, cs, cl); hp += cl;
    hello[hp++] = nl >> 8; hello[hp++] = nl; memcpy(hello + hp, ns, nl); hp += nl;
    uint8_t nonce[32]; bool ok = tlsWriteAll(&ssl, up, hello, hp, 8000) && tlsReadAll(&ssl, up, nonce, 32, 8000);
    uint8_t sig[80]; size_t siglen = 0;
    if (ok) {
      uint8_t msg[8 + 32 + 128], dg[32]; memcpy(msg, "WRS1auth", 8); memcpy(msg + 8, nonce, 32); memcpy(msg + 40, ns, nl);
      mbedtls_sha256(msg, 40 + nl, dg, 0);
      ok = mbedtls_pk_sign(&cur, MBEDTLS_MD_SHA256, dg, 32, sig, &siglen, mbedtls_ctr_drbg_random, &drbg) == 0;
    }
    uint8_t st = 255;
    if (ok) { uint8_t sb[2 + 80]; sb[0] = siglen >> 8; sb[1] = siglen; memcpy(sb + 2, sig, siglen); ok = tlsWriteAll(&ssl, up, sb, 2 + siglen, 8000) && tlsReadAll(&ssl, up, &st, 1, 8000); }
    if (ok && st == 0) {                                                  // admitted: the next key becomes the current one
      uint8_t kb[200]; int n = mbedtls_pk_write_key_der(&nxt, kb, sizeof kb); nv.putBytes("cur", kb + sizeof kb - n, n);
    }
    nv.end(); mbedtls_pk_free(&cur);
    xSemaphoreGive(gKeyLock); locked = false;
    if (!ok || st != 0) { LOGW("Tunnel: proxy answered %s", !ok ? "nothing" : st == 1 ? "refused (device not admitted)" : st == 2 ? "rate limit" : "unknown"); break; }
    LOGI("Tunnel: admitted, key rotated (setup %u ms)", (unsigned) (millis() - h0));

    // relay: one thread owns the SSL object
    fcntl(local, F_SETFL, fcntl(local, F_GETFL, 0) | O_NONBLOCK);
    uint8_t* b1 = (uint8_t*) heap_caps_malloc(4096, MALLOC_CAP_SPIRAM); uint8_t* b2 = (uint8_t*) heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!b1 || !b2) { free(b1); free(b2); break; }
    size_t l1 = 0, p1 = 0, l2 = 0, p2 = 0;
    if (reqLen) { memcpy(b1, req, reqLen); l1 = reqLen; }            // l1: bytes from the Palm waiting for TLS; l2: bytes from TLS waiting for the Palm
    bool eofLocal = false, eofUp = false, shutLocal = false;
    uint32_t lastAct = millis();
    while (gRun) {
      bool prog = false;
      if (!eofLocal && l1 == 0) { int r = recv(local, b1, 4096, MSG_DONTWAIT); if (r > 0) { l1 = r; p1 = 0; prog = true; } else if (r == 0) eofLocal = true; }
      if (l1 > p1) { int r = mbedtls_ssl_write(&ssl, b1 + p1, l1 - p1); if (r > 0) { p1 += r; prog = true; if (p1 == l1) l1 = p1 = 0; } else if (r != MBEDTLS_ERR_SSL_WANT_WRITE && r != MBEDTLS_ERR_SSL_WANT_READ) break; }
      if (!eofUp && l2 == 0) {
        int r = mbedtls_ssl_read(&ssl, b2, 4096);
        if (r > 0) { l2 = r; p2 = 0; prog = true; }
        else if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == MBEDTLS_ERR_NET_CONN_RESET) eofUp = true;
        else if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) eofUp = true;
      }
      if (l2 > p2) { int r = send(local, b2 + p2, l2 - p2, MSG_DONTWAIT); if (r > 0) { p2 += r; prog = true; if (p2 == l2) l2 = p2 = 0; } else if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK) break; }
      if (eofLocal && l1 == 0 && !shutLocal) { mbedtls_ssl_close_notify(&ssl); shutLocal = true; }
      if (eofUp && l2 == 0) { break; }
      if (shutLocal && eofUp && l2 == 0) break;
      if (prog) lastAct = millis();
      else {
        if (millis() - lastAct > 120000) break;
        fd_set rs; FD_ZERO(&rs); int mx = local; FD_SET(local, &rs); FD_SET(up, &rs); if (up > mx) mx = up;
        timeval tv = { 0, 50000 };
        if (mbedtls_ssl_get_bytes_avail(&ssl) == 0) select(mx + 1, &rs, nullptr, nullptr, &tv);
      }
    }
    free(b1); free(b2);
  } while (0);
  if (locked) xSemaphoreGive(gKeyLock);
  if (req) free(req);
  if (tlsUp) mbedtls_ssl_close_notify(&ssl);
  mbedtls_pk_free(&nxt); mbedtls_ssl_free(&ssl); mbedtls_ssl_config_free(&conf); mbedtls_ctr_drbg_free(&drbg); mbedtls_entropy_free(&ent);
  if (up >= 0) close(up);
  close(local);
  gSessions--;
  vTaskDelete(nullptr);
}

static void listenTask(void*) {
  caReady();                                   // read the trusted certificates now, so the first page does not wait for them
  while (gRun) {
    fd_set rs; FD_ZERO(&rs); FD_SET(gListen, &rs); timeval tv = { 0, 500000 };
    if (select(gListen + 1, &rs, nullptr, nullptr, &tv) <= 0) continue;
    int c = accept(gListen, nullptr, nullptr); if (c < 0) continue;
    if (gSessions >= TUN_MAX_SESSIONS) { LOGW("Tunnel: %d sessions already, refused", TUN_MAX_SESSIONS); close(c); continue; }
    gSessions++;
    if (xTaskCreate(sessionTask, "tun", 14336, (void*) (intptr_t) c, 1, nullptr) != pdPASS) { gSessions--; close(c); }
  }
  close(gListen); gListen = -1; gListenTask = nullptr; vTaskDelete(nullptr);
}

void tunnelStart() {
  if (gRun) return;
  static bool resetChecked = false;
  if (!resetChecked) {                                   // pins are forgotten on a power-on or reset-button restart, kept across deep-sleep wakes, software restarts and crashes
    resetChecked = true; esp_reset_reason_t rr = esp_reset_reason();
    if (rr != ESP_RST_DEEPSLEEP && rr != ESP_RST_SW && rr != ESP_RST_PANIC && rr != ESP_RST_INT_WDT && rr != ESP_RST_TASK_WDT && rr != ESP_RST_WDT) {
      Preferences np; np.begin("wtunp", false); np.clear(); np.end(); LOGW("Tunnel: restart (reason %d) - proxy pins forgotten", (int) rr);
    }
  }
  gCaTried = false;                                      // the CA bundle is read again for each SLIP session
#ifdef WIRSA_TUN_FORGET_PIN_IP      // test aid: forget the pin of this proxy at every start, so the Trust page can be tried again
  { IPAddress fi; fi.fromString(WIRSA_TUN_FORGET_PIN_IP); Preferences nv; nv.begin("wtunp", false); nv.remove(pinName(((uint32_t) fi[0] << 24) | (fi[1] << 16) | (fi[2] << 8) | fi[3], TUN_PALM_PORT).c_str()); nv.end(); LOGW("Tunnel: test aid - pin of %s forgotten", WIRSA_TUN_FORGET_PIN_IP); }
#endif
  if (!gAllocSet) { mbedtls_platform_set_calloc_free(psCalloc, psFree); gAllocSet = true; }
  if (!gKeyLock) gKeyLock = xSemaphoreCreateMutex();
  if (!gPendLock) gPendLock = xSemaphoreCreateMutex();
  if (!gCaLock) gCaLock = xSemaphoreCreateMutex();
  if (!gSessLock) gSessLock = xSemaphoreCreateMutex();
  gListen = socket(AF_INET, SOCK_STREAM, 0); if (gListen < 0) return;
  int one = 1; setsockopt(gListen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons(TUN_LOCAL_PORT);
  if (bind(gListen, (sockaddr*) &a, sizeof a) < 0 || listen(gListen, 4) < 0) { LOGW("Tunnel: cannot listen (%d)", errno); close(gListen); gListen = -1; return; }
  gRun = true;
  xTaskCreate(listenTask, "tunl", 4096, nullptr, 1, &gListenTask);
  LOGI("Tunnel: started (port %d -> TLS, max %d sessions)", TUN_PALM_PORT, TUN_MAX_SESSIONS);
}

void tunnelStop() { gRun = false; }
#else
void tunnelStart() {}
void tunnelStop() {}
bool tunnelWants(uint16_t) { return false; }
#endif
