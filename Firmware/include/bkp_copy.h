// Bkp1 card copy: during a Bkp1 "Diff" backup, files that did not change are copied card to card by WiRSa instead of being sent again over the serial line.
// Only Bkp1 can turn it on, and only for one backup: it writes a start record into /PALM/PROGRAMS/BKP1/DIFFREQ.BIN, then copy requests, then an end record. In between WiRSa
// answers the Palm's reads of /PALM/PROGRAMS/BKP1/DIFFSTAT.BIN with a live status sector (it never writes that file). Without a valid start record nothing here does anything but
// one 16-byte compare per written sector. It turns itself off on the end record, when the Palm goes quiet for the lease time, on a new driver session (PING / GET_INFO), and when
// SASD mode ends. It writes only the data sectors of the destination files the Palm created and sized for it (never the FAT, a directory, or any other file).
// Wire format: Bkp1/Src/cardcopy.h on the Palm side (big-endian fields). Portable C++ (no Arduino): the same file runs in the WiRSa and, built for a PC, in sasd_fake.py.
#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  bool (*rd)(void *ctx, uint32_t lba, uint8_t *buf);          // one 512-byte sector
  bool (*wr)(void *ctx, uint32_t lba, const uint8_t *buf);
  bool (*flush)(void *ctx);                                   // make written sectors durable (the virtual card's block cache); NULL if not needed
  uint32_t (*ms)(void *ctx);                                  // a millisecond clock
  void (*log)(void *ctx, int level, const char *msg);         // level 0 info, 1 verbose, 2 warning
  void *ctx;
} BkcIo;

void bkcBegin(const BkcIo *io, uint32_t sectors);   // SASD mode entered with a disk of this many sectors: off, the used-id list cleared
void bkcEnd(void);                                  // SASD mode ends: stop and turn off
void bkcSession(void);                              // the Palm's driver starts a new session (PING / GET_INFO): stop and turn off
void bkcWritten(uint32_t lba, const uint8_t *data); // the Palm wrote this sector and it was acknowledged: cheap, only notes a request for bkcPoll
bool bkcRead(uint32_t lba, uint8_t *data);          // the Palm reads this sector: true when data now holds a status sector to send instead of the card's
void bkcPoll(void);                                 // a short slice of work (a few sector reads/writes); call when no Palm byte is waiting
bool bkcActive(void);                               // on (a backup is using it): keep the capacity scan from starting

#ifdef __cplusplus
}
#endif
