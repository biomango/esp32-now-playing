// NowPlaying: muestra en la pantalla CO5300 (Waveshare ESP32-S3-AMOLED-1.75)
// la cancion que suena en el PC (portada 234x234 giratoria a pantalla completa,
// titulo, artista y controles tactiles) o la cuota de Antigravity / Gemini + AI activo.
// Soporta conexion por USB serie y por Wi-Fi TCP (descubrimiento automatico por UDP).
//
// Arduino IDE: Placa ESP32S3 Dev Module, USB Mode: Hardware CDC and JTAG,
// "USB CDC On Boot: Enabled", PSRAM: OPI.
// Librerias: "GFX Library for Arduino", U8g2, XPowersLib, SensorLib.
//
// Protocolo (PC -> ESP32, mismo formato por USB y Wi-Fi TCP):
//   0xAA 0x55 | tipo (1 byte) | largo uint32 LE | payload
//   tipo 1: texto UTF-8 "titulo\nartista"
//   tipo 3: borrar portada (no hay caratula)
//   tipo 4: uso de cuota IA, UTF-8, linea opcional "@ACTIVE|n|texto" + "etiqueta|pct|reset"
//   tipo 5: estado de musica, 1 byte: 1 = suena, 0 = no suena
//   tipo 6: franja de portada: uint16 y, uint16 h, ART * h * 2 bytes RGB565 LE
//   tipo 7: ping (len 0)
//   tipo 8: guardar Wi-Fi: UTF-8 "ssid\npassword" (se guarda en NVS y conecta)
//
// Protocolo ESP32 -> PC (1 byte):
//   0x06: ACK
//   0x11: Anterior (Previous)
//   0x12: Reproducir / Pausar (Play/Pause)
//   0x13: Siguiente (Next)
#include <math.h>
#include <Arduino_GFX_Library.h>
#include <U8g2lib.h>  // solo se usan las fuentes u8g2_font_*
#include <Wire.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <Preferences.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>
#include "pin_config.h"

#define ART 200
#define ART_CENTER 100
#define CENTER 233
#define RADIUS 231
#define BAND_Y0 248
#define BAND_Y1 430

// Banner de texto anti-aliased (enviado por PC como 4-bit alpha, 380x74 = 14 KB)
#define TEXT_W 380
#define TEXT_H 74
#define TEXT_X0 ((LCD_WIDTH - TEXT_W) / 2)
#define TEXT_Y0 260
#define TEXT_SPLIT 42  // filas 0..41 titulo (blanco), 42..73 artista (plata)

// Botones tactiles de control de reproduccion
#define BTN_PREV_X 136
#define BTN_PLAY_X 233
#define BTN_NEXT_X 330
#define BTN_MUSIC_Y 382
#define BTN_IDLE_Y  412

#define CMD_PREV 0x11
#define CMD_PLAY 0x12
#define CMD_NEXT 0x13

#define TCP_PORT 5678
#define UDP_PORT 5679

