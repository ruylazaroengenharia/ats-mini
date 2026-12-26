#include "Common.h"
#include "Themes.h"
#include "Utils.h"
#include "Menu.h"
#include "Draw.h"
#include "Storage.h"
#include "Online.h"
#include "EIBI.h"
#include "src/sgp4/Sgp4.h"
#include <LittleFS.h>

#include <atomic>
#include <math.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <Preferences.h>

// CA bundle shipped with the ESP32 core (also used by the OTA updater)
extern const uint8_t caBundleStart[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t caBundleEnd[] asm("_binary_x509_crt_bundle_end");

#define DX_MAX_SPOTS      60
#define APRS_MAX_STATIONS 60
#define LIST_ROWS          8
#define ROW_H             16
#define LIST_Y            19
#define IDLE_DISCONNECT   (120UL * 1000UL)  // Keep connected after leaving the screen
#define RETRY_DELAY       (30UL * 1000UL)
#define CONNECT_TIMEOUT   4000
#define WX_MAX_AGE        (10UL * 60UL * 1000UL)
#define WX_RETRY          (60UL * 1000UL)

//
// Settings
//

struct OnlineConfig
{
  String callsign;
  float  lat = NAN;
  float  lon = NAN;
  String dxHost;
  uint16_t dxPort = ONLINE_DX_PORT;
  bool   dxBackground = false;
  String aprsHost;
  uint16_t aprsPort = ONLINE_APRS_PORT;
  uint16_t aprsRange = ONLINE_APRS_RANGE;
  bool   aprsBackground = false;
  String satIds;
  uint16_t satAlert = 5;   // Minutes before AOS, 0 = off
  uint8_t satMinEl = 10;   // Degrees
};

static OnlineConfig cfg;
static std::atomic<bool> reloadPending{false};

static bool haveLocation() { return !isnan(cfg.lat) && !isnan(cfg.lon); }

static void onlineLoadConfig()
{
  Preferences p;
  p.begin(ONLINE_PREFS_NS, true, STORAGE_PARTITION);
  cfg.callsign       = p.getString("callsign", "");
  cfg.lat            = p.getFloat("lat", NAN);
  cfg.lon            = p.getFloat("lon", NAN);
  cfg.dxHost         = p.getString("dxhost", ONLINE_DX_HOST);
  cfg.dxPort         = p.getUShort("dxport", ONLINE_DX_PORT);
  cfg.dxBackground   = p.getBool("dxbg", false);
  cfg.aprsHost       = p.getString("aprshost", ONLINE_APRS_HOST);
  cfg.aprsPort       = p.getUShort("aprsport", ONLINE_APRS_PORT);
  cfg.aprsRange      = p.getUShort("aprsrange", ONLINE_APRS_RANGE);
  cfg.aprsBackground = p.getBool("aprsbg", false);
  cfg.satIds         = p.getString("satids", ONLINE_SAT_IDS);
  cfg.satAlert       = p.getUShort("satalert", 5);
  cfg.satMinEl       = p.getUChar("satminel", 10);
  p.end();
  cfg.callsign.toUpperCase();
}

void onlineRequestReload() { reloadPending = true; }

static bool wifiOnline() { return WiFi.status() == WL_CONNECTED; }

static const char *nowAgo(uint32_t since, char *buf, size_t size)
{
  uint32_t s = (millis() - since) / 1000;
  if(s < 60) snprintf(buf, size, "%lus", (unsigned long)s);
  else if(s < 3600) snprintf(buf, size, "%lum", (unsigned long)(s / 60));
  else snprintf(buf, size, "%luh", (unsigned long)(s / 3600));
  return buf;
}

// Shorten text so it fits into the given width
static const char *fitText(const char *text, int maxWidth, char *buf, size_t size)
{
  strncpy(buf, text, size - 1);
  buf[size - 1] = '\0';
  size_t len = strlen(buf);
  while(len > 0 && spr.textWidth(buf, FONT_SMALL) > maxWidth) buf[--len] = '\0';
  return buf;
}

//
// Line based TCP client (telnet style) shared by DX Cluster and APRS-IS
//

enum LinkState : uint8_t { LINK_OFF, LINK_CONNECTING, LINK_LOGIN, LINK_ONLINE, LINK_FAILED };

struct LineLink
{
  NetworkClient client;
  LinkState state = LINK_OFF;
  char line[256];
  size_t len = 0;
  uint32_t lastUse = 0;      // Last time the view was open or background enabled
  uint32_t retryAt = 0;
  uint32_t loginAt = 0;
  bool loginSent = false;
  bool historySent = false;
  const char *error = "";
};

static void linkClose(LineLink &link, LinkState state = LINK_OFF)
{
  if(link.client.connected()) link.client.stop();
  link.state = state;
  link.len = 0;
  link.loginSent = false;
  link.historySent = false;
}

static bool linkConnect(LineLink &link, const String &host, uint16_t port)
{
  link.len = 0;
  link.loginSent = false;
  link.historySent = false;
  if(!host.length() || !link.client.connect(host.c_str(), port, CONNECT_TIMEOUT))
  {
    link.error = "Falha ao conectar";
    link.state = LINK_FAILED;
    link.retryAt = millis() + RETRY_DELAY;
    return false;
  }
  link.client.setNoDelay(true);
  link.state = LINK_LOGIN;
  link.loginAt = millis();
  link.error = "";
  return true;
}

// Read available bytes; calls handler(line) for each complete line.
// Returns true when at least one line was processed.
template<typename F>
static bool linkRead(LineLink &link, F handler)
{
  bool any = false;
  int budget = 2048; // Limit work per loop iteration

  while(budget-- > 0 && link.client.available())
  {
    int c = link.client.read();
    if(c < 0) break;

    // Skip telnet IAC negotiation (IAC cmd [opt])
    if(c == 0xFF)
    {
      int cmd = link.client.read();
      if(cmd >= 251 && cmd <= 254) link.client.read();
      continue;
    }

    if(c == '\r') continue;
    if(c == '\n')
    {
      link.line[link.len] = '\0';
      handler(link.line);
      link.len = 0;
      any = true;
      continue;
    }
    if(c == 7 || (c < ' ' && c != '\t')) continue; // Bells and control characters
    if(link.len < sizeof(link.line) - 1) link.line[link.len++] = (char)c;
  }

  if(!link.client.connected() && link.state != LINK_OFF)
  {
    linkClose(link, LINK_FAILED);
    link.error = "Conexao encerrada";
    link.retryAt = millis() + RETRY_DELAY;
    any = true;
  }
  return any;
}

static const char *linkStatus(const LineLink &link)
{
  if(!wifiOnline()) return "Sem Wi-Fi";
  switch(link.state)
  {
    case LINK_OFF:        return "Desligado";
    case LINK_CONNECTING: return "Conectando...";
    case LINK_LOGIN:      return "Login...";
    case LINK_ONLINE:     return "Online";
    case LINK_FAILED:     return link.error && *link.error ? link.error : "Erro";
  }
  return "";
}

// Decide whether the link must stay up; connect or disconnect as needed
static bool linkSupervise(LineLink &link, bool viewOpen, bool background, const String &host, uint16_t port)
{
  uint32_t now = millis();
  if(viewOpen || background) link.lastUse = now;
  bool wanted = wifiOnline() && cfg.callsign.length() && (now - link.lastUse) < IDLE_DISCONNECT;

  if(!wanted)
  {
    if(link.state != LINK_OFF)
    {
      linkClose(link);
      return true;
    }
    return false;
  }

  if(link.state == LINK_OFF || (link.state == LINK_FAILED && (int32_t)(now - link.retryAt) >= 0))
  {
    if(link.state != LINK_CONNECTING)
    {
      // Show "Connecting..." first, connect on the next pass
      link.state = LINK_CONNECTING;
      return true;
    }
  }
  if(link.state == LINK_CONNECTING)
  {
    linkConnect(link, host, port);
    return true;
  }
  return false;
}

//
// DX Cluster
//

struct DxSpot
{
  uint32_t freq;      // kHz * 10
  char dx[13];
  char spotter[13];
  char info[32];
  char time[6];       // HHMMZ
  uint32_t rx;        // millis() when received
};

static LineLink dxLink;
static DxSpot *dxSpots = nullptr;   // Newest first
static int dxCount = 0;
static int dxSel = 0;
static int dxTop = 0;

static void trim(char *s)
{
  char *p = s;
  while(*p == ' ' || *p == '\t') p++;
  if(p != s) memmove(s, p, strlen(p) + 1);
  for(int i = strlen(s) - 1 ; i >= 0 && (s[i] == ' ' || s[i] == '\t') ; i--) s[i] = '\0';
}

static void dxAddSpot(const DxSpot &spot, bool history)
{
  // Receiver range: 150 kHz .. 30 MHz
  if(spot.freq < 1500 || spot.freq > 300000 || !spot.dx[0]) return;

  // Replace an existing spot of the same station on (almost) the same frequency
  for(int i = 0 ; i < dxCount ; i++)
  {
    if(!strcmp(dxSpots[i].dx, spot.dx) && abs((int)dxSpots[i].freq - (int)spot.freq) <= 20)
    {
      if(history) return;
      memmove(&dxSpots[1], &dxSpots[0], i * sizeof(DxSpot));
      dxSpots[0] = spot;
      return;
    }
  }

  if(history)
  {
    // History arrives newest first: append to the end
    if(dxCount < DX_MAX_SPOTS) dxSpots[dxCount++] = spot;
    return;
  }

  int keep = dxCount < DX_MAX_SPOTS ? dxCount : DX_MAX_SPOTS - 1;
  memmove(&dxSpots[1], &dxSpots[0], keep * sizeof(DxSpot));
  dxSpots[0] = spot;
  dxCount = keep + 1;
  // Keep the cursor on the same spot while the list moves
  if(dxSel > 0 && dxSel < dxCount - 1) dxSel++;
}

// "DX de PY2ABC:     14025.0  JA1XYZ       CW 599 tnx                1923Z"
static bool dxParseLive(const char *line, DxSpot &spot)
{
  if(strncmp(line, "DX de ", 6)) return false;
  const char *colon = strchr(line + 6, ':');
  if(!colon) return false;

  memset(&spot, 0, sizeof(spot));
  size_t n = colon - (line + 6);
  if(n > sizeof(spot.spotter) - 1) n = sizeof(spot.spotter) - 1;
  memcpy(spot.spotter, line + 6, n);
  trim(spot.spotter);

  float khz;
  int used = 0;
  if(sscanf(colon + 1, " %f %12s %n", &khz, spot.dx, &used) < 2) return false;
  spot.freq = (uint32_t)lroundf(khz * 10);

  char rest[96];
  strncpy(rest, colon + 1 + used, sizeof(rest) - 1);
  rest[sizeof(rest) - 1] = '\0';
  trim(rest);

  // Time is the last token "HHMMZ" (optionally followed by a locator)
  char *z = nullptr;
  for(char *p = rest ; *p ; p++)
    if(p - rest >= 4 && *p == 'Z' && isdigit(p[-1]) && isdigit(p[-2]) && isdigit(p[-3]) && isdigit(p[-4]) &&
       (p - rest == 4 || p[-5] == ' ') && (p[1] == '\0' || p[1] == ' '))
      z = p;
  if(z)
  {
    memcpy(spot.time, z - 4, 5);
    z[-4] = '\0';
  }
  trim(rest);
  strncpy(spot.info, rest, sizeof(spot.info) - 1);
  spot.rx = millis();
  return true;
}

// "  14025.0  JA1XYZ      18-Dec-2026 1923Z  CW 599                <PY2ABC>"
static bool dxParseHistory(const char *line, DxSpot &spot)
{
  const char *p = line;
  while(*p == ' ') p++;
  if(!isdigit(*p)) return false;

  memset(&spot, 0, sizeof(spot));
  float khz;
  char date[16], tm[8];
  int used = 0;
  if(sscanf(p, "%f %12s %15s %7s %n", &khz, spot.dx, date, tm, &used) < 4) return false;
  if(strlen(tm) != 5 || tm[4] != 'Z' || !strchr(date, '-')) return false;
  spot.freq = (uint32_t)lroundf(khz * 10);
  memcpy(spot.time, tm, 5);

  char rest[96];
  strncpy(rest, p + used, sizeof(rest) - 1);
  rest[sizeof(rest) - 1] = '\0';
  char *lt = strrchr(rest, '<');
  char *gt = lt ? strchr(lt, '>') : nullptr;
  if(lt && gt)
  {
    *gt = '\0';
    strncpy(spot.spotter, lt + 1, sizeof(spot.spotter) - 1);
    *lt = '\0';
  }
  trim(rest);
  strncpy(spot.info, rest, sizeof(spot.info) - 1);
  spot.rx = millis();
  return true;
}

static bool dxPromptPending(const LineLink &link)
{
  // Login prompts arrive without a newline
  if(!link.len) return false;
  char tmp[64];
  size_t n = link.len < sizeof(tmp) - 1 ? link.len : sizeof(tmp) - 1;
  memcpy(tmp, link.line + link.len - n, n);
  tmp[n] = '\0';
  for(char *c = tmp ; *c ; c++) *c = tolower(*c);
  return strstr(tmp, "login") || strstr(tmp, "call") || strstr(tmp, "name");
}

static bool dxTick(bool viewOpen)
{
  bool redraw = linkSupervise(dxLink, viewOpen, cfg.dxBackground, cfg.dxHost, cfg.dxPort);
  if(dxLink.state != LINK_LOGIN && dxLink.state != LINK_ONLINE) return redraw;

  redraw |= linkRead(dxLink, [](const char *line) {
    DxSpot spot;
    if(dxParseLive(line, spot)) dxAddSpot(spot, false);
    else if(dxLink.historySent && dxParseHistory(line, spot)) dxAddSpot(spot, true);
  });
  if(dxLink.state == LINK_OFF || dxLink.state == LINK_FAILED) return true;

  uint32_t now = millis();
  if(!dxLink.loginSent && (dxPromptPending(dxLink) || now - dxLink.loginAt > 5000))
  {
    dxLink.client.print(cfg.callsign + "\r\n");
    dxLink.loginSent = true;
    dxLink.loginAt = now;
    dxLink.len = 0;
    redraw = true;
  }
  else if(dxLink.loginSent && !dxLink.historySent && now - dxLink.loginAt > 3000)
  {
    // Ask for recent spots once logged in
    dxLink.client.print("sh/dx 30\r\n");
    dxLink.historySent = true;
    dxLink.state = LINK_ONLINE;
    redraw = true;
  }
  return redraw;
}

// Case-insensitive whole word search
static bool hasWord(const char *text, const char *word)
{
  size_t n = strlen(word);
  for(const char *p = text ; *p ; p++)
  {
    if(strncasecmp(p, word, n)) continue;
    bool startOk = p == text || !isalnum((unsigned char)p[-1]);
    bool endOk = !isalnum((unsigned char)p[n]);
    if(startOk && endOk) return true;
  }
  return false;
}

static bool inBroadcastBand(uint32_t khz)
{
  static const uint16_t bc[][2] = {
    {150, 285}, {520, 1710}, {2300, 2495}, {3200, 3400}, {3900, 4000}, {4750, 5060},
    {5900, 6200}, {7200, 7450}, {9400, 9900}, {11600, 12100}, {13570, 13870},
    {15100, 15800}, {17480, 17900}, {18900, 19020}, {21450, 21850}, {25670, 26100}
  };
  for(auto &r : bc) if(khz >= r[0] && khz <= r[1]) return true;
  return false;
}

static uint8_t dxModeFor(const DxSpot &s)
{
  uint32_t khz = s.freq / 10;
  if(hasWord(s.info, "AM")) return AM;
  if(hasWord(s.info, "LSB")) return LSB;
  if(hasWord(s.info, "USB") || hasWord(s.info, "FT8") || hasWord(s.info, "FT4") ||
     hasWord(s.info, "RTTY") || hasWord(s.info, "PSK31") || hasWord(s.info, "SSTV") ||
     hasWord(s.info, "JS8") || hasWord(s.info, "WSPR")) return USB;
  if(inBroadcastBand(khz) && !hasWord(s.info, "CW") && !hasWord(s.info, "SSB")) return AM;
  return khz < 10000 ? LSB : USB;
}

static void dxTune(const DxSpot &s)
{
  uint8_t mode = dxModeFor(s);
  if(setVfoFrequency(vfoIdx, s.freq * 100, mode))
  {
    char msg[40];
    snprintf(msg, sizeof(msg), "%s %s", s.dx, bandModeDesc[mode]);
    statusShow("DX Cluster", msg);
  }
  else statusShow("DX Cluster", "Frequencia fora das bandas");
}

static void drawHeader(const char *title, const char *status)
{
  spr.setTextDatum(TL_DATUM);
  spr.setTextColor(TH.menu_hdr, TH.bg);
  spr.drawString(title, 2, 1, FONT_SMALL);
  spr.setTextDatum(TR_DATUM);
  spr.setTextColor(TH.text_muted, TH.bg);
  spr.drawString(status, 318, 1, FONT_SMALL);
  spr.drawLine(0, 17, 319, 17, TH.menu_border);
}

static void drawFooter(const char *text)
{
  char buf[64];
  spr.drawLine(0, 151, 319, 151, TH.menu_border);
  spr.setTextDatum(TL_DATUM);
  spr.setTextColor(TH.text_muted, TH.bg);
  spr.drawString(fitText(text, 316, buf, sizeof(buf)), 2, 153, FONT_SMALL);
}

static void listScroll(int &sel, int &top, int count, int16_t enc)
{
  if(count <= 0) { sel = top = 0; return; }
  sel = constrain(sel + enc, 0, count - 1);
  if(sel < top) top = sel;
  if(sel >= top + LIST_ROWS) top = sel - LIST_ROWS + 1;
  top = constrain(top, 0, max(0, count - LIST_ROWS));
}

static void drawRowBg(int row, bool selected)
{
  if(selected) spr.fillRect(0, LIST_Y + row * ROW_H, 320, ROW_H, TH.menu_hl_bg);
}

static void drawDx()
{
  char title[40], buf[40];
  snprintf(title, sizeof(title), "DX Cluster  %d spots", dxCount);
  drawHeader(title, linkStatus(dxLink));

  if(!cfg.callsign.length())
  {
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.text_warn, TH.bg);
    spr.drawString("Configure o indicativo na pagina", 160, 70, FONT_SMALL);
    spr.drawString("web \"Online\" do radio", 160, 88, FONT_SMALL);
    return;
  }

  listScroll(dxSel, dxTop, dxCount, 0);
  for(int row = 0 ; row < LIST_ROWS && dxTop + row < dxCount ; row++)
  {
    const DxSpot &s = dxSpots[dxTop + row];
    bool sel = dxTop + row == dxSel;
    int y = LIST_Y + row * ROW_H;
    drawRowBg(row, sel);
    uint16_t bg = sel ? TH.menu_hl_bg : TH.bg;

    spr.setTextDatum(TR_DATUM);
    spr.setTextColor(sel ? TH.menu_hl_text : TH.freq_text, bg);
    snprintf(buf, sizeof(buf), "%lu.%lu", (unsigned long)(s.freq / 10), (unsigned long)(s.freq % 10));
    spr.drawString(buf, 62, y, FONT_SMALL);

    spr.setTextDatum(TL_DATUM);
    spr.setTextColor(sel ? TH.menu_hl_text : TH.text, bg);
    spr.drawString(fitText(s.dx, 84, buf, sizeof(buf)), 68, y, FONT_SMALL);

    spr.setTextColor(sel ? TH.menu_hl_text : TH.text_muted, bg);
    spr.drawString(fitText(s.info, 118, buf, sizeof(buf)), 156, y, FONT_SMALL);

    spr.setTextDatum(TR_DATUM);
    spr.drawString(s.time, 318, y, FONT_SMALL);
  }

  if(!dxCount)
  {
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.text_muted, TH.bg);
    spr.drawString(wifiOnline() ? "Aguardando spots..." : "Conecte o Wi-Fi a uma rede", 160, 80, FONT_SMALL);
  }

  if(dxCount && dxSel < dxCount)
  {
    const DxSpot &s = dxSpots[dxSel];
    char foot[80];
    snprintf(foot, sizeof(foot), "de %s | clique: sintonizar %s | segurar: sair",
             s.spotter[0] ? s.spotter : "?", bandModeDesc[dxModeFor(s)]);
    drawFooter(foot);
  }
  else drawFooter("Clique: sair");
}

