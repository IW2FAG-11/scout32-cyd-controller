/*
  Scout32 CYD Remote Controller - v2
  Controller touch per rover Scout32 su Cheap Yellow Display (ESP32-2432S028R)

  Novità rispetto alla v1:
   - Grafica in stile pagina web "Pilot Scout-32" (pulsanti viola sfumati, slider)
   - Pagina SETUP con: Speed, Left Trim, Right Trim, Lights, Quality,
     Resolution, Rotate Cam (0/180 gradi)
   - Impostazioni salvate in memoria (NVS) e re-inviate al rover a ogni
     (ri)connessione: i trim non si perdono quando il rover si riavvia
   - Comandi movimento con codici corretti del rover:
       1=avanti 2=indietro 3=sinistra 4=destra 5=stop
     (trascinando il dito da Forward a Left/Right il rover fa una curva)
   - Heartbeat: il comando premuto viene ripetuto ogni 1 s, lo stop ogni 3 s
     (come fa la pagina web), così il failsafe del rover non interviene
   - Risoluzione video adattata automaticamente all'area video
   - Indicatore del segnale WiFi (tacche + dBm) nella barra in alto, accanto
     al nome: serve per capire fino a che distanza il rover resta controllabile
*/

#include <WiFi.h>
#include <HTTPClient.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <JPEGDEC.h>
#include <Preferences.h>

// ===================== CONFIGURAZIONE =====================

// Wi-Fi dello Scout32
const char* ssid     = "Scout32";
const char* password = "";
const char* ROVER    = "http://192.168.4.1";

// Pin CYD (touch su bus SPI separato)
#define CYD_BACKLIGHT_PIN 21
#define XPT_CS    33
#define XPT_IRQ   36
#define XPT_MOSI  32
#define XPT_MISO  39
#define XPT_CLK   25

// Orientamento: 0 = verticale (come la pagina web sul telefono).
// Al boot il monitor seriale stampa la risoluzione: deve essere 240x320.
#define SCREEN_ROTATION 0

// Calibrazione touch (stessi valori della v1)
const int TS_MINX = 200, TS_MAXX = 3700;
const int TS_MINY = 240, TS_MAXY = 3800;
const bool TOUCH_SWAP_XY = false;  // scambia assi se il touch è "ruotato"
const bool TOUCH_INV_X   = false;  // inverte asse X
const bool TOUCH_INV_Y   = false;  // inverte asse Y
#define DEBUG_TOUCH false          // true = stampa coordinate e disegna un punto

// Correzione contrasto sul video (come v1)
#define USE_CONTRAST_FIX true

// ===================== LAYOUT (240x320) =====================
const int SCR_W = 240, SCR_H = 320;
const int HEADER_H = 24;
const int VID_X = 0, VID_Y = HEADER_H, VID_W = 240, VID_H = 176;
const int MAX_JPEG = 60000;

// Codici comando del rover
enum { CMD_FWD = 1, CMD_BACK = 2, CMD_LEFT = 3, CMD_RIGHT = 4, CMD_STOP = 5 };

struct UiButton { int x, y, w, h; const char* label; };

// Pagina guida (stessa disposizione della pagina web)
UiButton bFwd   = {4,   204, 74, 55,  "Forward"};
UiButton bBack  = {4,   263, 74, 55,  "Backward"};
UiButton bLeft  = {83,  204, 74, 114, "Left"};
UiButton bRight = {162, 204, 74, 114, "Right"};
UiButton bSetup = {182, 2,   54, 20,  "Setup"};

// Pagina setup
struct Slider {
  const char* label;
  const char* var;   // nome variabile per /control?var=
  int minV, maxV, def;
  int val, sentVal;
};

