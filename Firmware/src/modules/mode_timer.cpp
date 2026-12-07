// mode_timer.cpp - see mode_timer.h.

#include "mode_timer.h"
#include "settings.h"
#include "globals.h"
#include "log.h"
#include "mode_exit.h"
#include "display_menu.h"

void modeTimerStart(ModeExitTimer &t) {
  t.enteredAt = millis();
  t.endedAt = 0;
  t.sessionSeen = false;
}

void modeTimerSessionActive(ModeExitTimer &t) {
  t.sessionSeen = true;
  t.endedAt = 0;
}

void modeTimerSessionEnded(ModeExitTimer &t) {
  t.sessionSeen = true;
  t.endedAt = millis();
  if (t.endedAt == 0) t.endedAt = 1;   // 0 means "not ended"
}

bool modeTimerExpired(const ModeExitTimer &t) {
  unsigned long now = millis();
  if (!t.sessionSeen)
    return modeUnusedExitSec && now - t.enteredAt > (unsigned long) modeUnusedExitSec * 1000UL;
  return t.endedAt && modeAfterExitSec && now - t.endedAt > (unsigned long) modeAfterExitSec * 1000UL;
}

static unsigned long gMenuUsedAt;
static int gMenuLastMode = -1;

void menuIdleKey() { gMenuUsedAt = millis(); }

void menuIdlePoll() {
  if (menuMode != gMenuLastMode) { gMenuLastMode = menuMode; gMenuUsedAt = millis(); }
  switch (menuMode) {
    case MODE_SETTINGS: case MODE_SETBAUD: case MODE_ORIENTATION: case MODE_WIFI_SETUP:
    case MODE_WIFI_PASSWORD: case MODE_DIAGNOSTICS: case MODE_FTPSERVER:
      break;
    default:
      return;   // the main menu, or a mode (those have their own exit timers)
  }
  readSwitches();
  if (BTNUP || BTNDN || BTNEN || BTNBK) gMenuUsedAt = millis();
  if (!modeUnusedExitSec || millis() - gMenuUsedAt <= (unsigned long) modeUnusedExitSec * 1000UL) return;
  LOGI("Menu: idle %u s - back to the main menu\r\n", (unsigned) modeUnusedExitSec);
  ModeExit::toMenu();
  gMenuLastMode = menuMode;
  gMenuUsedAt = millis();
}