//
// APRS-IS
//

struct AprsStation
{
  char call[10];
  float lat, lon;
  float dist;         // km
  uint16_t bearing;   // degrees
  char symbol[3];     // table + code
  char comment[40];
  uint32_t rx;
  uint16_t packets;
};

static LineLink aprsLink;
static AprsStation *aprsStations = nullptr; // Most recently heard first
static int aprsCount = 0;
static int aprsSel = 0;
static int aprsTop = 0;
static uint32_t aprsPackets = 0;

static void geoDistance(float lat1, float lon1, float lat2, float lon2, float &km, uint16_t &bearing)
{
  const float rad = M_PI / 180.0f;
  float p1 = lat1 * rad, p2 = lat2 * rad, dl = (lon2 - lon1) * rad;
  float a = sinf((p2 - p1) / 2) * sinf((p2 - p1) / 2) + cosf(p1) * cosf(p2) * sinf(dl / 2) * sinf(dl / 2);
  km = 6371.0f * 2 * atan2f(sqrtf(a), sqrtf(1 - a));
  float y = sinf(dl) * cosf(p2);
  float x = cosf(p1) * sinf(p2) - sinf(p1) * cosf(p2) * cosf(dl);
  float b = atan2f(y, x) / rad;
  bearing = (uint16_t)fmodf(b + 360.0f, 360.0f);
}

static const char *compass(uint16_t deg)
{
  static const char *dirs[] = {"N", "NE", "L", "SE", "S", "SO", "O", "NO"};
  return dirs[((deg + 22) % 360) / 45];
}

// "DDMM.hhN/DDDMM.hhW>" -> lat, lon, symbol
static bool aprsParseUncompressed(const char *p, float &lat, float &lon, char *sym)
{
  if(strlen(p) < 19) return false;
  char la[9], lo[10];
  memcpy(la, p, 8); la[8] = '\0';
  memcpy(lo, p + 9, 9); lo[9] = '\0';
  for(char *c = la ; *c ; c++) if(*c == ' ') *c = '0'; // Position ambiguity
  for(char *c = lo ; *c ; c++) if(*c == ' ') *c = '0';
  if(!isdigit(la[0]) || la[4] != '.' || !isdigit(lo[0]) || lo[5] != '.') return false;
  char ns = la[7], ew = lo[8];
  if((ns != 'N' && ns != 'S') || (ew != 'E' && ew != 'W')) return false;
  lat = (la[0] - '0') * 10 + (la[1] - '0') + atof(la + 2) / 60.0f;
  lon = (lo[0] - '0') * 100 + (lo[1] - '0') * 10 + (lo[2] - '0') + atof(lo + 3) / 60.0f;
  if(ns == 'S') lat = -lat;
  if(ew == 'W') lon = -lon;
  sym[0] = p[8];
  sym[1] = p[18];
  sym[2] = '\0';
  return lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180;
}

// Compressed: T YYYY XXXX C ...
static bool aprsParseCompressed(const char *p, float &lat, float &lon, char *sym)
{
  if(strlen(p) < 10) return false;
  for(int i = 1 ; i < 9 ; i++) if(p[i] < 33 || p[i] > 124) return false;
  uint32_t y = 0, x = 0;
  for(int i = 1 ; i <= 4 ; i++) y = y * 91 + (p[i] - 33);
  for(int i = 5 ; i <= 8 ; i++) x = x * 91 + (p[i] - 33);
  lat = 90.0f - y / 380926.0f;
  lon = -180.0f + x / 190463.0f;
  sym[0] = p[0];
  sym[1] = p[9];
  sym[2] = '\0';
  return lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180;
}

static bool aprsParsePosition(const char *p, float &lat, float &lon, char *sym, const char **rest)
{
  if(isdigit(p[0]) && aprsParseUncompressed(p, lat, lon, sym)) { *rest = p + 19; return true; }
  if(!isdigit(p[0]) && aprsParseCompressed(p, lat, lon, sym))
  {
    size_t len = strlen(p);
    *rest = p + (len >= 13 ? 13 : len);
    return true;
  }
  return false;
}

// Mic-E: latitude in the destination address, longitude in the payload
static bool aprsParseMicE(const char *dest, const char *info, float &lat, float &lon, char *sym, const char **rest)
{
  if(strlen(dest) < 6 || strlen(info) < 9) return false;
  int dig[6];
  for(int i = 0 ; i < 6 ; i++)
  {
    char c = dest[i];
    if(c >= '0' && c <= '9') dig[i] = c - '0';
    else if(c >= 'A' && c <= 'J') dig[i] = c - 'A';
    else if(c >= 'P' && c <= 'Y') dig[i] = c - 'P';
    else if(c == 'K' || c == 'L' || c == 'Z') dig[i] = 0;
    else return false;
  }
  lat = dig[0] * 10 + dig[1] + (dig[2] * 10 + dig[3] + (dig[4] * 10 + dig[5]) / 100.0f) / 60.0f;
  bool north = dest[3] >= 'P' && dest[3] <= 'Z';
  bool lonOffset = dest[4] >= 'P' && dest[4] <= 'Z';
  bool west = dest[5] >= 'P' && dest[5] <= 'Z';
  if(!north) lat = -lat;

  int d = info[1] - 28;
  if(lonOffset) d += 100;
  if(d >= 180 && d <= 189) d -= 80;
  else if(d >= 190 && d <= 199) d -= 190;
  int m = info[2] - 28;
  if(m >= 60) m -= 60;
  int h = info[3] - 28;
  lon = d + (m + h / 100.0f) / 60.0f;
  if(west) lon = -lon;

  sym[0] = info[8];
  sym[1] = info[7];
  sym[2] = '\0';
  *rest = info + 9;
  return lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180;
}

static void aprsAdd(const char *call, float lat, float lon, const char *sym, const char *comment)
{
  int idx = -1;
  for(int i = 0 ; i < aprsCount ; i++)
    if(!strcmp(aprsStations[i].call, call)) { idx = i; break; }

  AprsStation st;
  if(idx >= 0) st = aprsStations[idx];
  else
  {
    memset(&st, 0, sizeof(st));
    strncpy(st.call, call, sizeof(st.call) - 1);
    idx = aprsCount < APRS_MAX_STATIONS ? aprsCount++ : APRS_MAX_STATIONS - 1;
  }

  st.lat = lat;
  st.lon = lon;
  strncpy(st.symbol, sym, sizeof(st.symbol) - 1);
  if(comment)
  {
    // Keep printable ASCII only
    size_t j = 0;
    for(const char *c = comment ; *c && j < sizeof(st.comment) - 1 ; c++)
      if(*c >= ' ' && *c <= '~') st.comment[j++] = *c;
    st.comment[j] = '\0';
    trim(st.comment);
  }
  st.rx = millis();
  st.packets++;
  if(haveLocation()) geoDistance(cfg.lat, cfg.lon, lat, lon, st.dist, st.bearing);

  // Move to the top (most recently heard)
  memmove(&aprsStations[1], &aprsStations[0], idx * sizeof(AprsStation));
  aprsStations[0] = st;
}

static void aprsParseLine(const char *line)
{
  if(line[0] == '#') return; // Server comments and keepalives

  const char *gt = strchr(line, '>');
  const char *colon = strchr(line, ':');
  if(!gt || !colon || gt > colon) return;

  char src[10], dest[10];
  size_t n = gt - line;
  if(n == 0 || n > 9) return;
  memcpy(src, line, n); src[n] = '\0';

  const char *dEnd = gt + 1;
  while(*dEnd && *dEnd != ',' && *dEnd != ':') dEnd++;
  n = dEnd - (gt + 1);
  if(n > 9) n = 9;
  memcpy(dest, gt + 1, n); dest[n] = '\0';

  const char *info = colon + 1;
  // Third-party traffic: parse the inner packet
  if(info[0] == '}') { aprsParseLine(info + 1); return; }

  aprsPackets++;
  float lat, lon;
  char sym[3];
  const char *rest = "";
  char name[10];
  strcpy(name, src);

  switch(info[0])
  {
    case '!': case '=':
      if(!aprsParsePosition(info + 1, lat, lon, sym, &rest)) return;
      break;
    case '/': case '@':
      if(strlen(info) < 9 || !aprsParsePosition(info + 8, lat, lon, sym, &rest)) return;
      break;
    case ';': // Object: ;NAME_____*DDHHMMz<pos>
    {
      if(strlen(info) < 18) return;
      memcpy(name, info + 1, 9); name[9] = '\0';
      trim(name);
      if(info[10] != '*') return; // Killed object
      if(!aprsParsePosition(info + 18, lat, lon, sym, &rest)) return;
      break;
    }
    case ')': // Item: )NAME!<pos>
    {
      const char *e = strpbrk(info + 1, "!_");
      if(!e || e - info - 1 < 3 || e - info - 1 > 9 || *e != '!') return;
      memcpy(name, info + 1, e - info - 1); name[e - info - 1] = '\0';
      if(!aprsParsePosition(e + 1, lat, lon, sym, &rest)) return;
      break;
    }
    case '\'': case '`':
      if(!aprsParseMicE(dest, info, lat, lon, sym, &rest)) return;
      break;
    default:
      return;
  }

  if(lat == 0 && lon == 0) return;
  aprsAdd(name, lat, lon, sym, rest);
}

static bool aprsTick(bool viewOpen)
{
  bool redraw = linkSupervise(aprsLink, viewOpen, cfg.aprsBackground, cfg.aprsHost, cfg.aprsPort);
  if(aprsLink.state != LINK_LOGIN && aprsLink.state != LINK_ONLINE) return redraw;

  if(!aprsLink.loginSent)
  {
    // Read-only login (pass -1) with a range filter around our location
    char login[160];
    if(haveLocation())
      snprintf(login, sizeof(login), "user %s pass -1 vers ATS-Mini %s filter r/%.3f/%.3f/%u\r\n",
               cfg.callsign.c_str(), getVersion(true), cfg.lat, cfg.lon, cfg.aprsRange);
    else
      snprintf(login, sizeof(login), "user %s pass -1 vers ATS-Mini %s\r\n",
               cfg.callsign.c_str(), getVersion(true));
    // Version strings may contain spaces; APRS-IS expects one token
    for(char *c = strstr(login, "vers ATS-Mini ") + 14 ; *c && strncmp(c, " filter", 7) && *c != '\r' ; c++)
      if(*c == ' ') *c = '_';
    aprsLink.client.print(login);
    aprsLink.loginSent = true;
    aprsLink.state = LINK_ONLINE;
    redraw = true;
  }

  redraw |= linkRead(aprsLink, aprsParseLine);
  return redraw;
}