Slider sliders[] = {
  {"Speed",      "speed",     0,    8,   8,  0, 0},
  {"Left Trim",  "ltrim",     -192, 192, 0,  0, 0},
  {"Right Trim", "rtrim",     -192, 192, 0,  0, 0},
  {"Lights",     "flash",     0,    255, 10, 0, 0},
  {"Quality",    "quality",   10,   63,  10, 0, 0},
  {"Resolution", "framesize", 0,    6,   3,  0, 0},  // 3 = HQVGA 240x176, riempie l'area video
};
const int NUM_SLIDERS = sizeof(sliders) / sizeof(sliders[0]);
const int ROW_H = 34;
const int TRACK_X = 84, TRACK_W = 150;

const int ROT_ROW_Y = HEADER_H + 2 + NUM_SLIDERS * ROW_H;   // 230
UiButton bRotate = {TRACK_X, ROT_ROW_Y + 4, TRACK_W, 28, "Rotate Cam"};
UiButton bDone   = {4, 272, 232, 42, "Guida"};

// ===================== OGGETTI / STATO =====================
TFT_eSPI tft = TFT_eSPI();
SPIClass touchSpi = SPIClass(VSPI);
XPT2046_Touchscreen ts(XPT_CS, XPT_IRQ);
JPEGDEC jpeg;
Preferences prefs;

uint16_t C_BG, C_TEXT, C_LABEL, C_PURPLE, C_SHADOW, C_TRACK, C_TRACKLINE;

enum Page { PAGE_DRIVE, PAGE_SETUP };
Page page = PAGE_DRIVE;

uint8_t* jpegBuf = nullptr;
bool rotate180 = false;
int frameW = 0, frameH = 0, drawOffX = 0, drawOffY = 0;

int currentCmd = CMD_STOP;
unsigned long lastCmdSend = 0;
int pressedBtn = -1;          // 0=fwd 1=back 2=left 3=right
bool wasTouched = false;
int activeSlider = -1;
bool wasConnected = false;

// ===================== UTILITY GRAFICHE =====================
inline uint16_t adjustContrast(uint16_t color) {
  uint8_t r = (color >> 11) & 0x1F;
  uint8_t g = (color >> 5) & 0x3F;
  uint8_t b = color & 0x1F;
  r = (r > 4) ? (r * 26 / 31) : 0;
  g = (g > 8) ? (g * 52 / 63) : 0;
  b = (b > 4) ? (b * 26 / 31) : 0;
  return (r << 11) | (g << 5) | b;
}

uint16_t mix565(uint8_t r1, uint8_t g1, uint8_t b1,
                uint8_t r2, uint8_t g2, uint8_t b2, float t, bool dark) {
  float r = r1 + (r2 - r1) * t;
  float g = g1 + (g2 - g1) * t;
  float b = b1 + (b2 - b1) * t;
  if (dark) { r *= 0.7f; g *= 0.7f; b *= 0.7f; }
  return tft.color565((uint8_t)r, (uint8_t)g, (uint8_t)b);
}

// Pulsante viola con sfumatura, angoli arrotondati e ombra (come il CSS originale)
void drawGradButton(const UiButton& b, bool pressed, uint8_t font = 2) {
  const int rad = 8;
  tft.fillRoundRect(b.x, b.y + 2, b.w, b.h, rad, C_SHADOW);
  for (int i = 0; i < b.h; i++) {
    float t = (float)i / (b.h - 1);
    uint16_t c;
    if (t < 0.5f) c = mix565(0x85, 0x6f, 0xa5, 0x73, 0x4c, 0xa7, t * 2, pressed);
    else          c = mix565(0x67, 0x3b, 0xa5, 0x7f, 0x63, 0xa5, (t - 0.5f) * 2, pressed);
    int dy = 0;
    if (i < rad) dy = rad - i;
    else if (i > b.h - 1 - rad) dy = i - (b.h - 1 - rad);
    int inset = dy > 0 ? rad - (int)sqrtf((float)(rad * rad - dy * dy)) : 0;
    tft.drawFastHLine(b.x + inset, b.y + i, b.w - 2 * inset, c);
  }
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_WHITE);
  tft.drawString(b.label, b.x + b.w / 2, b.y + b.h / 2, font);
}

