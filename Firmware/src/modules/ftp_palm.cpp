// ftp_palm.cpp - see include/ftp_palm.h. The share rules (seq, repeats, lease, jobs) are PalmShare.md section 4; the Palm side is
// palmos_sdk apps/WiRSaControl/Share.c, and apps/WiRSaControl/tools/fake_wirsa_share.py implements the same rules in Python.

#include "ftp_palm.h"
#include "log.h"
#include "relay_proto.h"
#include "palm_text.h"
#include "ftp_server.h"
#include "palm_ctl.h"
#include <FSImpl.h>
#include <vector>
#include <esp_heap_caps.h>

using RelayProto::Reader;
using RelayProto::Writer;

namespace {

enum : uint8_t { JOB_NONE = 0, JOB_LIST = 1, JOB_GET = 2, JOB_PUT = 3, JOB_DEL = 4, RES_FAIL = 0xFF };
enum : uint8_t { FAIL_NOT_FOUND = 1, FAIL_IN_USE = 2, FAIL_NO_MEMORY = 3, FAIL_BAD = 4, FAIL_CANCELLED = 5, FAIL_DENIED = 6 };
enum : uint8_t { FLAG_UPLOAD = 2, FLAG_DOWNLOAD = 4 };   // LIST result flags: the Palm's share settings (bit 1 is unused)

const uint32_t LEASE_MS = 3000;        // /Palm shows the databases while a SHARE came within this
const uint32_t STALL_MS = 10000;       // a job with no progress for this long fails (a Palm sizing 18 big databases for a LIST page takes a while)
const uint32_t LIST_CACHE_MS = 5000;   // clients send LIST, SIZE, RETR in a row
const size_t DATA_MAX = 960;           // file bytes per frame
const size_t FILE_MAX = 4u << 20;      // a database larger than this is refused (PSRAM)
const time_t PALM_EPOCH = 2082844800;  // seconds from 1904-01-01 (Palm) to 1970-01-01

const char kReadme[] =
  "Palm folder\n"
  "===========\n"
  "This folder shows the databases of a Palm connected to this WiRSa.\n"
  "\n"
  "1. Connect the Palm to the WiRSa.\n"
  "2. On the Palm, in WiRSaCtl, tick Share Upload and/or Dnload\n"
  "   (Setup > FTP Setup). It shares while WiRSaCtl is open.\n"
  "3. Refresh this folder. It lists every database on the Palm:\n"
  "   - download a .prc or .pdb to copy it to this computer (a web clipping app is a .pdb)\n"
  "   - upload a .prc, .pdb or .pqa to install it on the Palm\n"
  "   - delete a file to delete that database from the Palm\n"
  "4. Leave WiRSaCtl when you are done (FTP keeps running).\n"
  "\n"
  "The WiRSa must be at its main menu or the FTP Server menu.\n"
  "Transfers run at about 8 KB/s.\n";

struct Entry {
  char raw[32];       // the Palm's name, Palm Latin
  uint8_t res;        // resource database (.prc)
  uint32_t mod;       // modification date, Palm seconds
  uint32_t size;      // the .pdb/.prc file size
  String file;        // the file name shown: UTF-8, '%' and '/' escaped, + extension
};

// ---- the share session ----
uint32_t gLastShareMs = 0;
bool gShared = false;               // a session is up (as of the last check)
uint16_t gJobSeq = 0;               // seq of the job handed out last
bool gAnswered = true;              // that job's result has arrived
uint8_t gLastReply[1024];
size_t gLastReplyLen = 0;
uint8_t gFlags = FLAG_UPLOAD | FLAG_DOWNLOAD;

// ---- the job: one at a time (the FTP server and the web page run in the same loop) ----
enum JobState : uint8_t { J_IDLE, J_PENDING, J_OUT };
struct Job {
  uint8_t kind = JOB_NONE;
  JobState state = J_IDLE;
  bool done = true;
  uint8_t failCode = 0;
  String failText;
  char raw[32] = {0};
  uint8_t res = 0;
  uint8_t page = 0;
  uint32_t offset = 0;
  uint8_t *data = nullptr;          // GET: the file as it arrives; PUT: the file to send
  size_t len = 0, cap = 0;
  uint32_t lastMs = 0;
} gJob;
bool gWaiting = false;
bool gDiscardUpload = false;
bool (*gSink)(const uint8_t *, size_t) = nullptr;          // palmFsStreamGet: GET data goes here, not to PSRAM
void (*gProgress)(uint32_t, uint32_t) = nullptr;           // palmFsSetProgress: PUT progress   // palmFsCancelUpload(): the next upload close sends nothing

std::vector<Entry> gList;
uint32_t gListMs = 0;
bool gListOk = false;

String gLastErr;
bool gLastDenied = false;

void setErr(const char *text, bool denied = false) {
  gLastErr = text;
  gLastDenied = denied;
}

uint8_t *psAlloc(size_t n) {
  void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return (uint8_t *) (p ? p : malloc(n));
}

bool grow(size_t need) {
  if (need <= gJob.cap) return true;
  size_t cap = gJob.cap ? gJob.cap : 16384;
  while (cap < need) cap *= 2;
  uint8_t *p = psAlloc(cap);
  if (!p) return false;
  if (gJob.data) { memcpy(p, gJob.data, gJob.len); free(gJob.data); }
  gJob.data = p;
  gJob.cap = cap;
  return true;
}

void dropData() {
  free(gJob.data);
  gJob.data = nullptr;
  gJob.len = gJob.cap = 0;
}

bool leaseFresh() {
  return ftpServerRunning && gLastShareMs && millis() - gLastShareMs < LEASE_MS;
}

void endJob(const char *why) {
  if (gJob.state != J_IDLE || (gWaiting && !gJob.done)) {
    gJob.failCode = FAIL_CANCELLED;
    gJob.failText = why;
    gJob.done = true;
    gJob.state = J_IDLE;
  }
  gAnswered = true;
}

String fileName(const char *raw, uint8_t res) {
  char utf[100];
  size_t n = PalmText::toUtf8(raw, strnlen(raw, 31), utf, sizeof(utf) - 1);
  utf[n] = 0;
  String s;
  for (size_t i = 0; i < n; i++) {
    if (utf[i] == '%') s += "%25";
    else if (utf[i] == '/') s += "%2F";
    else s += utf[i];
  }
  s += res ? ".prc" : ".pdb";
  return s;
}

bool isDbName(const char *name) {
  size_t n = strlen(name);
  return n > 4 && (!strcasecmp(name + n - 4, ".pdb") || !strcasecmp(name + n - 4, ".prc") || !strcasecmp(name + n - 4, ".pqa"));   // .pqa: a web clipping application, a record database sent as it is
}

size_t remember(const uint8_t *out, size_t n) {
  memcpy(gLastReply, out, n);
  gLastReplyLen = n;
  return n;
}

size_t handOut(uint8_t *out, size_t cap) {
  gJobSeq++;
  gAnswered = false;
  gJob.state = J_OUT;
  gJob.lastMs = millis();
  Writer w(out, cap);
  w.u8(1);
  w.u8(gJob.kind);
  w.u16(gJobSeq);
  switch (gJob.kind) {
    case JOB_LIST: w.u8(gJob.page); break;
    case JOB_GET:  w.str(String(gJob.raw)); w.u8(gJob.res); w.u32(gJob.offset); break;
    case JOB_DEL:  w.str(String(gJob.raw)); w.u8(gJob.res); break;
    case JOB_PUT: {
      size_t n = gJob.len - gJob.offset < DATA_MAX ? gJob.len - gJob.offset : DATA_MAX;
      w.u32(gJob.offset);
      w.u8(gJob.offset + n >= gJob.len ? 1 : 0);
      w.u16((uint16_t) n);
      w.bytesRaw(gJob.data + gJob.offset, n);
      break;
    }
    default: break;
  }
  return remember(out, w.len);
}

void fail(uint8_t code, const String &text) {
  gJob.failCode = code;
  gJob.failText = text;
}

// One result for the job handed out. True if the job takes another step (handed out again).
bool takeResult(uint8_t result, Reader &r) {
  if (result == RES_FAIL) {
    uint8_t code = r.u8();
    String t = r.str();
    char utf[160];
    size_t n = PalmText::toUtf8(t.c_str(), t.length(), utf, sizeof(utf) - 1);
    utf[n] = 0;
    fail(r.ok ? code : FAIL_BAD, r.ok ? String(utf) : String("The Palm failed"));
    return false;
  }
  if (result != gJob.kind) { fail(FAIL_BAD, "The Palm answered another job"); return false; }
  switch (gJob.kind) {
    case JOB_LIST: {
      uint8_t flags = r.u8(), n = r.u8();
      for (uint8_t i = 0; i < n && r.ok; i++) {
        Entry e;
        String name = r.str();
        uint16_t attr = r.u16();
        (void) r.u32();   // type
        (void) r.u32();   // creator
        e.mod = r.u32();
        e.size = r.u32();
        strncpy(e.raw, name.c_str(), sizeof(e.raw) - 1);
        e.raw[sizeof(e.raw) - 1] = 0;
        e.res = (attr & 0x0001) ? 1 : 0;   // dmHdrAttrResDB
        e.file = fileName(e.raw, e.res);
        if (r.ok) gList.push_back(e);
      }
      uint8_t more = r.u8();
      if (!r.ok) { fail(FAIL_BAD, "Bad listing from the Palm"); return false; }
      gFlags = flags;
      if (more) { gJob.page++; return true; }
      return false;
    }
    case JOB_GET: {
      uint32_t off = r.u32();
      uint8_t last = r.u8();
      uint16_t n = r.u16();
      if (!r.ok || off != gJob.len || r.pos + n > r.len) { fail(FAIL_BAD, "The download went out of step"); return false; }
      if (gSink) {                                   // streamed to the browser as it comes
        if (n && !gSink(r.buf + r.pos, n)) { fail(FAIL_CANCELLED, "The browser stopped the download"); return false; }
        gJob.len += n;
        gJob.offset = gJob.len;
        return !last;
      }
      if (gJob.len + n > FILE_MAX) { fail(FAIL_NO_MEMORY, "The database is too large (4 MB at most)"); return false; }
      if (!grow(gJob.len + n)) { fail(FAIL_NO_MEMORY, "Out of memory on the WiRSa"); return false; }
      memcpy(gJob.data + gJob.len, r.buf + r.pos, n);
      gJob.len += n;
      gJob.offset = gJob.len;
      return !last;
    }
    case JOB_PUT: {
      uint32_t off = r.u32();
      uint8_t done = r.u8();
      if (!r.ok) { fail(FAIL_BAD, "Bad upload answer from the Palm"); return false; }
      if (done) return false;
      if (off > gJob.len) { fail(FAIL_BAD, "The upload went out of step"); return false; }
      gJob.offset = off;
      if (gProgress) gProgress(off, (uint32_t) gJob.len);
      return off < gJob.len;
    }
    default:
      return false;   // DEL
  }
}

// Queue gJob (its fields set by the caller) and wait for it, serving the Palm line meanwhile.
bool runJob() {
  setErr("");
  if (!palmShareActive()) { setErr("The Palm is not sharing"); return false; }
  gJob.done = false;
  gJob.failCode = 0;
  gJob.failText = "";
  gJob.state = J_PENDING;
  gJob.lastMs = millis();
  gWaiting = true;
  while (!gJob.done) {
    palmCtlShareService();
    if (gJob.done) break;
    if (millis() - gJob.lastMs > STALL_MS) {
      fail(FAIL_CANCELLED, "The Palm stopped answering");
      gJob.state = J_IDLE;
      gAnswered = true;
      break;
    }
    if (!palmShareActive()) break;   // endJob() has failed it
    delay(1);
  }
  gWaiting = false;
  gJob.done = true;
  if (gJob.failCode) {
    setErr(gJob.failText.c_str(), gJob.failCode == FAIL_DENIED);
    LOGI("PalmShare: %s\r\n", gJob.failText.c_str());
    return false;
  }
  return true;
}

bool fetchList(bool force) {
  if (!force && gListOk && millis() - gListMs < LIST_CACHE_MS) return true;
  gList.clear();
  gListOk = false;
  gJob.kind = JOB_LIST;
  gJob.page = 0;
  if (!runJob()) return false;
  gListOk = true;
  gListMs = millis();
  return true;
}

const Entry *lookup(const char *name) {
  for (int pass = 0; pass < 2; pass++) {
    if (!fetchList(pass == 1)) return nullptr;
    for (const Entry &e : gList)
      if (e.file == name) return &e;
  }
  return nullptr;
}

// ---- the /Palm file system ----

class PalmNode : public fs::FileImpl {
 public:
  enum Kind { DIR, ENTRY, RFILE, WFILE };
  PalmNode(Kind k, const String &name) : _kind(k), _name(name), _path(k == DIR ? String("/Palm") : String("/Palm/") + name) {}
  ~PalmNode() override { if (_own) free(_buf); }

