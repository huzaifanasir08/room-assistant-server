#pragma once

#include <Arduino.h>

// Web control panel (server: app/api/routes/panel.py). The server can't reach
// the board, so every PANEL_SYNC_INTERVAL_MS the board POSTs its state to
// /api/v1/devices/sync on the kept connection, and the answer carries the
// commands queued from the panel: switch a relay, set the speaker volume.
constexpr unsigned long PANEL_SYNC_INTERVAL_MS = 2000;

// Network task: one sync. Returns the HTTP status, a negative HTTPClient
// error, or BACKEND_BUSY when a question is using the connection. New
// commands are handed to the main loop.
int panelSync(const char* firmwareVersion, bool assistantAwake);

// False once the server answered 404 (an older server): use the heartbeat.
bool panelSyncSupported();

// True right after commands were carried out, so the panel sees the new
// state at once instead of in the next regular sync.
bool panelSyncWanted();

// Main loop: carries out the commands the last sync brought, like voice
// commands (so the two never switch relays at the same time), and prints
// "Panel: Fan ON, volume 30%.".
void panelApplyCommands();