static void drawAprs()
{
  char title[48], buf[48], ago[8];
  snprintf(title, sizeof(title), "APRS-IS  %d estacoes", aprsCount);
  drawHeader(title, linkStatus(aprsLink));

  if(!cfg.callsign.length() || !haveLocation())
  {
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.text_warn, TH.bg);
    spr.drawString("Configure indicativo e localizacao", 160, 70, FONT_SMALL);
    spr.drawString("na pagina web \"Online\" do radio", 160, 88, FONT_SMALL);
    return;
  }

  listScroll(aprsSel, aprsTop, aprsCount, 0);
  for(int row = 0 ; row < LIST_ROWS && aprsTop + row < aprsCount ; row++)
  {
    const AprsStation &s = aprsStations[aprsTop + row];
    bool sel = aprsTop + row == aprsSel;
    int y = LIST_Y + row * ROW_H;
    drawRowBg(row, sel);
    uint16_t bg = sel ? TH.menu_hl_bg : TH.bg;

    spr.setTextDatum(TL_DATUM);
    spr.setTextColor(sel ? TH.menu_hl_text : TH.text, bg);
    spr.drawString(s.call, 2, y, FONT_SMALL);

    spr.setTextColor(sel ? TH.menu_hl_text : TH.text_muted, bg);
    spr.drawString(s.symbol, 92, y, FONT_SMALL);

    spr.setTextDatum(TR_DATUM);
    spr.setTextColor(sel ? TH.menu_hl_text : TH.freq_text, bg);
    snprintf(buf, sizeof(buf), s.dist < 10 ? "%.1f km" : "%.0f km", s.dist);
    spr.drawString(buf, 190, y, FONT_SMALL);

    spr.setTextColor(sel ? TH.menu_hl_text : TH.text, bg);
    snprintf(buf, sizeof(buf), "%u %s", s.bearing, compass(s.bearing));
    spr.drawString(buf, 262, y, FONT_SMALL);

    spr.setTextColor(sel ? TH.menu_hl_text : TH.text_muted, bg);
    spr.drawString(nowAgo(s.rx, ago, sizeof(ago)), 318, y, FONT_SMALL);
  }

  if(!aprsCount)
  {
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.text_muted, TH.bg);
    snprintf(buf, sizeof(buf), wifiOnline() ? "Aguardando pacotes (raio %u km)..." : "Conecte o Wi-Fi a uma rede", cfg.aprsRange);
    spr.drawString(buf, 160, 80, FONT_SMALL);
  }

  if(aprsCount && aprsSel < aprsCount)
  {
    const AprsStation &s = aprsStations[aprsSel];
    char foot[96];
    snprintf(foot, sizeof(foot), "%.4f %.4f %s", s.lat, s.lon, s.comment);
    drawFooter(foot);
  }
  else drawFooter("Clique: sair");
}

//
// Weather (Open-Meteo, no API key needed)
//

struct WeatherData
{
  bool valid = false;
  uint32_t fetched = 0;
  uint32_t lastTry = 0;
  const char *error = "";
  float temp, feels, humidity, pressure, wind, precip;
  int windDir, code;
  char time[6];
  char day[3][6];
  int dayCode[3];
  float dayMax[3], dayMin[3], dayPop[3];
};

static WeatherData wx;

static const char *wmoText(int code)
{
  switch(code)
  {
    case 0:  return "Ceu limpo";
    case 1:  return "Poucas nuvens";
    case 2:  return "Parc. nublado";
    case 3:  return "Nublado";
    case 45: case 48: return "Neblina";
    case 51: case 53: case 55: return "Garoa";
    case 56: case 57: return "Garoa gelada";
    case 61: return "Chuva fraca";
    case 63: return "Chuva";
    case 65: return "Chuva forte";
    case 66: case 67: return "Chuva gelada";
    case 71: case 73: case 75: case 77: return "Neve";
    case 80: return "Pancadas fracas";
    case 81: return "Pancadas";
    case 82: return "Pancadas fortes";
    case 85: case 86: return "Neve";
    case 95: return "Trovoadas";
    case 96: case 99: return "Trovoada/granizo";
    default: return "?";
  }
}

// Find "key": inside the given JSON object section and return a pointer to its value
static const char *jsonFind(const char *json, const char *section, const char *key)
{
  char pat[48];
  snprintf(pat, sizeof(pat), "\"%s\":{", section);
  const char *s = strstr(json, pat);
  if(!s) return nullptr;
  const char *end = strchr(s, '}');
  snprintf(pat, sizeof(pat), "\"%s\":", key);
  const char *k = strstr(s, pat);
  if(!k || (end && k > end)) return nullptr;
  return k + strlen(pat);
}

static float jsonNumber(const char *json, const char *section, const char *key, float def = NAN)
{
  const char *v = jsonFind(json, section, key);
  return v ? atof(v) : def;
}

// Read element idx of a numeric array value
static float jsonArrayNumber(const char *json, const char *section, const char *key, int idx, float def = NAN)
{
  const char *v = jsonFind(json, section, key);
  if(!v || *v != '[') return def;
  v++;
  for(int i = 0 ; i < idx ; i++)
  {
    v = strchr(v, ',');
    if(!v) return def;
    v++;
  }
  if(!strncmp(v, "null", 4)) return def;
  return atof(v);
}

static void jsonArrayString(const char *json, const char *section, const char *key, int idx, char *out, size_t size)
{
  out[0] = '\0';
  const char *v = jsonFind(json, section, key);
  if(!v || *v != '[') return;
  v++;
  for(int i = 0 ; i < idx ; i++)
  {
    v = strchr(v, ',');
    if(!v) return;
    v++;
  }
  if(*v != '"') return;
  v++;
  size_t n = 0;
  while(v[n] && v[n] != '"' && n < size - 1) { out[n] = v[n]; n++; }
  out[n] = '\0';
}

static bool weatherFetch()
{
  wx.lastTry = millis();
  if(!haveLocation()) { wx.error = "Configure a localizacao"; return false; }
  if(!wifiOnline()) { wx.error = "Sem Wi-Fi"; return false; }
  if(!clockGetDate(nullptr, nullptr, nullptr, nullptr)) { wx.error = "Relogio nao sincronizado"; return false; }

  statusShow("Tempo", "Atualizando...", 0);
  drawScreen();

  char url[512];
  snprintf(url, sizeof(url),
    "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
    "&current=temperature_2m,relative_humidity_2m,apparent_temperature,precipitation,weather_code,"
    "pressure_msl,wind_speed_10m,wind_direction_10m"
    "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
    "&timezone=auto&forecast_days=3&wind_speed_unit=kmh",
    cfg.lat, cfg.lon);

  NetworkClientSecure client;
  client.setCACertBundle(caBundleStart, caBundleEnd - caBundleStart);
  client.setHandshakeTimeout(10);
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  http.useHTTP10(true);
  http.setUserAgent(getUserAgent());

  bool ok = false;
  WiFi.setSleep(false);
  if(http.begin(client, url))
  {
    int code = http.GET();
    if(code == HTTP_CODE_OK)
    {
      String body = http.getString();
      const char *j = body.c_str();
      wx.temp     = jsonNumber(j, "current", "temperature_2m");
      wx.feels    = jsonNumber(j, "current", "apparent_temperature");
      wx.humidity = jsonNumber(j, "current", "relative_humidity_2m");
      wx.pressure = jsonNumber(j, "current", "pressure_msl");
      wx.wind     = jsonNumber(j, "current", "wind_speed_10m");
      wx.windDir  = (int)jsonNumber(j, "current", "wind_direction_10m", 0);
      wx.precip   = jsonNumber(j, "current", "precipitation");
      wx.code     = (int)jsonNumber(j, "current", "weather_code", -1);
      const char *t = jsonFind(j, "current", "time");
      wx.time[0] = '\0';
      if(t && *t == '"' && strlen(t) >= 17) { memcpy(wx.time, t + 12, 5); wx.time[5] = '\0'; }
      for(int i = 0 ; i < 3 ; i++)
      {
        char date[12];
        jsonArrayString(j, "daily", "time", i, date, sizeof(date));
        // "2026-12-18" -> "18/12"
        if(strlen(date) == 10) snprintf(wx.day[i], sizeof(wx.day[i]), "%.2s/%.2s", date + 8, date + 5);
        else wx.day[i][0] = '\0';
        wx.dayCode[i] = (int)jsonArrayNumber(j, "daily", "weather_code", i, -1);
        wx.dayMax[i]  = jsonArrayNumber(j, "daily", "temperature_2m_max", i);
        wx.dayMin[i]  = jsonArrayNumber(j, "daily", "temperature_2m_min", i);
        wx.dayPop[i]  = jsonArrayNumber(j, "daily", "precipitation_probability_max", i);
      }
      ok = !isnan(wx.temp);
      wx.error = ok ? "" : "Resposta invalida";
    }
    else wx.error = "Falha no servidor";
    http.end();
  }
  else wx.error = "Falha ao conectar";
  WiFi.setSleep(true);

  if(ok)
  {
    wx.valid = true;
    wx.fetched = millis();
    statusShow("Tempo", "Atualizado");
  }
  else statusShow("Tempo", wx.error);
  return ok;
}

static void drawWeather()
{
  char buf[64], ago[8];
  const char *status = wx.valid ? nowAgo(wx.fetched, ago, sizeof(ago)) : (*wx.error ? wx.error : "");
  if(wx.valid) { snprintf(buf, sizeof(buf), "atualizado ha %s", status); status = buf; }
  drawHeader("Tempo", status);

  if(!haveLocation())
  {
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.text_warn, TH.bg);
    spr.drawString("Configure latitude e longitude", 160, 70, FONT_SMALL);
    spr.drawString("na pagina web \"Online\" do radio", 160, 88, FONT_SMALL);
    return;
  }
  if(!wx.valid)
  {
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.text_muted, TH.bg);
    spr.drawString(*wx.error ? wx.error : "Carregando...", 160, 80, FONT_SMALL);
    drawFooter("Clique: atualizar  |  segurar: sair");
    return;
  }

  // Current conditions
  spr.setTextDatum(TL_DATUM);
  spr.setTextColor(TH.freq_text, TH.bg);
  snprintf(buf, sizeof(buf), "%.1f", wx.temp);
  spr.drawString(buf, 4, 22, FONT_LARGE);
  int w = spr.textWidth(buf, FONT_LARGE);
  spr.setTextColor(TH.funit_text, TH.bg);
  spr.drawString("C", 8 + w, 22, FONT_SMALL);
  spr.setTextColor(TH.text, TH.bg);
  spr.drawString(wmoText(wx.code), 4, 50, FONT_SMALL);
  spr.setTextColor(TH.text_muted, TH.bg);
  snprintf(buf, sizeof(buf), "Sensacao %.0f C", wx.feels);
  spr.drawString(buf, 4, 68, FONT_SMALL);

  spr.setTextColor(TH.text, TH.bg);
  snprintf(buf, sizeof(buf), "Umidade  %.0f %%", wx.humidity);
  spr.drawString(buf, 150, 22, FONT_SMALL);
  snprintf(buf, sizeof(buf), "Vento    %.0f km/h %s", wx.wind, compass((wx.windDir + 180) % 360));
  spr.drawString(buf, 150, 38, FONT_SMALL);
  snprintf(buf, sizeof(buf), "Pressao  %.0f hPa", wx.pressure);
  spr.drawString(buf, 150, 54, FONT_SMALL);
  snprintf(buf, sizeof(buf), "Chuva    %.1f mm", wx.precip);
  spr.drawString(buf, 150, 70, FONT_SMALL);

  // Three day forecast
  spr.drawLine(0, 88, 319, 88, TH.menu_border);
  static const char *labels[] = {"Hoje", "Amanha", nullptr};
  for(int i = 0 ; i < 3 ; i++)
  {
    int x = 4 + i * 106;
    spr.setTextDatum(TL_DATUM);
    spr.setTextColor(TH.menu_hdr, TH.bg);
    spr.drawString(labels[i] ? labels[i] : wx.day[i], x, 92, FONT_SMALL);
    spr.setTextColor(TH.text, TH.bg);
    spr.drawString(fitText(wmoText(wx.dayCode[i]), 100, buf, sizeof(buf)), x, 108, FONT_SMALL);
    spr.setTextColor(TH.freq_text, TH.bg);
    snprintf(buf, sizeof(buf), "%.0f / %.0f C", wx.dayMax[i], wx.dayMin[i]);
    spr.drawString(buf, x, 124, FONT_SMALL);
    spr.setTextColor(TH.text_muted, TH.bg);
    if(!isnan(wx.dayPop[i])) snprintf(buf, sizeof(buf), "chuva %.0f %%", wx.dayPop[i]);
    else buf[0] = '\0';
    spr.drawString(buf, x, 140, FONT_SMALL);
  }
  snprintf(buf, sizeof(buf), "Dados de %s | clique: atualizar | segurar: sair", wx.time);
  drawFooter(buf);
}

//
// Propagation (solar data from hamqsl.com) and sunrise/sunset
//

struct SolarData
{
  bool valid = false;
  uint32_t fetched = 0;
  uint32_t lastTry = 0;
  const char *error = "";
  int sfi = -1, ssn = -1, aIndex = -1, kIndex = -1;
  char xray[8] = "";
  char geomag[16] = "";
  char noise[12] = "";
  char updated[32] = "";
  char band[4][2][6];   // [80-40, 30-20, 17-15, 12-10][day, night]
};

static SolarData solar;
static const char *solarBands[] = {"80m-40m", "30m-20m", "17m-15m", "12m-10m"};

#define SOLAR_MAX_AGE (30UL * 60UL * 1000UL)

static void xmlTag(const char *xml, const char *tag, char *out, size_t size)
{
  char open[32];
  snprintf(open, sizeof(open), "<%s>", tag);
  out[0] = '\0';
  const char *p = strstr(xml, open);
  if(!p) return;
  p += strlen(open);
  while(*p == ' ' || *p == '\n' || *p == '\r') p++;
  size_t n = 0;
  while(p[n] && p[n] != '<' && n < size - 1) { out[n] = p[n]; n++; }
  out[n] = '\0';
  trim(out);
}

static void xmlBand(const char *xml, const char *name, const char *time, char *out, size_t size)
{
  char pat[64];
  snprintf(pat, sizeof(pat), "name=\"%s\" time=\"%s\">", name, time);
  out[0] = '\0';
  const char *p = strstr(xml, pat);
  if(!p) return;
  p += strlen(pat);
  size_t n = 0;
  while(p[n] && p[n] != '<' && n < size - 1) { out[n] = p[n]; n++; }
  out[n] = '\0';
}

static bool solarFetch()
{
  solar.lastTry = millis();
  if(!wifiOnline()) { solar.error = "Sem Wi-Fi"; return false; }
  if(!clockGetDate(nullptr, nullptr, nullptr, nullptr)) { solar.error = "Relogio nao sincronizado"; return false; }

  statusShow("Propagacao", "Atualizando...", 0);
  drawScreen();

  NetworkClientSecure client;
  client.setCACertBundle(caBundleStart, caBundleEnd - caBundleStart);
  client.setHandshakeTimeout(10);
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  http.useHTTP10(true);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setUserAgent(getUserAgent());

  bool ok = false;
  WiFi.setSleep(false);
  if(http.begin(client, "https://www.hamqsl.com/solarxml.php"))
  {
    if(http.GET() == HTTP_CODE_OK)
    {
      String body = http.getString();
      const char *x = body.c_str();
      char v[32];
      xmlTag(x, "solarflux", v, sizeof(v)); solar.sfi = *v ? atoi(v) : -1;
      xmlTag(x, "sunspots", v, sizeof(v));  solar.ssn = *v ? atoi(v) : -1;
      xmlTag(x, "aindex", v, sizeof(v));    solar.aIndex = *v ? atoi(v) : -1;
      xmlTag(x, "kindex", v, sizeof(v));    solar.kIndex = *v ? atoi(v) : -1;
      xmlTag(x, "xray", solar.xray, sizeof(solar.xray));
      xmlTag(x, "geomagfield", solar.geomag, sizeof(solar.geomag));
      xmlTag(x, "signalnoise", solar.noise, sizeof(solar.noise));
      xmlTag(x, "updated", solar.updated, sizeof(solar.updated));
      for(int i = 0 ; i < 4 ; i++)
      {
        xmlBand(x, solarBands[i], "day", solar.band[i][0], sizeof(solar.band[i][0]));
        xmlBand(x, solarBands[i], "night", solar.band[i][1], sizeof(solar.band[i][1]));
      }
      ok = solar.sfi > 0;
      solar.error = ok ? "" : "Resposta invalida";
    }
    else solar.error = "Falha no servidor";
    http.end();
  }
  else solar.error = "Falha ao conectar";
  WiFi.setSleep(true);

  if(ok)
  {
    solar.valid = true;
    solar.fetched = millis();
    statusShow("Propagacao", "Atualizado");
  }
  else statusShow("Propagacao", solar.error);
  return ok;
}