Arduino_DataBus *bus = new Arduino_ESP32QSPI(
  LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_CO5300 *panel = new Arduino_CO5300(
  bus, LCD_RESET, LCD_ROTATION, LCD_WIDTH, LCD_HEIGHT, 6, 0, 0, 0);

// Doble framebuffer en PSRAM: mientras Core 0 envia uno por QSPI DMA,
// Core 1 ya renderiza el siguiente frame en el otro (~40 FPS).
Arduino_Canvas *gfx0 = new Arduino_Canvas(LCD_WIDTH, LCD_HEIGHT, panel);
Arduino_Canvas *gfx1 = new Arduino_Canvas(LCD_WIDTH, LCD_HEIGHT, panel);
Arduino_Canvas *gfx = gfx0;

// Tactil: auto-detecta CST820 (0x15) o CST9217 (0x5A) directo por Wire (sin SensorLib)
static uint8_t gTouchAddr = 0;
static bool cst820Inited = false;
static int16_t lastTapX = -1, lastTapY = -1;
static uint32_t tapRingUntil = 0;

// Wi-Fi TCP + descubrimiento UDP
static WiFiServer tcpServer(TCP_PORT);
static WiFiClient wifiClient;
static WiFiUDP udp;
static bool wifiConfigured = false;
static bool wifiWasConnected = false;
static uint32_t lastBeaconMs = 0;
static Stream *activeLink = &Serial;

// artBuf (200x200 = 80 KB) y textAlpha (14 KB) en SRAM interna
static uint16_t *artBuf = nullptr;
static uint8_t textAlpha[(TEXT_W * TEXT_H) / 2];
static bool hasTextImg = false;
static uint16_t lineBuf[LCD_WIDTH];
static uint16_t vidSrcRow[ART];
static int16_t circleX0[LCD_HEIGHT], circleX1[LCD_HEIGHT];
static uint8_t scaleMap[LCD_WIDTH];
static bool hasArt = false;
static bool playing = false;
static String curTitle, curArtist;
static String fitTitle, fitArtist;
static int titleX = 36, artistX = 36;
static String usageTxt;  // ultimo informe de cuota recibido
static float angleDeg = 0.0f;
static uint32_t lastRotMs = 0;

// Modo de visualizacion: 0 = portada CD giratoria, 1 = video/GIF en bucle (PSRAM)
#define MAX_VID_FRAMES 48
static uint8_t displayMode = 0;
static uint16_t *vidBuf = nullptr;
static uint16_t vidTotalFrames = 0;
static uint16_t vidLoadedFrames = 0;
static uint16_t vidFps = 12;
static uint16_t vidCurFrame = 0;
static uint32_t lastVidMs = 0;

// Feedback visual al tocar un boton (0=ninguno, 1=prev, 2=play, 3=next)
static uint8_t activeBtn = 0;
static uint32_t activeBtnUntil = 0;

// Pipeline de flush asincrono en Core 0
static SemaphoreHandle_t semFlushStart = nullptr;
static SemaphoreHandle_t semFlushDone = nullptr;
static Arduino_Canvas *volatile flushTarget = nullptr;
static bool flushInFlight = false;

static void flushWorker(void *) {
  for (;;) {
    xSemaphoreTake(semFlushStart, portMAX_DELAY);
    if (flushTarget) flushTarget->flush();
    xSemaphoreGive(semFlushDone);
    vTaskDelay(1);  // cede Core 0 a IDLE0 para que nunca salte el Task Watchdog (TWDT)
  }
}

static void waitFlush() {
  if (flushInFlight) {
    xSemaphoreTake(semFlushDone, portMAX_DELAY);
    flushInFlight = false;
  }
}

static void submitFlush(Arduino_Canvas *c) {
  if (semFlushStart && semFlushDone) {
    waitFlush();
    flushTarget = c;
    flushInFlight = true;
    xSemaphoreGive(semFlushStart);
  } else {
    c->flush();
  }
}

static inline uint16_t blendTo(uint16_t bg, uint8_t a, uint32_t tr, uint32_t tg, uint32_t tb) {
  if (a == 0) return bg;
  if (a >= 15) return (uint16_t)((tr << 11) | (tg << 5) | tb);
  uint32_t r = (bg >> 11) & 31;
  uint32_t g = (bg >> 5) & 63;
  uint32_t b = bg & 31;
  r += ((tr - r) * a) >> 4;
  g += ((tg - g) * a) >> 4;
  b += ((tb - b) * a) >> 4;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

static inline void blendTextRow(int y, int x0, int x1) {
  if (!hasTextImg || y < TEXT_Y0 || y >= TEXT_Y0 + TEXT_H) return;
  int ty = y - TEXT_Y0;
  const uint8_t *arow = textAlpha + ty * (TEXT_W / 2);
  bool isTitle = (ty < TEXT_SPLIT);
  uint32_t tr = isTitle ? 31 : 25;
  uint32_t tg = isTitle ? 63 : 50;
  uint32_t tb = isTitle ? 31 : 25;
  int sx0 = max(x0, TEXT_X0);
  int sx1 = min(x1, TEXT_X0 + TEXT_W - 1);
  for (int sx = sx0; sx <= sx1; sx++) {
    int tx = sx - TEXT_X0;
    uint8_t packed = arow[tx >> 1];
    uint8_t a = (tx & 1) ? (packed & 0x0F) : (packed >> 4);
    if (a) lineBuf[sx] = blendTo(lineBuf[sx], a, tr, tg, tb);
  }
}

// Rotacion en SRAM interna + mezcla anti-aliased del banner de texto -> burst memcpy a PSRAM
static void renderRotated(uint16_t *fb, int32_t ca, int32_t sa) {
  const int32_t cFixed = (ART_CENTER << 16) + 32768;
  const uint16_t *src = artBuf;
  for (int y = 0; y < LCD_HEIGHT; y++) {
    int x0 = circleX0[y];
    int x1 = circleX1[y];
    if (x0 > x1) continue;
    int dy = y - CENTER;
    int dx0 = x0 - CENTER;
    int32_t u = cFixed + dx0 * ca - dy * sa;
    int32_t v = cFixed + dx0 * sa + dy * ca;
    uint16_t *dst = lineBuf + x0;
    int count = x1 - x0 + 1;
    if (y >= BAND_Y0 && y < BAND_Y1) {
      for (int i = 0; i < count; i++) {
        uint16_t px = src[(v >> 16) * ART + (u >> 16)];
        dst[i] = (px >> 2) & 0x39E7;
        u += ca;
        v += sa;
      }
      blendTextRow(y, x0, x1);
    } else {
      for (int i = 0; i < count; i++) {
        dst[i] = src[(v >> 16) * ART + (u >> 16)];
        u += ca;
        v += sa;
      }
    }
    memcpy(fb + y * LCD_WIDTH + x0, dst, count * sizeof(uint16_t));
  }
}

// Dibuja un frame 200x200 del video en bucle escalado al circulo 466x466
static void renderVideoScaled(uint16_t *fb, const uint16_t *frame) {
  int lastSy = -1;
  for (int y = 0; y < LCD_HEIGHT; y++) {
    int x0 = circleX0[y];
    int x1 = circleX1[y];
    if (x0 > x1) continue;
    int sy = scaleMap[y];
    if (sy != lastSy) {
      memcpy(vidSrcRow, frame + sy * ART, ART * sizeof(uint16_t));
      lastSy = sy;
    }
    uint16_t *dst = lineBuf + x0;
    int count = x1 - x0 + 1;
    if (y >= BAND_Y0 && y < BAND_Y1) {
      for (int i = 0; i < count; i++) {
        uint16_t px = vidSrcRow[scaleMap[x0 + i]];
        dst[i] = (px >> 2) & 0x39E7;
      }
      blendTextRow(y, x0, x1);
    } else {
      for (int i = 0; i < count; i++) {
        dst[i] = vidSrcRow[scaleMap[x0 + i]];
      }
    }
    memcpy(fb + y * LCD_WIDTH + x0, dst, count * sizeof(uint16_t));
  }
}

// Lee exactamente n bytes de s (con timeout); false si se corta.
static bool readN(Stream *s, uint8_t *dst, size_t n) {
  uint32_t t0 = millis();
  while (n) {
    int a = s->available();
    if (a <= 0) {
      if (millis() - t0 > 3000) return false;
      delay(1);
      continue;
    }
    size_t got = s->readBytes(dst, min((size_t)a, n));
    dst += got; n -= got; t0 = millis();
  }
  return true;
}

// Trunca una cadena UTF-8 para que no supere maxW pixeles.
static String fitText(const String &s, int maxW) {
  int16_t x1, y1; uint16_t w, h;
  gfx->getTextBounds(s.c_str(), 0, 0, &x1, &y1, &w, &h);
  if ((int)w <= maxW) return s;
  int len = s.length();
  while (len > 0) {
    len--;
    while (len > 0 && ((uint8_t)s[len] & 0xC0) == 0x80) len--;
    String cand = s.substring(0, len) + "...";
    gfx->getTextBounds(cand.c_str(), 0, 0, &x1, &y1, &w, &h);
    if ((int)w <= maxW) return cand;
  }
  return "";
}

static void cacheMusicText() {
  int16_t x1, y1; uint16_t w, h;
  gfx->setFont(u8g2_font_wqy16_t_gb2312);
  gfx->setTextSize(1);
  fitTitle = fitText(curTitle, 380);
  gfx->getTextBounds(fitTitle.c_str(), 0, 0, &x1, &y1, &w, &h);
  titleX = max(36, (LCD_WIDTH - (int)w) / 2);

  fitArtist = fitText(curArtist, 360);
  gfx->getTextBounds(fitArtist.c_str(), 0, 0, &x1, &y1, &w, &h);
  artistX = max(36, (LCD_WIDTH - (int)w) / 2);
}

static void drawCentered(const String &s, int y, uint16_t color, int maxW = 360) {
  String t = fitText(s, maxW);
  int16_t x1, y1; uint16_t w, h;
  gfx->setTextColor(color);
  gfx->getTextBounds(t.c_str(), 0, 0, &x1, &y1, &w, &h);
  int x = (LCD_WIDTH - (int)w) / 2;
  if (x < 36) x = 36;
  gfx->setCursor(x, y);
  gfx->print(t);
}

static void drawControls(int cy, bool isPlaying) {
  uint8_t hi = (millis() < activeBtnUntil) ? activeBtn : 0;
  uint16_t cPrev = (hi == 1) ? 0x07FF : RGB565_WHITE;
  uint16_t cPlay = (hi == 2) ? 0x07FF : RGB565_WHITE;
  uint16_t cNext = (hi == 3) ? 0x07FF : RGB565_WHITE;

  // Previous (|<)
  gfx->fillRect(BTN_PREV_X - 16, cy - 12, 4, 24, cPrev);
  gfx->fillTriangle(BTN_PREV_X - 10, cy, BTN_PREV_X + 12, cy - 12, BTN_PREV_X + 12, cy + 12, cPrev);

  // Play / Pause circle
  int r = isPlaying ? 28 : 24;
  gfx->drawCircle(BTN_PLAY_X, cy, r, cPlay);
  gfx->drawCircle(BTN_PLAY_X, cy, r - 1, cPlay);
  if (isPlaying) {
    gfx->fillRect(BTN_PLAY_X - 9, cy - 11, 6, 22, cPlay);
    gfx->fillRect(BTN_PLAY_X + 3, cy - 11, 6, 22, cPlay);
  } else {
    gfx->fillTriangle(BTN_PLAY_X - 7, cy - 11, BTN_PLAY_X - 7, cy + 11, BTN_PLAY_X + 12, cy, cPlay);
  }

  // Next (>|)
  gfx->fillTriangle(BTN_NEXT_X - 12, cy - 12, BTN_NEXT_X - 12, cy + 12, BTN_NEXT_X + 10, cy, cNext);
  gfx->fillRect(BTN_NEXT_X + 12, cy - 12, 4, 24, cNext);

  if (lastTapX >= 0 && millis() < tapRingUntil) {
    gfx->drawCircle(lastTapX, lastTapY, 18, 0x07FF);
    gfx->drawCircle(lastTapX, lastTapY, 17, 0x07FF);
  }
}

static void drawTitleOverlay() {
  if (!hasTextImg) {
    gfx->setFont(u8g2_font_wqy16_t_gb2312);
    gfx->setTextSize(1);
    gfx->setTextColor(RGB565_WHITE);
    gfx->setCursor(titleX, 294);
    gfx->print(fitTitle);
    gfx->setTextColor(0xCE79);
    gfx->setCursor(artistX, 324);
    gfx->print(fitArtist);
  }
  drawControls(BTN_MUSIC_Y, true);
}

// Dibuja portada giratoria o frame de video en bucle en el buffer libre.
static void renderMusicFrame() {
  gfx = (gfx == gfx0) ? gfx1 : gfx0;
  uint16_t *fb = gfx->getFramebuffer();
  if (!fb) return;

  if (displayMode == 1 && vidBuf && vidLoadedFrames > 0) {
    uint16_t f = vidCurFrame % vidLoadedFrames;
    renderVideoScaled(fb, vidBuf + (size_t)f * ART * ART);
    drawTitleOverlay();
    submitFlush(gfx);
    return;
  }

  if (!hasArt || !artBuf) {
    gfx->fillScreen(RGB565_BLACK);
    if (hasTextImg) {
      for (int ty = 0; ty < TEXT_H; ty++) {
        const uint8_t *arow = textAlpha + ty * (TEXT_W / 2);
        bool isTitle = (ty < TEXT_SPLIT);
        uint32_t tr = isTitle ? 31 : 25;
        uint32_t tg = isTitle ? 63 : 50;
        uint32_t tb = isTitle ? 31 : 25;
        uint16_t *row = fb + (TEXT_Y0 + ty) * LCD_WIDTH + TEXT_X0;
        for (int tx = 0; tx < TEXT_W; tx++) {
          uint8_t packed = arow[tx >> 1];
          uint8_t a = (tx & 1) ? (packed & 0x0F) : (packed >> 4);
          if (a) row[tx] = blendTo(0, a, tr, tg, tb);
        }
      }
    }
    drawTitleOverlay();
    submitFlush(gfx);
    return;
  }

  float rad = angleDeg * 0.0174532925f;
  const float scale = (float)ART / (float)LCD_WIDTH;
  int32_t ca = (int32_t)(cosf(rad) * scale * 65536.0f);
  int32_t sa = (int32_t)(sinf(rad) * scale * 65536.0f);

  renderRotated(fb, ca, sa);
  drawTitleOverlay();
  submitFlush(gfx);
}

static const char *resetReasonStr() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "PWR";
    case ESP_RST_EXT:      return "EXT";
    case ESP_RST_SW:       return "SW";
    case ESP_RST_PANIC:    return "PANIC";
    case ESP_RST_INT_WDT:  return "IWDT";
    case ESP_RST_TASK_WDT: return "TWDT";
    case ESP_RST_WDT:      return "WDT";
    case ESP_RST_BROWNOUT: return "BROWN";
    case ESP_RST_USB:      return "USB";
    default:               return "OTH";
  }
}

