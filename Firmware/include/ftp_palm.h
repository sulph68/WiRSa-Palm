// ftp_palm.h - the Palm share: the Palm's databases as the /Palm folder of the FTP mode (FTP server and web page).
// Spec: palmos_sdk apps/PalmShare.md; wire: docs/protocol/Protocol-wire.md section 12 (FTP request, op 2 SHARE and 3 UNSHARE).
//
// WiRSaCtl (its Palm share, Share.c; on while it is open, FTP runs and Setup > FTP Setup > Share has Upload or Dnload ticked) polls
// with SHARE on the control link (palm_ctl.cpp); each reply hands it the next job (LIST, GET, PUT, DEL).
// /Palm holds README.md while no Palm shares, and the Palm's RAM databases (name + .pdb/.prc) while one does. A file operation under /Palm runs a job and waits for it, reading the Palm line itself meanwhile
// (palmCtlShareService): nothing else reads it then, since loop() runs one thing at a time.
// Only the FTP mode uses any of this: nothing here runs unless the FTP server is running and a Palm shares.
#pragma once
#include <Arduino.h>
#include <FS.h>

// palm_ctl.cpp, the FTP request's op 2 (SHARE) and 3 (UNSHARE). body = the request body (op first). Returns the reply body length
// written to out (ok u8, job u8, seq u16, args), or 0 for a malformed request.
size_t palmShareRequest(const uint8_t *body, size_t len, uint8_t *out, size_t cap);
void palmShareUnshare();

// The FTP server stopped: any running job fails and the share ends.
void palmShareFtpStopped();

// A Palm is sharing (a SHARE arrived within the lease, 3 s).
bool palmShareActive();

// A job is running and waiting for the Palm: palm_ctl.cpp answers only PING, STATUS and FTP op 2/3 meanwhile.
bool palmShareBusy();

// The text of the last failed /Palm operation ("Permission denied: ..."), for the web page; "" if the last one worked.
const char *palmFsLastError();
// The last failure was a refusal by the Palm's preferences (HTTP 403 rather than 404/503).
bool palmFsLastDenied();

// The web page's progress (ftp_web.cpp). Download: the file's size, then its bytes passed to sink as they come from the Palm (no
// buffering; sink returns false when the browser has gone). Upload: progress(done, total) after each chunk the Palm takes, while
// set. Both false/no-op when the Palm is not sharing or the file is not there.
bool palmFsFileSize(const char *rest, uint32_t *size);
bool palmFsStreamGet(const char *rest, bool (*sink)(const uint8_t *data, size_t len));
void palmFsSetProgress(void (*progress)(uint32_t done, uint32_t total));

// The upload being written under /Palm is not to be sent when it is closed (the web upload was interrupted or too large).
void palmFsCancelUpload();

// ftp_rootfs.cpp: the /Palm part of the root file system. rest is what follows "/Palm" ("" , "/" or "/name").
fs::FileImplPtr palmFsOpen(const char *rest, const char *mode);
bool palmFsExists(const char *rest);
bool palmFsRemove(const char *rest);
