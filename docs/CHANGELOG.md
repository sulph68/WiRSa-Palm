# Changes from the original WiRSa firmware

This fork against the original [nullvalue0/WiRSa](https://github.com/nullvalue0/WiRSa) firmware. (It was the history block at the top of `Firmware/src/main.cpp`.)

## Version 1.1

- The signal monitor shows on screen in modem mode.
- Telnet call mode asserts DCD.
- Some pin polarity fixes.

## Added

- **HotSync Install mode:** pushes `.PRC`/`.PDB` files from an SD card to the Palm over a real HotSync session.
- **SASD (Serial-Attached SD Card) mode:** the Palm browses and uses the SD card as mass storage over serial.
- **BitWarden Relay mode:** bridges a Palm password-manager client to a Vaultwarden server over WiFi.
- **FTP Server mode:** a background FTP server for the SD card over WiFi.
- Background WiFi connect and reconnect, with a live signal-strength icon on every title bar.
- **WiFi On/Off from WiRSaControl** (`WIFI_SCAN` op 1 / 2, PING flag 0x1000): Off stops the FTP server and the radio; not saved, so WiFi is on after any restart.
- Per-feature compile-time switches (`WIRSA_FEATURE_*`) for a trimmed-down firmware.
- **Boards:** the LilyGO T7-S3 (`WIRSA_BOARD_T7S3`) and a plain ESP32-S3 board with the OLED, built with its own flags (PSRAM, the 16 MB partition table, NimBLE); deep sleep is opt-in there (`-DWIRSA_DEEP_SLEEP`).
- **SASD over a wireless serial link:** the receiver drops a packet that stalls for 100 ms and looks inside the bytes of any dropped packet for a real one (`sasd_rx.h`), SASD goes back to 9600 when a Palm that started over is not heard at the negotiated rate, and the INFO reply carries `SASD_FLAG_PIPE` (0x2000). See `README-Palm.md`, "Over a wireless serial link (NOWttl)".
- **Bkp1 Diff backup (card copy) in SASD mode:** during a Bkp1 Diff backup WiRSa copies the unchanged backup files card to card, so only the changed ones cross the serial line (`bkp_copy.cpp`, hooked into `sasd.cpp`). Off except while Bkp1 has it on; writes only the data of the files Bkp1 made for it. See `README-Palm.md`, "Bkp1 Diff backup (card copy)".
- **Palm share: the Palm in the FTP mode:** the FTP root gets a `Palm` folder; while a Palm shares (WiRSaCtl open, Setup > FTP Setup > Share on) it lists the Palm's databases for download, upload (install) and delete, else a short README (`ftp_palm.cpp`; control link `FTP` op 2/3, PING flag `0x0200`, `ERR 8`). See `README-Palm.md`, "FTP Server mode".
- **FTP mode web page:** off by default; with an FTP password it serves the same folders at `http://<IP>/` while FTP runs, behind the FTP login (`ftp_web.cpp`, `web/index.html`; CFG `webPage`, STATUS `web`/`share`, PING flag `0x0400`).
- **UART Passthrough mode** (T7-S3): the Palm line is joined to the expansion UART, GPIO15 TX / GPIO16 RX, for a peripheral (e.g. a Marauder), both at **PT Baud** (Config > PT Bau[d], WiRSaCtl Setup; default 115200). WiRSaCtl still reaches WiRSa while it runs (its frames are answered, not passed on); it ends from WiRSaCtl (Main Menu), on the **PT timeout** (no byte either way; Off, 1, 3, 5, 15 or 30 min; Exit Timers), `+++` on USB, or a reset (`passthru_mode.cpp`; ENTER `P`, PING flag `0x2000`, CFG `ptBaud`/`ptTimeoutMin`; Protocol-wire.md 12.3).
- **Web Clipping TLS tunnel** (`WIRSA_FEATURE_TLSTUNNEL`, default 1; `tls_tunnel.cpp`, hooks in `slip_nat_tcp.cpp`): while SLIP runs, every Palm connection to port 5002 is carried to the proxy the Clipper is set to in TLS 1.2 (mbedTLS in PSRAM, up to 4 sessions, sessions resumed for 20 minutes). The proxy is trusted by a certificate from `/WebClip/certs/*.pem` (SD and virtual card) or pinned on first use with a "Trust this proxy?" page on the Clipper; a changed key needs a second confirmation. Admission (open, pairing window or list) is the proxy's choice; WiRSa's device key rotates after each session. Nothing to set on WiRSa. See `README-Palm.md`, "Web Clipping through a TLS tunnel", and `Protocol-wire.md` section 15.
- **PQA install:** HotSync Install also installs `.PQA` web clipping applications from `/PALM/PROGRAMS/INSTALL` (after the `.PDB`s, then moved to INSTALLED), and the FTP web page and the `/Palm` folder accept a `.pqa` upload to the Palm (`hotsync.cpp`, `ftp_palm.cpp`, `web/index.html`). No wire change; the Palm side needed none.
- **PT Dbg** (UART Passthrough): a checkbox on the PT Baud row of WiRSaCtl Setup (default off). On, the bytes passing through are also written to the USB console as text, one `Palm>` or `Dev>` line per run in each direction (printable as is, other bytes as `<hh>`), so the traffic can be watched. CFG `ptDbg` after `ptTimeoutMin`; EEPROM 516 (`passthru_mode.cpp`; Protocol-wire.md 12.3). Builds without the mode (`WIRSA_FEATURE_PASSTHRU` 0, the default on the generic ESP32-S3 board) send no PT settings and leave the mode out; WiRSaCtl hides PT Baud and Dbg and refuses Passthrough for them (docs/BUILD.md).
- **Menu timeout:** an idle menu screen (Config, Utilities, FTP Server, WiFi Setup) returns to the main menu after the Unused mode exit time; keys and buttons reset it, control frames do not (`mode_timer.cpp`).
- **Web API for other pages (CORS):** the `/api/*` calls allow any origin, with an `Authorization` header; OPTIONS preflights are answered without the login; every reply carries the headers, 401 and errors included (`ftp_web.cpp`).
- **Web page records:** while a Palm shares, the page edits PIM records: Date Book, Address, To Do, Memo Pad and CryptoNote (plaintext notes, 54000 characters max) new/edit/delete; Datebook35, ToDo35 and Address35 new records only, written into each app's beam inbox and imported by the app when it next opens (records in the app read-only). One change per save on a freshly read copy, refused when the record changed on the device (`web/index.html`; see `README-Palm.md`, "Web page").
- **WiRSa's clock from NTP:** it syncs every time WiFi connects (saved server, `pool.ntp.org` when blank), SNTP refreshes it hourly, the last sync survives deep sleep (`ntp_time.cpp`); Utilities > Information shows it. WiRSaCtl sets the Palm's clock from it (control link `SYSINFO` op 1 TIME, PING flag `0x0800`, STATUS `utc`/`ntpAge`; Protocol-wire.md 12.2).
- **Status LEDs** (colour LED: three LEDs on the T7-S3, `-DWIRSA_LED_DISCRETE`, red GPIO4, green GPIO7, blue GPIO8, or the WS2812, `-DWIRSA_LED_NEOPIXEL=<gpio>`): green flickers on Palm serial traffic, red on SD traffic, blue on WiFi and BLE traffic of ours (unicast IP: no ARP, broadcast, multicast or mDNS); the BOOT button blinks red. No mode has a state of its own: HotSync, SASD, SLIP, CalDAV, BitWarden and Mesh show as the traffic they cause (SLIP: green and blue). Blue shows connecting (slow blink), connected (steady 30 s) and lost (three blinks), and while the WiFi or BLE is up follows **Wifi Pulse** (WiRSaControl Setup, below Sleep; `wifiPulse`, CFG byte after `sasdTimeoutMin`): Always On / a 100 ms blip every 15s, 30s (default) or 1min / Never. The GPIO17 LED is unchanged. See `README-Palm.md`, "Status LED".

## Removed

- **MODEM mode:** the Hayes AT-command dial-up/telnet/BBS emulation.
- **PPP Gateway** (replaced by SLIP Gateway).
- **Built-in web server** for status and file management (replaced by the FTP Server).
- **File Transfer** (XMODEM/YMODEM/ZMODEM) as a menu: its mode slot became HotSync.
- **Text Playback** from the SD card: its mode slot became SASD.
- **Speed-dial entries:** they were only usable in MODEM mode. The EEPROM storage (`speedDials[]`, `DIAL0-9_ADDRESS`) went in a later size cleanup.
- **RTS/CTS flow control and DTR:** not wired on this hardware.
- **Utilities items:** Auto-Detect Baud, Hex Dump Mode, Loopback Test and Signal Monitor, and the `AT$SIG`/`AT$LOOP`/`AT$HEX`/`AT$BAUD?`/`AT$SYS`/`AT$STAT` dispatcher. They had stayed unreachable after MODEM mode went. `hexDumpByte()` remains (still called from `serial_io.cpp`), and is inert because its enabling flag can no longer be set.
- **Settings with no consumer:** echo, autoAnswer, petTranslate, consoleMode and IP_TYPE, with their EEPROM storage (removed in the same cleanup).
- **`serialConfig`, `bits[]` and `bitsDisp[]`** (the 24-entry serial format table and labels): `serialConfig` was only ever assigned from the EEPROM and never written by the UI. The five `PhysicalSerial.begin()` calls now use `WIRSA_SERIAL_FORMAT`, as the relay modes already did.

## Other behaviour

- SLIP Gateway starts at once from the main menu; BACK returns to its submenu.
- The live baud rate shows on every screen's title bar, including BitWarden Relay and SLIP Gateway.
- The Utilities Information screen scrolls instead of using a fixed popup that could overflow.
- `globals.h` holds the pin and EEPROM `#define` blocks; `main.cpp`, `network.cpp` and `settings.cpp` no longer keep copies.
- **Deep sleep holds the Palm TX line at MARK.** Before this, the floating TX pin put a break (+5 V) on the Palm's RX for the
  whole sleep. The first HotSync after a long sleep then failed until the Palm was re-seated.
- **HotSync stops when OpenConduit gets no answer.** It no longer goes on to the install and EndSync with a Palm that has
  gone.
- **Auto HotSync:** a HotSync WAKE from the Palm at the main menu starts HotSync mode, as the H key does, including when
  the HotSync press wakes WiRSa from deep sleep (`README-Palm.md`, HotSync mode, Using it).
- **HotSync line diagnostic at Log level Verbose:** RX and TX edge counts after the rate switch, and a probe of the other
  rates (`README-Palm.md`, HotSync mode, Notes).

Later work (CalDAV and CardDAV, Mesh, WiRSaCtl, the Palm wire protocol) is described in `Relay-Modes.md`, `Mesh-Palm.md`, `README-Palm.md` and `protocol/Protocol-wire.md`.