// Sunrise/sunset in UTC hours for today ("Almanac for Computers" method).
// Returns false for polar day/night.
static bool sunTimes(float lat, float lon, float &riseUtc, float &setUtc)
{
  time_t now = time(NULL);
  struct tm t;
  gmtime_r(&now, &t);
  const float rad = M_PI / 180.0f;
  int n = t.tm_yday + 1;
  float lngHour = lon / 15.0f;

  for(int k = 0 ; k < 2 ; k++)
  {
    bool rising = k == 0;
    float tt = n + ((rising ? 6.0f : 18.0f) - lngHour) / 24.0f;
    float m = 0.9856f * tt - 3.289f;
    float l = fmodf(m + 1.916f * sinf(m * rad) + 0.020f * sinf(2 * m * rad) + 282.634f + 360.0f, 360.0f);
    float ra = fmodf(atanf(0.91764f * tanf(l * rad)) / rad + 360.0f, 360.0f);
    ra += floorf(l / 90.0f) * 90.0f - floorf(ra / 90.0f) * 90.0f;
    ra /= 15.0f;
    float sinDec = 0.39782f * sinf(l * rad);
    float cosDec = cosf(asinf(sinDec));
    float cosH = (cosf(90.833f * rad) - sinDec * sinf(lat * rad)) / (cosDec * cosf(lat * rad));
    if(cosH > 1 || cosH < -1) return false;
    float h = rising ? 360.0f - acosf(cosH) / rad : acosf(cosH) / rad;
    h /= 15.0f;
    float ut = fmodf(h + ra - 0.06571f * tt - 6.622f - lngHour + 48.0f, 24.0f);
    if(rising) riseUtc = ut; else setUtc = ut;
  }
  return true;
}

// Is the sun up at the given location right now?
static bool isDaytime(float lat, float lon)
{
  float rise, set;
  time_t now = time(NULL);
  struct tm t;
  gmtime_r(&now, &t);
  float h = t.tm_hour + t.tm_min / 60.0f;
  if(!sunTimes(lat, lon, rise, set))
  {
    // Polar: fall back to local solar time
    float solarHour = fmodf(h + lon / 15.0f + 24.0f, 24.0f);
    return solarHour >= 6 && solarHour < 18;
  }
  return rise < set ? (h >= rise && h < set) : (h >= rise || h < set);
}

static void formatLocal(float utcHours, char *buf, size_t size)
{
  int minutes = (int)lroundf(utcHours * 60) + getCurrentUTCOffset() * 15;
  minutes = ((minutes % 1440) + 1440) % 1440;
  snprintf(buf, size, "%02d:%02d", minutes / 60, minutes % 60);
}

static uint16_t conditionColor(const char *c)
{
  if(!strcasecmp(c, "Good")) return TH.rf_icon_conn;
  if(!strcasecmp(c, "Poor")) return TH.text_warn;
  return TH.text;
}

static const char *conditionText(const char *c)
{
  if(!strcasecmp(c, "Good")) return "Boa";
  if(!strcasecmp(c, "Fair")) return "Regular";
  if(!strcasecmp(c, "Poor")) return "Ruim";
  return *c ? c : "?";
}

static void drawPropagation()
{
  char buf[64], ago[8];
  if(solar.valid) snprintf(buf, sizeof(buf), "atualizado ha %s", nowAgo(solar.fetched, ago, sizeof(ago)));
  else snprintf(buf, sizeof(buf), "%s", *solar.error ? solar.error : "Carregando...");
  drawHeader("Propagacao HF", buf);

  if(solar.valid)
  {
    spr.setTextDatum(TL_DATUM);
    const struct { const char *label; int value; } nums[] = {
      {"SFI", solar.sfi}, {"SSN", solar.ssn}, {"A", solar.aIndex}, {"K", solar.kIndex}
    };
    for(int i = 0 ; i < 4 ; i++)
    {
      spr.setTextColor(TH.text_muted, TH.bg);
      spr.drawString(nums[i].label, 4, 22 + i * 16, FONT_SMALL);
      spr.setTextColor(i == 3 && nums[i].value >= 5 ? TH.text_warn : TH.freq_text, TH.bg);
      snprintf(buf, sizeof(buf), "%d", nums[i].value);
      spr.drawString(buf, 40, 22 + i * 16, FONT_SMALL);
    }
    spr.setTextColor(TH.text_muted, TH.bg);
    spr.drawString("Raio-X", 4, 86, FONT_SMALL);
    spr.drawString("Ruido", 4, 102, FONT_SMALL);
    spr.setTextColor(TH.text, TH.bg);
    spr.drawString(solar.xray, 56, 86, FONT_SMALL);
    spr.drawString(solar.noise, 56, 102, FONT_SMALL);
    spr.drawString(fitText(solar.geomag, 100, buf, sizeof(buf)), 4, 118, FONT_SMALL);

    // Band conditions table
    spr.setTextColor(TH.menu_hdr, TH.bg);
    spr.drawString("Banda", 128, 22, FONT_SMALL);
    spr.drawString("Dia", 206, 22, FONT_SMALL);
    spr.drawString("Noite", 264, 22, FONT_SMALL);
    for(int i = 0 ; i < 4 ; i++)
    {
      int y = 40 + i * 18;
      spr.setTextColor(TH.text, TH.bg);
      spr.drawString(solarBands[i], 128, y, FONT_SMALL);
      for(int d = 0 ; d < 2 ; d++)
      {
        spr.setTextColor(conditionColor(solar.band[i][d]), TH.bg);
        spr.drawString(conditionText(solar.band[i][d]), d ? 264 : 206, y, FONT_SMALL);
      }
    }
  }
  else
  {
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.text_muted, TH.bg);
    spr.drawString(*solar.error ? solar.error : "Carregando...", 160, 70, FONT_SMALL);
  }

  // Sun at the receiver location
  if(haveLocation() && clockAvailable())
  {
    float rise, set;
    char r[8], s[8];
    spr.setTextDatum(TL_DATUM);
    if(sunTimes(cfg.lat, cfg.lon, rise, set))
    {
      formatLocal(rise, r, sizeof(r));
      formatLocal(set, s, sizeof(s));
      snprintf(buf, sizeof(buf), "Sol nasce %s  se poe %s  (agora: %s)", r, s, isDaytime(cfg.lat, cfg.lon) ? "dia" : "noite");
    }
    else snprintf(buf, sizeof(buf), "Agora: %s", isDaytime(cfg.lat, cfg.lon) ? "dia" : "noite");
    spr.setTextColor(TH.text, TH.bg);
    spr.drawString(buf, 128, 118, FONT_SMALL);
  }
  drawFooter("Fonte: hamqsl.com | clique: atualizar | segurar: sair");
}

//
// On air now: EiBi schedule + prediction score + measured signal
//

#define ONAIR_MAX      60
#define ONAIR_COLLECT 400

struct OnAirItem
{
  uint16_t freq;      // kHz
  int16_t score;      // Predicted
  uint8_t rssi, snr;
  bool measured;
  bool here;          // Aimed at South America/Brazil
  char name[26];
  char lang[4];
  char target[6];
};

static OnAirItem *onAir = nullptr;
static OnAirItem *onAirTmp = nullptr;
static int onAirCount = 0;
static int onAirSel = 0;    // 0 = "measure" action row
static int onAirTop = 0;
static uint32_t onAirMeasured = 0;
static const char *onAirError = "";

static bool targetIsHere(const char *t)
{
  static const char *here[] = {"SAm", "LAm", "Am", "B", "SA", "AmS"};
  for(auto h : here) if(!strcmp(t, h)) return true;
  return false;
}

static int16_t onAirScore(const StationSchedule *e, bool day)
{
  float mhz = e->freq / 1000.0f;
  int score = 0;
  if(targetIsHere(e->target)) score += 40;
  if(!strcmp(e->lang, "P")) score += 8;
  else if(!strcmp(e->lang, "S")) score += 4;

  if(day)
  {
    if(mhz > 11.5f) score += 20;
    else if(mhz > 9.0f) score += 10;
    else if(mhz < 7.0f) score -= 20;
  }
  else
  {
    if(mhz < 10.0f) score += 20;
    else if(mhz < 14.0f) score += 5;
    else score -= 15;
  }

  if(solar.valid)
  {
    if(day && solar.sfi >= 150 && mhz > 15.0f) score += 10;
    if(solar.sfi > 0 && solar.sfi < 90 && mhz > 17.0f) score -= 15;
    if(solar.kIndex >= 5) score -= 10;
  }
  return score;
}

struct OnAirCollect { int count; bool day; };

static bool onAirVisit(const StationSchedule *e, void *context)
{
  OnAirCollect *c = (OnAirCollect *)context;
  if(e->freq < 2300 || e->freq > 26100) return true;

  int16_t score = onAirScore(e, c->day);
  // One entry per frequency: keep the best scored one
  for(int i = 0 ; i < c->count ; i++)
  {
    if(onAirTmp[i].freq == e->freq)
    {
      if(score > onAirTmp[i].score)
      {
        onAirTmp[i].score = score;
        strncpy(onAirTmp[i].name, e->name, sizeof(onAirTmp[i].name) - 1);
        strncpy(onAirTmp[i].lang, e->lang, sizeof(onAirTmp[i].lang) - 1);
        strncpy(onAirTmp[i].target, e->target, sizeof(onAirTmp[i].target) - 1);
        onAirTmp[i].here = targetIsHere(e->target);
      }
      return true;
    }
  }
  if(c->count >= ONAIR_COLLECT) return true;

  OnAirItem &it = onAirTmp[c->count++];
  memset(&it, 0, sizeof(it));
  it.freq = e->freq;
  it.score = score;
  it.here = targetIsHere(e->target);
  strncpy(it.name, e->name, sizeof(it.name) - 1);
  strncpy(it.lang, e->lang, sizeof(it.lang) - 1);
  strncpy(it.target, e->target, sizeof(it.target) - 1);
  return true;
}

static int cmpScore(const void *a, const void *b)
{
  const OnAirItem *x = (const OnAirItem *)a, *y = (const OnAirItem *)b;
  if(x->score != y->score) return y->score - x->score;
  return x->freq - y->freq;
}

static int cmpFreq(const void *a, const void *b)
{
  return ((const OnAirItem *)a)->freq - ((const OnAirItem *)b)->freq;
}

static int cmpSignal(const void *a, const void *b)
{
  const OnAirItem *x = (const OnAirItem *)a, *y = (const OnAirItem *)b;
  if(x->snr != y->snr) return y->snr - x->snr;
  if(x->rssi != y->rssi) return y->rssi - x->rssi;
  return y->score - x->score;
}

static void onAirBuild()
{
  onAirCount = 0;
  onAirSel = onAirTop = 0;
  onAirMeasured = 0;
  uint8_t hour, minute;
  if(!eibiAvailable()) { onAirError = "Carregue a EiBi (Settings > Load EiBi)"; return; }
  if(!clockGetHM(&hour, &minute)) { onAirError = "Relogio nao sincronizado"; return; }

  OnAirCollect c = {0, haveLocation() ? isDaytime(cfg.lat, cfg.lon) : (hour >= 9 && hour < 21)};
  eibiForEachNow(hour, minute, onAirVisit, &c);
  qsort(onAirTmp, c.count, sizeof(OnAirItem), cmpScore);
  onAirCount = c.count < ONAIR_MAX ? c.count : ONAIR_MAX;
  memcpy(onAir, onAirTmp, onAirCount * sizeof(OnAirItem));
  onAirError = onAirCount ? "" : "Nada na grade agora";
}

struct OnAirGroup { int first, last; };

static bool onAirSample(uint32_t freq, uint8_t rssi, uint8_t snr, void *context)
{
  OnAirGroup *g = (OnAirGroup *)context;
  uint32_t khz = freq / 1000;
  for(int i = g->first ; i <= g->last ; i++)
    if(onAir[i].freq == khz)
    {
      onAir[i].rssi = rssi;
      onAir[i].snr = snr;
      onAir[i].measured = true;
    }
  return true;
}

static void onAirMeasure()
{
  if(!onAirCount) return;
  qsort(onAir, onAirCount, sizeof(OnAirItem), cmpFreq);
  for(int i = 0 ; i < onAirCount ; i++) onAir[i].measured = false;

  char msg[40];
  int done = 0;
  bool aborted = false;
  for(int i = 0 ; i < onAirCount && !aborted ; )
  {
    // Group nearby channels on a 5 kHz grid into one sweep
    int j = i;
    while(j + 1 < onAirCount &&
          onAir[j + 1].freq - onAir[j].freq <= 15 &&
          (onAir[j + 1].freq - onAir[i].freq) % 5 == 0 &&
          onAir[j + 1].freq - onAir[i].freq <= 60) j++;

    snprintf(msg, sizeof(msg), "Medindo %d/%d...", done + 1, onAirCount);
    statusShow("No ar agora", msg, 0);

    OnAirGroup g = {i, j};
    uint32_t from = onAir[i].freq * 1000UL, to = onAir[j].freq * 1000UL;
    uint32_t step = i == j ? 1000 : 5000;
    // False means the button was pressed (or a tune failed): stop measuring
    if(!scanBandRange(from, to, step, 0, onAirSample, &g)) aborted = true;
    done += j - i + 1;
    i = j + 1;
  }

  qsort(onAir, onAirCount, sizeof(OnAirItem), cmpSignal);
  onAirMeasured = millis();
  onAirSel = 1;
  onAirTop = 0;
  statusShow("No ar agora", aborted ? "Medicao interrompida" : "Pronto: ordenado por sinal");
}

static void drawOnAir()
{
  char title[48], buf[48];
  snprintf(title, sizeof(title), "No ar agora  %d", onAirCount);
  char ago[8];
  const char *status = onAirMeasured ? nowAgo(onAirMeasured, ago, sizeof(ago)) : "previsao";
  if(onAirMeasured) { snprintf(buf, sizeof(buf), "medido ha %s", status); status = buf; }
  drawHeader(title, status);

  if(!onAirCount)
  {
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.text_warn, TH.bg);
    spr.drawString(onAirError, 160, 80, FONT_SMALL);
    drawFooter("Clique: atualizar  |  segurar: sair");
    return;
  }

  // Row 0 is the action, rows 1.. are stations
  int total = onAirCount + 1;
  listScroll(onAirSel, onAirTop, total, 0);
  for(int row = 0 ; row < LIST_ROWS && onAirTop + row < total ; row++)
  {
    int idx = onAirTop + row;
    bool sel = idx == onAirSel;
    int y = LIST_Y + row * ROW_H;
    drawRowBg(row, sel);
    uint16_t bg = sel ? TH.menu_hl_bg : TH.bg;

    if(idx == 0)
    {
      spr.setTextDatum(TL_DATUM);
      spr.setTextColor(sel ? TH.menu_hl_text : TH.menu_hdr, bg);
      spr.drawString(onAirMeasured ? "> Medir de novo" : "> Medir sinais agora", 4, y, FONT_SMALL);
      continue;
    }

    const OnAirItem &it = onAir[idx - 1];
    spr.setTextDatum(TR_DATUM);
    spr.setTextColor(sel ? TH.menu_hl_text : TH.freq_text, bg);
    snprintf(buf, sizeof(buf), "%u", it.freq);
    spr.drawString(buf, 44, y, FONT_SMALL);

    spr.setTextDatum(TL_DATUM);
    spr.setTextColor(sel ? TH.menu_hl_text : (it.here ? TH.rf_icon_conn : TH.text_muted), bg);
    spr.drawString(it.here ? "*" : " ", 48, y, FONT_SMALL);
    spr.setTextColor(sel ? TH.menu_hl_text : TH.text, bg);
    spr.drawString(fitText(it.name, 168, buf, sizeof(buf)), 58, y, FONT_SMALL);
    spr.setTextColor(sel ? TH.menu_hl_text : TH.text_muted, bg);
    spr.drawString(it.lang, 232, y, FONT_SMALL);

    spr.setTextDatum(TR_DATUM);
    if(it.measured)
    {
      spr.setTextColor(sel ? TH.menu_hl_text : (it.snr >= 10 ? TH.rf_icon_conn : it.snr >= 3 ? TH.text : TH.text_muted), bg);
      snprintf(buf, sizeof(buf), "%udB", it.snr);
    }
    else
    {
      spr.setTextColor(sel ? TH.menu_hl_text : TH.text_muted, bg);
      snprintf(buf, sizeof(buf), onAirMeasured ? "--" : "%+d", it.score);
    }
    spr.drawString(buf, 318, y, FONT_SMALL);
  }

  if(onAirSel > 0 && onAirSel <= onAirCount)
  {
    const OnAirItem &it = onAir[onAirSel - 1];
    char foot[80];
    if(it.measured)
      snprintf(foot, sizeof(foot), "alvo %s, RSSI %u dBuV | clique: sintonizar", it.target[0] ? it.target : "?", it.rssi);
    else
      snprintf(foot, sizeof(foot), "alvo %s, idioma %s | clique: sintonizar", it.target[0] ? it.target : "?", it.lang[0] ? it.lang : "?");
    drawFooter(foot);
  }
  else drawFooter("* = dirigida a America do Sul | clique: medir | segurar: sair");
}