// Pantalla de cuota IA (cuando no suena musica): Wi-Fi + AI activo + 4 barras + controles.
static void usageDraw() {
  gfx->fillScreen(RGB565_BLACK);

  // Estado de red + chip tactil arriba en pequeno
  gfx->setFont(u8g2_font_helvR12_tr);
  gfx->setTextSize(1);
  String netInfo = (WiFi.status() == WL_CONNECTED)
                   ? ("WiFi " + WiFi.localIP().toString())
                   : (wifiConfigured ? "WiFi..." : "USB");
  netInfo += gTouchAddr ? (" | TP:" + String(gTouchAddr, HEX)) : " | TP:--";
  drawCentered(netInfo, 38, 0x632C, 290);

  gfx->setFont(u8g2_font_helvB18_tr);
  gfx->setTextSize(1);
  drawCentered("AI Usage", 68, 0x7BEF, 300);

  // Parsear primera linea opcional "@ACTIVE|count|texto"
  int activeCount = 0;
  String activeInfo = "AI Idle";
  int pos = 0;
  if (usageTxt.startsWith("@ACTIVE|")) {
    int nl = usageTxt.indexOf('\n');
    String line0 = (nl < 0) ? usageTxt : usageTxt.substring(0, nl);
    pos = (nl < 0) ? usageTxt.length() : nl + 1;
    int a = line0.indexOf('|');
    int b = line0.indexOf('|', a + 1);
    if (b > a) {
      activeCount = line0.substring(a + 1, b).toInt();
      activeInfo = line0.substring(b + 1);
    }
  }

  // Indicador de AI trabajando (punto verde si activo, gris si inactivo)
  uint16_t dotCol = (activeCount > 0) ? 0x07E0 : 0x632C;
  uint16_t txtCol = (activeCount > 0) ? 0x87F0 : 0x9CF3;
  gfx->setFont(u8g2_font_wqy16_t_gb2312);
  gfx->setTextSize(1);
  String statusStr = fitText(activeInfo, 290);
  int16_t sx1, sy1; uint16_t sw, sh;
  gfx->getTextBounds(statusStr.c_str(), 0, 0, &sx1, &sy1, &sw, &sh);
  int totalW = 18 + (int)sw;
  int startX = (LCD_WIDTH - totalW) / 2;
  if (startX < 64) startX = 64;
  gfx->fillCircle(startX + 5, 93, 5, dotCol);
  gfx->setTextColor(txtCol);
  gfx->setCursor(startX + 16, 99);
  gfx->print(statusStr);

  if (pos >= (int)usageTxt.length()) {
    gfx->setFont(u8g2_font_helvB14_tr);
    drawCentered("Waiting for data...", 225, 0x7BEF, 340);
    drawControls(BTN_IDLE_Y, false);
    return;
  }

  int y = 132, rows = 0;
  while (pos < (int)usageTxt.length() && rows < 4) {
    int nl = usageTxt.indexOf('\n', pos);
    if (nl < 0) nl = usageTxt.length();
    String ln = usageTxt.substring(pos, nl);
    pos = nl + 1;
    int a = ln.indexOf('|'), b = ln.indexOf('|', a + 1);
    if (a < 0) continue;
    String label = ln.substring(0, a);
    bool isConsuming = label.startsWith("*");
    if (isConsuming) label = label.substring(1);
    int pct = (b < 0 ? ln.substring(a + 1) : ln.substring(a + 1, b)).toInt();
    String reset = b < 0 ? "" : ln.substring(b + 1);
    pct = constrain(pct, 0, 100);
    uint16_t col = pct > 50 ? 0x07E0 : (pct > 20 ? 0xFFE0 : 0xF800);

    gfx->setFont(u8g2_font_helvB14_tr);
    gfx->setTextSize(1);
    gfx->setTextColor(isConsuming ? 0x07FF : RGB565_WHITE);
    if (isConsuming) {
      gfx->fillCircle(68, y - 5, 4, 0x07FF);
    }
    gfx->setCursor(78, y);
    gfx->print(label.substring(0, 22));
    String ps = String(pct) + "%";
    int16_t x1, y1; uint16_t w, h;
    gfx->getTextBounds(ps.c_str(), 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor(388 - (int)w, y);
    gfx->print(ps);

    gfx->drawRoundRect(78, y + 6, 310, 13, 5, isConsuming ? 0x07FF : 0x4208);
    int fillW = 310 * pct / 100;
    if (fillW > 2) gfx->fillRoundRect(78, y + 6, fillW, 13, 5, col);

    gfx->setFont(u8g2_font_helvR12_tr);
    gfx->setTextColor(0x9CF3);
    gfx->setCursor(78, y + 35);
    gfx->print(reset.substring(0, 28));
    y += 61;
    rows++;
  }
  drawControls(BTN_IDLE_Y, false);
}

static void usageScreen() {
  gfx = (gfx == gfx0) ? gfx1 : gfx0;
  usageDraw();
  submitFlush(gfx);
}

static void startWifi(const String &ssid, const String &pass) {
  if (ssid.length() == 0) return;
  wifiConfigured = true;
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // baja latencia para portadas y toques
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid.c_str(), pass.c_str());
  Serial.printf("NowPlaying: WiFi connecting to %s\n", ssid.c_str());
}