void drawHeader(const char* right) {
  tft.fillRect(0, 0, SCR_W, HEADER_H, C_BG);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_PURPLE);
  tft.drawString("Pilot", 6, 4, 2);
  tft.drawString("Pilot", 7, 4, 2);           // finto grassetto
  tft.setTextColor(C_TEXT);
  tft.drawString("Scout32-32", 46, 4, 2);
  tft.drawString("Scout32-32", 47, 4, 2);
  if (right) {
    tft.setTextColor(C_LABEL);
    tft.drawString(right, 130, 4, 2);
  }
}

bool inBtn(const UiButton& b, int x, int y) {
  return x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h;
}

// ===================== INDICATORE SEGNALE WIFI =====================
// Mostra 4 tacche + valore in dBm nella barra in alto. E' il segnale del
// Scout32 visto dal CYD (WiFi.RSSI()). Il valore e' mediato per non ballare.
//   >= -55 dBm : 4 tacche (ottimo)      >= -65 : 3 (buono)
//   >= -75     : 2 (video a scatti)     >= -85 : 1 (al limite)
const int SIG_X_DRIVE = 134;   // posizione nella pagina guida (prima del tasto Setup)
const int SIG_X_SETUP = 190;   // posizione nella pagina setup (dopo la scritta "Setup")
const int SIG_W = 44;

float rssiAvg = 0;
int lastShownRssi = 1;         // valore impossibile: forza il primo disegno
unsigned long lastRssiUpdate = 0;

int rssiToBars(int rssi) {
  if (rssi >= -55) return 4;
  if (rssi >= -65) return 3;
  if (rssi >= -75) return 2;
  if (rssi >= -85) return 1;
  return 0;
}

void drawSignal() {
  const int x0 = (page == PAGE_DRIVE) ? SIG_X_DRIVE : SIG_X_SETUP;
  bool conn = WiFi.status() == WL_CONNECTED;
  int rssi = (int)lroundf(rssiAvg);
  int bars = conn ? rssiToBars(rssi) : 0;

  uint16_t col = (bars >= 3) ? tft.color565(0, 160, 0)
               : (bars == 2) ? tft.color565(240, 150, 0)
                             : tft.color565(210, 0, 0);
  uint16_t off = tft.color565(200, 200, 200);

  tft.fillRect(x0, 0, SIG_W, HEADER_H, C_BG);
  for (int i = 0; i < 4; i++) {
    int h = 4 + i * 3;                                   // 4,7,10,13 px
    tft.fillRect(x0 + i * 5, 19 - h, 3, h, i < bars ? col : off);
  }
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_TEXT, C_BG);
  tft.drawString(conn ? String(rssi) : String("--"), x0 + 21, 8, 1);
}

void updateSignal(bool force = false) {
  if (!force && millis() - lastRssiUpdate < 500) return;
  lastRssiUpdate = millis();
  int shown = 0;
  if (WiFi.status() == WL_CONNECTED) {
    int r = WiFi.RSSI();
    rssiAvg = (rssiAvg == 0) ? r : rssiAvg * 0.7f + r * 0.3f;
    shown = (int)lroundf(rssiAvg);
  } else {
    rssiAvg = 0;
  }
  if (force || shown != lastShownRssi) {
    lastShownRssi = shown;
    drawSignal();
  }
}

// ===================== RETE =====================
bool roverGet(const String& path, int timeoutMs = 400) {
  if (WiFi.status() != WL_CONNECTED) return false;
  HTTPClient http;
  http.setConnectTimeout(timeoutMs);
  http.setTimeout(timeoutMs);
  http.begin(String(ROVER) + path);
  int code = http.GET();
  http.end();
  return code == 200;
}

void sendVar(const char* var, int val) {
  roverGet(String("/control?var=") + var + "&val=" + val);
}

void sendCmd(int cmd) {
  sendVar("car", cmd);
  currentCmd = cmd;
  lastCmdSend = millis();
}

void applyAllSettings() {
  for (int i = 0; i < NUM_SLIDERS; i++) {
    sendVar(sliders[i].var, sliders[i].val);
    sliders[i].sentVal = sliders[i].val;
  }
}