//
// Zumbido DX: endless runner with the angry radio bee
//

#define GAME_FRAME_MS   40
#define GAME_GROUND_Y  142
#define GAME_BEE_X      52
#define GAME_MAX_OBS     4

#define BEE_AMBER  0xFD20
#define BEE_BLACK  0x0000
#define BEE_WHITE  0xFFFF
#define BEE_WING   0xC7FF

enum { OBS_MAST = 0, OBS_TWIN, OBS_QRM };

struct GameObstacle
{
  bool active;
  uint8_t type;
  float x;
  int16_t w, h;   // Size
  int16_t y;      // Top (QRM only)
};

static struct
{
  bool started = false;
  bool running = false;
  bool over = false;
  bool record = false;
  uint32_t lastFrame = 0;
  uint32_t frames = 0;
  float speed = 4.0f;
  float beeY = GAME_GROUND_Y;   // Bottom of the bee
  float vy = 0;
  float distance = 0;
  float dial = 0;
  uint32_t score = 0;
  uint32_t best = 0;
  bool bestLoaded = false;
  GameObstacle obs[GAME_MAX_OBS];
} game;

static void gameLoadBest()
{
  if(game.bestLoaded) return;
  Preferences p;
  p.begin(ONLINE_PREFS_NS, true, STORAGE_PARTITION);
  game.best = p.getULong("gamehi", 0);
  p.end();
  game.bestLoaded = true;
}

static void gameSaveBest()
{
  Preferences p;
  p.begin(ONLINE_PREFS_NS, false, STORAGE_PARTITION);
  p.putULong("gamehi", game.best);
  p.end();
}

static void gameReset()
{
  memset(game.obs, 0, sizeof(game.obs));
  game.speed = 4.0f;
  game.beeY = GAME_GROUND_Y;
  game.vy = 0;
  game.distance = 0;
  game.score = 0;
  game.frames = 0;
  game.over = false;
  game.record = false;
  game.running = true;
  game.started = true;
  game.lastFrame = millis();
}

static bool gameOnGround() { return game.beeY >= GAME_GROUND_Y - 0.5f; }

static void gameJump()
{
  if(!game.running || game.over) return;
  if(gameOnGround()) game.vy = -10.8f;
}

static void gameSpawn()
{
  // Find the rightmost obstacle
  float lastX = -1000;
  for(auto &o : game.obs) if(o.active && o.x > lastX) lastX = o.x + o.w;

  float minGap = 120 + game.speed * 14;
  float gap = minGap + random(0, 140);
  if(lastX > 320 - gap) return;

  for(auto &o : game.obs)
  {
    if(o.active) continue;
    o.active = true;
    o.x = 324;
    int r = random(0, 100);
    if(game.score > 250 && r < 25)
    {
      // Static crash at head height: stay on the ground
      o.type = OBS_QRM;
      o.w = 22;
      o.h = 14;
      o.y = GAME_GROUND_Y - 44 - random(0, 8);
    }
    else if(game.score > 120 && r < 50)
    {
      o.type = OBS_TWIN;
      o.w = 30;
      o.h = 22 + random(0, 10);
      o.y = GAME_GROUND_Y - o.h;
    }
    else
    {
      o.type = OBS_MAST;
      o.w = 12;
      o.h = 20 + random(0, 22);
      o.y = GAME_GROUND_Y - o.h;
    }
    return;
  }
}

static bool gameHit(const GameObstacle &o)
{
  // Bee hitbox, a bit smaller than the drawing to be fair
  float bx0 = GAME_BEE_X - 9, bx1 = GAME_BEE_X + 14;
  float by1 = game.beeY - 2, by0 = game.beeY - 18;
  float ox0 = o.x + 2, ox1 = o.x + o.w - 2;
  float oy0 = o.y + 2, oy1 = o.type == OBS_QRM ? o.y + o.h - 2 : GAME_GROUND_Y;
  return bx1 > ox0 && bx0 < ox1 && by1 > oy0 && by0 < oy1;
}

static void gameStep()
{
  uint32_t now = millis();
  float dt = (now - game.lastFrame) / (float)GAME_FRAME_MS;
  if(dt > 3) dt = 3; // After a slow draw or a pause
  game.lastFrame = now;
  game.frames++;

  if(!game.running || game.over) return;

  // Bee physics
  game.vy += 0.95f * dt;
  game.beeY += game.vy * dt;
  if(game.beeY >= GAME_GROUND_Y) { game.beeY = GAME_GROUND_Y; game.vy = 0; }

  // World scroll
  float dx = game.speed * dt;
  game.distance += dx;
  game.dial = fmodf(game.dial + dx, 50.0f);
  game.score = (uint32_t)(game.distance / 8);
  game.speed = fminf(10.0f, 4.0f + game.distance / 2500.0f);

  for(auto &o : game.obs)
  {
    if(!o.active) continue;
    o.x -= dx;
    if(o.x + o.w < -4) o.active = false;
    else if(gameHit(o))
    {
      game.over = true;
      game.running = false;
      if(game.score > game.best)
      {
        game.best = game.score;
        game.record = true;
        gameSaveBest();
      }
    }
  }
  gameSpawn();
}

static void drawBee(int x, int y, bool flap, bool dead)
{
  // y is the bottom of the bee
  int cy = y - 10;
  // Wings (behind)
  int wy = flap ? 7 : 4;
  spr.fillEllipse(x - 2, cy - 9, 6, wy, BEE_WING);
  spr.drawEllipse(x - 2, cy - 9, 6, wy, BEE_WHITE);
  spr.fillEllipse(x + 4, cy - 10, 5, wy - 1, BEE_WING);
  // Stinger
  spr.fillTriangle(x - 13, cy + 1, x - 20, cy + 4, x - 12, cy + 4, BEE_BLACK);
  spr.drawLine(x - 13, cy + 1, x - 20, cy + 4, BEE_WHITE);
  // Body with stripes
  spr.fillEllipse(x - 2, cy + 2, 12, 8, BEE_AMBER);
  spr.fillRect(x - 8, cy - 5, 3, 14, BEE_BLACK);
  spr.fillRect(x - 1, cy - 6, 3, 16, BEE_BLACK);
  spr.drawEllipse(x - 2, cy + 2, 12, 8, BEE_WHITE);
  // Head
  spr.fillCircle(x + 12, cy - 3, 7, BEE_AMBER);
  spr.drawCircle(x + 12, cy - 3, 7, BEE_WHITE);
  // Antennas
  spr.drawLine(x + 10, cy - 9, x + 7, cy - 16, BEE_BLACK);
  spr.drawLine(x + 14, cy - 9, x + 16, cy - 16, BEE_BLACK);
  spr.fillCircle(x + 7, cy - 16, 1, TH.scale_pointer);
  spr.fillCircle(x + 16, cy - 16, 1, TH.scale_pointer);
  if(dead)
  {
    // X eyes
    spr.drawLine(x + 12, cy - 6, x + 16, cy - 2, BEE_BLACK);
    spr.drawLine(x + 16, cy - 6, x + 12, cy - 2, BEE_BLACK);
  }
  else
  {
    // Angry eye and eyebrow
    spr.fillCircle(x + 14, cy - 3, 2, BEE_WHITE);
    spr.fillCircle(x + 15, cy - 3, 1, BEE_BLACK);
    spr.drawLine(x + 11, cy - 8, x + 17, cy - 5, BEE_BLACK);
    spr.drawLine(x + 11, cy - 7, x + 17, cy - 4, BEE_BLACK);
  }
  // Teeth
  spr.fillRect(x + 13, cy + 1, 5, 2, BEE_WHITE);
}

static void drawMast(int x, int top, int w, bool light)
{
  int bottom = GAME_GROUND_Y;
  uint16_t c = TH.text;
  int mid = x + w / 2;
  // Tapered lattice tower
  spr.drawLine(x, bottom, mid - 1, top, c);
  spr.drawLine(x + w, bottom, mid + 1, top, c);
  for(int y = bottom - 6 ; y > top + 2 ; y -= 6)
  {
    float k = (float)(bottom - y) / (bottom - top);
    int l = x + (int)((mid - 1 - x) * k);
    int r = x + w - (int)((x + w - mid - 1) * k);
    spr.drawLine(l, y, r, y + 6 > bottom ? bottom : y + 6, c);
    spr.drawLine(r, y, l, y + 6 > bottom ? bottom : y + 6, c);
  }
  // Aircraft warning light
  spr.fillCircle(mid, top - 2, 2, light ? TH.scale_pointer : TH.text_muted);
}

static void drawQrm(int x, int y, int w, int h, uint32_t frames)
{
  // Zig-zag static crash
  uint16_t c = (frames / 3) & 1 ? TH.text_warn : TH.freq_text;
  int px = x, py = y + h / 2;
  for(int i = 1 ; i <= 6 ; i++)
  {
    int nx = x + i * w / 6;
    int ny = y + ((i + frames / 2) % 2 ? 0 : h);
    spr.drawLine(px, py, nx, ny, c);
    spr.drawLine(px, py + 1, nx, ny + 1, c);
    px = nx; py = ny;
  }
}

static void drawGame()
{
  char buf[40];

  // Score bar
  spr.setTextDatum(TL_DATUM);
  spr.setTextColor(TH.menu_hdr, TH.bg);
  spr.drawString("ZUMBIDO DX", 4, 2, FONT_SMALL);
  spr.setTextDatum(TR_DATUM);
  spr.setTextColor(TH.text_muted, TH.bg);
  snprintf(buf, sizeof(buf), "REC %05lu", (unsigned long)game.best);
  spr.drawString(buf, 230, 2, FONT_SMALL);
  spr.setTextColor(TH.freq_text, TH.bg);
  snprintf(buf, sizeof(buf), "%05lu", (unsigned long)game.score);
  spr.drawString(buf, 316, 2, FONT_SMALL);

  // Ground: a moving radio dial
  spr.drawLine(0, GAME_GROUND_Y, 319, GAME_GROUND_Y, TH.scale_line);
  for(int i = 0 ; i < 34 ; i++)
  {
    int x = i * 10 - ((int)game.dial % 10);
    bool major = ((i * 10 + (int)game.dial - ((int)game.dial % 10)) % 50) == 0;
    spr.drawLine(x, GAME_GROUND_Y + 1, x, GAME_GROUND_Y + (major ? 7 : 3), TH.scale_line);
  }
  spr.setTextDatum(BL_DATUM);
  spr.setTextColor(TH.scale_text, TH.bg);
  snprintf(buf, sizeof(buf), "%.3f MHz", 3.5f + game.distance / 20000.0f);
  spr.drawString(buf, 4, 169, FONT_SMALL);

  // Obstacles
  bool light = (game.frames / 10) & 1;
  for(auto &o : game.obs)
  {
    if(!o.active) continue;
    if(o.type == OBS_QRM) drawQrm((int)o.x, o.y, o.w, o.h, game.frames);
    else if(o.type == OBS_TWIN)
    {
      drawMast((int)o.x, o.y, 12, light);
      drawMast((int)o.x + 18, o.y + 6, 12, !light);
    }
    else drawMast((int)o.x, o.y, o.w, light);
  }

  // Bee
  bool flap = !gameOnGround() || ((game.frames / 2) & 1);
  drawBee(GAME_BEE_X, (int)game.beeY, flap, game.over);

  // Messages
  spr.setTextDatum(MC_DATUM);
  if(!game.started)
  {
    spr.setTextColor(TH.freq_text, TH.bg);
    spr.drawString("ZUMBIDO DX", 190, 52, FONT_LARGE);
    spr.setTextColor(TH.text, TH.bg);
    spr.drawString("Pule as torres, fuja do QRM!", 190, 86, FONT_SMALL);
    spr.setTextColor(TH.text_muted, TH.bg);
    spr.drawString("Clique ou gire: pular | segurar: sair", 190, 104, FONT_SMALL);
  }
  else if(game.over)
  {
    spr.setTextColor(TH.text_warn, TH.bg);
    spr.drawString(game.record ? "NOVO RECORDE!" : "FIM DE JOGO", 190, 60, FONT_SMALL);
    spr.setTextColor(TH.freq_text, TH.bg);
    snprintf(buf, sizeof(buf), "%lu pontos", (unsigned long)game.score);
    spr.drawString(buf, 190, 80, FONT_SMALL);
    spr.setTextColor(TH.text_muted, TH.bg);
    spr.drawString("Clique: jogar de novo | segurar: sair", 190, 100, FONT_SMALL);
  }
}

//
// Satellite passes (SGP4 with CelesTrak TLEs)
//

#define SAT_MAX           10
#define SAT_PASSES        24
#define SAT_PER_SAT        3
#define SAT_TLE_PATH      "/tle.txt"
#define SAT_TLE_MAX_AGE   (24UL * 3600UL)        // seconds
#define SAT_RECOMPUTE     (30UL * 60UL * 1000UL) // ms
#define SAT_HORIZON_DAYS  1.0

struct SatTle
{
  uint32_t norad;
  char name[25];
  char line1[72];
  char line2[72];
};

struct SatPass
{
  uint8_t sat;          // Index into satTle
  uint32_t aos, tca, los; // Unix time
  float maxEl;
  uint16_t azAos, azLos;
  bool alerted, alertedAos;
};

static SatTle *satTle = nullptr;
static int satCount = 0;
static uint32_t satTleTime = 0;  // Unix time of the last download
static SatPass *satPasses = nullptr;
static int satPassCount = 0;
static uint32_t satComputed = 0;  // millis
static int satSel = 0, satTop = 0;
static const char *satError = "";
static uint32_t satLastTry = 0;
static uint32_t satLiveTick = 0;

static uint32_t unixNow() { return (uint32_t)time(NULL); }
static uint32_t jdToUnix(double jd) { return (uint32_t)lround((jd - 2440587.5) * 86400.0); }

// Known FM downlinks (shown as a hint)
static const char *satDownlink(uint32_t norad)
{
  switch(norad)
  {
    case 25544: return "voz 145.800 FM";
    case 27607: return "436.795 FM";
    default:    return "";
  }
}

static void satParseIds(uint32_t *ids, int &count)
{
  count = 0;
  const char *p = cfg.satIds.c_str();
  while(*p && count < SAT_MAX)
  {
    while(*p && !isdigit((unsigned char)*p)) p++;
    if(!*p) break;
    uint32_t id = strtoul(p, (char **)&p, 10);
    if(id) ids[count++] = id;
  }
}