static void initWifiFromNvs() {
  Preferences prefs;
  if (prefs.begin("npwifi", true)) {
    String ssid = prefs.getString("ssid", "");
    String pass = prefs.getString("pass", "");
    prefs.end();
    if (ssid.length() > 0) startWifi(ssid, pass);
  }
}

static void pollWifi() {
  bool conn = (WiFi.status() == WL_CONNECTED);
  if (conn && !wifiWasConnected) {
    wifiWasConnected = true;
    tcpServer.begin();
    tcpServer.setNoDelay(true);
    udp.begin(UDP_PORT);
    Serial.printf("NowPlaying: WiFi IP %s\n", WiFi.localIP().toString().c_str());
    if (!playing) usageScreen();
  } else if (!conn && wifiWasConnected) {
    wifiWasConnected = false;
    if (wifiClient) wifiClient.stop();
    if (!playing) usageScreen();
  }
  if (!conn) return;

  // Aceptar nueva conexion TCP del PC (reemplaza la anterior)
  if (tcpServer.hasClient()) {
    if (wifiClient) wifiClient.stop();
    wifiClient = tcpServer.available();
    wifiClient.setNoDelay(true);
    activeLink = &wifiClient;
  }

  // Responder a descubrimiento UDP o emitir beacon cada 2 s si no hay cliente TCP
  int pkt = udp.parsePacket();
  if (pkt > 0) {
    char buf[32];
    int n = udp.read(buf, sizeof(buf) - 1);
    if (n > 0) {
      buf[n] = 0;
      if (strstr(buf, "WHO_IS_NOWPLAYING")) {
        udp.beginPacket(udp.remoteIP(), udp.remotePort());
        udp.printf("NOWPLAYING_ESP32:%d", TCP_PORT);
        udp.endPacket();
      }
    }
  }
  if (!wifiClient.connected() && (millis() - lastBeaconMs >= 2000)) {
    lastBeaconMs = millis();
    udp.beginPacket(IPAddress(255, 255, 255, 255), UDP_PORT);
    udp.printf("NOWPLAYING_ESP32:%d", TCP_PORT);
    udp.endPacket();
  }
}