  // A read file over a buffer (own: freed with the node), or an entry of a listing (size only).
  static PalmNode *file(const String &name, uint8_t *buf, size_t len, bool own, time_t when) {
    PalmNode *n = new PalmNode(RFILE, name);
    n->_buf = buf; n->_len = len; n->_own = own; n->_when = when;
    return n;
  }
  static PalmNode *entry(const String &name, size_t size, time_t when) {
    PalmNode *n = new PalmNode(ENTRY, name);
    n->_len = size; n->_when = when;
    return n;
  }

  size_t write(const uint8_t *p, size_t n) override {
    if (_kind != WFILE || !_open) return 0;
    if (_len + n > FILE_MAX) return 0;
    if (_len + n > _cap) {
      size_t cap = _cap ? _cap : 16384;
      while (cap < _len + n) cap *= 2;
      uint8_t *b = psAlloc(cap);
      if (!b) return 0;
      if (_buf) { memcpy(b, _buf, _len); free(_buf); }
      _buf = b; _cap = cap; _own = true;
    }
    memcpy(_buf + _len, p, n);
    _len += n;
    return n;
  }
  size_t read(uint8_t *p, size_t n) override {
    if (_kind != RFILE) return 0;
    if (n > _len - _pos) n = _len - _pos;
    memcpy(p, _buf + _pos, n);
    _pos += n;
    return n;
  }
  void flush() override {}
  bool seek(uint32_t pos, fs::SeekMode mode) override {
    if (_kind != RFILE) return false;
    size_t to = mode == fs::SeekSet ? pos : mode == fs::SeekCur ? _pos + pos : _len + pos;
    if (to > _len) return false;
    _pos = to;
    return true;
  }
  size_t position() const override { return _pos; }
  size_t size() const override { return _len; }
  bool setBufferSize(size_t) override { return false; }
  void close() override {
    if (!_open) return;
    _open = false;
    if (_kind == WFILE) {
      if (gDiscardUpload) { gDiscardUpload = false; LOGI("PalmShare: upload of %s dropped\r\n", _name.c_str()); }
      else upload();
    }
  }
  time_t getLastWrite() override { return _when; }
  const char *path() const override { return _path.c_str(); }
  const char *name() const override { return _name.c_str(); }
  boolean isDirectory() override { return _kind == DIR; }
  fs::FileImplPtr openNextFile(const char *) override {
    if (_kind != DIR || _i >= _names.size()) return fs::FileImplPtr();
    size_t i = _i++;
    return fs::FileImplPtr(entry(_names[i], _sizes[i], _whens[i]));
  }
  boolean seekDir(long) override { return false; }
  String getNextFileName() override { return _kind == DIR && _i < _names.size() ? _names[_i++] : String(); }
  String getNextFileName(bool *isDir) override { if (isDir) *isDir = false; return getNextFileName(); }
  void rewindDirectory() override { _i = 0; }
  operator bool() override { return true; }