static bool satLoadFile()
{
  satCount = 0;
  satTleTime = 0;
  fs::File f = LittleFS.open(SAT_TLE_PATH, "r");
  if(!f) return false;
  String t = f.readStringUntil('\n');
  satTleTime = strtoul(t.c_str(), nullptr, 10);
  while(f.available() && satCount < SAT_MAX)
  {
    String n = f.readStringUntil('\n');
    String l1 = f.readStringUntil('\n');
    String l2 = f.readStringUntil('\n');
    n.trim(); l1.trim(); l2.trim();
    if(l1.length() < 69 || l2.length() < 69 || l1[0] != '1' || l2[0] != '2') break;
    SatTle &s = satTle[satCount++];
    memset(&s, 0, sizeof(s));
    strncpy(s.name, n.c_str(), sizeof(s.name) - 1);
    strncpy(s.line1, l1.c_str(), sizeof(s.line1) - 1);
    strncpy(s.line2, l2.c_str(), sizeof(s.line2) - 1);
    s.norad = strtoul(s.line1 + 2, nullptr, 10);
  }
  f.close();
  return satCount > 0;
}

static bool satDownload()
{
  satLastTry = millis();
  if(!wifiOnline()) { satError = "Sem Wi-Fi"; return false; }
  if(!clockAvailable()) { satError = "Relogio nao sincronizado"; return false; }

  uint32_t ids[SAT_MAX];
  int n;
  satParseIds(ids, n);
  if(!n) { satError = "Nenhum satelite configurado"; return false; }

  String out = String(unixNow()) + "\n";
  int got = 0;
  WiFi.setSleep(false);
  for(int i = 0 ; i < n ; i++)
  {
    char msg[40];
    snprintf(msg, sizeof(msg), "Baixando TLE %d/%d...", i + 1, n);
    statusShow("Satelites", msg, 0);
    drawScreen();

    char url[96];
    snprintf(url, sizeof(url), "https://celestrak.org/NORAD/elements/gp.php?CATNR=%lu&FORMAT=TLE", (unsigned long)ids[i]);
    NetworkClientSecure client;
    client.setCACertBundle(caBundleStart, caBundleEnd - caBundleStart);
    client.setHandshakeTimeout(10);
    HTTPClient http;
    http.setConnectTimeout(8000);
    http.setTimeout(8000);
    http.useHTTP10(true);
    http.setUserAgent(getUserAgent());
    if(http.begin(client, url))
    {
      if(http.GET() == HTTP_CODE_OK)
      {
        String body = http.getString();
        body.replace("\r", "");
        // Expect three lines: name, line 1, line 2
        int a = body.indexOf('\n'), b = a >= 0 ? body.indexOf('\n', a + 1) : -1;
        if(a > 0 && b > a && body.length() >= (unsigned)b + 70 && body[a + 1] == '1' && body[b + 1] == '2')
        {
          String name = body.substring(0, a); name.trim();
          String l1 = body.substring(a + 1, b); l1.trim();
          String l2 = body.substring(b + 1, b + 70); l2.trim();
          out += name + "\n" + l1 + "\n" + l2 + "\n";
          got++;
        }
      }
      http.end();
    }
  }
  WiFi.setSleep(true);

  if(!got)
  {
    satError = "Falha ao baixar TLE";
    statusShow("Satelites", satError);
    return false;
  }

  fs::File f = LittleFS.open(SAT_TLE_PATH, "w");
  if(f) { f.print(out); f.close(); }
  satLoadFile();
  satError = "";
  statusShow("Satelites", got == n ? "TLE atualizados" : "Alguns TLE falharam");
  return true;
}

static int cmpPass(const void *a, const void *b)
{
  const SatPass *x = (const SatPass *)a, *y = (const SatPass *)b;
  return x->aos < y->aos ? -1 : x->aos > y->aos;
}

static void satCompute()
{
  satComputed = millis();
  if(!satCount || !haveLocation() || !clockAvailable()) return;

  // Keep alert flags of passes we already knew about
  SatPass old[SAT_PASSES];
  int oldCount = satPassCount;
  memcpy(old, satPasses, oldCount * sizeof(SatPass));

  satPassCount = 0;
  uint32_t now = unixNow();
  double jdEnd = now / 86400.0 + 2440587.5 + SAT_HORIZON_DAYS;
  Sgp4 *sat = new Sgp4();
  if(!sat) return;
  sat->site(cfg.lat, cfg.lon, 0);

  for(int i = 0 ; i < satCount && satPassCount < SAT_PASSES ; i++)
  {
    if(!sat->init(satTle[i].name, satTle[i].line1, satTle[i].line2)) continue;
    // Start a little in the past so a pass in progress is found
    sat->initpredpoint((unsigned long)(now - 20 * 60), (double)cfg.satMinEl);
    for(int k = 0 ; k < SAT_PER_SAT && satPassCount < SAT_PASSES ; k++)
    {
      passinfo p;
      if(!sat->nextpass(&p, 20)) break;
      if(p.jdstart > jdEnd) break;
      uint32_t los = jdToUnix(p.jdstop);
      if(los < now) continue;
      SatPass &sp = satPasses[satPassCount++];
      memset(&sp, 0, sizeof(sp));
      sp.sat = i;
      sp.aos = jdToUnix(p.jdstart);
      sp.tca = jdToUnix(p.jdmax);
      sp.los = los;
      sp.maxEl = p.maxelevation;
      sp.azAos = (uint16_t)lround(p.azstart);
      sp.azLos = (uint16_t)lround(p.azstop);
      for(int o = 0 ; o < oldCount ; o++)
        if(old[o].sat == i && labs((long)old[o].aos - (long)sp.aos) < 120)
        {
          sp.alerted = old[o].alerted;
          sp.alertedAos = old[o].alertedAos;
        }
    }
    delay(1);
  }
  delete sat;
  qsort(satPasses, satPassCount, sizeof(SatPass), cmpPass);
}

static void formatUnixLocal(uint32_t t, char *buf, size_t size, bool withDay)
{
  time_t lt = (time_t)t + getCurrentUTCOffset() * 15 * 60;
  struct tm tm;
  gmtime_r(&lt, &tm);
  if(withDay) snprintf(buf, size, "%02d/%02d %02d:%02d", tm.tm_mday, tm.tm_mon + 1, tm.tm_hour, tm.tm_min);
  else snprintf(buf, size, "%02d:%02d", tm.tm_hour, tm.tm_min);
}

// Alerts work on every screen while the radio has passes computed
static bool satAlerts()
{
  if(!cfg.satAlert || !satPassCount || !clockAvailable()) return false;
  uint32_t now = unixNow();
  bool shown = false;
  for(int i = 0 ; i < satPassCount ; i++)
  {
    SatPass &p = satPasses[i];
    if(now >= p.los) continue;
    char l1[48], l2[64], t[8];
    const SatTle &s = satTle[p.sat];
    if(!p.alerted && p.aos > now && p.aos - now <= cfg.satAlert * 60UL)
    {
      p.alerted = true;
      formatUnixLocal(p.aos, t, sizeof(t), false);
      snprintf(l1, sizeof(l1), "%s em %lu min", s.name, (unsigned long)((p.aos - now + 59) / 60));
      snprintf(l2, sizeof(l2), "%s, max %.0f graus %s", t, p.maxEl, satDownlink(s.norad));
      statusShow(l1, l2, 10000);
      shown = true;
    }
    else if(!p.alertedAos && now >= p.aos)
    {
      p.alerted = p.alertedAos = true;
      snprintf(l1, sizeof(l1), "%s no ar agora!", s.name);
      snprintf(l2, sizeof(l2), "nasce em %u %s, max %.0f graus", p.azAos, compass(p.azAos), p.maxEl);
      statusShow(l1, l2, 10000);
      shown = true;
    }
  }
  return shown;
}

static void drawSatellites()
{
  char title[40], buf[64], t[16];
  snprintf(title, sizeof(title), "Satelites  %d passagens", satPassCount);
  if(satTleTime && clockAvailable())
  {
    uint32_t age = unixNow() - satTleTime;
    snprintf(buf, sizeof(buf), "TLE ha %luh", (unsigned long)(age / 3600));
  }
  else snprintf(buf, sizeof(buf), "%s", *satError ? satError : "sem TLE");
  drawHeader(title, buf);

  if(!haveLocation())
  {
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.text_warn, TH.bg);
    spr.drawString("Configure a localizacao na", 160, 70, FONT_SMALL);
    spr.drawString("pagina web \"Online\" do radio", 160, 88, FONT_SMALL);
    return;
  }

  uint32_t now = clockAvailable() ? unixNow() : 0;
  listScroll(satSel, satTop, satPassCount, 0);
  for(int row = 0 ; row < LIST_ROWS && satTop + row < satPassCount ; row++)
  {
    const SatPass &p = satPasses[satTop + row];
    const SatTle &s = satTle[p.sat];
    bool sel = satTop + row == satSel;
    bool live = now >= p.aos && now < p.los;
    int y = LIST_Y + row * ROW_H;
    drawRowBg(row, sel);
    uint16_t bg = sel ? TH.menu_hl_bg : TH.bg;

    spr.setTextDatum(TL_DATUM);
    spr.setTextColor(sel ? TH.menu_hl_text : (live ? TH.rf_icon_conn : TH.text), bg);
    spr.drawString(fitText(s.name, 120, buf, sizeof(buf)), 2, y, FONT_SMALL);

    spr.setTextColor(sel ? TH.menu_hl_text : TH.freq_text, bg);
    if(live) snprintf(t, sizeof(t), "AGORA");
    else formatUnixLocal(p.aos, t, sizeof(t), (p.aos - now) > 20 * 3600);
    spr.drawString(t, 128, y, FONT_SMALL);

    spr.setTextDatum(TR_DATUM);
    spr.setTextColor(sel ? TH.menu_hl_text : (p.maxEl >= 45 ? TH.rf_icon_conn : TH.text), bg);
    snprintf(buf, sizeof(buf), "%.0f'", p.maxEl);
    spr.drawString(buf, 268, y, FONT_SMALL);

    spr.setTextColor(sel ? TH.menu_hl_text : TH.text_muted, bg);
    snprintf(buf, sizeof(buf), "%lum", (unsigned long)((p.los - p.aos + 30) / 60));
    spr.drawString(buf, 318, y, FONT_SMALL);
  }

  if(!satPassCount)
  {
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.text_muted, TH.bg);
    spr.drawString(*satError ? satError : (satCount ? "Nenhuma passagem nas proximas 24h" : "Clique para baixar os TLE"), 160, 80, FONT_SMALL);
    drawFooter("Clique: atualizar | segurar: sair");
    return;
  }

  // Footer: live position or pass details
  const SatPass &p = satPasses[satSel];
  const SatTle &s = satTle[p.sat];
  char foot[96];
  if(now >= p.aos && now < p.los)
  {
    Sgp4 *sat = new Sgp4();
    if(sat)
    {
      sat->site(cfg.lat, cfg.lon, 0);
      sat->init(s.name, (char *)s.line1, (char *)s.line2);
      sat->findsat((unsigned long)now);
      snprintf(foot, sizeof(foot), "AGORA az %.0f %s el %.0f | %s", sat->satAz, compass((uint16_t)sat->satAz), sat->satEl, satDownlink(s.norad));
      delete sat;
    }
    else foot[0] = '\0';
  }
  else
  {
    char tl[8];
    formatUnixLocal(p.los, tl, sizeof(tl), false);
    snprintf(foot, sizeof(foot), "%s -> %s, termina %s  %s", compass(p.azAos), compass(p.azLos), tl, satDownlink(s.norad));
  }
  drawFooter(foot);
}

//
// Spectrum analyzer for the SI4732 bands (visual only, audio muted)
//

#define SPEC_MAX_POINTS 96
#define SPEC_HISTORY    22
#define SPEC_PLOT_Y     19
#define SPEC_PLOT_H     88
#define SPEC_WF_Y      122
#define SPEC_DB_MAX     70     // dBuV at the top of the plot

static const uint32_t specSpansAm[] = {20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 30000}; // kHz
static const uint32_t specSpansFm[] = {1000, 2000, 5000, 10000, 20000, 44000};                // kHz
static const uint32_t specStepsAm[] = {1, 2, 5, 10, 20, 50, 100, 200, 500};                    // kHz
static const uint32_t specStepsFm[] = {50, 100, 200, 500};                                     // kHz

enum { SPEC_FOCUS_MARKER = 0, SPEC_FOCUS_CENTER, SPEC_FOCUS_SPAN, SPEC_FOCUS_COUNT };

static struct
{
  bool active = false;
  bool savedMute = false;
  uint8_t focus = SPEC_FOCUS_MARKER;
  uint32_t center = 0;     // Hz
  int spanIdx = 3;
  uint32_t from = 0, step = 0;
  int points = 0;
  int marker = 0;
  uint8_t level[SPEC_MAX_POINTS];
  uint8_t peak[SPEC_MAX_POINTS];
  uint8_t *history = nullptr;   // SPEC_HISTORY rows
  int historyRows = 0;
  uint32_t sweeps = 0;
  uint32_t lastSweep = 0;
  int cursor = 0;          // Next point to measure
  bool tuning = false;     // Waiting for the chip to settle on spec.target
  uint16_t target = 0;
  uint32_t tuneStart = 0;
  const char *error = "";
} spec;

static bool specIsFm() { return currentMode == FM; }

static void specLayout(bool resetPeaks)
{
  const Band *band = getCurrentBand();
  bool fm = specIsFm();
  const uint32_t *spans = fm ? specSpansFm : specSpansAm;
  int nSpans = fm ? ITEM_COUNT(specSpansFm) : ITEM_COUNT(specSpansAm);
  spec.spanIdx = constrain(spec.spanIdx, 0, nSpans - 1);

  uint32_t bandSpan = (band->maximumFreq - band->minimumFreq) / 1000;
  uint32_t span = spans[spec.spanIdx];
  // Do not exceed the current band
  while(span > bandSpan && spec.spanIdx > 0) span = spans[--spec.spanIdx];
  if(span > bandSpan) span = bandSpan;

  const uint32_t *steps = fm ? specStepsFm : specStepsAm;
  int nSteps = fm ? ITEM_COUNT(specStepsFm) : ITEM_COUNT(specStepsAm);
  uint32_t stepK = steps[nSteps - 1];
  for(int i = 0 ; i < nSteps ; i++)
    if(span / steps[i] + 1 <= SPEC_MAX_POINTS) { stepK = steps[i]; break; }

  spec.step = stepK * 1000;
  spec.points = min((int)(span / stepK) + 1, SPEC_MAX_POINTS);
  uint32_t width = (spec.points - 1) * spec.step;

  // Keep the window inside the band, aligned to the step
  int64_t from = (int64_t)spec.center - width / 2;
  from = (from / spec.step) * spec.step;
  if(from < (int64_t)band->minimumFreq) from = ((band->minimumFreq + spec.step - 1) / spec.step) * spec.step;
  if(from + width > band->maximumFreq) from = ((band->maximumFreq - width) / spec.step) * spec.step;
  if(from < (int64_t)band->minimumFreq) from = band->minimumFreq;
  spec.from = (uint32_t)from;
  spec.center = spec.from + width / 2;
  spec.marker = constrain(spec.marker, 0, spec.points - 1);

  if(resetPeaks)
  {
    memset(spec.level, 0, sizeof(spec.level));
    memset(spec.peak, 0, sizeof(spec.peak));
    spec.historyRows = 0;
    spec.sweeps = 0;
  }
  spec.cursor = 0;
  spec.tuning = false;
}

static void specOpen()
{
  spec.error = "";
  spec.focus = SPEC_FOCUS_MARKER;
  if(currentMode == LSB || currentMode == USB)
  {
    spec.error = "Use AM ou FM: em SSB o chip nao mede sinal";
    spec.active = false;
    return;
  }
  if(!spec.history) spec.history = (uint8_t *)ps_calloc(SPEC_HISTORY * SPEC_MAX_POINTS, 1);
  spec.center = currentFrequency;
  specLayout(true);
  spec.marker = spec.points / 2;
  spec.savedMute = muteOn(MUTE_MAIN);
  muteOn(MUTE_MAIN, true);
  spec.active = true;
  spec.lastSweep = 0;
}

