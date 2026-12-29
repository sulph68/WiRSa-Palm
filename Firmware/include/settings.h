#ifndef SETTINGS_H
#define SETTINGS_H

#include <Arduino.h>

// EEPROM and settings management functions
void writeSettings();
void readSettings();
void defaultEEPROM();
String getEEPROM(int startAddress, int len);
void setEEPROM(String inString, int startAddress, int maxLen);

// Exit Timers (mode_timer.h), seconds, 0 = never: HotSync / CalDAV Relay /
// Bitwarden Relay go back to the main menu if no session starts within
// modeUnusedExitSec, or modeAfterExitSec after a session ended.
#define MODE_UNUSED_EXIT_DEFAULT  45
#define MODE_AFTER_EXIT_DEFAULT   15
extern uint8_t modeUnusedExitSec;
extern uint8_t modeAfterExitSec;

// SLIP Gateway goes back to the main menu after this many minutes with
// nothing heard from the Palm (Config > Exit Timers / WiRSaCtl Setup).
// One of 1, 2, 3, 5.
#define SLIP_TIMEOUT_DEFAULT  5
extern uint8_t slipTimeoutMin;
bool slipTimeoutValid(uint8_t minutes);

// SASD goes back to the main menu after this many minutes with nothing heard from the Palm (Config > Exit Timers / WiRSaCtl Setup).
// One of 1, 2, 3, 5, 10, 15. The Palm's SASD driver holds the serial port while it works, so WiRSaCtl cannot end SASD from the Palm.
#define SASD_TIMEOUT_DEFAULT  3
extern uint8_t sasdTimeoutMin;
bool sasdTimeoutValid(uint8_t minutes);

// Which disk SASD serves to the Palm (WiRSaCtl Setup): the SD card if one answers else the
// internal virtual card (vdisk.h), the SD card only, or the virtual card only.
enum { SASD_DISK_AUTO = 0, SASD_DISK_SD = 1, SASD_DISK_VIRTUAL = 2 };
extern uint8_t sasdDiskMode;

// Deep sleep (deep_sleep.h): after this many minutes with nothing from the Palm in the main
// menu the board sleeps; the Palm line wakes it. 0 = off, else one of 1, 3, 5, 15.
extern uint8_t deepSleepMin;
bool deepSleepValid(uint8_t minutes);

// WiFi pulse (led.h): how the blue LED shows that the WiFi or BLE is up. 0 always on, 1 a blip every 15 s, 2 every 30 s, 3 every minute, 4 never (no blip).
// Boot, a connect and a drop are shown whatever the setting (led.h).
enum { WIFI_PULSE_ALWAYS = 0, WIFI_PULSE_15S = 1, WIFI_PULSE_30S = 2, WIFI_PULSE_1MIN = 3, WIFI_PULSE_NEVER = 4, WIFI_PULSE_DEFAULT = WIFI_PULSE_30S };
extern uint8_t wifiPulse;
// The FTP mode's web page (ftp_web.h): 0 off (the default), 1 on. It runs only while FTP runs, and only with an FTP password set.
extern uint8_t webPage;
// NTP server for WiRSa's own clock (ntp_time.h); blank = pool.ntp.org. WiRSaCtl sets it with its time request.
#define NTP_SERVER_MAX 63
extern String ntpServer;
bool wifiPulseValid(uint8_t mode);

// UART Passthrough (passthru_mode.h): the one rate of the Palm line and the peripheral while it runs (a bauds[] index, default 115200), and the minutes with no
// byte either way before it goes back to the main menu (0 = off, else 1, 3, 5, 15, 30). Config and WiRSaCtl Setup.
#define PT_BAUD_DEFAULT 6
extern uint8_t ptBaudIdx;
extern uint8_t ptTimeoutMin;
extern uint8_t ptDbg;   // 1 = the passthrough bytes are also shown on the USB console (WiRSaCtl Setup "Dbg")
bool ptTimeoutValid(uint8_t minutes);

#endif // SETTINGS_H