  void add(const String &name, size_t size, time_t when) { _names.push_back(name); _sizes.push_back(size); _whens.push_back(when); }

 private:
  void upload() {
    gJob.kind = JOB_PUT;
    gJob.offset = 0;
    dropData();
    gJob.data = _buf; gJob.len = _len; gJob.cap = _cap;
    _buf = nullptr; _own = false;
    gListOk = false;
    bool ok = runJob();
    if (ok) LOGI("PalmShare: received %s (%u bytes)\r\n", _name.c_str(), (unsigned) gJob.len);
    dropData();
  }

  Kind _kind;
  String _name, _path;
  uint8_t *_buf = nullptr;
  size_t _len = 0, _cap = 0, _pos = 0;
  bool _own = false, _open = true;
  time_t _when = 0;
  std::vector<String> _names;
  std::vector<size_t> _sizes;
  std::vector<time_t> _whens;
  size_t _i = 0;
};

const char *nameOf(const char *rest, bool *root) {
  *root = !*rest || (rest[0] == '/' && !rest[1]);
  return *root ? "" : rest + 1;
}

}  // namespace

// ---- the session, from palm_ctl.cpp ----

bool palmShareActive() {
  if (leaseFresh()) return true;
  if (gShared) {
    gShared = false;
    gList.clear();
    gListOk = false;
    LOGI("PalmShare: the Palm stopped sharing\r\n");
    endJob("The Palm stopped sharing");
  }
  return false;
}