static void specClose()
{
  if(!spec.active) return;
  spec.active = false;
  // Back to the frequency the receiver was on
  rx.setFrequency(freqFromHz(currentFrequency, currentMode));
  muteOn(MUTE_MAIN, spec.savedMute);
}

#define SPEC_TUNE_TIMEOUT 300

// Non-blocking measurement: one point is tuned per pass and read on a later
// pass, so the main loop keeps handling the button and the encoder normally.
// (scanSweep() swallows button presses, which made the screen impossible to leave.)
static bool specStep()
{
  uint32_t now = millis();
  if(spec.cursor >= spec.points) spec.cursor = 0;

  if(!spec.tuning)
  {
    uint32_t f = spec.from + spec.cursor * spec.step;
    spec.target = freqFromHz(f, currentMode);
    rx.setFrequency(spec.target);
    spec.tuneStart = now;
    spec.tuning = true;
    return false;
  }

  bool done = rx.pollTuneStatus();
  if(!done && now - spec.tuneStart < SPEC_TUNE_TIMEOUT) return false;
  spec.tuning = false;

  if(done && rx.getCurrentFrequency() == spec.target)
  {
    rx.getCurrentReceivedSignalQuality();
    uint8_t rssi = rx.getCurrentRSSI();
    spec.level[spec.cursor] = rssi;
    if(rssi > spec.peak[spec.cursor]) spec.peak[spec.cursor] = rssi;
  }

  spec.cursor++;
  if(spec.cursor < spec.points) return (spec.cursor % 4) == 0; // Redraw every few points

  // Sweep complete
  spec.cursor = 0;
  spec.sweeps++;
  if(spec.history)
  {
    // Scroll the waterfall down by one row
    memmove(spec.history + SPEC_MAX_POINTS, spec.history, (SPEC_HISTORY - 1) * SPEC_MAX_POINTS);
    memcpy(spec.history, spec.level, SPEC_MAX_POINTS);
    if(spec.historyRows < SPEC_HISTORY) spec.historyRows++;
  }
  return true;
}

static uint16_t heatColor(uint8_t v)
{
  // Dark blue -> green -> yellow -> red
  int x = constrain((int)v * 255 / SPEC_DB_MAX, 0, 255);
  uint8_t r, g, b;
  if(x < 85)       { r = 0;            g = x * 3;          b = 80 + x; }
  else if(x < 170) { r = (x - 85) * 3; g = 255;            b = 165 - (x - 85) * 2; }
  else             { r = 255;          g = 255 - (x - 170) * 3; b = 0; }
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

static void specFormatFreq(uint32_t hz, char *buf, size_t size)
{
  if(specIsFm()) snprintf(buf, size, "%.2f", hz / 1e6);
  else if(hz >= 10000000) snprintf(buf, size, "%.3f", hz / 1e6);
  else snprintf(buf, size, "%lu", (unsigned long)(hz / 1000));
}

static void drawSpectrum()
{
  char buf[64], a[16], b[16];
  if(!spec.active)
  {
    drawHeader("Espectro", "");
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.text_warn, TH.bg);
    spr.drawString(spec.error, 160, 80, FONT_SMALL);
    drawFooter("Segurar: sair");
    return;
  }

  uint32_t to = spec.from + (spec.points - 1) * spec.step;
  specFormatFreq(spec.from, a, sizeof(a));
  specFormatFreq(to, b, sizeof(b));
  snprintf(buf, sizeof(buf), "Espectro %s-%s %s", a, b, specIsFm() ? "MHz" : (to >= 10000000 ? "MHz" : "kHz"));
  char st[24];
  snprintf(st, sizeof(st), "%s #%lu", spec.sweeps ? "" : "varrendo...", (unsigned long)spec.sweeps);
  drawHeader(buf, st);

  // Grid
  int x0 = 2, w = 316;
  for(int db = 0 ; db <= SPEC_DB_MAX ; db += 20)
  {
    int y = SPEC_PLOT_Y + SPEC_PLOT_H - db * SPEC_PLOT_H / SPEC_DB_MAX;
    for(int x = x0 ; x < x0 + w ; x += 4) spr.drawPixel(x, y, TH.scan_grid);
    spr.setTextDatum(TL_DATUM);
    spr.setTextColor(TH.text_muted, TH.bg);
    snprintf(buf, sizeof(buf), "%d", db);
    if(db) spr.drawString(buf, x0, y + 1, FONT_SMALL);
  }

  auto px = [&](int i) { return x0 + (spec.points > 1 ? i * (w - 1) / (spec.points - 1) : w / 2); };
  auto py = [&](uint8_t v) { return SPEC_PLOT_Y + SPEC_PLOT_H - min((int)v, SPEC_DB_MAX) * SPEC_PLOT_H / SPEC_DB_MAX; };

  // Peak hold (dim) and live trace
  for(int i = 1 ; i < spec.points ; i++)
    spr.drawLine(px(i - 1), py(spec.peak[i - 1]), px(i), py(spec.peak[i]), TH.text_muted);
  for(int i = 0 ; i < spec.points ; i++)
  {
    int x = px(i), y = py(spec.level[i]);
    spr.drawLine(x, SPEC_PLOT_Y + SPEC_PLOT_H, x, y, TH.scan_rssi);
    if(i) spr.drawLine(px(i - 1), py(spec.level[i - 1]), x, y, TH.freq_text);
  }

  // Sweep position
  if(spec.cursor > 0 && spec.cursor < spec.points)
    spr.drawLine(px(spec.cursor), SPEC_PLOT_Y + SPEC_PLOT_H - 4, px(spec.cursor), SPEC_PLOT_Y + SPEC_PLOT_H, TH.text);

  // Marker
  int mx = px(spec.marker);
  spr.drawLine(mx, SPEC_PLOT_Y, mx, SPEC_PLOT_Y + SPEC_PLOT_H, TH.scale_pointer);

  // Waterfall
  if(spec.history)
  {
    int colW = max(1, w / spec.points);
    for(int r = 0 ; r < spec.historyRows ; r++)
      for(int i = 0 ; i < spec.points ; i++)
        spr.fillRect(px(i) - colW / 2, SPEC_WF_Y + r, colW + 1, 1, heatColor(spec.history[r * SPEC_MAX_POINTS + i]));
  }

  // Marker readout
  uint32_t mf = spec.from + spec.marker * spec.step;
  specFormatFreq(mf, a, sizeof(a));
  spr.setTextDatum(TL_DATUM);
  spr.setTextColor(TH.freq_text, TH.bg);
  snprintf(buf, sizeof(buf), "%s %s  %u dBuV  (max %u)", a, specIsFm() || mf >= 10000000 ? "MHz" : "kHz",
           spec.level[spec.marker], spec.peak[spec.marker]);
  spr.drawString(buf, 2, SPEC_PLOT_Y + SPEC_PLOT_H + 1, FONT_SMALL);

  static const char *focusName[] = {"Girar: marcador", "Girar: centro", "Girar: largura"};
  snprintf(buf, sizeof(buf), "%s | clique: trocar | segurar: sair", focusName[spec.focus]);
  drawFooter(buf);
}

static void specRotate(int16_t enc)
{
  if(!spec.active || !enc) return;
  switch(spec.focus)
  {
    case SPEC_FOCUS_MARKER:
      spec.marker = constrain(spec.marker + enc, 0, spec.points - 1);
      break;
    case SPEC_FOCUS_CENTER:
    {
      int64_t c = (int64_t)spec.center + (int64_t)enc * (spec.points - 1) * spec.step / 4;
      spec.center = c < 0 ? 0 : (uint32_t)c;
      specLayout(true);
      break;
    }
    case SPEC_FOCUS_SPAN:
      spec.spanIdx += enc > 0 ? 1 : -1;
      specLayout(true);
      spec.marker = spec.points / 2;
      break;
  }
}

//
// 2.4 GHz analyzer: Wi-Fi networks (scan) and Bluetooth LE devices
//

#include <BLEDevice.h>
#include <BLEScan.h>
#include <esp_bt.h>

#define RF24_MAX_AP   40
#define RF24_MAX_BLE  40
#define RF24_PLOT_Y   19
#define RF24_PLOT_H   86

struct Rf24Ap
{
  char ssid[33];
  int8_t rssi;
  uint8_t channel;
  bool open;
};

struct Rf24Ble
{
  char addr[18];
  char name[20];
  int8_t rssi;
};

static struct
{
  bool active = false;
  bool startedWifi = false;   // We turned Wi-Fi on for the scan
  bool bleView = false;
  bool bleStarted = false;
  bool scanning = false;
  uint32_t lastScan = 0;
  int apCount = 0;
  int sel = 0, top = 0;
  uint32_t scans = 0;
  Rf24Ap *ap = nullptr;
  Rf24Ble *ble = nullptr;
  volatile int bleCount = 0;
  volatile bool bleBusy = false;
  uint32_t bleLast = 0;
  const char *bleError = "";
} rf24;

static portMUX_TYPE rf24Mux = portMUX_INITIALIZER_UNLOCKED;

static int rf24ChannelMHz(int ch) { return ch == 14 ? 2484 : 2407 + ch * 5; }

static int cmpAp(const void *a, const void *b)
{
  return ((const Rf24Ap *)b)->rssi - ((const Rf24Ap *)a)->rssi;
}

static void rf24CollectWifi(int n)
{
  int count = 0;
  for(int i = 0 ; i < n && count < RF24_MAX_AP ; i++)
  {
    Rf24Ap &a = rf24.ap[count++];
    String s = WiFi.SSID(i);
    strncpy(a.ssid, s.length() ? s.c_str() : "(oculta)", sizeof(a.ssid) - 1);
    a.ssid[sizeof(a.ssid) - 1] = '\0';
    a.rssi = WiFi.RSSI(i);
    a.channel = WiFi.channel(i);
    a.open = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
  }
  qsort(rf24.ap, count, sizeof(Rf24Ap), cmpAp);
  rf24.apCount = count;
  WiFi.scanDelete();
}

static void rf24BleDone(BLEScanResults results)
{
  int n = results.getCount();
  portENTER_CRITICAL(&rf24Mux);
  int count = 0;
  for(int i = 0 ; i < n && count < RF24_MAX_BLE ; i++)
  {
    BLEAdvertisedDevice d = results.getDevice(i);
    Rf24Ble &e = rf24.ble[count++];
    strncpy(e.addr, d.getAddress().toString().c_str(), sizeof(e.addr) - 1);
    e.addr[sizeof(e.addr) - 1] = '\0';
    String name = d.haveName() ? String(d.getName().c_str()) : String("");
    strncpy(e.name, name.c_str(), sizeof(e.name) - 1);
    e.name[sizeof(e.name) - 1] = '\0';
    e.rssi = d.getRSSI();
  }
  // Strongest first (simple insertion sort, small list)
  for(int i = 1 ; i < count ; i++)
    for(int j = i ; j > 0 && rf24.ble[j].rssi > rf24.ble[j - 1].rssi ; j--)
    {
      Rf24Ble t = rf24.ble[j]; rf24.ble[j] = rf24.ble[j - 1]; rf24.ble[j - 1] = t;
    }
  rf24.bleCount = count;
  portEXIT_CRITICAL(&rf24Mux);
  rf24.bleBusy = false;
  BLEDevice::getScan()->clearResults();
}

static bool rf24BleStart()
{
  if(bleModeIdx != BLE_OFF) { rf24.bleError = "Desligue o Bluetooth em Settings"; return false; }
  if(!BLEDevice::getInitialized()) BLEDevice::init("ATS-Mini");
  if(!BLEDevice::getInitialized()) { rf24.bleError = "Falha ao iniciar BLE"; return false; }
  esp_bt_controller_status_t st = esp_bt_controller_get_status();
  if(st == ESP_BT_CONTROLLER_STATUS_INITED && esp_bt_controller_enable(ESP_BT_MODE_BLE) != ESP_OK)
  {
    rf24.bleError = "Falha ao ligar BLE";
    return false;
  }
  rf24.bleStarted = true;
  rf24.bleError = "";
  return true;
}

static void rf24BleScan()
{
  if(rf24.bleBusy || (!rf24.bleStarted && !rf24BleStart())) return;
  BLEScan *scan = BLEDevice::getScan();
  scan->setActiveScan(true);
  scan->setInterval(100);
  scan->setWindow(90);
  rf24.bleBusy = true;
  rf24.bleLast = millis();
  if(!scan->start(4, rf24BleDone, false)) rf24.bleBusy = false;
}

static void rf24Open()
{
  if(!rf24.ap) rf24.ap = (Rf24Ap *)ps_calloc(RF24_MAX_AP, sizeof(Rf24Ap));
  if(!rf24.ble) rf24.ble = (Rf24Ble *)ps_calloc(RF24_MAX_BLE, sizeof(Rf24Ble));
  rf24.sel = rf24.top = 0;
  rf24.startedWifi = false;
  if(WiFi.getMode() == WIFI_MODE_NULL)
  {
    WiFi.mode(WIFI_STA);
    rf24.startedWifi = true;
  }
  rf24.active = true;
  rf24.scanning = false;
  rf24.lastScan = 0;
}

static void rf24Close()
{
  if(!rf24.active) return;
  rf24.active = false;
  WiFi.scanDelete();
  if(rf24.bleStarted)
  {
    BLEDevice::getScan()->stop();
    // Leave the controller off like the firmware does when Bluetooth is Off
    if(bleModeIdx == BLE_OFF && esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED)
      esp_bt_controller_disable();
    rf24.bleStarted = false;
    rf24.bleBusy = false;
  }
  if(rf24.startedWifi) WiFi.mode(WIFI_MODE_NULL);
}

static bool rf24Tick()
{
  uint32_t now = millis();
  bool redraw = false;
  if(!rf24.bleView)
  {
    if(rf24.scanning)
    {
      int n = WiFi.scanComplete();
      if(n >= 0) { rf24CollectWifi(n); rf24.scanning = false; rf24.scans++; redraw = true; }
      else if(n == WIFI_SCAN_FAILED) { rf24.scanning = false; redraw = true; }
    }
    else if(!rf24.lastScan || now - rf24.lastScan > 2500)
    {
      rf24.lastScan = now;
      if(WiFi.scanNetworks(true, true, false, 120) == WIFI_SCAN_RUNNING) rf24.scanning = true;
    }
  }
  else
  {
    static int lastBle = -1;
    if(!rf24.bleBusy && (!rf24.bleLast || now - rf24.bleLast > 5000)) { rf24BleScan(); redraw = true; }
    if(rf24.bleCount != lastBle) { lastBle = rf24.bleCount; redraw = true; }
    static uint32_t lastRedraw = 0;
    if(now - lastRedraw > 1000) { lastRedraw = now; redraw = true; }
  }
  return redraw;
}

// Least crowded of channels 1, 6 and 11 (sum of power from overlapping networks)
static int rf24BestChannel()
{
  static const int chans[] = {1, 6, 11};
  int best = 1;
  float bestPow = 1e30f;
  for(int c : chans)
  {
    float p = 0;
    for(int i = 0 ; i < rf24.apCount ; i++)
    {
      int d = abs((int)rf24.ap[i].channel - c);
      if(d < 5) p += powf(10.0f, rf24.ap[i].rssi / 10.0f) * (5 - d) / 5.0f;
    }
    if(p < bestPow) { bestPow = p; best = c; }
  }
  return best;
}