static void sendCtrlCmd(uint8_t cmd) {
  if (wifiClient && wifiClient.connected()) {
    wifiClient.write(cmd);
  }
  Serial.write(cmd);
}

static bool i2cProbe(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission(true) == 0;
}

static bool cst820DisableSleep() {
  Wire.beginTransmission(TOUCH_ADDR_CST820);
  Wire.write(0xFE);  // CST820_REG_AUTO_SLP
  Wire.write(0x01);  // disable auto-sleep
  return Wire.endTransmission(true) == 0;
}

static void initTouch() {
  pinMode(TP_RESET, OUTPUT);
  pinMode(TP_INT, INPUT_PULLUP);
  digitalWrite(TP_RESET, LOW);
  delay(20);
  digitalWrite(TP_RESET, HIGH);
  delay(80);
  if (i2cProbe(TOUCH_ADDR_CST820)) {
    gTouchAddr = TOUCH_ADDR_CST820;
    cst820Inited = cst820DisableSleep();
  } else if (i2cProbe(TOUCH_ADDR_CST9217)) {
    gTouchAddr = TOUCH_ADDR_CST9217;
  } else {
    gTouchAddr = 0;  // CST820 puede estar dormido hasta el primer toque
  }
}

static bool readTouchPoint(int &outX, int &outY) {
  // Si no se detecto al arrancar, reintentar ambos al detectar actividad
  if (gTouchAddr == 0) {
    if (i2cProbe(TOUCH_ADDR_CST820)) {
      gTouchAddr = TOUCH_ADDR_CST820;
      cst820Inited = cst820DisableSleep();
    } else if (i2cProbe(TOUCH_ADDR_CST9217)) {
      gTouchAddr = TOUCH_ADDR_CST9217;
    } else {
      return false;
    }
  }

  if (gTouchAddr == TOUCH_ADDR_CST820) {
    uint8_t buf[6] = {0};
    Wire.beginTransmission(TOUCH_ADDR_CST820);
    Wire.write(0x01);
    if (Wire.endTransmission(false) != 0) {
      // Fallback con STOP si repeated-start falla
      Wire.beginTransmission(TOUCH_ADDR_CST820);
      Wire.write(0x01);
      if (Wire.endTransmission(true) != 0) return false;
    }
    if (Wire.requestFrom((uint8_t)TOUCH_ADDR_CST820, (uint8_t)6, (uint8_t)true) != 6) return false;
    for (int i = 0; i < 6; i++) buf[i] = Wire.read();
    if (!cst820Inited) cst820Inited = cst820DisableSleep();
    if ((buf[1] & 0x0F) == 0) return false;
    outX = ((buf[2] & 0x0F) << 8) | buf[3];
    outY = ((buf[4] & 0x0F) << 8) | buf[5];
    return true;
  }

  if (gTouchAddr == TOUCH_ADDR_CST9217) {
    uint8_t buf[7] = {0};
    Wire.beginTransmission(TOUCH_ADDR_CST9217);
    Wire.write(0xD0);
    Wire.write(0x00);
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom((uint8_t)TOUCH_ADDR_CST9217, (uint8_t)7, (uint8_t)true) != 7) return false;
    for (int i = 0; i < 7; i++) buf[i] = Wire.read();
    // ACK lectura CST9217 (0xD000 = 0xAB)
    Wire.beginTransmission(TOUCH_ADDR_CST9217);
    Wire.write(0xD0);
    Wire.write(0x00);
    Wire.write(0xAB);
    Wire.endTransmission(true);
    if ((buf[0] & 0x0F) != 0x06) return false;
    int rx = ((int)buf[1] << 4) | (buf[3] >> 4);
    int ry = ((int)buf[2] << 4) | (buf[3] & 0x0F);
    // Panel original Waveshare montado girado 180 grados
    outX = LCD_WIDTH - 1 - rx;
    outY = LCD_HEIGHT - 1 - ry;
    return true;
  }
  return false;
}