bool palmShareBusy() { return gWaiting; }

size_t palmShareRequest(const uint8_t *body, size_t len, uint8_t *out, size_t cap) {
  Reader r(body, len);
  (void) r.u8();   // op
  uint16_t seq = r.u16();
  uint8_t result = r.u8();
  if (!r.ok) return 0;

  if (!palmShareActive()) {          // a new session: forget an outstanding job of an old one
    gAnswered = true;
    gLastReplyLen = 0;
    gFlags = FLAG_UPLOAD | FLAG_DOWNLOAD;
    LOGI("PalmShare: a Palm is sharing\r\n");
  }
  gLastShareMs = millis();
  gShared = true;

  // A repeat (the Palm retried after a lost reply) gets the previous reply again and is not taken twice (PalmShare.md 4.3).
  uint16_t prev = gJobSeq - 1;
  if (gLastReplyLen && gLastReplyLen <= cap) {
    if ((result != 0 && ((seq == gJobSeq && gAnswered) || seq == prev)) || (result == 0 && seq == prev && !gAnswered)) {
      memcpy(out, gLastReply, gLastReplyLen);
      return gLastReplyLen;
    }
  }
  if (result != 0) {
    if (gJob.state == J_OUT && seq == gJobSeq) {
      gAnswered = true;
      gJob.lastMs = millis();
      bool more = takeResult(result, r);
      if (more && !gJob.failCode) return handOut(out, cap);
      gJob.done = true;
      gJob.state = J_IDLE;
    } else {
      LOGV("PalmShare: result %u for seq %u with no job - ignored\r\n", result, seq);
    }
  }
  if (gJob.state == J_PENDING) return handOut(out, cap);
  Writer w(out, cap);
  w.u8(1);
  w.u8(JOB_NONE);
  w.u16(gJobSeq);
  return remember(out, w.len);
}

