#ifndef ONLINE_H
#define ONLINE_H

#include <Arduino.h>

// Online services: DX Cluster, APRS-IS and Weather (Open-Meteo).
// All network work runs from the main loop; settings come from the
// "Online" web page and are stored in the "online" preferences namespace.

#define ONLINE_PREFS_NS "online"

// Defaults
#define ONLINE_DX_HOST    "dxc.ve7cc.net"
#define ONLINE_DX_PORT    23
#define ONLINE_APRS_HOST  "rotate.aprs2.net"
#define ONLINE_APRS_PORT  14580
#define ONLINE_APRS_RANGE 50
#define ONLINE_SAT_IDS    "25544,27607"

void onlineInit();
// Ask the main loop to reload settings (safe to call from the web task)
void onlineRequestReload();
// Run network clients; returns true when the screen needs a redraw
bool onlineTick();

// Full screen views for CMD_DXCLUSTER, CMD_APRS and CMD_WEATHER
bool onlineIsScreen(uint16_t cmd);
void onlineOpen(uint16_t cmd);
void drawOnline(uint16_t cmd);
void onlineRotate(uint16_t cmd, int16_t enc);
bool onlineClick(uint16_t cmd, bool shortPress);

#endif // ONLINE_H
