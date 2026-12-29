// passthru_mode.h - UART Passthrough: the Palm line and the expansion UART (UART0, EXP_TX_PIN 15 / EXP_RX_PIN 16) are joined, both at PT Baud (Config > PT Baud,
// WiRSaCtl Setup), so a Palm app talks to a peripheral (e.g. a Marauder) as if it were wired to it.
//
// WiRSaCtl still reaches WiRSa while it runs: a control frame (0x16 + a whole, checksummed PING / STATUS / EXIT / ENTER frame) from the Palm is answered and not passed on; any other byte, a lone
// 0x16 included, goes to the peripheral. Ways out, as the other modes: Main Menu in WiRSaCtl (EXIT), the PT timeout (no byte either way for that long; Config > Exit Timers, 0 = off), "+++" on
// the USB console, BACK on a board with buttons, or a reset (the mode is never saved). Built with WIRSA_FEATURE_PASSTHRU.
#pragma once

#include "globals.h"

#if WIRSA_FEATURE_PASSTHRU
void enterPassthruMode();
void passthruLoop();
#endif