// ===================== VIDEO =====================
int JPEGDraw(JPEGDRAW* p) {
  int n = p->iWidth * p->iHeight;
#if USE_CONTRAST_FIX
  for (int i = 0; i < n; i++) p->pPixels[i] = adjustContrast(p->pPixels[i]);
#endif
  int x = p->x, y = p->y;
  if (rotate180) {
    // Rotazione 180°: inverto l'ordine dei pixel del blocco e lo specchio di posizione
    for (int i = 0, j = n - 1; i < j; i++, j--) {
      uint16_t t = p->pPixels[i]; p->pPixels[i] = p->pPixels[j]; p->pPixels[j] = t;
    }
    x = frameW - p->x - p->iWidth;
    y = frameH - p->y - p->iHeight;
  }
  tft.pushImage(drawOffX + x, drawOffY + y, p->iWidth, p->iHeight, p->pPixels);
  return 1;
}

void drawJpeg(uint8_t* buf, int len) {
  if (!jpeg.openRAM(buf, len, JPEGDraw)) return;

  int w = jpeg.getWidth(), h = jpeg.getHeight();
  int opt = 0, sw = w, sh = h;
  if (sw > VID_W || sh > VID_H) { opt = JPEG_SCALE_HALF;    sw = w / 2; sh = h / 2; }
  if (sw > VID_W || sh > VID_H) { opt = JPEG_SCALE_QUARTER; sw = w / 4; sh = h / 4; }

  if (sw != frameW || sh != frameH) {        // cambio risoluzione: pulisco l'area
    tft.fillRect(VID_X, VID_Y, VID_W, VID_H, TFT_BLACK);
  }
  frameW = sw; frameH = sh;
  drawOffX = VID_X + (VID_W - sw) / 2;
  drawOffY = VID_Y + (VID_H - sh) / 2;

  tft.setViewport(VID_X, VID_Y, VID_W, VID_H, false);  // ritaglio sull'area video
  jpeg.decode(0, 0, opt);
  tft.resetViewport();
  jpeg.close();
}

void fetchAndDrawFrame() {
  if (WiFi.status() != WL_CONNECTED || !jpegBuf) return;
  HTTPClient http;
  http.setConnectTimeout(800);
  http.setTimeout(800);
  http.begin(String(ROVER) + "/capture");
  if (http.GET() == 200) {
    int len = http.getSize();
    if (len > 0 && len < MAX_JPEG) {
      WiFiClient* s = http.getStreamPtr();
      int got = s->readBytes(jpegBuf, len);
      if (got == len) drawJpeg(jpegBuf, len);
    }
  }
  http.end();
}

// ===================== PAGINA GUIDA =====================
const UiButton* driveBtns[4] = {&bFwd, &bBack, &bLeft, &bRight};
const int driveCmds[4] = {CMD_FWD, CMD_BACK, CMD_LEFT, CMD_RIGHT};

void drawDrivePage() {
  tft.fillScreen(C_BG);
  drawHeader(nullptr);
  updateSignal(true);
  drawGradButton(bSetup, false, 1);
  tft.fillRect(VID_X, VID_Y, VID_W, VID_H, TFT_BLACK);
  frameW = frameH = 0;
  for (int i = 0; i < 4; i++) drawGradButton(*driveBtns[i], false);
}

// ===================== PAGINA SETUP =====================
int sliderRowY(int i) { return HEADER_H + 2 + i * ROW_H; }

int thumbX(const Slider& s) {
  return TRACK_X + 12 + (long)(s.val - s.minV) * (TRACK_W - 24) / (s.maxV - s.minV);
}

void drawSlider(int i) {
  Slider& s = sliders[i];
  int y = sliderRowY(i);
  tft.fillRect(0, y, SCR_W, ROW_H, C_BG);

  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_LABEL, C_BG);
  tft.drawString(s.label, 6, y + 3, 2);
  tft.setTextColor(C_TEXT, C_BG);
  tft.drawString(String(s.val), 6, y + 21, 1);

  tft.fillRect(TRACK_X, y + 5, TRACK_W, 24, C_TRACK);
  tft.fillRect(TRACK_X + 4, y + 15, TRACK_W - 8, 4, C_TRACKLINE);
  tft.fillCircle(thumbX(s), y + 17, 12, C_PURPLE);
}