void palmShareUnshare() {
  if (gLastShareMs) LOGI("PalmShare: UNSHARE\r\n");
  gLastShareMs = 0;
  palmShareActive();
}

void palmShareFtpStopped() {
  gLastShareMs = 0;
  palmShareActive();
}

void palmFsCancelUpload() { gDiscardUpload = true; }
const char *palmFsLastError() { return gLastErr.c_str(); }
bool palmFsLastDenied() { return gLastDenied; }

// ---- the /Palm file system, from ftp_rootfs.cpp ----

fs::FileImplPtr palmFsOpen(const char *rest, const char *mode) {
  bool root;
  const char *name = nameOf(rest, &root);
  bool rd = !mode || mode[0] == 'r';
  setErr("");
  if (strchr(name, '/')) { setErr("No folders in /Palm"); return fs::FileImplPtr(); }

  if (root) {
    if (!rd) return fs::FileImplPtr();
    PalmNode *d = new PalmNode(PalmNode::DIR, "Palm");
    if (!palmShareActive()) {
      d->add("README.md", sizeof(kReadme) - 1, 0);
    } else if (fetchList(false)) {
      for (const Entry &e : gList) d->add(e.file, e.size, (time_t) e.mod - PALM_EPOCH);
    }
    return fs::FileImplPtr(d);
  }

  if (rd) {
    if (!palmShareActive()) {
      if (!strcmp(name, "README.md")) return fs::FileImplPtr(PalmNode::file("README.md", (uint8_t *) kReadme, sizeof(kReadme) - 1, false, 0));
      setErr("The Palm is not sharing");
      return fs::FileImplPtr();
    }
    const Entry *e = lookup(name);
    if (!e) { if (!gLastErr.length()) setErr("No such database on the Palm"); return fs::FileImplPtr(); }
    if (!(gFlags & FLAG_DOWNLOAD)) { setErr("Permission denied: download is disabled on the Palm", true); return fs::FileImplPtr(); }
    String file = e->file;
    time_t when = (time_t) e->mod - PALM_EPOCH;
    gJob.kind = JOB_GET;
    memcpy(gJob.raw, e->raw, sizeof(gJob.raw));
    gJob.res = e->res;
    gJob.offset = 0;
    dropData();
    if (!runJob()) { dropData(); return fs::FileImplPtr(); }
    LOGI("PalmShare: sent %s (%u bytes)\r\n", file.c_str(), (unsigned) gJob.len);
    PalmNode *f = PalmNode::file(file, gJob.data, gJob.len, true, when);
    gJob.data = nullptr;
    gJob.len = gJob.cap = 0;
    return fs::FileImplPtr(f);
  }

  // write: an upload, sent to the Palm when the file is closed
  if (!palmShareActive()) { setErr("The Palm is not sharing"); return fs::FileImplPtr(); }
  if (!isDbName(name)) { setErr("Only .prc, .pdb and .pqa files can be put on the Palm"); return fs::FileImplPtr(); }
  if (!strcmp(name, "README.md")) { setErr("Permission denied", true); return fs::FileImplPtr(); }
  if (!fetchList(false)) return fs::FileImplPtr();
  if (!(gFlags & FLAG_UPLOAD)) { setErr("Permission denied: upload is disabled on the Palm", true); return fs::FileImplPtr(); }
  gDiscardUpload = false;
  return fs::FileImplPtr(new PalmNode(PalmNode::WFILE, name));
}

