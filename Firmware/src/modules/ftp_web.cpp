// ftp_web.cpp - see include/ftp_web.h.

#include "ftp_web.h"
#include "log.h"
#include "ftp_server.h"
#include "settings.h"
#include "ftp_palm.h"
#include "ftp_rootfs.h"
#include "ftp_web_page.h"
#include <WebServer.h>

namespace {

WebServer *gWeb = nullptr;
bool gRunning = false;

// the upload in progress (POST /api/put)
fs::File gUp;
String gUpErr;
int gUpStatus = 200;
size_t gUpBytes = 0;
bool gUpPalm = false;
bool gUpPending = false;   // a /Palm upload is complete here; onPutDone sends it to the Palm, streaming progress
String gUpPath;

void progressLine(uint32_t done, uint32_t total) {
  gWeb->sendContent("p " + String((unsigned long) done) + " " + String((unsigned long) total) + "\n");
}

bool isPalm(const String &p) { return p == "/Palm" || p.startsWith("/Palm/"); }

String esc(const String &s) {
  String o;
  o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if ((uint8_t) c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
    else o += c;
  }
  return o;
}

// CORS: another web page (any origin) may use the API with its own Authorization header. The browser first sends an
// OPTIONS preflight without the login, answered by onOptions. Every reply carries these headers, the 401 and errors included:
// auth() adds them (every handler calls it first) and onPutDone adds them itself. Not enableCORS(): its
// "Access-Control-Allow-Headers: *" does not cover Authorization.
void cors() {
  gWeb->sendHeader("Access-Control-Allow-Origin", "*");
  gWeb->sendHeader("Access-Control-Allow-Headers", "Authorization");
  gWeb->sendHeader("Access-Control-Allow-Methods", "GET, POST");
  gWeb->sendHeader("Access-Control-Expose-Headers", "Content-Disposition, Content-Length");
  gWeb->sendHeader("Access-Control-Allow-Private-Network", "true");   // older Chrome, for devices on the home network
  gWeb->sendHeader("Access-Control-Max-Age", "600");
}

void onOptions() {
  cors();
  gWeb->send(204);
}

bool auth() {
  cors();
  if (gWeb->authenticate(ftpUser.c_str(), ftpPass.c_str())) return true;
  gWeb->requestAuthentication(BASIC_AUTH, "WiRSa");
  return false;
}

String argPath() {
  String p = gWeb->arg("p");
  if (!p.length() || p[0] != '/') p = "/" + p;
  while (p.length() > 1 && p.endsWith("/")) p.remove(p.length() - 1);
  return p;
}

void sendErr(int code, const String &msg) {
  gWeb->send(code, "application/json", "{\"error\":\"" + esc(msg) + "\"}");
}

// The error of a failed operation: the Palm's own text under /Palm, else a plain one.
void sendFail(const String &p, int code, const char *plain) {
  if (isPalm(p) && palmFsLastError()[0]) sendErr(palmFsLastDenied() ? 403 : code, palmFsLastError());
  else sendErr(code, plain);
}

String baseName(const String &p) {
  int i = p.lastIndexOf('/');
  return i < 0 ? p : p.substring(i + 1);
}

void onRoot() {
  if (!auth()) return;
  gWeb->sendHeader("Content-Encoding", "gzip");
  gWeb->send_P(200, "text/html; charset=utf-8", (const char *) kWebPageGz, sizeof(kWebPageGz));
}

void onLs() {
  if (!auth()) return;
  String p = argPath();
  fs::File d = gFtpRootFs.open(p.c_str(), "r");
  if (!d || !d.isDirectory()) { sendFail(p, 404, "No such folder"); return; }
  String out = "{\"path\":\"" + esc(p) + "\",\"files\":[";
  bool first = true;
  for (fs::File f = d.openNextFile(); f; f = d.openNextFile()) {
    String n = baseName(f.name());
    if (!n.length() || n[0] == '.') continue;   // dotfiles and resource forks, as HotSync skips them
    if (!first) out += ',';
    first = false;
    out += "{\"name\":\"" + esc(n) + "\",\"dir\":" + (f.isDirectory() ? "true" : "false") + ",\"size\":" + String((unsigned long) f.size()) + "}";
  }
  out += "]}";
  gWeb->send(200, "application/json", out);
}

// /Palm download: the size first, then the bytes as they come from the Palm, so the browser shows progress.
bool sinkToClient(const uint8_t *data, size_t len) {
  return gWeb->client().write(data, len) == len;
}

void onGet() {
  if (!auth()) return;
  String p = argPath();
  if (p.startsWith("/Palm/") && p != "/Palm/README.md") {
    uint32_t size;
    if (!palmFsFileSize(p.c_str() + 5, &size)) { sendFail(p, 404, "No such file"); return; }
    gWeb->sendHeader("Content-Disposition", "attachment; filename=\"" + baseName(p) + "\"");
    gWeb->setContentLength(size);
    gWeb->send(200, "application/octet-stream", "");
    palmFsStreamGet(p.c_str() + 5, sinkToClient);   // a failure now can only cut the download short
    return;
  }
  fs::File f = gFtpRootFs.open(p.c_str(), "r");
  if (!f || f.isDirectory()) { sendFail(p, 404, "No such file"); return; }
  gWeb->sendHeader("Content-Disposition", "attachment; filename=\"" + baseName(p) + "\"");
  gWeb->streamFile(f, "application/octet-stream");
  f.close();
}

void onPutData() {
  HTTPUpload &up = gWeb->upload();
  if (up.status == UPLOAD_FILE_START) {
    gUpErr = "";
    gUpStatus = 200;
    gUpBytes = 0;
    gUpPending = false;
    if (!gWeb->authenticate(ftpUser.c_str(), ftpPass.c_str())) { gUpErr = "Login required"; gUpStatus = 401; return; }
    gUpPath = argPath();
    gUpPalm = isPalm(gUpPath);
    gUp = gFtpRootFs.open(gUpPath.c_str(), "w", true);
    if (!gUp) {
      gUpStatus = gUpPalm && palmFsLastDenied() ? 403 : 400;
      gUpErr = gUpPalm && palmFsLastError()[0] ? String(palmFsLastError()) : String("Cannot create the file there");
    }
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (gUp && gUp.write(up.buf, up.currentSize) != up.currentSize) {
      gUpErr = gUpPalm ? "The file is too large for the Palm (4 MB at most)" : "Write failed (is the disk full?)";
      gUpStatus = 507;
      palmFsCancelUpload();
      gUp.close();
      if (!gUpPalm) gFtpRootFs.remove(gUpPath.c_str());
    }
    gUpBytes += up.currentSize;
  } else if (up.status == UPLOAD_FILE_END) {
    if (gUp && gUpPalm) {
      gUpPending = true;   // closing it sends it to the Palm: done in onPutDone, with progress
    } else if (gUp) {
      gUp.close();   // under /Palm this is where the Palm installs it
      if (gUpPalm && palmFsLastError()[0]) {
        gUpErr = palmFsLastError();
        gUpStatus = palmFsLastDenied() ? 403 : 400;
      }
    }
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    if (gUp) {
      palmFsCancelUpload();   // a half file never reaches the Palm
      gUp.close();
      if (!gUpPalm) gFtpRootFs.remove(gUpPath.c_str());
    }
    gUpErr = "The upload was interrupted";
    gUpStatus = 400;
  }
}

void onPutDone() {
  cors();
  if (gUpStatus == 401) { gWeb->requestAuthentication(BASIC_AUTH, "WiRSa"); return; }
  if (gUpPending && !gUpErr.length()) {
    // To the Palm now: a text reply, a "p done total" line per chunk the Palm takes, then the JSON result on the last line.
    gUpPending = false;
    gWeb->setContentLength(CONTENT_LENGTH_UNKNOWN);
    gWeb->sendHeader("X-Content-Type-Options", "nosniff");   // else browsers hold short text back to sniff its type: no progress
    gWeb->send(200, "text/plain", "");
    palmFsSetProgress(progressLine);
    gUp.close();
    palmFsSetProgress(nullptr);
    if (palmFsLastError()[0])
      gWeb->sendContent("{\"error\":\"" + esc(palmFsLastError()) + "\",\"status\":" + String(palmFsLastDenied() ? 403 : 400) + "}\n");
    else
      gWeb->sendContent("{\"ok\":true,\"size\":" + String((unsigned long) gUpBytes) + "}\n");
    gWeb->sendContent("");
    LOGI("Web: sent %s to the Palm (%lu bytes)\r\n", gUpPath.c_str(), (unsigned long) gUpBytes);
    return;
  }
  if (gUpPending) { gUpPending = false; palmFsCancelUpload(); gUp.close(); }
  if (gUpErr.length()) { sendErr(gUpStatus, gUpErr); return; }
  gWeb->send(200, "application/json", "{\"ok\":true,\"size\":" + String((unsigned long) gUpBytes) + "}");
  LOGI("Web: received %s (%lu bytes)\r\n", gUpPath.c_str(), (unsigned long) gUpBytes);
}

void onRm() {
  if (!auth()) return;
  String p = argPath();
  bool ok;   // a top folder (SDCard, ESP32, Palm) itself: the root's rules refuse it
  fs::File f = gFtpRootFs.open(p.c_str(), "r");
  bool dir = f && f.isDirectory();
  f.close();
  ok = dir ? gFtpRootFs.rmdir(p.c_str()) : gFtpRootFs.remove(p.c_str());
  if (!ok) { sendFail(p, dir ? 409 : 404, dir ? "Cannot delete the folder (is it empty?)" : "Cannot delete the file"); return; }
  gWeb->send(200, "application/json", "{\"ok\":true}");
}

void onMkdir() {
  if (!auth()) return;
  String p = argPath();
  if (isPalm(p)) { sendErr(403, "Permission denied: no folders on the Palm"); return; }
  if (!gFtpRootFs.mkdir(p.c_str())) { sendErr(400, "Cannot create the folder there"); return; }
  gWeb->send(200, "application/json", "{\"ok\":true}");
}

void onNotFound() {
  if (gWeb->method() == HTTP_OPTIONS) { onOptions(); return; }   // the preflight of any API call
  if (!auth()) return;
  sendErr(404, "Not found");
}

void start() {
  if (gRunning) return;
  if (!gWeb) {
    gWeb = new WebServer(80);
    gWeb->on("/", HTTP_GET, onRoot);
    gWeb->on("/api/ls", HTTP_GET, onLs);
    gWeb->on("/api/get", HTTP_GET, onGet);
    gWeb->on("/api/put", HTTP_POST, onPutDone, onPutData);
    gWeb->on("/api/rm", HTTP_POST, onRm);
    gWeb->on("/api/mkdir", HTTP_POST, onMkdir);
    gWeb->onNotFound(onNotFound);
  }
  gWeb->begin();
  gRunning = true;
  LOGI("Web: page started on port 80\r\n");
}

}  // namespace

bool ftpWebRunning() { return gRunning; }

void ftpWebStop() {
  if (!gRunning) return;
  gWeb->stop();
  gRunning = false;
  LOGI("Web: page stopped\r\n");
}

void ftpWebApply() {
  if (ftpServerRunning && webPage && ftpPass.length()) start();
  else ftpWebStop();
}

void ftpWebPump() {
  if (!gRunning) return;
  if (!ftpPass.length() || !webPage) { ftpWebStop(); return; }   // the password was cleared, or the setting turned off
  gWeb->handleClient();
}
