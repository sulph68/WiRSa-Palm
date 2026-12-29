// passthru_mode.cpp - UART Passthrough, see passthru_mode.h.
#include "passthru_mode.h"

#if WIRSA_FEATURE_PASSTHRU

#include "mode_exit.h"
#include "palm_ctl.h"
#include "relay_proto.h"
#include "serial_io.h"
#include "settings.h"
#include "log.h"
#include "driver/uart.h"
#if WIRSA_FEATURE_FTPSERVER
#include "ftp_palm.h"
#endif

extern int menuMode;
extern const int bauds[];
extern void showMessage(String message);

namespace {

HardwareSerial &Pt = Serial0;   // UART0 on the expansion pins; the USB console is the USB CDC port (ARDUINO_USB_CDC_ON_BOOT)

const unsigned long HOLD_GAP_MS = 100;   // a control frame's bytes come back to back; a longer gap means it was peripheral data
const size_t MAX_CTL_BODY = 64;          // the frames WiRSaCtl sends in a mode are a few bytes (PING 4, ENTER 2)

bool gActive = false;
uint32_t gRate = 0;
unsigned long gLastTrafficMs = 0;
uint32_t gToDevice = 0, gFromDevice = 0;

// A possible control frame from the Palm: 0x16, type, lenHi, lenLo, body, checksum. Held back from the peripheral until it is whole and checked, or shown not to be one.
uint8_t gHold[4 + MAX_CTL_BODY + 1];
size_t gHoldLen = 0;
unsigned long gHoldMs = 0;

// PT Dbg: the passthrough traffic as text on the USB console. Each run of bytes in one direction starts a line tagged "Palm>" (Palm to peripheral) or "Dev>" (peripheral to Palm);
// printable bytes show as they are, CR is dropped, LF ends the line, anything else is <hh>.
char gDbgDir = 0;
bool gDbgBol = true;
void dbgShow(char dir, const uint8_t *p, size_t n) {
  if (!ptDbg || !n) return;
  for (size_t i = 0; i < n; i++) {
    if (dir != gDbgDir || gDbgBol) {
      Serial.print(gDbgBol ? "" : "\r\n");
      Serial.print(dir == 'P' ? "Palm> " : "Dev>  ");
      gDbgDir = dir;
      gDbgBol = false;
    }
    uint8_t c = p[i];
    if (c == '\n') { Serial.print("\r\n"); gDbgBol = true; }
    else if (c == '\r') continue;
    else if (c >= 0x20 && c < 0x7F) Serial.write(c);
    else Serial.printf("<%02X>", c);
  }
}

void toDevice(const uint8_t *p, size_t n) {
  if (!n) return;
  Pt.write(p, n);
  dbgShow('P', p, n);
  gToDevice += n;
  gLastTrafficMs = millis();
}

// The held bytes were not a control frame: they are the Palm's data for the peripheral. A 0x16 later in them may begin a real frame, so the scan starts again from there.
void releaseHold() {
  size_t start = 1;
  while (start < gHoldLen && gHold[start] != RelayProto::CTL_LEAD) start++;
  toDevice(gHold, start);
  size_t rest = gHoldLen - start;
  memmove(gHold, gHold + start, rest);
  gHoldLen = rest;
  gHoldMs = millis();
}

void leave(const char *why) {
  LOGI("Passthrough: mode exit (%s) - %lu byte(s) to the device, %lu from it; GPIO%d/%d released\r\n", why,
       (unsigned long) gToDevice, (unsigned long) gFromDevice, EXP_TX_PIN, EXP_RX_PIN);
  gActive = false;
  gHoldLen = 0;
  Pt.flush();
  Pt.end();
  pinMode(EXP_TX_PIN, INPUT);
  pinMode(EXP_RX_PIN, INPUT);
  // The Palm line back to the menu's rate; what is half-received at the old rate goes.
  PhysicalSerial.flush();
  PhysicalSerial.updateBaudRate(menuBaud());
  while (PhysicalSerial.available()) PhysicalSerial.read();
  setBinaryMode(false);
  SerialPrintLn("\r\nExiting Passthrough Mode...");
  ModeExit::toMenu();
}

// Checks the held bytes. True when they made a whole control frame, which has been handled (and the mode may have been left).
bool checkHold() {
  while (gHoldLen >= 2) {
    uint8_t type = gHold[1];
    if (type == RelayProto::CTL_LEAD) { releaseHold(); continue; }   // 0x16 0x16: the first is data
    if (type < 0x40 || type > 0x4F) { releaseHold(); continue; }
    if (gHoldLen < 4) return false;
    size_t n = ((size_t) gHold[2] << 8) | gHold[3];
    if (n > MAX_CTL_BODY) { releaseHold(); continue; }
    if (gHoldLen < 4 + n + 1) return false;
    uint8_t ck = 0;
    for (size_t i = 1; i < 4 + n; i++) ck ^= gHold[i];
    if (ck != gHold[4 + n]) { releaseHold(); continue; }
    // A real control frame (not peripheral traffic: it does not count for the PT timeout).
    size_t used = 4 + n + 1;
    uint8_t body[MAX_CTL_BODY];
    memcpy(body, gHold + 4, n);
    memmove(gHold, gHold + used, gHoldLen - used);
    gHoldLen -= used;
    if (palmCtlModeFrame('P', type, body, n, true)) {
      LOGI("PalmCtl: EXIT in mode P\r\n");
      leave("Main Menu");
      return true;
    }
    if (gHoldLen && gHold[0] != RelayProto::CTL_LEAD) {   // bytes after the frame: data
      size_t k = 0;
      while (k < gHoldLen && gHold[k] != RelayProto::CTL_LEAD) k++;
      toDevice(gHold, k);
      memmove(gHold, gHold + k, gHoldLen - k);
      gHoldLen -= k;
    }
    return true;
  }
  return false;
}

}  // namespace