void drawRotateRow() {
  int y = ROT_ROW_Y;
  tft.fillRect(0, y, TRACK_X - 2, 40, C_BG);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_LABEL, C_BG);
  tft.drawString("Rotation", 6, y + 7, 2);
  tft.setTextColor(C_TEXT, C_BG);
  tft.drawString(rotate180 ? "180 deg" : "0 deg", 6, y + 25, 1);
  drawGradButton(bRotate, false);
}

void drawSetupPage() {
  tft.fillScreen(C_BG);
  drawHeader("Setup");
  updateSignal(true);
  for (int i = 0; i < NUM_SLIDERS; i++) drawSlider(i);
  drawRotateRow();
  drawGradButton(bDone, false, 4);
}

void saveSlider(int i) {
  prefs.putInt(sliders[i].var, sliders[i].val);
}

// ===================== TOUCH =====================
bool readTouch(int& x, int& y) {
  if (!(ts.tirqTouched() && ts.touched())) return false;
  TS_Point p = ts.getPoint();
  int rx = p.x, ry = p.y;
  if (TOUCH_SWAP_XY) { int t = rx; rx = ry; ry = t; }
  x = map(rx, TS_MINX, TS_MAXX, 0, SCR_W);
  y = map(ry, TS_MINY, TS_MAXY, 0, SCR_H);
  if (TOUCH_INV_X) x = SCR_W - x;
  if (TOUCH_INV_Y) y = SCR_H - y;
  x = constrain(x, 0, SCR_W - 1);
  y = constrain(y, 0, SCR_H - 1);
#if DEBUG_TOUCH
  Serial.printf("raw %d,%d -> %d,%d\n", p.x, p.y, x, y);
  tft.fillCircle(x, y, 2, TFT_RED);
#endif
  return true;
}

void handleDriveTouch() {
  int x, y;
  bool touched = readTouch(x, y);
  bool newPress = touched && !wasTouched;
  wasTouched = touched;

  if (newPress && inBtn(bSetup, x, y)) {
    sendCmd(CMD_STOP);
    pressedBtn = -1;
    page = PAGE_SETUP;
    drawSetupPage();
    return;
  }

  int idx = -1;
  if (touched) {
    for (int i = 0; i < 4; i++) if (inBtn(*driveBtns[i], x, y)) { idx = i; break; }
  }
  if (idx != pressedBtn) {
    if (pressedBtn >= 0) drawGradButton(*driveBtns[pressedBtn], false);
    if (idx >= 0)        drawGradButton(*driveBtns[idx], true);
    pressedBtn = idx;
  }

  int cmd = (idx >= 0) ? driveCmds[idx] : CMD_STOP;
  unsigned long since = millis() - lastCmdSend;
  if (cmd != currentCmd ||
      (cmd != CMD_STOP && since > 1000) ||
      (cmd == CMD_STOP && since > 3000)) {
    sendCmd(cmd);
  }
}

void handleSetupTouch() {
  int x, y;
  bool touched = readTouch(x, y);
  bool newPress = touched && !wasTouched;
  wasTouched = touched;

  if (newPress) {
    activeSlider = -1;
    for (int i = 0; i < NUM_SLIDERS; i++) {
      int ry = sliderRowY(i);
      if (y >= ry && y < ry + ROW_H && x >= TRACK_X - 10) { activeSlider = i; break; }
    }
    if (activeSlider < 0 && inBtn(bRotate, x, y)) {
      drawGradButton(bRotate, true);
      rotate180 = !rotate180;
      prefs.putBool("rot180", rotate180);
      delay(120);
      drawRotateRow();
    } else if (activeSlider < 0 && inBtn(bDone, x, y)) {
      drawGradButton(bDone, true, 4);
      delay(120);
      page = PAGE_DRIVE;
      drawDrivePage();
      return;
    }
  }

  if (touched && activeSlider >= 0) {
    Slider& s = sliders[activeSlider];
    int v = map(x, TRACK_X + 12, TRACK_X + TRACK_W - 12, s.minV, s.maxV);
    v = constrain(v, s.minV, s.maxV);
    if (v != s.val) { s.val = v; drawSlider(activeSlider); }
  }

  if (!touched && activeSlider >= 0) {          // rilascio: invio e salvo
    Slider& s = sliders[activeSlider];
    if (s.val != s.sentVal) {
      sendVar(s.var, s.val);
      s.sentVal = s.val;
      saveSlider(activeSlider);
    }
    activeSlider = -1;
  }

  // Heartbeat di stop mentre si è nel setup
  if (millis() - lastCmdSend > 3000) sendCmd(CMD_STOP);
}

