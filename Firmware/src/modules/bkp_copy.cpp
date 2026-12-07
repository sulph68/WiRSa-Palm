// Bkp1 card copy (bkp_copy.h): the WiRSa half of Bkp1's Diff backup. Wire format: see the table at the end of this comment, and Bkp1/Src/cardcopy.h (the Palm half).
//
// How it stays out of the way of ordinary SASD use:
//  - Off is the normal state. Off, bkcWritten() compares 16 bytes, bkcRead() and bkcPoll() test one flag. Nothing else runs.
//  - It turns on only for a start record written into the first sector of /PALM/PROGRAMS/BKP1/DIFFREQ.BIN (checked against the FAT and directories, not just the marker), with a
//    good checksum and an id not used before in this SASD session. A copy of the bytes anywhere else does nothing.
//  - It turns off on the end record, when the Palm has not read the status or written a request for the lease time, on a new driver session, and when SASD mode ends. Its state is
//    in RAM only.
//  - It writes only the data sectors of destination files that exist with exactly the size and cluster count the request names, in a folder other than the source's, whose chains
//    end properly and do not meet the source file's chain, the control files' or the two folders'. Never the FAT, a directory, or the status file (that is answered live).
//  - Work is done in slices of a few sector reads and writes per bkcPoll(), called only when no Palm byte is waiting, so a Palm packet waits at most one slice.
//
// Request (DIFFREQ.BIN sector 0, big-endian):  0 magic "BKP1 CARDCOPY RQ"  16 u16 version 1  18 u16 kind (1 start, 2 copy, 3 end)  20 u32 job id  24 u32 seq  28 u32 lease ms
//   32 u16 body sectors (in sectors 1.., 0..31)  36 u32 body length  40 u32 body CRC  508 u32 CRC of bytes 0..507
// Copy body:  0 u16 entries  2 u16 source folder length  4 u16 destination folder length  8 the two paths (no NUL), padded to 4, then 32 bytes per entry:
//   0 source 8.3 name (11 bytes, as in the directory)  12 destination 8.3 name  24 u32 size  28 u32 CRC-32 of the file
// Status (any of the first 64 sectors of DIFFSTAT.BIN, made up when read):  0 magic "BKP1 CARDCOPY ST"  16 u16 version  18 u16 state (1 on, 2 working, 3 done)  20 u32 job id
//   24 u32 seq  28 u16 which sector this is  30 u16 entries  32 u16 current entry  34 u16 copied  36 u16 failed  38 u16 last error  40 u32 bytes done  44 u32 bytes total
//   48 one byte per entry (0 waiting, 1 copied and verified, 2 failed)  508 u32 CRC of bytes 0..507

#include "bkp_copy.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stddef.h>

#define BKC_MAX_ENTRIES   448
#define BKC_STAT_SECTORS  64
#define BKC_REQ_SECTORS   32
#define BKC_SLICE_IO      8          // sector reads/writes per bkcPoll()
#define BKC_LEASE_MIN     2000
#define BKC_LEASE_MAX     30000
#define BKC_USED_IDS      16

static const char kReqMagic[16] = { 'B','K','P','1',' ','C','A','R','D','C','O','P','Y',' ','R','Q' };
static const char kStatMagic[16] = { 'B','K','P','1',' ','C','A','R','D','C','O','P','Y',' ','S','T' };
static const char kReqPath[] = "/PALM/PROGRAMS/BKP1/DIFFREQ.BIN";
static const char kStatPath[] = "/PALM/PROGRAMS/BKP1/DIFFSTAT.BIN";
static const char kBkpPrefix[] = "/PALM/PROGRAMS/BKP1/";

enum { K_START = 1, K_COPY = 2, K_END = 3 };
enum { S_OFF = 0, S_ON = 1, S_WORK = 2, S_DONE = 3 };
enum { R_WAIT = 0, R_OK = 1, R_FAIL = 2 };
enum { E_NONE, E_VOLUME, E_PATH, E_SRCDIR, E_DSTDIR, E_SRCFILE, E_DSTFILE, E_CHAIN, E_OVERLAP, E_READ, E_WRITE, E_SRCCRC, E_VERIFY, E_REQUEST };

// ---------------------------------------------------------------- small helpers
static uint32_t gCrcTab[256];
static bool gCrcReady = false;
static void crcInit() {
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = i;
    for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320UL ^ (c >> 1) : c >> 1;
    gCrcTab[i] = c;
  }
  gCrcReady = true;
}
static uint32_t crcAdd(uint32_t crc, const uint8_t *p, uint32_t n) {   // running form: start at 0xFFFFFFFF, finish with ^ 0xFFFFFFFF
  while (n--) crc = gCrcTab[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
  return crc;
}
static uint32_t crc32(const uint8_t *p, uint32_t n) { return crcAdd(0xFFFFFFFFUL, p, n) ^ 0xFFFFFFFFUL; }
static uint32_t be32(const uint8_t *p) { return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t) ((p[0] << 8) | p[1]); }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void put16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static uint32_t le32(const uint8_t *p) { return p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24); }
static uint16_t le16(const uint8_t *p) { return (uint16_t) (p[0] | (p[1] << 8)); }
static uint32_t upc(uint32_t c) { return (c >= 'a' && c <= 'z') ? c - 32 : c; }

