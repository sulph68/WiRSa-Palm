#pragma once
// (In the library folder so the library's own translation unit finds it too.)
// The file system the FTP server serves (the library's STORAGE_MANAGER, see FtpServerKey.h): a root
// directory that lists "SDCard" (when a card is mounted), "ESP32" (the virtual card, when
// mounted) and "Palm" (PalmShare, ftp_palm.h), with each volume's own tree underneath.
#include <FS.h>

class FtpRootFs : public fs::FS {
 public:
  FtpRootFs();
  bool keepOnStore(const char *path);   // STOR replaces this file in place: no remove first (the /Palm databases)
};

extern FtpRootFs gFtpRootFs;