bool palmFsFileSize(const char *rest, uint32_t *size) {
  bool root;
  const char *name = nameOf(rest, &root);
  setErr("");
  if (root || !palmShareActive()) return false;
  const Entry *e = lookup(name);
  if (!e) { if (!gLastErr.length()) setErr("No such database on the Palm"); return false; }
  if (!(gFlags & FLAG_DOWNLOAD)) { setErr("Permission denied: download is disabled on the Palm", true); return false; }
  *size = e->size;
  return true;
}

bool palmFsStreamGet(const char *rest, bool (*sink)(const uint8_t *data, size_t len)) {
  bool root;
  const char *name = nameOf(rest, &root);
  uint32_t size;
  if (!palmFsFileSize(rest, &size)) return false;
  const Entry *e = lookup(name);
  if (!e) return false;
  String file = e->file;
  gJob.kind = JOB_GET;
  memcpy(gJob.raw, e->raw, sizeof(gJob.raw));
  gJob.res = e->res;
  gJob.offset = 0;
  dropData();
  gSink = sink;
  bool ok = runJob();
  gSink = nullptr;
  if (ok) LOGI("PalmShare: sent %s (%u bytes, web)\r\n", file.c_str(), (unsigned) gJob.len);
  gJob.len = 0;
  return ok;
}

void palmFsSetProgress(void (*progress)(uint32_t done, uint32_t total)) { gProgress = progress; }

bool palmFsExists(const char *rest) {
  bool root;
  const char *name = nameOf(rest, &root);
  if (root) return true;
  if (!palmShareActive()) return !strcmp(name, "README.md");
  return lookup(name) != nullptr;
}

bool palmFsRemove(const char *rest) {
  bool root;
  const char *name = nameOf(rest, &root);
  setErr("");
  if (root) return false;
  if (!strcmp(name, "README.md")) { setErr("Permission denied: that file cannot be deleted", true); return false; }
  if (!palmShareActive()) { setErr("The Palm is not sharing"); return false; }
  const Entry *e = lookup(name);
  if (!e) { if (!gLastErr.length()) setErr("No such database on the Palm"); return false; }
  if (!(gFlags & FLAG_UPLOAD)) { setErr("Permission denied: upload (and delete) is disabled on the Palm", true); return false; }
  String file = e->file;
  gJob.kind = JOB_DEL;
  memcpy(gJob.raw, e->raw, sizeof(gJob.raw));
  gJob.res = e->res;
  gListOk = false;
  if (!runJob()) return false;
  LOGI("PalmShare: deleted %s\r\n", file.c_str());
  return true;
}