static void pollTouch() {
  static uint32_t lastPoll = 0;
  static uint32_t lastTapMs = 0;
  static bool wasPressed = false;
  uint32_t now = millis();
  if (now - lastPoll < 35) return;
  lastPoll = now;

  int x = 0, y = 0;
  bool pressed = readTouchPoint(x, y);
  if (pressed && !wasPressed && (now - lastTapMs >= 260)) {
    x = constrain(x, 0, LCD_WIDTH - 1);
    y = constrain(y, 0, LCD_HEIGHT - 1);

    lastTapX = x;
    lastTapY = y;
    tapRingUntil = now + 260;

    int minY = playing ? 300 : 340;
    if (y >= minY) {
      lastTapMs = now;
      if (x < 185) {
        activeBtn = 1;
        sendCtrlCmd(CMD_PREV);
      } else if (x <= 281) {
        activeBtn = 2;
        sendCtrlCmd(CMD_PLAY);
      } else {
        activeBtn = 3;
        sendCtrlCmd(CMD_NEXT);
      }
      activeBtnUntil = now + 220;
    }
    if (!playing) usageScreen();
  }
  wasPressed = pressed;
}

static void handleStream(Stream *link) {
  if (link->read() != 0xAA) return;
  uint8_t b;
  if (!readN(link, &b, 1) || b != 0x55) return;
  uint8_t hdr[5];
  if (!readN(link, hdr, 5)) return;
  uint8_t type = hdr[0];
  uint32_t len = hdr[1] | (hdr[2] << 8) | (hdr[3] << 16) | ((uint32_t)hdr[4] << 24);
  activeLink = link;

  if (type == 1 && len < 1024) {
    static char txt[1025];
    if (!readN(link, (uint8_t *)txt, len)) return;
    txt[len] = 0;
    String s(txt);
    int nl = s.indexOf('\n');
    curTitle = nl < 0 ? s : s.substring(0, nl);
    curArtist = nl < 0 ? "" : s.substring(nl + 1);
    cacheMusicText();
    if (playing) renderMusicFrame();
    link->write(0x06);
  } else if (type == 6 && len >= 4) {
    uint8_t sh[4];
    if (!readN(link, sh, 4)) return;
    uint16_t sy = sh[0] | (sh[1] << 8);
    uint16_t shh = sh[2] | (sh[3] << 8);
    if (artBuf && len == 4 + (uint32_t)ART * shh * 2 && sy + shh <= ART) {
      if (sy == 0) hasArt = false;
      if (!readN(link, (uint8_t *)(artBuf + (size_t)sy * ART), (size_t)ART * shh * 2)) return;
      if (sy + shh >= ART) {
        hasArt = true;
        angleDeg = 0.0f;
        lastRotMs = millis();
        waitFlush();
        gfx0->fillScreen(RGB565_BLACK);
        gfx1->fillScreen(RGB565_BLACK);
        if (playing) renderMusicFrame();
      }
      link->write(0x06);
    } else {
      uint32_t rem = len - 4;
      uint8_t d;
      while (rem-- && readN(link, &d, 1)) {}
    }
  } else if (type == 10 && len == 4) {
    // Iniciar carga de video en bucle: uint16 totalFrames, uint16 fps
    uint8_t vh[4];
    if (!readN(link, vh, 4)) return;
    uint16_t cnt = vh[0] | (vh[1] << 8);
    uint16_t fps = vh[2] | (vh[3] << 8);
    if (cnt > MAX_VID_FRAMES) cnt = MAX_VID_FRAMES;
    if (fps < 1) fps = 10;
    if (fps > 30) fps = 30;
    waitFlush();
    if (vidBuf) { free(vidBuf); vidBuf = nullptr; }
    vidTotalFrames = 0;
    vidLoadedFrames = 0;
    vidCurFrame = 0;
    vidFps = fps;
    if (cnt > 0) {
      vidBuf = (uint16_t *)ps_malloc((size_t)cnt * ART * ART * sizeof(uint16_t));
      if (vidBuf) vidTotalFrames = cnt;
    }
    link->write(0x06);
  } else if (type == 11 && len >= 6) {
    // Franja de frame de video: uint16 frameIdx, uint16 y, uint16 h, pixeles RGB565
    uint8_t sh[6];
    if (!readN(link, sh, 6)) return;
    uint16_t fi = sh[0] | (sh[1] << 8);
    uint16_t sy = sh[2] | (sh[3] << 8);
    uint16_t shh = sh[4] | (sh[5] << 8);
    if (vidBuf && fi < vidTotalFrames && sy + shh <= ART && len == 6 + (uint32_t)ART * shh * 2) {
      uint16_t *dst = vidBuf + (size_t)fi * ART * ART + (size_t)sy * ART;
      if (!readN(link, (uint8_t *)dst, (size_t)ART * shh * 2)) return;
      if (sy + shh >= ART && fi + 1 > vidLoadedFrames) {
        vidLoadedFrames = fi + 1;
      }
      link->write(0x06);
    } else {
      uint32_t rem = len - 6;
      uint8_t d;
      while (rem-- && readN(link, &d, 1)) {}
    }
  } else if (type == 12 && len == 1) {
    uint8_t mode;
    if (!readN(link, &mode, 1)) return;
    displayMode = (mode != 0) ? 1 : 0;
    vidCurFrame = 0;
    lastVidMs = millis();
    waitFlush();
    gfx0->fillScreen(RGB565_BLACK);
    gfx1->fillScreen(RGB565_BLACK);
    if (playing) renderMusicFrame();
    link->write(0x06);
  } else if (type == 4 && len < 1024) {
    static char u[1025];
    if (!readN(link, (uint8_t *)u, len)) return;
    u[len] = 0;
    usageTxt = String(u);
    if (!playing) usageScreen();
    link->write(0x06);
  } else if (type == 5 && len == 1) {
    uint8_t st;
    if (!readN(link, &st, 1)) return;
    bool now = st != 0;
    if (now != playing) {
      playing = now;
      if (!playing) {
        usageScreen();
      } else {
        waitFlush();
        gfx0->fillScreen(RGB565_BLACK);
        gfx1->fillScreen(RGB565_BLACK);
        lastRotMs = millis();
        lastVidMs = millis();
        renderMusicFrame();
      }
    }
    link->write(0x06);
  } else if (type == 3 && len == 0) {
    hasArt = false;
    if (playing) renderMusicFrame();
    link->write(0x06);
  } else if (type == 7 && len == 0) {
    link->write(0x06);
  } else if (type == 9 && len == sizeof(textAlpha)) {
    if (!readN(link, textAlpha, sizeof(textAlpha))) return;
    hasTextImg = true;
    if (playing) renderMusicFrame();
    link->write(0x06);
  } else if (type == 8 && len < 256) {
    static char wbuf[257];
    if (!readN(link, (uint8_t *)wbuf, len)) return;
    wbuf[len] = 0;
    String s(wbuf);
    int nl = s.indexOf('\n');
    String ssid = (nl < 0) ? s : s.substring(0, nl);
    String pass = (nl < 0) ? "" : s.substring(nl + 1);
    Preferences prefs;
    if (prefs.begin("npwifi", false)) {
      prefs.putString("ssid", ssid);
      prefs.putString("pass", pass);
      prefs.end();
    }
    link->write(0x06);
    startWifi(ssid, pass);
    if (!playing) usageScreen();
  } else {
    uint8_t d;
    while (len-- && readN(link, &d, 1)) {}
  }
}