// ===================== CONNESSIONE =====================
void showConnecting() {
  tft.fillRect(VID_X, VID_Y, VID_W, VID_H, TFT_BLACK);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Connessione a Scout32...", VID_X + VID_W / 2, VID_Y + VID_H / 2, 2);
}

void checkWifi() {
  bool conn = WiFi.status() == WL_CONNECTED;
  if (conn && !wasConnected) {
    wasConnected = true;
    applyAllSettings();
    if (page == PAGE_DRIVE) {
      tft.fillRect(VID_X, VID_Y, VID_W, VID_H, TFT_BLACK);
      frameW = frameH = 0;
    }
  } else if (!conn && wasConnected) {
    wasConnected = false;
    if (page == PAGE_DRIVE) showConnecting();
  }
}

// ===================== SETUP / LOOP =====================
void setup() {
  Serial.begin(115200);

  pinMode(CYD_BACKLIGHT_PIN, OUTPUT);
  digitalWrite(CYD_BACKLIGHT_PIN, HIGH);

  tft.init();
  ledcSetup(0, 5000, 8);
  ledcAttachPin(CYD_BACKLIGHT_PIN, 0);
  ledcWrite(0, 100);      // molto scuro: se non vedi differenza, il pin è sbagliato
  tft.writecommand(0x26);   // GAMSET
  tft.writedata(0x04);      // 0x04 = gamma 2.5 (più contrasto)
  tft.setRotation(SCREEN_ROTATION);
  tft.invertDisplay(true);
  tft.setSwapBytes(true);
  Serial.printf("Display: %dx%d (atteso 240x320)\n", tft.width(), tft.height());

  C_BG        = TFT_WHITE;
  C_TEXT      = TFT_BLACK;
  C_LABEL     = tft.color565(0x80, 0x70, 0xA0);
  C_PURPLE    = tft.color565(0x73, 0x4C, 0xA7);
  C_SHADOW    = tft.color565(0x15, 0x05, 0x2D);
  C_TRACK     = tft.color565(0x36, 0x36, 0x36);
  C_TRACKLINE = tft.color565(0xEF, 0xEF, 0xEF);

  touchSpi.begin(XPT_CLK, XPT_MISO, XPT_MOSI, XPT_CS);
  ts.begin(touchSpi);
  ts.setRotation(0);

  prefs.begin("Scout32", false);
  for (int i = 0; i < NUM_SLIDERS; i++) {
    sliders[i].val = prefs.getInt(sliders[i].var, sliders[i].def);
    sliders[i].sentVal = sliders[i].val;
  }
  rotate180 = prefs.getBool("rot180", false);

  jpegBuf = (uint8_t*)malloc(MAX_JPEG);
  if (!jpegBuf) Serial.println("Memoria insufficiente per il buffer JPEG");

  drawDrivePage();
  showConnecting();

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, password);
}

void loop() {
  checkWifi();
  updateSignal();

  if (page == PAGE_DRIVE) {
    handleDriveTouch();
    if (page == PAGE_DRIVE && wasConnected) {
      fetchAndDrawFrame();
      handleDriveTouch();        // seconda lettura: risposta più pronta ai comandi
    }
  } else {
    handleSetupTouch();
  }
}
