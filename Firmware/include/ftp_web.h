// ftp_web.h - the FTP mode's web page: one self-contained page (web/index.html, embedded gzipped as ftp_web_page.h by
// tools/embed_web.py) and a small JSON API on port 80, over the same folders as the FTP server (gFtpRootFs: SDCard, ESP32, Palm).
// Spec: palmos_sdk apps/PalmShare.md section 8.
//
// Off by default (the webPage setting). It runs only while the FTP server runs and only with an FTP password set; every request
// needs HTTP Basic auth with the FTP user and password. Plaintext on the Wi-Fi, like FTP itself.
//
// API: GET /api/ls?p=DIR, GET /api/get?p=FILE, POST /api/put?p=FILE (multipart, one file), POST /api/rm?p=PATH,
// POST /api/mkdir?p=DIR. JSON replies; errors are an HTTP status and {"error": "..."}.
// CORS: any origin may call the API with its own Authorization header (Allow-Origin *); OPTIONS preflights need no login.
#pragma once
#include <Arduino.h>

// Start or stop the page to match the setting, the FTP server and the FTP password. Called when any of them changes.
void ftpWebApply();
// Stop it (the FTP server is stopping).
void ftpWebStop();
// Serve it; every loop() pass, from ftpServerPump().
void ftpWebPump();
bool ftpWebRunning();