static void bootPattern() {
  const uint16_t cols[] = {RGB565_RED, RGB565_GREEN, RGB565_BLUE, RGB565_WHITE};
  for (uint16_t c : cols) {
    gfx0->fillScreen(c);
    gfx0->flush();
    delay(160);
  }
  gfx0->fillScreen(RGB565_BLACK);
  gfx1->fillScreen(RGB565_BLACK);
  gfx0->flush();
}

void setup() {
  Serial.setRxBufferSize(32768);
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);

  artBuf = (uint16_t *)heap_caps_malloc((size_t)ART * ART * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!artBuf) artBuf = (uint16_t *)ps_malloc((size_t)ART * ART * sizeof(uint16_t));
  for (int i = 0; i < LCD_WIDTH; i++) {
    scaleMap[i] = (uint8_t)((i * ART) / LCD_WIDTH);
  }
  for (int y = 0; y < LCD_HEIGHT; y++) {
    int dy = y - CENTER;
    int r2 = RADIUS * RADIUS - dy * dy;
    if (r2 <= 0) {
      circleX0[y] = LCD_WIDTH;
      circleX1[y] = -1;
    } else {
      int hw = (int)sqrtf((float)r2);
      circleX0[y] = max(0, CENTER - hw);
      circleX1[y] = min(LCD_WIDTH - 1, CENTER + hw);
    }
  }
  semFlushStart = xSemaphoreCreateBinary();
  semFlushDone = xSemaphoreCreateBinary();
  if (semFlushStart && semFlushDone) {
    xTaskCreatePinnedToCore(flushWorker, "flush", 4096, nullptr, 2, nullptr, 0);
  }

  Wire.begin(IIC_SDA, IIC_SCL);
  Wire.setClock(100000);
  Wire.setTimeOut(20);
  XPowersPMU pmu;
  if (pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) {
    pmu.setVbusCurrentLimit(XPOWERS_AXP2101_VBUS_CUR_LIM_900MA);
    pmu.setChargeTargetVoltage(XPOWERS_AXP2101_CHG_VOL_4V2);
    pmu.setChargerConstantCurr(XPOWERS_AXP2101_CHG_CUR_500MA);
    pmu.setBLDO1Voltage(3300);
    pmu.enableBLDO1();
    delay(50);
  }
  Serial.println("NowPlaying: init display");
  if (!gfx0->begin(80000000)) {
    Serial.println("gfx0->begin(80MHz) failed, retry 40MHz");
    gfx0->begin(40000000);
  }
  gfx1->begin(GFX_SKIP_OUTPUT_BEGIN);
  gfx0->setUTF8Print(true);
  gfx1->setUTF8Print(true);
  panel->setBrightness(180);
  initTouch();
  initWifiFromNvs();
  bootPattern();
  usageScreen();
  Serial.println("NowPlaying: ready");
}

void loop() {
  pollWifi();

  if (Serial.available() >= 1) {
    handleStream(&Serial);
    return;
  }
  if (wifiClient && wifiClient.connected() && wifiClient.available() >= 1) {
    handleStream(&wifiClient);
    return;
  }

  pollTouch();

  if (!playing && activeBtn && millis() >= activeBtnUntil) {
    activeBtn = 0;
    usageScreen();
  }

  if (playing) {
    uint32_t now = millis();
    if (displayMode == 1 && vidBuf && vidLoadedFrames > 0) {
      uint32_t period = 1000 / max((uint16_t)1, vidFps);
      if (now - lastVidMs >= period) {
        lastVidMs = now;
        vidCurFrame = (vidCurFrame + 1) % vidLoadedFrames;
        renderMusicFrame();
      }
    } else if (hasArt) {
      uint32_t dt = now - lastRotMs;
      if (dt > 0) {
        if (dt > 200) dt = 200;
        lastRotMs = now;
        angleDeg += dt * 0.018f;
        if (angleDeg >= 360.0f) angleDeg -= 360.0f;
        renderMusicFrame();
      }
    }
  }
  delay(1);
}