static void drawRf24Wifi()
{
  char buf[64];
  snprintf(buf, sizeof(buf), "2.4 GHz Wi-Fi  %d redes", rf24.apCount);
  char st[32];
  if(rf24.apCount) snprintf(st, sizeof(st), "melhor canal: %d", rf24BestChannel());
  else snprintf(st, sizeof(st), "%s", rf24.scanning ? "procurando..." : "");
  drawHeader(buf, st);

  // Frequency axis 2400..2490 MHz
  int x0 = 2, w = 316;
  auto fx = [&](float mhz) { return x0 + (int)((mhz - 2400.0f) * w / 90.0f); };
  auto ry = [&](int rssi) { return RF24_PLOT_Y + RF24_PLOT_H - constrain(rssi + 100, 0, 70) * RF24_PLOT_H / 70; };
  int base = RF24_PLOT_Y + RF24_PLOT_H;

  for(int db = -90 ; db <= -30 ; db += 20)
  {
    int y = ry(db);
    for(int x = x0 ; x < x0 + w ; x += 4) spr.drawPixel(x, y, TH.scan_grid);
    spr.setTextDatum(TL_DATUM);
    spr.setTextColor(TH.text_muted, TH.bg);
    snprintf(buf, sizeof(buf), "%d", db);
    spr.drawString(buf, x0, y + 1, FONT_SMALL);
  }
  spr.drawLine(x0, base, x0 + w, base, TH.scale_line);
  spr.setTextDatum(TC_DATUM);
  for(int ch = 1 ; ch <= 13 ; ch++)
  {
    int x = fx(rf24ChannelMHz(ch));
    spr.drawLine(x, base, x, base + 3, TH.scale_line);
    spr.setTextColor(ch == 1 || ch == 6 || ch == 11 ? TH.text : TH.text_muted, TH.bg);
    snprintf(buf, sizeof(buf), "%d", ch);
    spr.drawString(buf, x, base + 3, FONT_SMALL);
  }

  // One 20 MHz "hump" per network, strongest drawn last
  static const uint16_t palette[] = {0x07FF, 0xFFE0, 0xF81F, 0x07E0, 0xFD20, 0x5DFF, 0xFB56, 0xAFE5};
  for(int i = rf24.apCount - 1 ; i >= 0 ; i--)
  {
    const Rf24Ap &a = rf24.ap[i];
    if(a.channel < 1 || a.channel > 14) continue;
    bool sel = i == rf24.sel;
    uint16_t c = sel ? TH.scale_pointer : palette[i % ITEM_COUNT(palette)];
    float cf = rf24ChannelMHz(a.channel);
    int top = ry(a.rssi);
    int px = fx(cf - 10), py = base;
    for(int k = 1 ; k <= 20 ; k++)
    {
      float f = cf - 10 + k;
      float t = (f - cf) / 10.0f;               // -1..1
      float shape = 1.0f - t * t * t * t;       // Flat top, steep sides
      int y = base - (int)((base - top) * shape);
      int x = fx(f);
      spr.drawLine(px, py, x, y, c);
      if(sel) spr.drawLine(px, py - 1, x, y - 1, c);
      px = x; py = y;
    }
  }
  // Names of the strongest networks at their peaks
  spr.setTextDatum(BC_DATUM);
  for(int i = 0 ; i < rf24.apCount && i < 3 ; i++)
  {
    const Rf24Ap &a = rf24.ap[i];
    spr.setTextColor(i == rf24.sel ? TH.scale_pointer : TH.text, TH.bg);
    spr.drawString(fitText(a.ssid, 70, buf, sizeof(buf)), fx(rf24ChannelMHz(a.channel)), max(RF24_PLOT_Y + 14, ry(a.rssi) - 1), FONT_SMALL);
  }

  if(rf24.apCount && rf24.sel < rf24.apCount)
  {
    const Rf24Ap &a = rf24.ap[rf24.sel];
    char foot[80];
    snprintf(foot, sizeof(foot), "%s  canal %u  %d dBm %s | clique: BLE", a.ssid, a.channel, a.rssi, a.open ? " ABERTA" : "");
    drawFooter(foot);
  }
  else drawFooter("Girar: escolher rede | clique: BLE | segurar: sair");
}

static void drawRf24Ble()
{
  char buf[64];
  int count = rf24.bleCount;
  snprintf(buf, sizeof(buf), "2.4 GHz Bluetooth LE  %d", count);
  drawHeader(buf, *rf24.bleError ? rf24.bleError : (rf24.bleBusy ? "procurando..." : ""));

  listScroll(rf24.sel, rf24.top, count, 0);
  portENTER_CRITICAL(&rf24Mux);
  Rf24Ble rows[LIST_ROWS];
  int shown = 0;
  for(int r = 0 ; r < LIST_ROWS && rf24.top + r < count ; r++) rows[shown++] = rf24.ble[rf24.top + r];
  portEXIT_CRITICAL(&rf24Mux);

  for(int r = 0 ; r < shown ; r++)
  {
    const Rf24Ble &e = rows[r];
    bool sel = rf24.top + r == rf24.sel;
    int y = LIST_Y + r * ROW_H;
    drawRowBg(r, sel);
    uint16_t bg = sel ? TH.menu_hl_bg : TH.bg;
    spr.setTextDatum(TL_DATUM);
    spr.setTextColor(sel ? TH.menu_hl_text : TH.text, bg);
    spr.drawString(fitText(e.name[0] ? e.name : "(sem nome)", 130, buf, sizeof(buf)), 2, y, FONT_SMALL);
    spr.setTextColor(sel ? TH.menu_hl_text : TH.text_muted, bg);
    spr.drawString(e.addr, 136, y, FONT_SMALL);
    // Signal bar
    int len = constrain(e.rssi + 100, 0, 60);
    spr.fillRect(262, y + 4, len * 30 / 60, 8, sel ? TH.menu_hl_text : TH.freq_text);
    spr.setTextDatum(TR_DATUM);
    snprintf(buf, sizeof(buf), "%d", e.rssi);
    spr.drawString(buf, 318, y, FONT_SMALL);
  }
  if(!count)
  {
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.text_muted, TH.bg);
    spr.drawString(*rf24.bleError ? rf24.bleError : "Procurando dispositivos BLE...", 160, 80, FONT_SMALL);
  }
  drawFooter("Girar: rolar | clique: Wi-Fi | segurar: sair");
}

static void drawRf24()
{
  if(rf24.bleView) drawRf24Ble();
  else drawRf24Wifi();
}

//
// Public interface
//

void onlineInit()
{
  dxSpots = (DxSpot *)ps_calloc(DX_MAX_SPOTS, sizeof(DxSpot));
  onAir = (OnAirItem *)ps_calloc(ONAIR_MAX, sizeof(OnAirItem));
  onAirTmp = (OnAirItem *)ps_calloc(ONAIR_COLLECT, sizeof(OnAirItem));
  aprsStations = (AprsStation *)ps_calloc(APRS_MAX_STATIONS, sizeof(AprsStation));
  satTle = (SatTle *)ps_calloc(SAT_MAX, sizeof(SatTle));
  satPasses = (SatPass *)ps_calloc(SAT_PASSES, sizeof(SatPass));
  onlineLoadConfig();
  if(satTle) satLoadFile();
}

bool onlineIsScreen(uint16_t cmd)
{
  return cmd == CMD_DXCLUSTER || cmd == CMD_APRS || cmd == CMD_WEATHER ||
         cmd == CMD_ONAIR || cmd == CMD_PROPAG || cmd == CMD_GAME || cmd == CMD_SATS ||
         cmd == CMD_SPECTRUM || cmd == CMD_RF24;
}

void onlineOpen(uint16_t cmd)
{
  currentCmd = cmd;
  if(cmd == CMD_DXCLUSTER) dxLink.lastUse = millis();
  if(cmd == CMD_APRS) aprsLink.lastUse = millis();
  if(cmd == CMD_ONAIR && onAir && onAirTmp) onAirBuild();
  if(cmd == CMD_SATS && satPasses) { satSel = satTop = 0; satComputed = 0; }
  if(cmd == CMD_SPECTRUM) specOpen();
  if(cmd == CMD_RF24) rf24Open();
  if(cmd == CMD_GAME)
  {
    gameLoadBest();
    game.started = game.running = game.over = false;
    game.lastFrame = millis();
  }
}

bool onlineTick()
{
  bool redraw = false;

  if(reloadPending.exchange(false))
  {
    onlineLoadConfig();
    linkClose(dxLink);
    linkClose(aprsLink);
    aprsCount = aprsSel = aprsTop = 0;
    wx.valid = false;
    wx.lastTry = 0;
    satComputed = 0;
    redraw = true;
  }

  // Satellite passes: keep predictions fresh and fire alerts on any screen
  if(satTle && satPasses && haveLocation() && clockAvailable() && currentCmd != CMD_GAME)
  {
    uint32_t nowMs = millis();
    bool open = currentCmd == CMD_SATS;
    bool wanted = open || cfg.satAlert;
    bool stale = !satCount || (unixNow() - satTleTime) > SAT_TLE_MAX_AGE;
    // Download TLEs when stale (on the satellite screen, or idle on the main screen)
    if(wanted && stale && wifiOnline() && (open || currentCmd == CMD_NONE) &&
       (!satLastTry || nowMs - satLastTry > (open ? 60000UL : 15UL * 60000UL)))
    {
      satDownload();
      satComputed = 0;
      redraw = true;
    }
    if(wanted && satCount && (!satComputed || nowMs - satComputed > SAT_RECOMPUTE))
    {
      if(open) { statusShow("Satelites", "Calculando passagens...", 0); drawScreen(); }
      satCompute();
      if(open) statusShow("Satelites", "Pronto");
      redraw = true;
    }
    if(satAlerts()) redraw = true;
    if(open && nowMs - satLiveTick > 2000) { satLiveTick = nowMs; redraw = true; }
  }

  // Leaving the analyzers restores the receiver and the radios
  if(spec.active && currentCmd != CMD_SPECTRUM) specClose();
  if(rf24.active && currentCmd != CMD_RF24) rf24Close();

  if(currentCmd == CMD_SPECTRUM)
  {
    if(spec.active && specStep()) return true;
    return redraw;
  }
  if(currentCmd == CMD_RF24) return rf24Tick() || redraw;

  // Game frames
  if(currentCmd == CMD_GAME)
  {
    if(millis() - game.lastFrame >= GAME_FRAME_MS)
    {
      gameStep();
      return true;
    }
    return redraw;
  }

  if(!dxSpots || !aprsStations) return redraw;

  bool dxOpen = currentCmd == CMD_DXCLUSTER;
  bool aprsOpen = currentCmd == CMD_APRS;
  bool dxNew = dxTick(dxOpen);
  bool aprsNew = aprsTick(aprsOpen);
  redraw |= (dxNew && dxOpen) || (aprsNew && aprsOpen);

  if(currentCmd == CMD_WEATHER)
  {
    uint32_t now = millis();
    bool stale = !wx.valid || now - wx.fetched > WX_MAX_AGE;
    if(stale && (!wx.lastTry || now - wx.lastTry > WX_RETRY))
    {
      weatherFetch();
      redraw = true;
    }

    // Refresh "updated N minutes ago"
    static uint32_t lastClock = 0;
    if(now - lastClock > 30000) { lastClock = now; redraw = true; }
  }
  else if(currentCmd == CMD_PROPAG)
  {
    uint32_t now = millis();
    bool stale = !solar.valid || now - solar.fetched > SOLAR_MAX_AGE;
    if(stale && (!solar.lastTry || now - solar.lastTry > WX_RETRY))
    {
      solarFetch();
      redraw = true;
    }
    static uint32_t lastClock = 0;
    if(now - lastClock > 30000) { lastClock = now; redraw = true; }
  }
  else if(currentCmd == CMD_ONAIR)
  {
    static uint32_t lastAge = 0;
    uint32_t now = millis();
    if(now - lastAge > 15000) { lastAge = now; redraw = true; }
  }
  else if(aprsOpen || dxOpen)
  {
    // Refresh ages every few seconds
    static uint32_t lastAge = 0;
    uint32_t now = millis();
    if(now - lastAge > 5000) { lastAge = now; redraw = true; }
  }

  return redraw;
}

void drawOnline(uint16_t cmd)
{
  switch(cmd)
  {
    case CMD_DXCLUSTER: drawDx(); break;
    case CMD_APRS:      drawAprs(); break;
    case CMD_WEATHER:   drawWeather(); break;
    case CMD_ONAIR:     drawOnAir(); break;
    case CMD_PROPAG:    drawPropagation(); break;
    case CMD_GAME:      drawGame(); break;
    case CMD_SATS:      drawSatellites(); break;
    case CMD_SPECTRUM:  drawSpectrum(); break;
    case CMD_RF24:      drawRf24(); break;
  }
  // Status messages (tuning, weather updates) on top
  if(statusLines[0][0])
  {
    spr.fillRoundRect(40, 60, 240, 46, 4, TH.menu_bg);
    spr.drawRoundRect(40, 60, 240, 46, 4, TH.menu_border);
    spr.setTextDatum(MC_DATUM);
    spr.setTextColor(TH.menu_hdr, TH.menu_bg);
    spr.drawString(statusLines[0], 160, 73, FONT_SMALL);
    spr.setTextColor(TH.menu_item, TH.menu_bg);
    spr.drawString(statusLines[1], 160, 92, FONT_SMALL);
  }
  spr.pushSprite(0, 0);
}

void onlineRotate(uint16_t cmd, int16_t enc)
{
  if(cmd == CMD_DXCLUSTER) listScroll(dxSel, dxTop, dxCount, enc);
  else if(cmd == CMD_APRS) listScroll(aprsSel, aprsTop, aprsCount, enc);
  else if(cmd == CMD_ONAIR && onAirCount) listScroll(onAirSel, onAirTop, onAirCount + 1, enc);
  else if(cmd == CMD_SATS) listScroll(satSel, satTop, satPassCount, enc);
  else if(cmd == CMD_SPECTRUM) specRotate(enc);
  else if(cmd == CMD_RF24)
  {
    if(rf24.bleView) listScroll(rf24.sel, rf24.top, rf24.bleCount, enc);
    else if(rf24.apCount) rf24.sel = constrain(rf24.sel + enc, 0, rf24.apCount - 1);
  }
  else if(cmd == CMD_GAME && enc)
  {
    if(game.running) gameJump();
    else gameReset();
  }
}

// Click: action (tune / refresh); short press (hold ~0.5 s): leave the screen
bool onlineClick(uint16_t cmd, bool shortPress)
{
  if(shortPress)
  {
    currentCmd = CMD_NONE;
    return true;
  }

  switch(cmd)
  {
    case CMD_DXCLUSTER:
      if(dxCount && dxSel < dxCount)
      {
        dxTune(dxSpots[dxSel]);
        currentCmd = CMD_NONE;
      }
      else currentCmd = CMD_NONE;
      break;
    case CMD_WEATHER:
      weatherFetch();
      break;
    case CMD_PROPAG:
      solarFetch();
      break;
    case CMD_GAME:
      if(game.running) gameJump();
      else gameReset();
      break;
    case CMD_SPECTRUM:
      if(spec.active) spec.focus = (spec.focus + 1) % SPEC_FOCUS_COUNT;
      break;
    case CMD_RF24:
      rf24.bleView = !rf24.bleView;
      rf24.sel = rf24.top = 0;
      if(rf24.bleView) rf24.bleLast = 0;
      break;
    case CMD_SATS:
      if(!satCount || (clockAvailable() && unixNow() - satTleTime > 6UL * 3600UL)) satDownload();
      satComputed = 0; // Recompute on the next tick
      break;
    case CMD_ONAIR:
      if(!onAirCount) onAirBuild();
      else if(onAirSel == 0) onAirMeasure();
      else
      {
        const OnAirItem &it = onAir[onAirSel - 1];
        if(setVfoFrequency(vfoIdx, it.freq * 1000UL, AM))
        {
          char msg[40];
          snprintf(msg, sizeof(msg), "%u kHz %s", it.freq, it.name);
          statusShow("No ar agora", msg);
          currentCmd = CMD_NONE;
        }
        else statusShow("No ar agora", "Fora das bandas");
      }
      break;
    default:
      currentCmd = CMD_NONE;
      break;
  }
  return true;
}