void enterPassthruMode() {
  menuMode = MODE_PASSTHRU;
  setBinaryMode(true);   // no menu text on the Palm line: it belongs to the peripheral now
#if WIRSA_FEATURE_FTPSERVER
  palmShareUnshare();    // the Palm's databases cannot be shared over a line that is not WiRSaCtl's
#endif
  gRate = (uint32_t) bauds[ptBaudIdx < 7 ? ptBaudIdx : PT_BAUD_DEFAULT];
  gToDevice = gFromDevice = 0;
  gDbgDir = 0; gDbgBol = true;
  gHoldLen = 0;
  Pt.setRxBufferSize(4096);
  Pt.begin(gRate, WIRSA_SERIAL_FORMAT, EXP_RX_PIN, EXP_TX_PIN);
  // Serial0's constructor gives UART0 its default pins, GPIO44/43 - the Palm line's pins - so the first begin() "detaches" them: GPIO43 goes back to a plain GPIO and the Palm's TX (UART2,
  // through the GPIO matrix) is cut off; WiRSa still hears the Palm but nothing reaches it. Put the Palm pins back on UART2.
  uart_set_pin((uart_port_t) WIRSA_PALM_UART, TXD2, RXD2, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
  while (Pt.available()) Pt.read();
  // The ENTER reply went out at the menu's rate before this; from here the Palm line runs at PT Baud too.
  PhysicalSerial.flush();
  PhysicalSerial.updateBaudRate(gRate);
  while (PhysicalSerial.available()) PhysicalSerial.read();
  gLastTrafficMs = millis();
  gActive = true;
  LOGI("Passthrough: GPIO%d/%d at %lu, Palm line at %lu, timeout %s\r\n", EXP_TX_PIN, EXP_RX_PIN, (unsigned long) gRate,
       (unsigned long) gRate, ptTimeoutMin ? (String(ptTimeoutMin) + " min").c_str() : "off");
  SerialPrintLn("\r\nPassthrough Mode. +++ to exit.");
  showMessage("PASSTHROUGH\n\n" + String(gRate) + " baud\nGPIO15/16");
}

void passthruLoop() {
  if (!gActive) { ModeExit::toMenu(); return; }

  if (ModeExit::backPressed()) { leave("BACK"); return; }
  if (ModeExit::escapeTyped()) { leave("+++"); return; }   // USB console only

  // Palm -> peripheral. A 0x16 may begin a WiRSaCtl frame: those bytes wait in gHold until they are known.
  uint8_t buf[256];
  while (PhysicalSerial.available()) {
    size_t n = 0;
    while (n < sizeof buf && PhysicalSerial.available()) {
      uint8_t b = (uint8_t) PhysicalSerial.read();
      if (gHoldLen || b == RelayProto::CTL_LEAD) {
        toDevice(buf, n);
        n = 0;
        gHold[gHoldLen++] = b;
        gHoldMs = millis();
        if (checkHold() && !gActive) return;
        if (gHoldLen >= sizeof gHold) releaseHold();
      } else {
        buf[n++] = b;
      }
    }
    toDevice(buf, n);
  }
  if (gHoldLen && millis() - gHoldMs > HOLD_GAP_MS) {
    while (gHoldLen) releaseHold();
  }

  // Peripheral -> Palm, unless a control frame is half in: its reply must not be mixed with the peripheral's bytes.
  if (!gHoldLen) {
    size_t n = 0;
    while (n < sizeof buf && Pt.available()) buf[n++] = (uint8_t) Pt.read();
    if (n) {
      PhysicalSerial.write(buf, n);
      dbgShow('D', buf, n);
      gFromDevice += n;
      gLastTrafficMs = millis();
    }
  }

  // PT timeout (Config > Exit Timers): no byte either way for that long.
  if (ptTimeoutMin && millis() - gLastTrafficMs > (unsigned long) ptTimeoutMin * 60000UL) {
    LOGI("Passthrough: no traffic for %u min - back to the main menu\r\n", (unsigned) ptTimeoutMin);
    leave("timeout");
  }
}

#endif  // WIRSA_FEATURE_PASSTHRU