// ---------------------------------------------------------------- I/O and log
static BkcIo gIo;
static bool gHaveIo = false;
static uint32_t gDiskSectors = 0;
static int gBudget = 0;                // sector I/Os left in this slice

static void bkcLog(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void bkcLog(int level, const char *fmt, ...) {
  if (!gIo.log) return;
  char b[160];
  va_list a;
  va_start(a, fmt);
  vsnprintf(b, sizeof(b), fmt, a);
  va_end(a);
  gIo.log(gIo.ctx, level, b);
}
static bool rdSec(uint32_t lba, uint8_t *buf) {
  gBudget--;
  if (lba >= gDiskSectors) return false;
  return gIo.rd(gIo.ctx, lba, buf);
}
static bool wrSec(uint32_t lba, const uint8_t *buf) {
  gBudget--;
  if (lba >= gDiskSectors) return false;
  return gIo.wr(gIo.ctx, lba, buf);
}

// ---------------------------------------------------------------- the volume (FAT16 or FAT32, superfloppy or the first MBR partition, as FatFs mounts it)
struct Vol {
  bool ok;
  bool fat32;
  uint32_t fatLba, fatSecs, dataLba, rootLba, rootSecs, rootClus, spc, clusters;
};
static Vol gV;
static uint8_t gFatBuf[512];
static uint32_t gFatBufLba = 0xFFFFFFFFUL;

static bool volTry(uint32_t base, const uint8_t *s) {
  if (s[510] != 0x55 || s[511] != 0xAA || (s[0] != 0xEB && s[0] != 0xE9)) return false;
  uint32_t bps = le16(s + 11), spc = s[13], rsv = le16(s + 14), nf = s[16], rootEnt = le16(s + 17);
  uint32_t tot = le16(s + 19) ? le16(s + 19) : le32(s + 32), fsz = le16(s + 22) ? le16(s + 22) : le32(s + 36);
  if (bps != 512 || !spc || (spc & (spc - 1)) || !rsv || nf < 1 || nf > 2 || !tot || !fsz) return false;
  uint32_t rootSecs = (rootEnt * 32 + 511) / 512;
  uint32_t meta = rsv + nf * fsz + rootSecs;
  if (meta >= tot) return false;
  uint32_t clusters = (tot - meta) / spc;
  if (clusters < 4085) return false;                  // FAT12: not used on these cards
  gV.fat32 = clusters >= 65525;
  if (gV.fat32 != !le16(s + 22)) return false;        // BPB and cluster count must agree
  gV.fatLba = base + rsv;
  gV.fatSecs = fsz;
  gV.rootLba = base + rsv + nf * fsz;
  gV.rootSecs = gV.fat32 ? 0 : rootSecs;
  gV.dataLba = gV.rootLba + gV.rootSecs;
  gV.rootClus = gV.fat32 ? le32(s + 44) : 0;
  gV.spc = spc;
  gV.clusters = clusters;
  if (gV.fat32 && (gV.rootClus < 2 || gV.rootClus >= clusters + 2)) return false;
  if (base + tot > gDiskSectors) return false;
  gV.ok = true;
  gFatBufLba = 0xFFFFFFFFUL;
  return true;
}
static bool volMount() {
  static uint8_t s[512];
  gV.ok = false;
  if (!rdSec(0, s)) return false;
  if (volTry(0, s)) return true;
  if (s[510] != 0x55 || s[511] != 0xAA || !s[446 + 4]) return false;
  uint32_t base = le32(s + 446 + 8);
  if (!base || !rdSec(base, s)) return false;
  return volTry(base, s);
}
static bool clusOk(uint32_t c) { return c >= 2 && c < gV.clusters + 2; }
static uint32_t clusLba(uint32_t c) { return gV.dataLba + (c - 2) * gV.spc; }
// next cluster: 0xFFFFFFFF = end of chain, 0 = error (free, bad, out of range, or the FAT could not be read)
static uint32_t fatNext(uint32_t c) {
  if (!clusOk(c)) return 0;
  uint32_t off = gV.fat32 ? c * 4 : c * 2, lba = gV.fatLba + off / 512;
  if (off / 512 >= gV.fatSecs) return 0;
  if (lba != gFatBufLba) {
    if (!rdSec(lba, gFatBuf)) { gFatBufLba = 0xFFFFFFFFUL; return 0; }
    gFatBufLba = lba;
  }
  uint32_t v = gV.fat32 ? le32(gFatBuf + off % 512) & 0x0FFFFFFFUL : le16(gFatBuf + off % 512);
  uint32_t eoc = gV.fat32 ? 0x0FFFFFF8UL : 0xFFF8;
  if (v >= eoc) return 0xFFFFFFFFUL;
  return clusOk(v) ? v : 0;
}

// ---------------------------------------------------------------- directory reading, a sector at a time
struct DirEnt {
  uint8_t sfn[11];
  uint8_t attr;
  uint32_t clus, size;
  uint16_t lfn[256];
  uint16_t lfnLen;      // 0: none
};
struct DirIt {
  bool root16;
  uint32_t clus, sec, idx;     // idx: entry in the current sector (0..15)
  uint32_t lastClus;           // the last cluster seen (for the overlap check)
  bool end, err, loaded;
  uint8_t buf[512];
  // long name being put together
  uint16_t lfn[256];
  int lfnOrd;                  // next order expected; 0 = none
  uint8_t lfnChk;
  uint32_t guard;              // clusters walked (loop guard)
};
static void dirOpen(DirIt *d, uint32_t clus) {   // clus 0 = the root
  memset(d, 0, sizeof(*d));
  d->lfnOrd = 0;
  if (!clus && !gV.fat32) d->root16 = true;
  else d->clus = clus ? clus : gV.rootClus;
  d->lastClus = d->clus;
}
static uint8_t sfnSum(const uint8_t *n) {
  uint8_t s = 0;
  for (int i = 0; i < 11; i++) s = (uint8_t) (((s & 1) << 7) + (s >> 1) + n[i]);
  return s;
}
// the next real entry (files and folders, not labels or deleted ones): 1 = got one, 0 = end, -1 = error, 2 = out of budget (call again)
static int dirNext(DirIt *d, DirEnt *e) {
  static const uint8_t lfnOff[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
  for (;;) {
    if (d->err) return -1;
    if (d->end) return 0;
    if (!d->loaded) {
      if (gBudget <= 0) return 2;
      uint32_t lba;
      if (d->root16) {
        if (d->sec >= gV.rootSecs) { d->end = true; return 0; }
        lba = gV.rootLba + d->sec;
      } else {
        if (!clusOk(d->clus)) { d->err = true; return -1; }
        lba = clusLba(d->clus) + d->sec;
      }
      if (!rdSec(lba, d->buf)) { d->err = true; return -1; }
      d->loaded = true;
      d->idx = 0;
    }
    while (d->idx < 16) {
      const uint8_t *p = d->buf + d->idx * 32;
      d->idx++;
      if (p[0] == 0) { d->end = true; return 0; }
      if (p[0] == 0xE5) { d->lfnOrd = 0; continue; }
      if (p[11] == 0x0F) {                                   // a piece of a long name
        int ord = p[0] & 0x3F;
        if (p[0] & 0x40) {
          if (ord < 1 || ord > 20) { d->lfnOrd = 0; continue; }
          for (int i = 0; i < 256; i++) d->lfn[i] = 0xFFFF;
          d->lfnChk = p[13];
          d->lfnOrd = ord;
        } else if (!d->lfnOrd || ord != d->lfnOrd || p[13] != d->lfnChk) { d->lfnOrd = 0; continue; }
        for (int i = 0; i < 13; i++) {
          int at = (ord - 1) * 13 + i;
          if (at < 255) d->lfn[at] = le16(p + lfnOff[i]);
        }
        d->lfnOrd = ord - 1;
        if (!d->lfnOrd) d->lfnOrd = -1;                       // complete: the short entry comes next
        continue;
      }
      if (p[11] & 0x08) { d->lfnOrd = 0; continue; }          // volume label
      memcpy(e->sfn, p, 11);
      e->attr = p[11];
      e->clus = le16(p + 26) | (gV.fat32 ? (uint32_t) le16(p + 20) << 16 : 0);
      e->size = le32(p + 28);
      e->lfnLen = 0;
      if (d->lfnOrd == -1 && d->lfnChk == sfnSum(p)) {
        uint16_t n = 0;
        while (n < 255 && d->lfn[n] && d->lfn[n] != 0xFFFF) { e->lfn[n] = d->lfn[n]; n++; }
        e->lfnLen = n;
      }
      d->lfnOrd = 0;
      return 1;
    }
    d->loaded = false;
    d->sec++;
    if (!d->root16 && d->sec >= gV.spc) {                    // next cluster of the folder
      if (gBudget <= 0) { d->sec--; d->idx = 16; d->loaded = true; return 2; }  // come back to the same point
      uint32_t n = fatNext(d->clus);
      if (!n) { d->err = true; return -1; }
      if (n == 0xFFFFFFFFUL) { d->end = true; return 0; }
      if (++d->guard > 65536) { d->err = true; return -1; }
      d->clus = d->lastClus = n;
      d->sec = 0;
    }
  }
}
// does one path component (bytes, Palm side) name this entry? Long name first, else the 8.3 name as "NAME.EXT"; letters compared without case
static bool nameIs(const DirEnt *e, const char *c, uint32_t len) {
  if (e->lfnLen) {
    if (e->lfnLen != len) goto sfn;
    for (uint32_t i = 0; i < len; i++) if (upc(e->lfn[i]) != upc((uint8_t) c[i])) goto sfn;
    return true;
  }
sfn:
  char s[13];
  int n = 0;
  for (int i = 0; i < 8 && e->sfn[i] != ' '; i++) s[n++] = (char) (i == 0 && e->sfn[0] == 0x05 ? 0xE5 : e->sfn[i]);
  if (e->sfn[8] != ' ') { s[n++] = '.'; for (int i = 8; i < 11 && e->sfn[i] != ' '; i++) s[n++] = (char) e->sfn[i]; }
  if ((uint32_t) n != len) return false;
  for (int i = 0; i < n; i++) if (upc((uint8_t) s[i]) != upc((uint8_t) c[i])) return false;
  return true;
}

// ---------------------------------------------------------------- path lookup, resumable
struct Look {
  char path[256];
  uint32_t pos;                // start of the component being looked for
  DirIt it;
  DirEnt ent;
  bool done, ok;
  uint32_t clus, size, lastDirClus;
  uint8_t attr;
};
static void lookStart(Look *l, const char *path, uint32_t len) {
  if (len > 255) len = 255;
  memcpy(l->path, path, len);
  l->path[len] = 0;
  l->pos = 1;
  l->done = l->ok = false;
  l->clus = 0;
  l->attr = 0x10;
  dirOpen(&l->it, 0);
  if (l->path[0] != '/') l->done = true;
}
// 1 = finished (l->ok says how), 2 = out of budget
static int lookStep(Look *l) {
  while (!l->done) {
    const char *c = l->path + l->pos;
    uint32_t n = 0;
    while (c[n] && c[n] != '/') n++;
    if (!n) { l->done = true; l->ok = true; break; }           // trailing slash: the folder itself
    int r = dirNext(&l->it, &l->ent);
    if (r == 2) return 2;
    if (r != 1) { l->done = true; break; }                     // not found, or a read error
    if (!nameIs(&l->ent, c, n)) continue;
    bool last = !c[n];
    if (!last && !(l->ent.attr & 0x10)) { l->done = true; break; }
    l->lastDirClus = l->it.lastClus;
    l->clus = l->ent.clus;
    l->size = l->ent.size;
    l->attr = l->ent.attr;
    if (last) { l->done = true; l->ok = true; break; }
    if (!clusOk(l->clus)) { l->done = true; break; }
    l->pos += n + 1;
    dirOpen(&l->it, l->clus);
  }
  return 1;
}

// ---------------------------------------------------------------- the job
struct Entry {
  uint8_t src[11], dst[11];
  uint32_t size, crc;
  uint32_t srcClus, dstClus;
  uint8_t found;               // bit 0 source, bit 1 destination
};
enum Phase { P_NONE, P_REQLOOK, P_STATLOOK, P_COPYREAD, P_SRCDIR, P_DSTDIR, P_SCANSRC, P_SCANDST, P_CHAIN, P_COPY, P_VERIFY };

static int gState = S_OFF;
static Phase gPhase = P_NONE;
static uint32_t gJob, gSeq, gLease, gSeen;
static uint32_t gUsed[BKC_USED_IDS];
static int gUsedN = 0, gUsedAt = 0;
static uint32_t gStatLba[BKC_STAT_SECTORS];
static uint32_t gReqLba[BKC_REQ_SECTORS];
static bool gReqKnown = false;
static uint32_t gReqLast, gStatLast;          // last clusters of the control files (overlap check)

static bool gPend = false;                    // a request sector waits for bkcPoll
static uint32_t gPendLba;
static uint8_t gPendHdr[512];
static uint8_t gHdr[512];                     // the request being handled

static Entry *gEnt = NULL;                    // allocated for a copy request only
static uint8_t gRes[BKC_MAX_ENTRIES];
static uint16_t gN, gCur, gOk, gFail, gLastErr;
static uint32_t gBytesDone, gBytesTotal;
static uint8_t *gBody = NULL;
static uint32_t gBodyLen;
static Look *gLook = NULL;
static uint32_t gSrcDir, gDstDir, gSrcDirLast, gDstDirLast;
static char gSrcPath[256], gDstPath[256];

// copy of one entry
static uint32_t gCs, gCd, gSec, gLeft, gRun, gCrcRun;
static uint8_t gBuf[512];
static uint32_t gHdrLba;                      // where the request in gHdr was written

static void logState(const char *what) { bkcLog(0, "Bkp1 copy: %s (job %08lx)", what, (unsigned long) gJob); }

static void freeJob() {
  free(gEnt); gEnt = NULL;
  free(gBody); gBody = NULL;
  free(gLook); gLook = NULL;
}
static void turnOff(const char *why) {
  if (gState == S_OFF) return;
  if (gIo.flush) gIo.flush(gIo.ctx);
  bkcLog(0, "Bkp1 copy: off - %s (job %08lx, %u copied, %u failed)", why, (unsigned long) gJob, gOk, gFail);
  freeJob();
  gState = S_OFF;
  gPhase = P_NONE;
  gReqKnown = false;
}
static bool idUsed(uint32_t id) {
  for (int i = 0; i < gUsedN; i++) if (gUsed[i] == id) return true;
  return false;
}
static void idNote(uint32_t id) {
  gUsed[gUsedAt] = id;
  gUsedAt = (gUsedAt + 1) % BKC_USED_IDS;
  if (gUsedN < BKC_USED_IDS) gUsedN++;
}

extern "C" void bkcBegin(const BkcIo *io, uint32_t sectors) {
  if (!gCrcReady) crcInit();
  gIo = *io;
  gHaveIo = true;
  gDiskSectors = sectors;
  gState = S_OFF;
  gPhase = P_NONE;
  gPend = false;
  gReqKnown = false;
  gUsedN = gUsedAt = 0;
  freeJob();
}
extern "C" void bkcEnd(void) {
  if (!gHaveIo) return;
  turnOff("SASD mode ended");
  gPend = false;
  gHaveIo = false;
}
extern "C" void bkcSession(void) {
  if (!gHaveIo) return;
  turnOff("the Palm connected again");
  gPend = false;
}
extern "C" bool bkcActive(void) { return gState != S_OFF; }

extern "C" void bkcWritten(uint32_t lba, const uint8_t *data) {
  if (!gHaveIo) return;
  if (lba == gFatBufLba) gFatBufLba = 0xFFFFFFFFUL;   // the Palm changed the FAT sector we keep: read it again when needed
  if (memcmp(data, kReqMagic, 16)) return;
  memcpy(gPendHdr, data, 512);
  gPendLba = lba;
  gPend = true;
}

static void statusBuild(uint8_t *s, uint16_t idx) {
  memset(s, 0, 512);
  memcpy(s, kStatMagic, 16);
  put16(s + 16, 1);
  put16(s + 18, (uint16_t) gState);
  put32(s + 20, gJob);
  put32(s + 24, gSeq);
  put16(s + 28, idx);
  put16(s + 30, gN);
  put16(s + 32, gCur);
  put16(s + 34, gOk);
  put16(s + 36, gFail);
  put16(s + 38, gLastErr);
  put32(s + 40, gBytesDone);
  put32(s + 44, gBytesTotal);
  memcpy(s + 48, gRes, gN);
  put32(s + 508, crc32(s, 508));
}
extern "C" bool bkcRead(uint32_t lba, uint8_t *data) {
  if (!gHaveIo || gState == S_OFF) return false;
  for (uint16_t i = 0; i < BKC_STAT_SECTORS; i++) {
    if (gStatLba[i] != lba) continue;
    statusBuild(data, i);
    gSeen = gIo.ms(gIo.ctx);
    return true;
  }
  return false;
}

// a request header: its own checks only (where it was written is checked against DIFFREQ.BIN separately)
static bool hdrValid(const uint8_t *h) {
  if (memcmp(h, kReqMagic, 16) || be16(h + 16) != 1) return false;
  if (crc32(h, 508) != be32(h + 508)) return false;
  uint16_t kind = be16(h + 18), nsec = be16(h + 32);
  uint32_t blen = be32(h + 36);
  if (kind < K_START || kind > K_END || nsec > BKC_REQ_SECTORS - 1 || blen > (uint32_t) nsec * 512) return false;
  if (kind == K_COPY && !blen) return false;
  return be32(h + 20) != 0;
}
// the sectors of a file from its first cluster (n sectors at most): false if the chain is shorter or broken
static bool fileSectors(uint32_t clus, uint32_t *out, uint32_t n, uint32_t *lastClus) {
  uint32_t got = 0, c = clus, guard = 0;
  while (got < n) {
    if (!clusOk(c)) return false;
    for (uint32_t s = 0; s < gV.spc && got < n; s++) out[got++] = clusLba(c) + s;
    if (got >= n) break;
    c = fatNext(c);
    if (!c || c == 0xFFFFFFFFUL || ++guard > 65536) return false;
  }
  // walk to the end for the last cluster
  for (;;) {
    uint32_t nx = fatNext(c);
    if (!nx || ++guard > 65536) return false;
    if (nx == 0xFFFFFFFFUL) break;
    c = nx;
  }
  *lastClus = c;
  return true;
}

static void failAll(uint16_t err) {
  for (uint16_t i = 0; i < gN; i++) if (gRes[i] == R_WAIT) { gRes[i] = R_FAIL; gFail++; }
  gLastErr = err;
  gBytesDone = gBytesTotal;
  gCur = gN;
  gState = S_DONE;
  gPhase = P_NONE;
  if (gIo.flush) gIo.flush(gIo.ctx);
  bkcLog(2, "Bkp1 copy: request stopped, error %u (job %08lx)", err, (unsigned long) gJob);
}

// a start record that passed its own checks, now known to be in DIFFREQ.BIN: find DIFFSTAT.BIN, then turn on
static void startApply() {
  gState = S_ON;
  gJob = be32(gHdr + 20);
  gSeq = be32(gHdr + 24);
  gLease = be32(gHdr + 28);
  if (gLease < BKC_LEASE_MIN) gLease = BKC_LEASE_MIN;
  if (gLease > BKC_LEASE_MAX) gLease = BKC_LEASE_MAX;
  gSeen = gIo.ms(gIo.ctx);
  gN = gCur = gOk = gFail = gLastErr = 0;
  gBytesDone = gBytesTotal = 0;
  idNote(gJob);
  logState("on");
}

static void copyStart();
static void requestHandle() {
  // gHdr holds a valid header written at gPendLba (taken from gPendHdr)
  uint16_t kind = be16(gHdr + 18);
  uint32_t job = be32(gHdr + 20), seq = be32(gHdr + 24);
  if (kind == K_START) {
    if (gState != S_OFF && job == gJob) return;               // the same start again (a resent write)
    if (idUsed(job)) { bkcLog(1, "Bkp1 copy: start record of an earlier job ignored (%08lx)", (unsigned long) job); return; }
    if (gState != S_OFF) turnOff("a new job started");
    if (!gLook) gLook = (Look *) malloc(sizeof(Look));
    if (!gLook) return;
    if (!volMount()) { bkcLog(2, "Bkp1 copy: start ignored, no FAT16/FAT32 volume found"); freeJob(); return; }
    lookStart(gLook, kReqPath, sizeof(kReqPath) - 1);
    gPhase = P_REQLOOK;
    return;
  }
  if (gState == S_OFF || job != gJob) return;                 // not for the job that is on
  if (!gReqKnown || gHdrLba != gReqLba[0]) return;            // not written where DIFFREQ.BIN is
  gSeen = gIo.ms(gIo.ctx);
  if (kind == K_END) { gSeq = seq; turnOff("end of the backup"); return; }
  if (kind == K_COPY) {
    if (gState == S_WORK || seq <= gSeq) return;
    gSeq = seq;
    copyStart();
  }
}

static void copyStart() {
  uint16_t nsec = be16(gHdr + 32);
  gFatBufLba = 0xFFFFFFFFUL;    // the Palm made the destination files since: nothing kept from before
  gBodyLen = be32(gHdr + 36);
  free(gBody);
  gBody = (uint8_t *) malloc((uint32_t) nsec * 512);
  free(gEnt);
  gEnt = NULL;
  gN = gCur = gOk = gFail = gLastErr = 0;
  gBytesDone = gBytesTotal = 0;
  memset(gRes, 0, sizeof(gRes));
  gState = S_WORK;
  if (!gBody) { failAll(E_REQUEST); return; }
  gRun = 0;                     // body sectors read so far
  gPhase = P_COPYREAD;
}

static bool pathOk(const char *p, uint32_t n) {
  if (n <= sizeof(kBkpPrefix) - 1 || n > 250) return false;
  for (uint32_t i = 0; i < sizeof(kBkpPrefix) - 1; i++) if (upc((uint8_t) p[i]) != upc((uint8_t) kBkpPrefix[i])) return false;
  for (uint32_t i = 0; i < n; i++) {
    if ((uint8_t) p[i] < 0x20) return false;
    if (p[i] == '.' && (i == 0 || p[i - 1] == '/')) return false;     // no "." or ".." components
  }
  return p[n - 1] != '/';
}
// the body is in gBody: check it and set up the entries
static bool bodyParse() {
  if (crc32(gBody, gBodyLen) != be32(gHdr + 40) || gBodyLen < 8) return false;
  uint16_t n = be16(gBody), ls = be16(gBody + 2), ld = be16(gBody + 4);
  uint32_t at = 8 + ls + ld;
  at = (at + 3) & ~3u;
  if (!n || n > BKC_MAX_ENTRIES || at + (uint32_t) n * 32 > gBodyLen) return false;
  if (!pathOk((const char *) gBody + 8, ls) || !pathOk((const char *) gBody + 8 + ls, ld)) return false;
  memcpy(gSrcPath, gBody + 8, ls); gSrcPath[ls] = 0;
  memcpy(gDstPath, gBody + 8 + ls, ld); gDstPath[ld] = 0;
  if (ls == ld && !memcmp(gSrcPath, gDstPath, ls)) return false;
  gEnt = (Entry *) calloc(n, sizeof(Entry));
  if (!gEnt) return false;
  gN = n;
  for (uint16_t i = 0; i < n; i++) {
    const uint8_t *p = gBody + at + (uint32_t) i * 32;
    memcpy(gEnt[i].src, p, 11);
    memcpy(gEnt[i].dst, p + 12, 11);
    gEnt[i].size = be32(p + 24);
    gEnt[i].crc = be32(p + 28);
    gBytesTotal += gEnt[i].size;
  }
  free(gBody);
  gBody = NULL;
  return true;
}

static void entryDone(bool ok, uint16_t err);
static void chainFail(const char *why, uint32_t need, uint32_t ns, uint32_t nd) {
  Entry *e = &gEnt[gCur];
  bkcLog(1, "Bkp1 copy: entry %u chain check (%s): src %lu dst %lu, at %lu/%lu, %lu %lu, next %lx %lx", gCur, why, (unsigned long) e->srcClus,
         (unsigned long) e->dstClus, (unsigned long) gCs, (unsigned long) gCd, (unsigned long) gSec, (unsigned long) need, (unsigned long) ns, (unsigned long) nd);
  gRun = 0;
  entryDone(false, E_CHAIN);
}
static void entryDone(bool ok, uint16_t err) {
  Entry *e = &gEnt[gCur];
  gRes[gCur] = ok ? R_OK : R_FAIL;
  if (ok) gOk++; else { gFail++; gLastErr = err; bkcLog(1, "Bkp1 copy: entry %u failed, error %u", gCur, err); }
  gBytesDone = 0;
  for (uint16_t i = 0; i <= gCur; i++) gBytesDone += gEnt[i].size;
  (void) e;
  gCur++;
  gPhase = P_CHAIN;
  if (gIo.flush) gIo.flush(gIo.ctx);
  if (gCur >= gN) {
    gState = S_DONE;
    gPhase = P_NONE;
    bkcLog(0, "Bkp1 copy: request done - %u copied, %u failed (job %08lx)", gOk, gFail, (unsigned long) gJob);
  }
}
// clusters a file of this size needs, and the walk of its chain: exactly that many, then end of chain. Out: the last cluster. Resumable through gRun/gCs.
static uint32_t clustersFor(uint32_t size) { uint32_t cb = gV.spc * 512; return (size + cb - 1) / cb; }

static void work() {
  while (gBudget > 0) {
    switch (gPhase) {
      case P_NONE:
        return;

      case P_REQLOOK: {
        if (lookStep(gLook) == 2) return;
        uint32_t last = 0;
        if (!gLook->ok || (gLook->attr & 0x10) || gLook->size < BKC_REQ_SECTORS * 512 ||
            !fileSectors(gLook->clus, gReqLba, BKC_REQ_SECTORS, &last) || gReqLba[0] != gHdrLba) {
          bkcLog(1, "Bkp1 copy: a request marker outside DIFFREQ.BIN ignored (sector %lu)", (unsigned long) gHdrLba);
          freeJob();
          gPhase = P_NONE;
          return;
        }
        gReqLast = last;
        lookStart(gLook, kStatPath, sizeof(kStatPath) - 1);
        gPhase = P_STATLOOK;
        break;
      }

      case P_STATLOOK: {
        if (lookStep(gLook) == 2) return;
        uint32_t last = 0;
        if (!gLook->ok || (gLook->attr & 0x10) || gLook->size < BKC_STAT_SECTORS * 512 ||
            !fileSectors(gLook->clus, gStatLba, BKC_STAT_SECTORS, &last)) {
          bkcLog(2, "Bkp1 copy: DIFFSTAT.BIN not found or too small - not turned on");
          freeJob();
          gPhase = P_NONE;
          return;
        }
        gStatLast = last;
        gReqKnown = true;
        free(gLook); gLook = NULL;
        startApply();
        gPhase = P_NONE;
        return;
      }

      case P_COPYREAD: {     // body sectors 1..n of DIFFREQ.BIN
        uint16_t nsec = be16(gHdr + 32);
        if (gRun < nsec) {
          if (!rdSec(gReqLba[1 + gRun], gBody + gRun * 512)) { failAll(E_READ); return; }
          gRun++;
          break;
        }
        if (!bodyParse()) { failAll(E_REQUEST); return; }
        bkcLog(0, "Bkp1 copy: copy request, %u file(s), %lu KB (job %08lx)", gN, (unsigned long) (gBytesTotal >> 10), (unsigned long) gJob);
        if (!gLook) gLook = (Look *) malloc(sizeof(Look));
        if (!gLook) { failAll(E_REQUEST); return; }
        lookStart(gLook, gSrcPath, strlen(gSrcPath));
        gPhase = P_SRCDIR;
        break;
      }

      case P_SRCDIR:
      case P_DSTDIR: {
        if (lookStep(gLook) == 2) return;
        bool src = gPhase == P_SRCDIR;
        if (!gLook->ok || !(gLook->attr & 0x10) || !clusOk(gLook->clus)) { failAll(src ? E_SRCDIR : E_DSTDIR); return; }
        if (src) {
          gSrcDir = gLook->clus;
          lookStart(gLook, gDstPath, strlen(gDstPath));
          gPhase = P_DSTDIR;
        } else {
          gDstDir = gLook->clus;
          if (gDstDir == gSrcDir) { failAll(E_OVERLAP); return; }
          dirOpen(&gLook->it, gSrcDir);
          gPhase = P_SCANSRC;
        }
        break;
      }

      case P_SCANSRC:
      case P_SCANDST: {
        bool src = gPhase == P_SCANSRC;
        int r = dirNext(&gLook->it, &gLook->ent);
        if (r == 2) return;
        if (r < 0) { failAll(E_READ); return; }
        if (r == 1) {
          const DirEnt *d = &gLook->ent;
          if (d->attr & 0x10) break;
          for (uint16_t i = 0; i < gN; i++) {
            Entry *e = &gEnt[i];
            if (memcmp(src ? e->src : e->dst, d->sfn, 11)) continue;
            uint8_t bit = src ? 1 : 2;
            if (e->found & bit) continue;                       // the first one only
            if (d->size != e->size) continue;                   // not the file we were told about
            e->found |= bit;
            if (src) e->srcClus = d->clus; else e->dstClus = d->clus;
          }
          break;
        }
        if (src) {
          gSrcDirLast = gLook->it.lastClus;
          dirOpen(&gLook->it, gDstDir);
          gPhase = P_SCANDST;
        } else {
          gDstDirLast = gLook->it.lastClus;
          free(gLook); gLook = NULL;
          gCur = 0;
          gRun = 0;
          gPhase = P_CHAIN;
        }
        break;
      }

      case P_CHAIN: {      // entry gCur: check both chains before anything is written
        if (gCur >= gN) { gState = S_DONE; gPhase = P_NONE; return; }
        Entry *e = &gEnt[gCur];
        if (gRun == 0) {
          if ((e->found & 3) != 3) { entryDone(false, (e->found & 1) ? E_DSTFILE : E_SRCFILE); break; }
          if (!e->size) {                                       // an empty file: nothing to copy
            entryDone(crc32(NULL, 0) == e->crc && !e->srcClus && !e->dstClus, E_CHAIN);
            break;
          }
          if (e->srcClus == e->dstClus) { entryDone(false, E_OVERLAP); break; }
          gCs = e->srcClus; gCd = e->dstClus; gSec = 0;          // gSec counts clusters walked
          gRun = 1;
        }
        // walk both chains together, one FAT lookup each per step
        uint32_t need = clustersFor(e->size);
        if (!clusOk(gCs) || !clusOk(gCd)) { chainFail("range", need, 0, 0); break; }
        gSec++;
        uint32_t ns = fatNext(gCs), nd = fatNext(gCd);
        if (!ns || !nd) { chainFail("FAT entry", need, ns, nd); break; }
        if (gSec < need) {
          if (ns == 0xFFFFFFFFUL || nd == 0xFFFFFFFFUL) { chainFail("short", need, ns, nd); break; }
          gCs = ns; gCd = nd;
          if (gSec > 65536) { chainFail("loop", need, ns, nd); break; }
          break;
        }
        // exactly need clusters: both must end here
        if (ns != 0xFFFFFFFFUL || nd != 0xFFFFFFFFUL) { chainFail("long", need, ns, nd); break; }
        // two proper chains meet only at their last cluster: compare the destination's with the source's, the control files' and the two folders'
        if (gCd == gCs || gCd == gReqLast || gCd == gStatLast || gCd == gSrcDirLast || gCd == gDstDirLast) { gRun = 0; entryDone(false, E_OVERLAP); break; }
        // the chains are good: copy, taking the source's CRC on the way
        gRun = 0;
        gCs = e->srcClus; gCd = e->dstClus; gSec = 0; gLeft = e->size;
        gCrcRun = 0xFFFFFFFFUL;
        gPhase = P_COPY;
        break;
      }

      case P_COPY:
      case P_VERIFY: {
        Entry *e = &gEnt[gCur];
        bool verify = gPhase == P_VERIFY;
        uint32_t n = gLeft > 512 ? 512 : gLeft;
        if (!verify) {
          if (!rdSec(clusLba(gCs) + gSec, gBuf)) { entryDone(false, E_READ); failAll(E_READ); return; }
          gCrcRun = crcAdd(gCrcRun, gBuf, n);
          if (!wrSec(clusLba(gCd) + gSec, gBuf)) { entryDone(false, E_WRITE); failAll(E_WRITE); return; }
        } else {
          if (!rdSec(clusLba(gCd) + gSec, gBuf)) { entryDone(false, E_READ); failAll(E_READ); return; }
          gCrcRun = crcAdd(gCrcRun, gBuf, n);
        }
        gLeft -= n;
        {
          uint32_t before = 0;
          for (uint16_t i = 0; i < gCur; i++) before += gEnt[i].size;
          uint32_t done = e->size - gLeft;
          gBytesDone = before + (verify ? e->size / 2 + done / 2 : done / 2);
        }
        if (gLeft) {
          if (++gSec >= gV.spc) {
            gSec = 0;
            uint32_t ns = verify ? 0xFFFFFFFFUL : fatNext(gCs), nd = fatNext(gCd);
            if ((!verify && (!ns || ns == 0xFFFFFFFFUL)) || !nd || nd == 0xFFFFFFFFUL) { entryDone(false, E_CHAIN); break; }
            if (!verify) gCs = ns;
            gCd = nd;
          }
          break;
        }
        uint32_t crc = gCrcRun ^ 0xFFFFFFFFUL;
        if (!verify) {
          if (crc != e->crc) { entryDone(false, E_SRCCRC); break; }
          if (gIo.flush && !gIo.flush(gIo.ctx)) { entryDone(false, E_WRITE); failAll(E_WRITE); return; }
          gCd = e->dstClus; gSec = 0; gLeft = e->size; gCrcRun = 0xFFFFFFFFUL;
          gPhase = P_VERIFY;
          break;
        }
        entryDone(crc == e->crc, E_VERIFY);
        break;
      }
    }
  }
}

extern "C" void bkcPoll(void) {
  if (!gHaveIo) return;
  if (!gPend && gState == S_OFF && gPhase == P_NONE) return;
  gBudget = BKC_SLICE_IO;
  if (gPend && gPhase != P_REQLOOK && gPhase != P_STATLOOK) {
    gPend = false;
    if (hdrValid(gPendHdr)) {
      memcpy(gHdr, gPendHdr, 512);
      gHdrLba = gPendLba;
      uint16_t kind = be16(gHdr + 18);
      if (kind == K_END || kind == K_START || gState != S_WORK) requestHandle();
      // a copy request while one is being worked on is ignored (Bkp1 sends one at a time)
    }
  }
  if (gState != S_OFF && gIo.ms(gIo.ctx) - gSeen > gLease) { turnOff("the Palm went quiet"); return; }
  work();
  if (gIo.flush && gState == S_WORK) gIo.flush(gIo.ctx);
}
