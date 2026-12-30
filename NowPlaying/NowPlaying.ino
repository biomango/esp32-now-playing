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
//   tipo 9: banner de texto anti-aliased (4-bit alpha, TEXT_W * TEXT_H / 2 bytes)
//   tipo 10/11/12: carga de video en bucle (PSRAM) y modo CD/video
//   tipo 13: cambiar pantalla activa, 1 byte: 0 = AI Usage, 1 = Music, 2 = Weather
//   tipo 14: franja de pantalla clima: uint16 y, uint16 h, LCD_WIDTH * h * 2 bytes RGB565 LE
//   tipo 15: brillo de pantalla, 1 byte (12..255, se guarda en NVS)
//   tipo 19: ahorro de energia, 6 bytes (mode, ecoBrightCap, dimSec u16 LE, offSec u16 LE)
//   tipo 20/21/22: actualizacion OTA de firmware (begin/chunk/end, conserva NVS)
//   tipo 23: configuracion modo autonomo Wi-Fi (ubicacion, carrusel, acciones; se guarda en NVS)
//   tipo 24: frame MJPEG de YouTube (1 byte flags + Baseline JPEG 368x208)
//   tipo 25: estado reproduccion YouTube (1 byte: 1 = reproduciendo, 0 = pausa)
//   tipo 26: banner titulo/canal YouTube (4-bit alpha, 380x54)
//
// Protocolo ESP32 -> PC (1 byte):
//   0x06: ACK
//   0x15: NACK (o Vol+ cuando no hay OTA activo)
//   0x11: Anterior (Previous)
//   0x12: Reproducir / Pausar (Play/Pause)
//   0x13: Siguiente (Next)
//   0x14: Bajar volumen (Vol-)
//   0x15: Subir volumen (Vol+)
//   0x16..0x1C: Deslizar pagina / paginacion de bolsa
//   0x1D: Pantalla apagada por ahorro / PWR
//   0x1E: Pantalla encendida
//   0x1F: Deslizar a pagina YouTube
#include <math.h>
#include <time.h>
#include <Arduino_GFX_Library.h>
#include <U8g2lib.h>  // solo se usan las fuentes u8g2_font_*
#include <Wire.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <WiFiUdp.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <Update.h>
#include <JPEGDEC.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>
#include "TouchDrvCST.hpp"
#include "pin_config.h"
#include "standalone_zh_font.h"
#include "standalone_parser.h"

#define ART 200
#define ART_CENTER 100
#define CENTER 233
#define RADIUS 231
#define BAND_Y0 290
#define BAND_Y1 466

// Banner de texto anti-aliased (enviado por PC como 4-bit alpha, 380x74 = 14 KB)
#define TEXT_W 380
#define TEXT_H 74
#define TEXT_X0 ((LCD_WIDTH - TEXT_W) / 2)
#define TEXT_Y0 296
#define TEXT_SPLIT 42  // filas 0..41 titulo (blanco), 42..73 artista (plata)

// Botones tactiles de control de reproduccion y volumen
#define BTN_VOLDN_X 92
#define BTN_PREV_X  158
#define BTN_PLAY_X  233
#define BTN_NEXT_X  308
#define BTN_VOLUP_X 374
#define BTN_MUSIC_Y 402
#define BTN_IDLE_Y  402

#define PAGE_USAGE   0
#define PAGE_MUSIC   1
#define PAGE_WEATHER 2
#define PAGE_STOCK   3
#define PAGE_CLOCK   4
#define PAGE_YOUTUBE 5

#define CMD_PREV          0x11
#define CMD_PLAY          0x12
#define CMD_NEXT          0x13
#define CMD_VOLDN         0x14
#define CMD_VOLUP         0x15
#define CMD_SWIPE_USAGE      0x16
#define CMD_SWIPE_MUSIC      0x17
#define CMD_SWIPE_WEATHER    0x18
#define CMD_SWIPE_STOCK      0x19
#define CMD_STOCK_PREV       0x1A
#define CMD_STOCK_NEXT       0x1B
#define CMD_SWIPE_STOCK_LAST 0x1C
#define CMD_SCREEN_OFF       0x1D
#define CMD_SCREEN_ON        0x1E
#define CMD_SWIPE_YOUTUBE    0x1F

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

// No declarar XPowersPMU local en setup(): su destructor llama Wire.end() y apaga el I2C en loop().
static XPowersPMU pmu;
static bool pmuOk = false;
static int batPct = -1;       // 0..100, o -1 si no hay bateria
static bool batChg = false;
static bool batUsb = false;
static uint32_t lastBatPollMs = 0;

// Tactil (identico a TamaPoke): CST820 (0x15) o CST9217 (0x5A)
TouchDrvCST816  touchCst820;
TouchDrvCST92xx touchCst9217;
TouchDrvInterface *touch = nullptr;
static uint8_t gTouchAddr = 0;
static bool gTouchIsCst820 = false;
static volatile bool gTouchIrq = false;
static void IRAM_ATTR touchIsr() { gTouchIrq = true; }

// Wi-Fi TCP + descubrimiento UDP
static WiFiServer tcpServer(TCP_PORT);
static WiFiClient wifiClient;
static WiFiUDP udp;
static bool wifiConfigured = false;
static bool wifiWasConnected = false;
static uint32_t lastBeaconMs = 0;

// artBuf (200x200 = 80 KB) y textAlpha (14 KB) en SRAM interna; weatherBuf y stockBuf en PSRAM
static uint16_t *artBuf = nullptr;
static uint16_t *weatherBuf = nullptr;
static bool hasWeather = false;
static uint16_t *stockBuf = nullptr;
static bool hasStock = false;
static uint8_t stockSubIdx = 0;
static uint8_t stockSubTotal = 1;
static uint8_t textAlpha[(TEXT_W * TEXT_H) / 2];
static bool hasTextImg = false;
static uint16_t lineBuf[LCD_WIDTH];
static uint16_t vidSrcRow[ART];
static int16_t circleX0[LCD_HEIGHT], circleX1[LCD_HEIGHT];
static uint8_t scaleMap[LCD_WIDTH];
static bool hasArt = false;
static bool musicPlaying = false;
static uint8_t activePage = PAGE_USAGE;
static bool pageExplicit = false;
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

// Feedback visual al tocar un boton (0=ninguno, 1=prev, 2=play, 3=next, 4=vol-, 5=vol+)
static uint8_t activeBtn = 0;
static uint32_t activeBtnUntil = 0;
static uint8_t curBrightness = 180;
static uint32_t brightSaveAt = 0;

// Modo ahorro de energia (AXP2101 PWR + brillo/apagado + Wi-Fi modem sleep + CPU 80 MHz)
static_assert(0x08 == (XPOWERS_AXP2101_PKEY_SHORT_IRQ >> 8), "AXP2101 PKEY_SHORT_IRQ bit mismatch");
#define ECO_MODE_OFF  0
#define ECO_MODE_AUTO 1
#define ECO_MODE_ON   2
#define PC_DISCONNECT_OFF_MS 30000UL

static uint8_t ecoMode = ECO_MODE_AUTO;
static uint8_t ecoBrightCap = 89;   // ~35% (12..255)
static uint16_t ecoDimSec = 60;     // 0 = sin atenuacion previa
static uint16_t ecoOffSec = 180;    // 0 = sin apagado por inactividad
static bool lowBatForce = false;    // <=20% sin cargar -> true; cargando o >=25% -> false
static bool ecoActive = false;
static bool manualScreenOff = false;
static bool disconnectScreenOff = false;
static volatile bool screenOff = false;
static uint8_t dimStage = 0;        // 0 = normal, 1 = atenuado, 2 = apagado por inactividad
static uint8_t appliedBrightness = 255;
static uint32_t lastInteractMs = 0;
static uint32_t lastPcRxMs = 0;
static bool pcTimedOut = false;
static uint32_t lastPwrPollMs = 0;
static wifi_ps_type_t appliedWifiPs = WIFI_PS_NONE;
static uint32_t appliedCpuMhz = 240;

// OTA por protocolo existente (USB o Wi-Fi TCP, conserva NVS)
#define OTA_MAX_CHUNK 4096
static uint8_t otaBuf[OTA_MAX_CHUNK];
static volatile bool otaActive = false;
static uint32_t otaTotal = 0;
static uint32_t otaWritten = 0;
static int otaLastPct = -1;
static uint32_t otaLastRxMs = 0;

// Modo autonomo Wi-Fi (reloj + clima + acciones cuando el PC esta apagado)
#define BOOT_STANDALONE_DELAY_MS 5000UL
#define PC_STANDALONE_DELAY_MS   15000UL
#define ST_WEATHER_EVERY_MS      600000UL
#define ST_STOCK_EVERY_MS        90000UL
#define ST_HTTP_BUF_SIZE         32768

static bool pcEverConnected = false;
static volatile bool pcTcpConnected = false;
static uint32_t wifiConnectedAtMs = 0;
static volatile bool standaloneActive = false;
static volatile bool standaloneFetching = false;
static bool stNtpStarted = false;
static int32_t stNtpOffset = 28800;
static bool stIpGeoDone = false;
static uint8_t stIpGeoFails = 0;
static uint8_t stStockSubIdx = 0;
static uint32_t stNextSwitchMs = 0;
static int stLastClockKey = -1;
static SemaphoreHandle_t stDataMutex = nullptr;
static StConfig stCfg;
static StWeatherData stWeather = {};
static StQuoteData stQuotes[MAX_ST_STOCKS] = {};
static volatile bool stWeatherDirty = false;
static volatile bool stStockDirty = false;
static volatile bool stForceNetRefresh = false;
static char *stHttpBuf = nullptr;
static uint32_t stWeatherNextMs = 0;
static uint32_t stStockNextMs = 0;

// Pagina de video YouTube en vivo (stream MJPEG desde ventana PiP del PC)
#define YT_W          368
#define YT_H          208
#define YT_X0         ((LCD_WIDTH - YT_W) / 2)
#define YT_Y0         100
#define YT_CORNER_R   14
#define YT_MAX_JPG    65536
#define YT_TEXT_W     380
#define YT_TEXT_H     54
#define YT_TEXT_X0    ((LCD_WIDTH - YT_TEXT_W) / 2)
#define YT_TEXT_Y0    314
#define YT_TEXT_SPLIT 30

static JPEGDEC *ytJpeg = nullptr;
static uint16_t *ytFrameBuf = nullptr;
static uint8_t *ytJpgBuf = nullptr;
static uint8_t *ytTextAlpha = nullptr;
static uint16_t ytFsX[LCD_WIDTH];
static uint16_t ytFsY[LCD_HEIGHT];
static uint8_t ytCornerInset[YT_CORNER_R];
static bool ytHasFrame = false;
static bool ytIsLive = false;
static bool ytHasTextImg = false;
static bool ytPlaying = false;
static bool ytFullscreen = false;
static uint32_t ytLastRxMs = 0;
static uint8_t ytChromeDirty = 2;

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
  const uint8_t *prow = (ty > 0) ? (textAlpha + (ty - 1) * (TEXT_W / 2)) : nullptr;
  bool isTitle = (ty < TEXT_SPLIT);
  uint32_t tr = isTitle ? 31 : 30;
  uint32_t tg = isTitle ? 63 : 62;
  uint32_t tb = isTitle ? 31 : 31;
  int sx0 = max(x0, TEXT_X0);
  int sx1 = min(x1, TEXT_X0 + TEXT_W - 1);
  for (int sx = sx0; sx <= sx1; sx++) {
    int tx = sx - TEXT_X0;
    uint8_t packed = arow[tx >> 1];
    uint8_t a = (tx & 1) ? (packed & 0x0F) : (packed >> 4);
    if (a) {
      lineBuf[sx] = blendTo(lineBuf[sx], a, tr, tg, tb);
    } else if (prow && tx > 0) {
      uint8_t pp = prow[(tx - 1) >> 1];
      uint8_t pa = ((tx - 1) & 1) ? (pp & 0x0F) : (pp >> 4);
      if (pa >= 5) lineBuf[sx] = (lineBuf[sx] >> 1) & 0x7BEF;
    }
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
  titleX = max(36, (LCD_WIDTH - (int)w - 1) / 2);

  fitArtist = fitText(curArtist, 360);
  gfx->getTextBounds(fitArtist.c_str(), 0, 0, &x1, &y1, &w, &h);
  artistX = max(36, (LCD_WIDTH - (int)w - 1) / 2);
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

static void drawBatteryBadge() {
  if (!pmuOk) return;

  String label = (batPct >= 0) ? (String(batPct) + "%") : (batUsb ? "USB" : "--");
  gfx->setFont(u8g2_font_helvB12_tr);
  gfx->setTextSize(1);
  int16_t x1, y1; uint16_t tw, th;
  gfx->getTextBounds(label.c_str(), 0, 0, &x1, &y1, &tw, &th);

  int batW = 26;                // cuerpo 24px + borne 2px
  int innerW = batW + 5 + (int)tw;

  bool useShadow = (activePage == PAGE_MUSIC || activePage == PAGE_WEATHER);
  uint16_t outlineCol = RGB565_WHITE;
  uint16_t boltCol = RGB565_WHITE;
  uint16_t fillCol = RGB565_WHITE;
  uint16_t txtCol = RGB565_WHITE;

  int cx = CENTER - innerW / 2;

  if (useShadow) {
    gfx->drawRoundRect(cx + 1, 15, 24, 12, 2, 0x0000);
    gfx->fillRect(cx + 25, 18, 2, 6, 0x0000);
  }
  gfx->drawRoundRect(cx, 14, 24, 12, 2, outlineCol);
  gfx->fillRect(cx + 24, 17, 2, 6, outlineCol);

  if (batPct > 0) {
    int fillW = (20 * batPct) / 100;
    if (fillW < 2) fillW = 2;
    gfx->fillRect(cx + 2, 16, fillW, 8, fillCol);
  }

  if (batChg) {
    int bx = cx + 8;
    int by = 13;
    for (int dy = -1; dy <= 1; dy++) {
      for (int dx = -1; dx <= 1; dx++) {
        if (dx == 0 && dy == 0) continue;
        gfx->fillTriangle(bx + 5 + dx, by + dy, bx + dx, by + 7 + dy, bx + 4 + dx, by + 7 + dy, RGB565_BLACK);
        gfx->fillTriangle(bx + 4 + dx, by + 6 + dy, bx + 8 + dx, by + 6 + dy, bx + 3 + dx, by + 13 + dy, RGB565_BLACK);
      }
    }
    gfx->fillTriangle(bx + 5, by, bx, by + 7, bx + 4, by + 7, boltCol);
    gfx->fillTriangle(bx + 4, by + 6, bx + 8, by + 6, bx + 3, by + 13, boltCol);
  }

  if (useShadow) {
    gfx->setTextColor(0x0000);
    gfx->setCursor(cx + batW + 6, 25);
    gfx->print(label);
  }
  gfx->setTextColor(txtCol);
  gfx->setCursor(cx + batW + 5, 24);
  gfx->print(label);
}

static void drawControls(int cy, bool isPlaying) {
  uint8_t hi = (millis() < activeBtnUntil) ? activeBtn : 0;
  int vcy = cy - 12;

  // Vol -
  if (hi == 4) {
    gfx->fillCircle(BTN_VOLDN_X, vcy, 16, RGB565_WHITE);
    gfx->fillRect(BTN_VOLDN_X - 7, vcy - 1, 15, 3, RGB565_BLACK);
  } else {
    gfx->drawCircle(BTN_VOLDN_X, vcy, 16, RGB565_WHITE);
    gfx->fillRect(BTN_VOLDN_X - 7, vcy - 1, 15, 3, RGB565_WHITE);
  }

  // Previous (|<)
  uint16_t cPrev = RGB565_WHITE;
  if (hi == 1) {
    gfx->fillCircle(BTN_PREV_X, cy, 21, RGB565_WHITE);
    cPrev = RGB565_BLACK;
  }
  gfx->fillRect(BTN_PREV_X - 15, cy - 11, 4, 22, cPrev);
  gfx->fillTriangle(BTN_PREV_X - 9, cy, BTN_PREV_X + 11, cy - 11, BTN_PREV_X + 11, cy + 11, cPrev);

  // Play / Pause circle
  int r = isPlaying ? 26 : 23;
  uint16_t cPlay = RGB565_WHITE;
  if (hi == 2) {
    gfx->fillCircle(BTN_PLAY_X, cy, r, RGB565_WHITE);
    cPlay = RGB565_BLACK;
  } else {
    gfx->drawCircle(BTN_PLAY_X, cy, r, RGB565_WHITE);
    gfx->drawCircle(BTN_PLAY_X, cy, r - 1, RGB565_WHITE);
  }
  if (isPlaying) {
    gfx->fillRect(BTN_PLAY_X - 8, cy - 10, 6, 20, cPlay);
    gfx->fillRect(BTN_PLAY_X + 2, cy - 10, 6, 20, cPlay);
  } else {
    gfx->fillTriangle(BTN_PLAY_X - 6, cy - 10, BTN_PLAY_X - 6, cy + 10, BTN_PLAY_X + 11, cy, cPlay);
  }

  // Next (>|)
  uint16_t cNext = RGB565_WHITE;
  if (hi == 3) {
    gfx->fillCircle(BTN_NEXT_X, cy, 21, RGB565_WHITE);
    cNext = RGB565_BLACK;
  }
  gfx->fillTriangle(BTN_NEXT_X - 11, cy - 11, BTN_NEXT_X - 11, cy + 11, BTN_NEXT_X + 9, cy, cNext);
  gfx->fillRect(BTN_NEXT_X + 11, cy - 11, 4, 22, cNext);

  // Vol +
  if (hi == 5) {
    gfx->fillCircle(BTN_VOLUP_X, vcy, 16, RGB565_WHITE);
    gfx->fillRect(BTN_VOLUP_X - 7, vcy - 1, 15, 3, RGB565_BLACK);
    gfx->fillRect(BTN_VOLUP_X - 1, vcy - 7, 3, 15, RGB565_BLACK);
  } else {
    gfx->drawCircle(BTN_VOLUP_X, vcy, 16, RGB565_WHITE);
    gfx->fillRect(BTN_VOLUP_X - 7, vcy - 1, 15, 3, RGB565_WHITE);
    gfx->fillRect(BTN_VOLUP_X - 1, vcy - 7, 3, 15, RGB565_WHITE);
  }
}

static void drawTitleOverlay() {
  drawBatteryBadge();
  if (!hasTextImg) {
    gfx->setFont(u8g2_font_wqy16_t_gb2312);
    gfx->setTextSize(1);
    gfx->setTextColor(0x0000);
    gfx->setCursor(titleX + 2, 331);
    gfx->print(fitTitle);
    gfx->setTextColor(RGB565_WHITE);
    gfx->setCursor(titleX, 330);
    gfx->print(fitTitle);
    gfx->setCursor(titleX + 1, 330);
    gfx->print(fitTitle);

    gfx->setTextColor(0x0000);
    gfx->setCursor(artistX + 2, 361);
    gfx->print(fitArtist);
    gfx->setTextColor(0xF7DF);
    gfx->setCursor(artistX, 360);
    gfx->print(fitArtist);
    gfx->setCursor(artistX + 1, 360);
    gfx->print(fitArtist);
  }
  drawControls(BTN_MUSIC_Y, musicPlaying);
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
        uint32_t tr = isTitle ? 31 : 30;
        uint32_t tg = isTitle ? 63 : 62;
        uint32_t tb = isTitle ? 31 : 31;
        uint16_t *row = fb + (TEXT_Y0 + ty) * LCD_WIDTH + TEXT_X0;
        for (int tx = 0; tx < TEXT_W; tx++) {
          uint8_t packed = arow[tx >> 1];
          uint8_t a = (tx & 1) ? (packed & 0x0F) : (packed >> 4);
          if (a) row[tx] = blendTo(0, a, tr, tg, tb);
        }
      }
    } else if (curTitle.length() == 0) {
      gfx->setFont(u8g2_font_helvB18_tr);
      gfx->setTextSize(1);
      drawCentered("Spotify Idle", 215, 0x7BEF, 300);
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

// Pantalla de cuota IA: Wi-Fi + AI activo + 4 barras + controles.
static void usageDraw() {
  gfx->fillScreen(RGB565_BLACK);
  drawBatteryBadge();

  // Estado de red arriba en pequeno
  gfx->setFont(u8g2_font_helvB12_tr);
  gfx->setTextSize(1);
  String netInfo = (WiFi.status() == WL_CONNECTED)
                   ? ("WiFi " + WiFi.localIP().toString())
                   : (wifiConfigured ? "WiFi..." : "USB");
  drawCentered(netInfo, 49, 0x9CF3, 290);

  gfx->setFont(u8g2_font_helvB18_tr);
  gfx->setTextSize(1);
  drawCentered("AI Usage", 74, 0x7BEF, 300);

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
  int totalW = 19 + (int)sw;
  int startX = (LCD_WIDTH - totalW) / 2;
  if (startX < 64) startX = 64;
  gfx->fillCircle(startX + 5, 95, 5, dotCol);
  gfx->setTextColor(txtCol);
  gfx->setCursor(startX + 16, 101);
  gfx->print(statusStr);
  gfx->setCursor(startX + 17, 101);
  gfx->print(statusStr);

  if (pos >= (int)usageTxt.length()) {
    gfx->setFont(u8g2_font_helvB14_tr);
    drawCentered("Waiting for data...", 225, 0x7BEF, 340);
    drawControls(BTN_IDLE_Y, musicPlaying);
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

    gfx->setFont(u8g2_font_helvB12_tr);
    gfx->setTextColor(0xBDF7);
    gfx->setCursor(78, y + 35);
    gfx->print(reset.substring(0, 28));
    y += 61;
    rows++;
  }
  drawControls(BTN_IDLE_Y, musicPlaying);
}

static void usageScreen() {
  gfx = (gfx == gfx0) ? gfx1 : gfx0;
  usageDraw();
  submitFlush(gfx);
}

static uint16_t rgb888To565(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

static const AaGlyph *findAaGlyph(const AaFont &font, uint32_t cp) {
  int lo = 0, hi = (int)font.count - 1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    uint32_t m = font.glyphs[mid].cp;
    if (m == cp) return &font.glyphs[mid];
    if (m < cp) lo = mid + 1;
    else hi = mid - 1;
  }
  return nullptr;
}

static int measureAaText(const AaFont &font, const char *utf8) {
  if (!utf8) return 0;
  int w = 0;
  size_t pos = 0;
  while (utf8[pos] != '\0') {
    uint32_t cp = stUtf8Next(utf8, &pos);
    const AaGlyph *g = findAaGlyph(font, cp);
    if (!g) g = findAaGlyph(font, '?');
    if (g) w += g->advance;
  }
  return w;
}

static void measureAaTextY(const AaFont &font, const char *utf8, int &minY, int &maxY) {
  minY = 999;
  maxY = -999;
  size_t pos = 0;
  while (utf8 && utf8[pos] != '\0') {
    uint32_t cp = stUtf8Next(utf8, &pos);
    const AaGlyph *g = findAaGlyph(font, cp);
    if (!g) g = findAaGlyph(font, '?');
    if (g && g->h > 0) {
      if (g->yOff < minY) minY = g->yOff;
      if (g->yOff + (int)g->h > maxY) maxY = g->yOff + (int)g->h;
    }
  }
  if (minY > maxY) {
    minY = font.ascent / 3;
    maxY = font.ascent;
  }
}

static void fitAaText(const AaFont &font, const char *src, int maxW, char *dst, size_t dstCap) {
  if (!dstCap) return;
  if (!src) { dst[0] = '\0'; return; }
  if (maxW <= 0 || measureAaText(font, src) <= maxW) {
    stCopyCStr(dst, dstCap, src);
    return;
  }
  int ellW = measureAaText(font, "...");
  size_t pos = 0, lastGood = 0;
  int w = 0;
  while (src[pos] != '\0') {
    size_t prev = pos;
    uint32_t cp = stUtf8Next(src, &pos);
    const AaGlyph *g = findAaGlyph(font, cp);
    if (!g) g = findAaGlyph(font, '?');
    int adv = g ? g->advance : 0;
    if (w + adv + ellW > maxW) break;
    w += adv;
    if (pos + 4 <= dstCap) lastGood = pos;
    else { pos = prev; break; }
  }
  if (lastGood == 0) {
    dst[0] = '\0';
    return;
  }
  memcpy(dst, src, lastGood);
  memcpy(dst + lastGood, "...", 4);
}

static void drawAaGlyphMask(uint16_t *fb, const AaFont &font, const AaGlyph *g,
                            int gx, int gy, uint32_t tr, uint32_t tg, uint32_t tb, bool halfAlpha) {
  const uint8_t *bmp = font.bitmap + g->offset;
  int rowBytes = (g->w + 1) >> 1;
  for (int row = 0; row < g->h; row++) {
    int py = gy + row;
    if ((unsigned)py >= (unsigned)LCD_HEIGHT) continue;
    const uint8_t *srow = bmp + row * rowBytes;
    uint16_t *drow = fb + py * LCD_WIDTH;
    for (int col = 0; col < g->w; col++) {
      int px = gx + col;
      if ((unsigned)px >= (unsigned)LCD_WIDTH) continue;
      uint8_t packed = srow[col >> 1];
      uint8_t a = (col & 1) ? (packed & 0x0F) : (packed >> 4);
      if (!a) continue;
      if (halfAlpha) a = (uint8_t)((a * 3) >> 2);
      if (a) drow[px] = blendTo(drow[px], a, tr, tg, tb);
    }
  }
}

static void drawAaText(const AaFont &font, int x, int yOrigin, const char *utf8,
                       uint16_t color, bool shadow = false, int maxW = 0) {
  uint16_t *fb = gfx->getFramebuffer();
  if (!fb || !utf8 || utf8[0] == '\0') return;
  char fitBuf[128];
  const char *s = utf8;
  if (maxW > 0) {
    fitAaText(font, utf8, maxW, fitBuf, sizeof(fitBuf));
    s = fitBuf;
  }
  if (shadow) {
    int sx = x + 1, sy = yOrigin + 2;
    size_t pos = 0;
    while (s[pos] != '\0') {
      uint32_t cp = stUtf8Next(s, &pos);
      const AaGlyph *g = findAaGlyph(font, cp);
      if (!g) g = findAaGlyph(font, '?');
      if (!g) continue;
      if (g->w > 0 && g->h > 0) drawAaGlyphMask(fb, font, g, sx + g->xOff, sy + g->yOff, 0, 0, 0, true);
      sx += g->advance;
    }
  }
  uint32_t tr = (color >> 11) & 31;
  uint32_t tg = (color >> 5) & 63;
  uint32_t tb = color & 31;
  int cx = x;
  size_t pos = 0;
  while (s[pos] != '\0') {
    uint32_t cp = stUtf8Next(s, &pos);
    const AaGlyph *g = findAaGlyph(font, cp);
    if (!g) g = findAaGlyph(font, '?');
    if (!g) continue;
    if (g->w > 0 && g->h > 0) drawAaGlyphMask(fb, font, g, cx + g->xOff, yOrigin + g->yOff, tr, tg, tb, false);
    cx += g->advance;
  }
}

static void drawAaTextCentered(const AaFont &font, int yOrigin, const char *utf8,
                               uint16_t color, bool shadow = false, int maxW = 360) {
  char fitBuf[128];
  fitAaText(font, utf8, maxW, fitBuf, sizeof(fitBuf));
  int tw = measureAaText(font, fitBuf);
  int x = (LCD_WIDTH - tw) / 2;
  drawAaText(font, x, yOrigin, fitBuf, color, shadow, 0);
}

static void drawAaTextMidX(const AaFont &font, int cx, int yTop, int yBot, const char *utf8,
                           uint16_t color, bool shadow = false, int maxW = 0) {
  char fitBuf[128];
  const char *s = utf8;
  if (maxW > 0) {
    fitAaText(font, utf8, maxW, fitBuf, sizeof(fitBuf));
    s = fitBuf;
  }
  int tw = measureAaText(font, s);
  int minY, maxY;
  measureAaTextY(font, s, minY, maxY);
  int yOrigin = (yTop + yBot - (minY + maxY)) / 2;
  drawAaText(font, cx - tw / 2, yOrigin, s, color, shadow, 0);
}

static void drawAaTextMidY(const AaFont &font, int x, int yTop, int yBot, const char *utf8,
                           uint16_t color, bool alignRight = false, bool shadow = false, int maxW = 0) {
  char fitBuf[128];
  const char *s = utf8;
  if (maxW > 0) {
    fitAaText(font, utf8, maxW, fitBuf, sizeof(fitBuf));
    s = fitBuf;
  }
  int tw = measureAaText(font, s);
  int minY, maxY;
  measureAaTextY(font, s, minY, maxY);
  int yOrigin = (yTop + yBot - (minY + maxY)) / 2;
  drawAaText(font, alignRight ? (x - tw) : x, yOrigin, s, color, shadow, 0);
}

static void blendRoundedRect(uint16_t *fb, int x0, int y0, int x1, int y1, int r,
                             uint8_t rr, uint8_t gg, uint8_t bb, uint8_t alpha4) {
  if (!fb) return;
  uint32_t tr = rr >> 3, tg = gg >> 2, tb = bb >> 3;
  for (int y = y0; y <= y1; y++) {
    if ((unsigned)y >= (unsigned)LCD_HEIGHT) continue;
    int inset = 0;
    if (y < y0 + r) {
      int dy = (y0 + r) - y;
      inset = r - (int)sqrtf((float)max(0, r * r - dy * dy));
    } else if (y > y1 - r) {
      int dy = y - (y1 - r);
      inset = r - (int)sqrtf((float)max(0, r * r - dy * dy));
    }
    uint16_t *row = fb + y * LCD_WIDTH;
    int rx0 = max(0, x0 + inset);
    int rx1 = min(LCD_WIDTH - 1, x1 - inset);
    for (int x = rx0; x <= rx1; x++) {
      row[x] = blendTo(row[x], alpha4, tr, tg, tb);
    }
  }
}

static void drawStandalonePageDots(uint8_t activeDot) {
  // 3 indicators centered at y=432: active capsule 18x6, inactive 6x6, gap 10px (total 50px)
  int x = CENTER - 25;
  for (uint8_t i = 0; i < 3; i++) {
    if (i == activeDot) {
      gfx->fillRoundRect(x, 429, 18, 6, 3, RGB565_WHITE);
      x += 18 + 10;
    } else {
      gfx->fillCircle(x + 3, 432, 3, 0x52AA);
      x += 6 + 10;
    }
  }
}

static void drawStCloud(int cx, int cy, float s, uint16_t col) {
  int r1 = max(2, (int)lroundf(14.0f * s));
  int r2 = max(3, (int)lroundf(19.0f * s));
  int r3 = max(2, (int)lroundf(13.0f * s));
  gfx->fillCircle(cx - (int)lroundf(15.0f * s), cy - (int)lroundf(1.0f * s), r1, col);
  gfx->fillCircle(cx - (int)lroundf(2.0f * s), cy - (int)lroundf(9.0f * s), r2, col);
  gfx->fillCircle(cx + (int)lroundf(14.0f * s), cy - (int)lroundf(1.0f * s), r3, col);
  int rw = max(8, (int)lroundf(58.0f * s));
  int rh = max(4, (int)lroundf(19.0f * s));
  gfx->fillRoundRect(cx - rw / 2, cy - (int)lroundf(2.0f * s), rw, rh, max(2, rh / 2), col);
}

static void drawStSun(int cx, int cy, float s) {
  int r = max(4, (int)lroundf(19.0f * s));
  uint16_t *fb = gfx->getFramebuffer();
  if (fb) {
    int gr = (int)lroundf(r * 1.48f);
    uint32_t tr = 255 >> 3, tg = 210 >> 2, tb = 70 >> 3;
    for (int dy = -gr; dy <= gr; dy++) {
      int py = cy + dy;
      if ((unsigned)py >= (unsigned)LCD_HEIGHT) continue;
      int hw = (int)sqrtf((float)max(0, gr * gr - dy * dy));
      uint16_t *row = fb + py * LCD_WIDTH;
      for (int dx = -hw; dx <= hw; dx++) {
        int px = cx + dx;
        if ((unsigned)px >= (unsigned)LCD_WIDTH) continue;
        row[px] = blendTo(row[px], 4, tr, tg, tb);
      }
    }
  }
  uint16_t rayCol = rgb888To565(255, 218, 90);
  int thick = max(1, (int)lroundf(3.0f * s));
  for (int k = 0; k < 8; k++) {
    float ang = k * 0.785398163f;
    int x0 = cx + (int)lroundf(cosf(ang) * r * 1.25f);
    int y0 = cy + (int)lroundf(sinf(ang) * r * 1.25f);
    int x1 = cx + (int)lroundf(cosf(ang) * r * 1.68f);
    int y1 = cy + (int)lroundf(sinf(ang) * r * 1.68f);
    gfx->drawLine(x0, y0, x1, y1, rayCol);
    if (thick >= 2) {
      gfx->drawLine(x0 + 1, y0, x1 + 1, y1, rayCol);
      gfx->drawLine(x0, y0 + 1, x1, y1 + 1, rayCol);
    }
  }
  gfx->fillCircle(cx, cy, r, rgb888To565(255, 208, 64));
}

static void drawStMoon(int cx, int cy, float s) {
  int r = max(4, (int)lroundf(22.0f * s));
  int cutX = cx + (int)lroundf(r * 0.48f);
  int cutY = cy - (int)lroundf(r * 0.30f);
  int cutR = (int)lroundf(r * 0.85f);
  uint16_t moonCol = rgb888To565(255, 228, 140);
  uint16_t *fb = gfx->getFramebuffer();
  if (fb) {
    for (int dy = -r; dy <= r; dy++) {
      int py = cy + dy;
      if ((unsigned)py >= (unsigned)LCD_HEIGHT) continue;
      uint16_t *row = fb + py * LCD_WIDTH;
      for (int dx = -r; dx <= r; dx++) {
        int px = cx + dx;
        if ((unsigned)px >= (unsigned)LCD_WIDTH) continue;
        if (dx * dx + dy * dy <= r * r) {
          int cdx = px - cutX, cdy = py - cutY;
          if (cdx * cdx + cdy * cdy > cutR * cutR) {
            row[px] = moonCol;
          }
        }
      }
    }
  } else {
    gfx->fillCircle(cx, cy, r, moonCol);
  }
  if (s >= 0.6f) {
    uint16_t starCol = rgb888To565(255, 245, 200);
    gfx->fillCircle(cx + (int)lroundf(26 * s), cy - (int)lroundf(18 * s), max(1, (int)lroundf(2.5f * s)), starCol);
    gfx->fillCircle(cx + (int)lroundf(32 * s), cy - (int)lroundf(2 * s), max(1, (int)lroundf(1.8f * s)), starCol);
  }
}

static void drawStandaloneWeatherIcon(int cx, int cy, uint8_t icon, bool isDay, float scale) {
  uint16_t whiteCloud = rgb888To565(242, 248, 255);
  uint16_t backCloud = rgb888To565(202, 220, 242);
  uint16_t stormCloud = rgb888To565(188, 205, 228);
  uint16_t rainCol = rgb888To565(120, 208, 255);
  if (icon == ST_ICON_SUN) {
    if (isDay) drawStSun(cx, cy, scale);
    else drawStMoon(cx, cy, scale);
  } else if (icon == ST_ICON_PARTLY) {
    if (isDay) drawStSun(cx - (int)lroundf(16 * scale), cy - (int)lroundf(14 * scale), scale * 0.72f);
    else drawStMoon(cx - (int)lroundf(14 * scale), cy - (int)lroundf(12 * scale), scale * 0.72f);
    drawStCloud(cx + (int)lroundf(6 * scale), cy + (int)lroundf(9 * scale), scale * 0.96f, whiteCloud);
  } else if (icon == ST_ICON_CLOUD) {
    drawStCloud(cx - (int)lroundf(9 * scale), cy - (int)lroundf(6 * scale), scale * 0.85f, backCloud);
    drawStCloud(cx + (int)lroundf(6 * scale), cy + (int)lroundf(8 * scale), scale * 0.98f, whiteCloud);
  } else if (icon == ST_ICON_FOG) {
    drawStCloud(cx, cy - (int)lroundf(8 * scale), scale * 0.95f, rgb888To565(224, 236, 248));
    uint16_t fCol = rgb888To565(206, 222, 240);
    int fw = max(8, (int)lroundf(66 * scale));
    int fh = max(2, (int)lroundf(5 * scale));
    for (int i = 0; i < 3; i++) {
      gfx->fillRoundRect(cx - fw / 2, cy + (int)lroundf((15 + i * 10) * scale), fw, fh, fh / 2, fCol);
    }
  } else if (icon == ST_ICON_DRIZZLE || icon == ST_ICON_RAIN || icon == ST_ICON_HEAVY_RAIN) {
    drawStCloud(cx, cy - (int)lroundf(10 * scale), scale * 0.96f, icon == ST_ICON_HEAVY_RAIN ? stormCloud : whiteCloud);
    int drops = (icon == ST_ICON_DRIZZLE) ? 3 : ((icon == ST_ICON_RAIN) ? 4 : 5);
    int span = (int)lroundf((drops - 1) * 12 * scale);
    int dl = max(4, (int)lroundf((icon == ST_ICON_DRIZZLE ? 10 : 17) * scale));
    for (int i = 0; i < drops; i++) {
      int dx = -span / 2 + (drops > 1 ? (i * span) / (drops - 1) : 0);
      int rx0 = cx + dx, ry0 = cy + (int)lroundf(15 * scale);
      int rx1 = rx0 - (int)lroundf(6 * scale), ry1 = ry0 + dl;
      gfx->drawLine(rx0, ry0, rx1, ry1, rainCol);
      if (scale >= 0.6f) {
        gfx->drawLine(rx0 + 1, ry0, rx1 + 1, ry1, rainCol);
        gfx->drawLine(rx0 + 2, ry0, rx1 + 2, ry1, rainCol);
      }
    }
  } else if (icon == ST_ICON_STORM) {
    drawStCloud(cx, cy - (int)lroundf(11 * scale), scale * 0.96f, stormCloud);
    int bx = cx, by = cy + (int)lroundf(10 * scale);
    uint16_t bCol = rgb888To565(255, 214, 56);
    gfx->fillTriangle(
      bx + (int)lroundf(4 * scale), by,
      bx - (int)lroundf(10 * scale), by + (int)lroundf(18 * scale),
      bx + (int)lroundf(2 * scale), by + (int)lroundf(18 * scale), bCol);
    gfx->fillTriangle(
      bx + (int)lroundf(1 * scale), by + (int)lroundf(14 * scale),
      bx + (int)lroundf(14 * scale), by + (int)lroundf(14 * scale),
      bx - (int)lroundf(6 * scale), by + (int)lroundf(36 * scale), bCol);
    if (scale >= 0.6f) {
      int rx = (int)lroundf(22 * scale);
      gfx->drawLine(cx - rx, by + (int)lroundf(6 * scale), cx - rx - 5, by + (int)lroundf(22 * scale), rainCol);
      gfx->drawLine(cx + rx, by + (int)lroundf(6 * scale), cx + rx - 5, by + (int)lroundf(22 * scale), rainCol);
    }
  } else if (icon == ST_ICON_SNOW) {
    drawStCloud(cx, cy - (int)lroundf(10 * scale), scale * 0.96f, whiteCloud);
    int sr = max(2, (int)lroundf(3.5f * scale));
    const int sx[5] = {-20, 0, 20, -10, 10};
    const int sy[5] = {20, 26, 20, 36, 36};
    for (int i = 0; i < 5; i++) {
      gfx->fillCircle(cx + (int)lroundf(sx[i] * scale), cy + (int)lroundf(sy[i] * scale), sr, RGB565_WHITE);
    }
  } else {
    drawStCloud(cx, cy, scale, whiteCloud);
  }
}

static void drawWeatherGradientBg(uint16_t *fb, bool isDay, uint8_t icon) {
  if (!fb) { gfx->fillScreen(RGB565_BLACK); return; }
  uint8_t cTop[3], cMid[3], cBot[3];
  if (!isDay) {
    cTop[0] = 8;  cTop[1] = 14; cTop[2] = 34;
    cMid[0] = 16; cMid[1] = 30; cMid[2] = 66;
    cBot[0] = 8;  cBot[1] = 12; cBot[2] = 24;
  } else if (icon == ST_ICON_SUN || icon == ST_ICON_PARTLY) {
    cTop[0] = 12; cTop[1] = 48; cTop[2] = 108;
    cMid[0] = 24; cMid[1] = 82; cMid[2] = 146;
    cBot[0] = 10; cBot[1] = 32; cBot[2] = 68;
  } else if (icon == ST_ICON_DRIZZLE || icon == ST_ICON_RAIN || icon == ST_ICON_HEAVY_RAIN || icon == ST_ICON_STORM) {
    cTop[0] = 12; cTop[1] = 26; cTop[2] = 50;
    cMid[0] = 24; cMid[1] = 46; cMid[2] = 78;
    cBot[0] = 10; cBot[1] = 18; cBot[2] = 34;
  } else if (icon == ST_ICON_SNOW) {
    cTop[0] = 24; cTop[1] = 52; cTop[2] = 90;
    cMid[0] = 42; cMid[1] = 78; cMid[2] = 120;
    cBot[0] = 16; cBot[1] = 32; cBot[2] = 58;
  } else {
    cTop[0] = 22; cTop[1] = 38; cTop[2] = 60;
    cMid[0] = 38; cMid[1] = 58; cMid[2] = 86;
    cBot[0] = 16; cBot[1] = 24; cBot[2] = 40;
  }

  for (int y = 0; y < LCD_HEIGHT; y++) {
    float t = (float)y / (float)(LCD_HEIGHT - 1);
    float rgb[3];
    for (int ch = 0; ch < 3; ch++) {
      if (t <= 0.55f) {
        float u = t / 0.55f;
        rgb[ch] = cTop[ch] + (cMid[ch] - cTop[ch]) * u;
      } else {
        float u = (t - 0.55f) / 0.45f;
        rgb[ch] = cMid[ch] + (cBot[ch] - cMid[ch]) * u;
      }
    }
    if (y > 350) {
      float vt = (float)(y - 350) / 95.0f;
      if (vt > 1.0f) vt = 1.0f;
      float k = 0.85f * vt;
      rgb[0] = rgb[0] * (1.0f - k) + 8.0f * k;
      rgb[1] = rgb[1] * (1.0f - k) + 12.0f * k;
      rgb[2] = rgb[2] * (1.0f - k) + 20.0f * k;
    }
    uint16_t px = rgb888To565((uint8_t)rgb[0], (uint8_t)rgb[1], (uint8_t)rgb[2]);
    uint16_t *row = fb + y * LCD_WIDTH;
    for (int x = 0; x < LCD_WIDTH; x++) row[x] = px;
  }

  if (!isDay && (icon == ST_ICON_SUN || icon == ST_ICON_PARTLY)) {
    uint16_t star = rgb888To565(220, 224, 210);
    gfx->fillCircle(128, 86, 1, star);
    gfx->fillCircle(342, 74, 2, star);
    gfx->fillCircle(376, 132, 1, star);
    gfx->fillCircle(96, 152, 1, star);
    gfx->fillCircle(318, 186, 1, star);
  }
}

static uint8_t stGetStockTotalPages() {
  uint8_t cnt = 1;
  if (stDataMutex && xSemaphoreTake(stDataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    cnt = stCfg.stockCount;
    xSemaphoreGive(stDataMutex);
  } else {
    cnt = stCfg.stockCount;
  }
  uint8_t total = (uint8_t)((cnt + ST_STOCKS_PER_PAGE - 1) / ST_STOCKS_PER_PAGE);
  return total < 1 ? 1 : total;
}

static void drawStandaloneClock() {
  static const char *WEEKDAYS[7] = {"週日", "週一", "週二", "週三", "週四", "週五", "週六"};
  StConfig cfgSnap;
  StWeatherData wxSnap;
  StQuoteData q0Snap;
  if (stDataMutex && xSemaphoreTake(stDataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    cfgSnap = stCfg;
    wxSnap = stWeather;
    q0Snap = stQuotes[0];
    xSemaphoreGive(stDataMutex);
  } else {
    cfgSnap = stCfg;
    wxSnap = stWeather;
    q0Snap = stQuotes[0];
  }

  gfx->fillScreen(RGB565_BLACK);

  // Subtle circular watch dial tick ring
  for (int i = 0; i < 60; i++) {
    float ang = (i * 6.0f - 90.0f) * 0.0174532925f;
    float ca = cosf(ang), sa = sinf(ang);
    bool isHour = ((i % 5) == 0);
    int rIn = isHour ? 210 : 215;
    int rOut = 220;
    uint16_t col = isHour ? 0x6B4D : 0x2945;
    int x0 = CENTER + (int)lroundf(ca * rIn);
    int y0 = CENTER + (int)lroundf(sa * rIn);
    int x1 = CENTER + (int)lroundf(ca * rOut);
    int y1 = CENTER + (int)lroundf(sa * rOut);
    gfx->drawLine(x0, y0, x1, y1, col);
    if (isHour) gfx->drawLine(x0 + 1, y0, x1 + 1, y1, col);
  }

  drawBatteryBadge();

  struct tm tmNow;
  bool timeOk = getLocalTime(&tmNow, 0) && (tmNow.tm_year + 1900 >= 2020);
  if (timeOk) {
    char dateBuf[48];
    snprintf(dateBuf, sizeof(dateBuf), "%d月%d日 %s",
             tmNow.tm_mon + 1, tmNow.tm_mday, WEEKDAYS[tmNow.tm_wday % 7]);
    drawAaTextCentered(FONT_AA_28, 68, dateBuf, 0xCE7F, false, 320);

    char hmBuf[12];
    snprintf(hmBuf, sizeof(hmBuf), "%02d:%02d", tmNow.tm_hour, tmNow.tm_min);
    if (!ecoActive) {
      char secBuf[8];
      snprintf(secBuf, sizeof(secBuf), ":%02d", tmNow.tm_sec);
      int wHm = measureAaText(FONT_AA_76, hmBuf);
      int wSec = measureAaText(FONT_AA_28, secBuf);
      int startX = (LCD_WIDTH - (wHm + 4 + wSec)) / 2;
      drawAaText(FONT_AA_76, startX, 96, hmBuf, RGB565_WHITE, false, 0);
      drawAaText(FONT_AA_28, startX + wHm + 4, 154, secBuf, 0x9CF3, false, 0);
    } else {
      drawAaTextCentered(FONT_AA_76, 96, hmBuf, RGB565_WHITE, false, 380);
    }
  } else {
    drawAaTextCentered(FONT_AA_28, 68, "NTP 校時中...", 0x9CF3, false, 320);
    drawAaTextCentered(FONT_AA_76, 96, "--:--", RGB565_WHITE, false, 380);
  }

  // Weather summary capsule
  gfx->fillRoundRect(76, 250, 314, 64, 32, 0x10A3);
  gfx->drawRoundRect(76, 250, 314, 64, 32, 0x4228);
  if (wxSnap.valid) {
    drawStandaloneWeatherIcon(118, 282, wxSnap.icon, wxSnap.isDay, 0.36f);
    char wxLine[96];
    snprintf(wxLine, sizeof(wxLine), "%s  %d°C  %s", cfgSnap.city, wxSnap.temp, wxSnap.desc);
    drawAaTextMidY(FONT_AA_20, 148, 250, 314, wxLine, RGB565_WHITE, false, false, 224);
  } else {
    drawAaTextMidX(FONT_AA_20, CENTER, 250, 314, "載入天氣中...", 0x9CF3, false, 260);
  }

  // Quick first stock ticker or standalone label
  if (cfgSnap.stockCount > 0 && q0Snap.valid) {
    char pBuf[24], pctBuf[20], leftBuf[48];
    stFormatPrice(q0Snap.price, cfgSnap.stocks[0].market, q0Snap.valid, pBuf, sizeof(pBuf));
    snprintf(leftBuf, sizeof(leftBuf), "%s  %s%s  ",
             cfgSnap.stocks[0].disp, q0Snap.isUsd ? "$" : "", pBuf);
    snprintf(pctBuf, sizeof(pctBuf), "%+.2f%%", q0Snap.pct);
    uint16_t pctCol = (q0Snap.pct >= 0.0f) ? 0xFA8A : 0x274F;
    int lw = measureAaText(FONT_AA_20, leftBuf);
    int pw = measureAaText(FONT_AA_20, pctBuf);
    int sx = (LCD_WIDTH - (lw + pw)) / 2;
    drawAaTextMidY(FONT_AA_20, sx, 336, 374, leftBuf, 0xE77F, false, false, 0);
    drawAaTextMidY(FONT_AA_20, sx + lw, 336, 374, pctBuf, pctCol, false, false, 0);
  } else {
    const char *sub = (WiFi.status() == WL_CONNECTED) ? "獨立模式" : "無網路";
    drawAaTextMidX(FONT_AA_20, CENTER, 336, 374, sub, 0x8410, false, 240);
  }

  drawStandalonePageDots(0);
}

static void clockScreen() {
  gfx = (gfx == gfx0) ? gfx1 : gfx0;
  drawStandaloneClock();
  submitFlush(gfx);
}

static void drawStandaloneWeather() {
  static const char *WEEKDAYS[7] = {"週日", "週一", "週二", "週三", "週四", "週五", "週六"};
  StConfig cfgSnap;
  StWeatherData wxSnap;
  if (stDataMutex && xSemaphoreTake(stDataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    cfgSnap = stCfg;
    wxSnap = stWeather;
    xSemaphoreGive(stDataMutex);
  } else {
    cfgSnap = stCfg;
    wxSnap = stWeather;
  }

  uint16_t *fb = gfx->getFramebuffer();
  if (!wxSnap.valid) {
    drawWeatherGradientBg(fb, false, ST_ICON_CLOUD);
    drawBatteryBadge();
    drawAaTextCentered(FONT_AA_28, 130, cfgSnap.city, RGB565_WHITE, true, 300);
    drawAaTextCentered(FONT_AA_20, 210, "載入天氣中...", 0xCE7F, true, 300);
    drawStandalonePageDots(1);
    return;
  }

  drawWeatherGradientBg(fb, wxSnap.isDay, wxSnap.icon);
  drawBatteryBadge();

  struct tm tmNow;
  if (getLocalTime(&tmNow, 0) && (tmNow.tm_year + 1900 >= 2020)) {
    char dtBuf[48];
    snprintf(dtBuf, sizeof(dtBuf), "%d/%d %s %02d:%02d",
             tmNow.tm_mon + 1, tmNow.tm_mday, WEEKDAYS[tmNow.tm_wday % 7], tmNow.tm_hour, tmNow.tm_min);
    drawAaTextCentered(FONT_AA_20, 32, dtBuf, 0xEF5F, true, 280);
  }

  drawAaTextCentered(FONT_AA_28, 56, cfgSnap.city, RGB565_WHITE, true, 284);
  drawStandaloneWeatherIcon(124, 170, wxSnap.icon, wxSnap.isDay, 0.96f);

  char tempBuf[16];
  snprintf(tempBuf, sizeof(tempBuf), "%d°", wxSnap.temp);
  int tempW = measureAaText(FONT_AA_76, tempBuf);
  drawAaText(FONT_AA_76, 200, 82, tempBuf, RGB565_WHITE, true, 0);
  if (200 + tempW + 28 < 420) {
    drawAaText(FONT_AA_28, 200 + tempW + 2, 108, "C", 0xEF5F, true, 0);
  }
  drawAaText(FONT_AA_28, 204, 184, wxSnap.desc, RGB565_WHITE, true, 200);

  char hiloBuf[64];
  snprintf(hiloBuf, sizeof(hiloBuf), "最高 %d°  最低 %d°  體感 %d°", wxSnap.hi, wxSnap.lo, wxSnap.feels);
  drawAaTextCentered(FONT_AA_20, 240, hiloBuf, 0xF7DF, true, 384);

  // Dark frosted-glass detail card (y=290..376)
  blendRoundedRect(fb, 60, 290, 406, 376, 20, 6, 14, 28, 10);
  gfx->drawRoundRect(60, 290, 347, 87, 20, 0x7BEF);
  gfx->drawFastVLine(175, 304, 59, 0x52AA);
  gfx->drawFastVLine(291, 304, 59, 0x52AA);

  char vHum[16], vPop[16], vWind[20];
  snprintf(vHum, sizeof(vHum), "%d%%", wxSnap.hum);
  snprintf(vPop, sizeof(vPop), "%d%%", wxSnap.pop);
  snprintf(vWind, sizeof(vWind), "%d km/h", wxSnap.wind);

  drawAaTextMidX(FONT_AA_20, 117, 298, 330, "濕度", 0xCE7F, true, 100);
  drawAaTextMidX(FONT_AA_20, 117, 330, 368, vHum, RGB565_WHITE, true, 100);
  drawAaTextMidX(FONT_AA_20, 233, 298, 330, "降雨機率", 0xCE7F, true, 104);
  drawAaTextMidX(FONT_AA_20, 233, 330, 368, vPop, RGB565_WHITE, true, 104);
  drawAaTextMidX(FONT_AA_20, 349, 298, 330, "風速", 0xCE7F, true, 104);
  drawAaTextMidX(FONT_AA_20, 349, 330, 368, vWind, RGB565_WHITE, true, 104);

  drawStandalonePageDots(1);
}

static void stSparkLine(int x0, int y0, int x1, int y1, uint16_t col) {
  gfx->drawLine(x0, y0, x1, y1, col);
  gfx->drawLine(x0, y0 + 1, x1, y1 + 1, col);
}

static void drawStandaloneStock() {
  StConfig cfgSnap;
  StQuoteData qSnap[MAX_ST_STOCKS];
  if (stDataMutex && xSemaphoreTake(stDataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    cfgSnap = stCfg;
    memcpy(qSnap, stQuotes, sizeof(qSnap));
    xSemaphoreGive(stDataMutex);
  } else {
    cfgSnap = stCfg;
    memcpy(qSnap, stQuotes, sizeof(qSnap));
  }

  gfx->fillScreen(RGB565_BLACK);
  drawBatteryBadge();

  uint8_t totalPages = (uint8_t)((cfgSnap.stockCount + ST_STOCKS_PER_PAGE - 1) / ST_STOCKS_PER_PAGE);
  if (totalPages < 1) totalPages = 1;
  if (stStockSubIdx >= totalPages) stStockSubIdx = totalPages - 1;

  if (totalPages > 1) {
    char pgBuf[16];
    snprintf(pgBuf, sizeof(pgBuf), "%u/%u", (unsigned)(stStockSubIdx + 1), (unsigned)totalPages);
    drawAaTextMidX(FONT_AA_20, CENTER, 34, 66, pgBuf, 0xCE7F, false, 100);
  }

  int startIdx = stStockSubIdx * ST_STOCKS_PER_PAGE;
  int countOnPage = min((int)ST_STOCKS_PER_PAGE, (int)cfgSnap.stockCount - startIdx);
  if (countOnPage <= 0) {
    drawAaTextCentered(FONT_AA_20, 210, "載入資料中...", 0x9CF3, false, 280);
    drawStandalonePageDots(2);
    return;
  }

  for (int row = 0; row < countOnPage; row++) {
    int qi = startIdx + row;
    const StStockDef &sd = cfgSnap.stocks[qi];
    const StQuoteData &q = qSnap[qi];
    const int x0 = 70, x1 = 396;
    const int y0 = 76 + row * 78;

    if (row > 0) {
      gfx->drawFastHLine(74, y0 - 6, 319, 0x31A8);
    }

    // Top row: symbol + market tag (left), mini 44x24 sparkline (center), price (right)
    char symFit[24];
    fitAaText(FONT_AA_28, sd.disp, 110, symFit, sizeof(symFit));
    int symW = measureAaText(FONT_AA_28, symFit);
    drawAaTextMidY(FONT_AA_28, x0, y0, y0 + 32, symFit, RGB565_WHITE, false, false, 0);

    int tagX = x0 + symW + 5;
    if (tagX + 18 <= 200) {
      const char *tLbl = (sd.market == ST_MKT_TW) ? "台" : ((sd.market == ST_MKT_CRYPTO) ? "幣" : "美");
      uint16_t tCol = (sd.market == ST_MKT_TW) ? 0x1A7B : ((sd.market == ST_MKT_CRYPTO) ? 0xB281 : 0x0BB5);
      gfx->fillRoundRect(tagX, y0 + 7, 18, 18, 4, tCol);
      drawAaTextMidX(FONT_AA_14, tagX + 9, y0 + 7, y0 + 25, tLbl, RGB565_WHITE, false, 0);
    }

    uint16_t lineCol = 0x94B2;
    uint16_t pillCol = 0x4AAA;
    char pctBuf[20] = "--";
    if (q.valid) {
      if (q.pct >= 0.0f) {
        lineCol = 0xFA8A;
        pillCol = 0xD127;
        snprintf(pctBuf, sizeof(pctBuf), "+%.2f%%", q.pct);
      } else {
        lineCol = 0x274F;
        pillCol = 0x1449;
        snprintf(pctBuf, sizeof(pctBuf), "%.2f%%", q.pct);
      }
    }

    if (q.valid && q.ptsCount >= 2) {
      const int sx = 206, sy = y0 + 4, sw = 44, sh = 24;
      float mn = q.prev, mx = q.prev;
      for (int i = 0; i < q.ptsCount; i++) {
        if (q.pts[i] < mn) mn = q.pts[i];
        if (q.pts[i] > mx) mx = q.pts[i];
      }
      float sp = mx - mn;
      if (sp < 1e-6f) sp = 1e-6f;
      int ry = sy + sh - (int)lroundf(((q.prev - mn) / sp) * (sh - 6)) - 3;
      for (int dx = 0; dx < sw; dx += 6) {
        gfx->drawFastHLine(sx + dx, ry, min(3, sw - dx), 0x632C);
      }
      for (int i = 0; i + 1 < q.ptsCount; i++) {
        int px0 = sx + (i * sw) / (q.ptsCount - 1);
        int py0 = sy + sh - (int)lroundf(((q.pts[i] - mn) / sp) * (sh - 6)) - 3;
        int px1 = sx + ((i + 1) * sw) / (q.ptsCount - 1);
        int py1 = sy + sh - (int)lroundf(((q.pts[i + 1] - mn) / sp) * (sh - 6)) - 3;
        stSparkLine(px0, py0, px1, py1, lineCol);
      }
    }

    char pNum[24], pBuf[28];
    stFormatPrice(q.price, sd.market, q.valid, pNum, sizeof(pNum));
    snprintf(pBuf, sizeof(pBuf), "%s%s", (q.valid && q.isUsd) ? "$" : "", pNum);
    drawAaTextMidY(FONT_AA_28, x1, y0, y0 + 32, pBuf, RGB565_WHITE, true, false, 140);

    // Bottom row: name (left), yesterday close + pct pill (right)
    const int byTop = y0 + 36, byBot = y0 + 64;
    drawAaTextMidY(FONT_AA_20, x0, byTop, byBot, sd.name, 0xD71F, false, false, 112);

    const int px0 = 304, px1 = 396;
    gfx->fillRoundRect(px0, byTop, px1 - px0, byBot - byTop, 8, pillCol);
    drawAaTextMidX(FONT_AA_20, (px0 + px1) / 2, byTop, byBot, pctBuf, RGB565_WHITE, false, 84);

    char prevNum[24], prevBuf[32];
    stFormatPrice(q.prev, sd.market, q.valid, prevNum, sizeof(prevNum));
    snprintf(prevBuf, sizeof(prevBuf), "昨 %s", prevNum);
    drawAaTextMidY(FONT_AA_20, px0 - 6, byTop, byBot, prevBuf, 0xE77F, true, false, 118);
  }

  drawStandalonePageDots(2);
}

static bool stHttpGetToBuf(const char *url, bool isHttps, size_t *outLen) {
  if (!stHttpBuf) return false;
  *outLen = 0;
  WiFiClientSecure secClient;
  WiFiClient plainClient;
  HTTPClient http;
  http.useHTTP10(true);
  http.setConnectTimeout(4000);
  http.setTimeout(6000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

  bool begun = false;
  if (isHttps) {
    secClient.setInsecure();
    begun = http.begin(secClient, url);
  } else {
    begun = http.begin(plainClient, url);
  }
  if (!begun) return false;

  http.addHeader("User-Agent", "Mozilla/5.0 NowPlayingESP32/1.0");
  http.addHeader("Accept", "application/json");
  http.addHeader("Accept-Encoding", "identity");

  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    http.end();
    return false;
  }

  WiFiClient *stream = http.getStreamPtr();
  int remaining = http.getSize();
  size_t total = 0;
  uint32_t t0 = millis();
  while ((remaining < 0 || remaining > 0) && total < ST_HTTP_BUF_SIZE - 1) {
    if (!standaloneActive || otaActive || screenOff || pcTcpConnected || WiFi.status() != WL_CONNECTED) {
      http.end();
      return false;
    }
    if (millis() - t0 > 6000UL) break;
    size_t avail = stream->available();
    if (avail > 0) {
      size_t want = avail;
      if (want > (ST_HTTP_BUF_SIZE - 1 - total)) want = ST_HTTP_BUF_SIZE - 1 - total;
      int n = stream->readBytes((uint8_t *)(stHttpBuf + total), want);
      if (n > 0) {
        total += (size_t)n;
        if (remaining > 0) remaining -= n;
        t0 = millis();
      }
    } else if (!stream->connected()) {
      break;
    } else {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
  http.end();
  stHttpBuf[total] = '\0';
  *outLen = total;
  return total > 0;
}

static bool stFetchOneYahoo(const char *sym, StQuoteData &out) {
  char encSym[48];
  stUrlEncode(sym, encSym, sizeof(encSym));
  static const char *HOSTS[2] = {"query1.finance.yahoo.com", "query2.finance.yahoo.com"};
  char url[192];
  for (int h = 0; h < 2; h++) {
    if (!standaloneActive || otaActive || screenOff || pcTcpConnected || WiFi.status() != WL_CONNECTED) return false;
    snprintf(url, sizeof(url), "https://%s/v8/finance/chart/%s?range=1d&interval=30m&includePrePost=false", HOSTS[h], encSym);
    size_t n = 0;
    if (stHttpGetToBuf(url, true, &n) && stParseYahooChartJson(stHttpBuf, out)) {
      return true;
    }
  }
  return false;
}

static void standaloneNetTask(void *) {
  for (;;) {
    if (!standaloneActive || otaActive || screenOff || pcTcpConnected || WiFi.status() != WL_CONNECTED) {
      standaloneFetching = false;
      vTaskDelay(pdMS_TO_TICKS(400));
      continue;
    }

    if (stForceNetRefresh) {
      stForceNetRefresh = false;
      stWeatherNextMs = 0;
      stStockNextMs = 0;
    }

    StConfig cfgSnap;
    bool hasWx = false;
    if (xSemaphoreTake(stDataMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      cfgSnap = stCfg;
      hasWx = stWeather.valid;
      xSemaphoreGive(stDataMutex);
    } else {
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }

    if (!stNtpStarted || stNtpOffset != cfgSnap.utcOffsetSec) {
      stNtpOffset = cfgSnap.utcOffsetSec;
      stNtpStarted = true;
      configTime(stNtpOffset, 0, "pool.ntp.org", "time.google.com", "time.nist.gov");
    }

    uint32_t now = millis();
    bool needGeo = (!cfgSnap.hasCoords && !stIpGeoDone && stIpGeoFails < 2);
    bool needWx = (!hasWx || stWeatherNextMs == 0 || (int32_t)(now - stWeatherNextMs) >= 0);
    bool needStk = (stStockNextMs == 0 || (int32_t)(now - stStockNextMs) >= 0);

    if (!needGeo && !needWx && !needStk) {
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    standaloneFetching = true;
    vTaskDelay(pdMS_TO_TICKS(35));  // allow Core 1 to boost CPU to 240MHz and disable Wi-Fi modem sleep

    if (needGeo && standaloneActive && !otaActive && !screenOff && !pcTcpConnected) {
      size_t n = 0;
      float lat = 0.0f, lon = 0.0f;
      int32_t off = 28800;
      char city[40] = "";
      if (stHttpGetToBuf("http://ip-api.com/json/?fields=status,city,lat,lon,offset", false, &n) &&
          stParseIpApiJson(stHttpBuf, lat, lon, off, city, sizeof(city))) {
        stIpGeoDone = true;
        if (xSemaphoreTake(stDataMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
          if (!stCfg.hasCoords) {
            stCfg.hasCoords = true;
            stCfg.lat = lat;
            stCfg.lon = lon;
            stCfg.utcOffsetSec = off;
            stCopyCStr(stCfg.city, sizeof(stCfg.city), city);
            cfgSnap = stCfg;
          }
          xSemaphoreGive(stDataMutex);
        }
        stWeatherDirty = true;
      } else {
        stIpGeoFails++;
      }
    }

    if (needWx && standaloneActive && !otaActive && !screenOff && !pcTcpConnected) {
      char url[280];
      snprintf(url, sizeof(url),
               "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
               "&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,wind_speed_10m,is_day"
               "&daily=temperature_2m_max,temperature_2m_min,precipitation_probability_max"
               "&timezone=auto&forecast_days=1",
               cfgSnap.lat, cfgSnap.lon);
      size_t n = 0;
      StWeatherData wxNew;
      if (stHttpGetToBuf(url, true, &n) && stParseOpenMeteoJson(stHttpBuf, wxNew)) {
        wxNew.fetchedMs = millis();
        if (xSemaphoreTake(stDataMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
          stWeather = wxNew;
          if (!stCfg.hasCoords) stCfg.utcOffsetSec = wxNew.utcOffsetSec;
          xSemaphoreGive(stDataMutex);
        }
        if (wxNew.utcOffsetSec != stNtpOffset) {
          stNtpOffset = wxNew.utcOffsetSec;
          configTime(stNtpOffset, 0, "pool.ntp.org", "time.google.com", "time.nist.gov");
        }
        stWeatherDirty = true;
        stWeatherNextMs = millis() + ST_WEATHER_EVERY_MS;
      } else {
        stWeatherNextMs = millis() + 60000UL;
      }
    }

    if (needStk && standaloneActive && !otaActive && !screenOff && !pcTcpConnected) {
      bool aborted = false;
      for (uint8_t i = 0; i < cfgSnap.stockCount; i++) {
        if (!standaloneActive || otaActive || screenOff || pcTcpConnected || WiFi.status() != WL_CONNECTED) {
          aborted = true;
          break;
        }
        StQuoteData qNew;
        bool ok = stFetchOneYahoo(cfgSnap.stocks[i].yfSym, qNew);
        if (!ok && cfgSnap.stocks[i].market == ST_MKT_TW) {
          size_t sl = strlen(cfgSnap.stocks[i].yfSym);
          if (sl > 3 && strcmp(cfgSnap.stocks[i].yfSym + sl - 3, ".TW") == 0) {
            char alt[28];
            snprintf(alt, sizeof(alt), "%sO", cfgSnap.stocks[i].yfSym);
            ok = stFetchOneYahoo(alt, qNew);
          }
        }
        if (ok) {
          if (xSemaphoreTake(stDataMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            stQuotes[i] = qNew;
            xSemaphoreGive(stDataMutex);
          }
          if (((i + 1) % 4) == 0) stStockDirty = true;
        }
        vTaskDelay(pdMS_TO_TICKS(40));
      }
      if (!aborted) {
        stStockDirty = true;
        stStockNextMs = millis() + ST_STOCK_EVERY_MS;
      }
    }

    standaloneFetching = false;
    vTaskDelay(pdMS_TO_TICKS(300));
  }
}

static void weatherScreen() {
  gfx = (gfx == gfx0) ? gfx1 : gfx0;
  if (standaloneActive) {
    drawStandaloneWeather();
    submitFlush(gfx);
    return;
  }
  uint16_t *fb = gfx->getFramebuffer();
  if (hasWeather && weatherBuf && fb) {
    memcpy(fb, weatherBuf, (size_t)LCD_WIDTH * LCD_HEIGHT * sizeof(uint16_t));
  } else {
    gfx->fillScreen(RGB565_BLACK);
    gfx->setFont(u8g2_font_helvB18_tr);
    gfx->setTextSize(1);
    drawCentered("Weather", 190, 0x7BEF, 300);
    gfx->setFont(u8g2_font_helvB14_tr);
    drawCentered("Loading...", 235, 0x9CF3, 300);
  }
  drawBatteryBadge();
  drawControls(BTN_IDLE_Y, musicPlaying);
  submitFlush(gfx);
}

static void stockScreen() {
  gfx = (gfx == gfx0) ? gfx1 : gfx0;
  if (standaloneActive) {
    drawStandaloneStock();
    submitFlush(gfx);
    return;
  }
  uint16_t *fb = gfx->getFramebuffer();
  if (hasStock && stockBuf && fb) {
    memcpy(fb, stockBuf, (size_t)LCD_WIDTH * LCD_HEIGHT * sizeof(uint16_t));
  } else {
    gfx->fillScreen(RGB565_BLACK);
    gfx->setFont(u8g2_font_helvB18_tr);
    gfx->setTextSize(1);
    drawCentered("Stocks", 190, 0x7BEF, 300);
    gfx->setFont(u8g2_font_helvB14_tr);
    drawCentered("Loading...", 235, 0x9CF3, 300);
  }
  drawBatteryBadge();
  drawControls(BTN_IDLE_Y, musicPlaying);
  submitFlush(gfx);
}

static void drawOtaScreen(int pct, const char *subtitle) {
  waitFlush();
  gfx = gfx0;
  gfx0->fillScreen(RGB565_BLACK);
  gfx0->setFont(u8g2_font_helvB18_tr);
  gfx0->setTextSize(1);
  drawCentered("Firmware Update", 165, RGB565_WHITE, 340);

  int p = constrain(pct, 0, 100);
  gfx0->drawRoundRect(78, 206, 310, 22, 8, RGB565_WHITE);
  int fw = (302 * p) / 100;
  if (fw > 2) gfx0->fillRoundRect(82, 210, fw, 14, 5, 0x07E0);

  String ps = String(p) + "%";
  drawCentered(ps, 268, RGB565_WHITE, 200);
  gfx0->setFont(u8g2_font_helvB14_tr);
  drawCentered(String(subtitle), 310, 0xBDF7, 340);
  gfx0->flush();
}

static int ytJpegDrawCb(JPEGDRAW *pDraw) {
  if (!ytFrameBuf || !pDraw || !pDraw->pPixels) return 0;
  int x = pDraw->x;
  int y = pDraw->y;
  int dw = pDraw->iWidth;
  int dh = pDraw->iHeight;
  if (x >= YT_W || y >= YT_H || x + dw <= 0 || y + dh <= 0) return 1;
  int srcX = (x < 0) ? -x : 0;
  int dstX = (x < 0) ? 0 : x;
  int copyW = min(dw - srcX, YT_W - dstX);
  if (copyW <= 0) return 1;
  for (int r = 0; r < dh; r++) {
    int ry = y + r;
    if ((unsigned)ry < (unsigned)YT_H) {
      memcpy(ytFrameBuf + ry * YT_W + dstX, pDraw->pPixels + r * dw + srcX, (size_t)copyW * sizeof(uint16_t));
    }
  }
  return 1;
}

static void renderYoutubeFrame() {
  gfx = (gfx == gfx0) ? gfx1 : gfx0;
  uint16_t *fb = gfx->getFramebuffer();

  if (ytFullscreen && ytHasFrame && ytFrameBuf && fb) {
    ytChromeDirty = 2;
    for (int y = 0; y < LCD_HEIGHT; y++) {
      int x0 = circleX0[y];
      int x1 = circleX1[y];
      uint16_t *drow = fb + y * LCD_WIDTH;
      if (x0 > x1) {
        memset(drow, 0, LCD_WIDTH * sizeof(uint16_t));
        continue;
      }
      if (x0 > 0) memset(drow, 0, (size_t)x0 * sizeof(uint16_t));
      if (x1 + 1 < LCD_WIDTH) memset(drow + x1 + 1, 0, (size_t)(LCD_WIDTH - 1 - x1) * sizeof(uint16_t));
      const uint16_t *srow = ytFrameBuf + ytFsY[y] * YT_W;
      for (int x = x0; x <= x1; x++) {
        lineBuf[x] = srow[ytFsX[x]];
      }
      memcpy(drow + x0, lineBuf + x0, (size_t)(x1 - x0 + 1) * sizeof(uint16_t));
    }
    submitFlush(gfx);
    return;
  }

  if (ytChromeDirty == 0 && ytHasFrame && ytFrameBuf && fb) {
    for (int row = 0; row < YT_H; row++) {
      int inset = 0;
      if (row < YT_CORNER_R) inset = ytCornerInset[row];
      else if (row >= YT_H - YT_CORNER_R) inset = ytCornerInset[YT_H - 1 - row];
      int copyW = YT_W - inset * 2;
      if (copyW > 0) {
        memcpy(
          fb + (YT_Y0 + row) * LCD_WIDTH + YT_X0 + inset,
          ytFrameBuf + row * YT_W + inset,
          (size_t)copyW * sizeof(uint16_t));
      }
    }
    submitFlush(gfx);
    return;
  }

  gfx->fillScreen(RGB565_BLACK);
  drawBatteryBadge();

  const char *hdrLbl = ytIsLive ? "LIVE" : "YouTube";
  uint16_t hdrCol = ytIsLive ? 0xFB8E : RGB565_WHITE;
  int lblW = measureAaText(FONT_AA_20, hdrLbl);
  int badgeW = 28 + 6 + lblW;
  int bx = CENTER - badgeW / 2;
  gfx->fillRoundRect(bx, 48, 28, 20, 5, 0xE800);
  gfx->fillTriangle(bx + 11, 53, bx + 11, 63, bx + 20, 58, RGB565_WHITE);
  drawAaTextMidY(FONT_AA_20, bx + 34, 48, 68, hdrLbl, hdrCol, false, false, 0);

  if (ytHasFrame && ytFrameBuf && fb) {
    for (int row = 0; row < YT_H; row++) {
      int inset = 0;
      if (row < YT_CORNER_R) inset = ytCornerInset[row];
      else if (row >= YT_H - YT_CORNER_R) inset = ytCornerInset[YT_H - 1 - row];
      int copyW = YT_W - inset * 2;
      if (copyW > 0) {
        memcpy(
          fb + (YT_Y0 + row) * LCD_WIDTH + YT_X0 + inset,
          ytFrameBuf + row * YT_W + inset,
          (size_t)copyW * sizeof(uint16_t));
      }
    }
  } else {
    gfx->fillRoundRect(YT_X0, YT_Y0, YT_W, YT_H, YT_CORNER_R, 0x1082);
    gfx->drawRoundRect(YT_X0, YT_Y0, YT_W, YT_H, YT_CORNER_R, 0x4208);
    gfx->fillRoundRect(CENTER - 34, YT_Y0 + 52, 68, 48, 12, 0xE800);
    gfx->fillTriangle(CENTER - 8, YT_Y0 + 64, CENTER - 8, YT_Y0 + 88, CENTER + 14, YT_Y0 + 76, RGB565_WHITE);
    drawAaTextCentered(FONT_AA_20, YT_Y0 + 124, "開啟瀏覽器子母畫面即可播放", 0xCE7F, false, 336);
  }

  if (ytHasTextImg && ytTextAlpha && fb) {
    for (int ty = 0; ty < YT_TEXT_H; ty++) {
      bool isTitle = (ty < YT_TEXT_SPLIT);
      uint32_t tr = isTitle ? 31 : 24;
      uint32_t tg = isTitle ? 63 : 50;
      uint32_t tb = isTitle ? 31 : 26;
      const uint8_t *arow = ytTextAlpha + ty * (YT_TEXT_W / 2);
      uint16_t *drow = fb + (YT_TEXT_Y0 + ty) * LCD_WIDTH + YT_TEXT_X0;
      for (int tx = 0; tx < YT_TEXT_W; tx++) {
        uint8_t packed = arow[tx >> 1];
        uint8_t a = (tx & 1) ? (packed & 0x0F) : (packed >> 4);
        if (a) drow[tx] = blendTo(drow[tx], a, tr, tg, tb);
      }
    }
  }

  drawControls(BTN_IDLE_Y, ytPlaying);
  if (ytChromeDirty > 0) ytChromeDirty--;
  submitFlush(gfx);
}

static void renderActivePage() {
  if (activePage == PAGE_CLOCK) {
    stLastClockKey = -1;
    clockScreen();
  } else if (activePage == PAGE_YOUTUBE) {
    ytChromeDirty = 2;
    renderYoutubeFrame();
  } else if (activePage == PAGE_MUSIC) {
    waitFlush();
    gfx0->fillScreen(RGB565_BLACK);
    gfx1->fillScreen(RGB565_BLACK);
    lastRotMs = millis();
    lastVidMs = millis();
    renderMusicFrame();
  } else if (activePage == PAGE_WEATHER) {
    weatherScreen();
  } else if (activePage == PAGE_STOCK) {
    stockScreen();
  } else {
    usageScreen();
  }
}

static void sendCtrlCmd(uint8_t cmd);

static bool isYtStreamingActive() {
  return (!standaloneActive && activePage == PAGE_YOUTUBE && !screenOff && ytHasFrame && (millis() - ytLastRxMs < 2000UL));
}

static void applyWifiPowerSave() {
  if (!wifiConfigured || WiFi.getMode() == WIFI_OFF) return;
  wifi_ps_type_t ps = WIFI_PS_NONE;
  if (!otaActive && !standaloneFetching && !isYtStreamingActive() && (ecoActive || screenOff)) {
    ps = (pcTimedOut || !pcTcpConnected) ? WIFI_PS_MAX_MODEM : WIFI_PS_MIN_MODEM;
  }
  if (ps != appliedWifiPs) {
    WiFi.setSleep(ps);
    appliedWifiPs = ps;
  }
}

static void applyCpuFreq() {
  uint32_t targetMhz = (!otaActive && !standaloneFetching && !isYtStreamingActive() && (screenOff || ecoActive)) ? 80 : 240;
  if (targetMhz != appliedCpuMhz) {
    waitFlush();
    setCpuFrequencyMhz(targetMhz);
    appliedCpuMhz = targetMhz;
  }
}

static uint16_t stGetCarouselSec() {
  uint16_t cSec = 10;
  if (stDataMutex && xSemaphoreTake(stDataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    cSec = stCfg.carouselSec;
    xSemaphoreGive(stDataMutex);
  } else {
    cSec = stCfg.carouselSec;
  }
  return (cSec < 3) ? 10 : cSec;
}

static void stAdvanceCarousel(int dir) {
  uint8_t totalStk = stGetStockTotalPages();
  if (dir > 0) {
    if (activePage == PAGE_CLOCK) {
      activePage = PAGE_WEATHER;
    } else if (activePage == PAGE_WEATHER) {
      activePage = PAGE_STOCK;
      stStockSubIdx = 0;
    } else if (activePage == PAGE_STOCK) {
      if (stStockSubIdx + 1 < totalStk) {
        stStockSubIdx++;
      } else {
        activePage = PAGE_CLOCK;
        stLastClockKey = -1;
      }
    } else {
      activePage = PAGE_CLOCK;
      stLastClockKey = -1;
    }
  } else {
    if (activePage == PAGE_CLOCK) {
      activePage = PAGE_STOCK;
      stStockSubIdx = (uint8_t)(totalStk - 1);
    } else if (activePage == PAGE_STOCK) {
      if (stStockSubIdx > 0) {
        stStockSubIdx--;
      } else {
        activePage = PAGE_WEATHER;
      }
    } else {
      activePage = PAGE_CLOCK;
      stLastClockKey = -1;
    }
  }
  stNextSwitchMs = millis() + (uint32_t)stGetCarouselSec() * 1000UL;
  if (!screenOff) renderActivePage();
}

static void updatePowerState(bool force = false) {
  uint32_t now = millis();
  if (pmuOk && batPct >= 0) {
    if (batChg || batPct >= 25) {
      lowBatForce = false;
    } else if (batPct <= 20) {
      lowBatForce = true;
    }
  } else {
    lowBatForce = false;
  }

  bool wantEco = (ecoMode == ECO_MODE_ON) || (ecoMode == ECO_MODE_AUTO && pmuOk && !batUsb) || lowBatForce;
  if (wantEco && !ecoActive) {
    lastInteractMs = now;
  } else if (!wantEco && ecoActive) {
    dimStage = 0;
    disconnectScreenOff = false;
  }
  ecoActive = wantEco;

  uint32_t sinceRx = (now > lastPcRxMs) ? (now - lastPcRxMs) : 0;
  uint32_t sinceWifi = (wifiConnectedAtMs && now > wifiConnectedAtMs) ? (now - wifiConnectedAtMs) : 0;
  bool wifiReady = (WiFi.status() == WL_CONNECTED);
  bool wantStandalone = !otaActive && wifiReady && !pcTcpConnected &&
      ((pcEverConnected && sinceRx >= PC_STANDALONE_DELAY_MS) ||
       (!pcEverConnected && wifiConnectedAtMs != 0 && sinceWifi >= BOOT_STANDALONE_DELAY_MS && sinceRx >= BOOT_STANDALONE_DELAY_MS));

  bool enteredStandalone = false;
  if (wantStandalone && !standaloneActive) {
    standaloneActive = true;
    pcTimedOut = true;
    disconnectScreenOff = false;
    ytFullscreen = false;
    activePage = PAGE_CLOCK;
    stStockSubIdx = 0;
    stLastClockKey = -1;
    stNextSwitchMs = now + (uint32_t)stGetCarouselSec() * 1000UL;
    lastInteractMs = now;
    enteredStandalone = true;
  } else if (!wifiReady && standaloneActive) {
    standaloneActive = false;
  }

  if (standaloneActive) {
    disconnectScreenOff = false;
  } else {
    if (!pcTimedOut && sinceRx >= PC_DISCONNECT_OFF_MS) {
      pcTimedOut = true;
      if (ecoActive) disconnectScreenOff = true;
    }
    if (pcTimedOut && ecoActive && !disconnectScreenOff) {
      uint32_t sinceTouch = (now > lastInteractMs) ? (now - lastInteractMs) : 0;
      if (sinceTouch >= PC_DISCONNECT_OFF_MS) disconnectScreenOff = true;
    }
  }

  uint32_t idle = (now > lastInteractMs) ? (now - lastInteractMs) : 0;
  if (!ecoActive) {
    dimStage = 0;
  } else if (ecoOffSec > 0 && idle >= (uint32_t)ecoOffSec * 1000UL) {
    dimStage = 2;
  } else if (ecoDimSec > 0 && idle >= (uint32_t)ecoDimSec * 1000UL) {
    dimStage = 1;
  } else {
    dimStage = 0;
  }

  bool wantOff = manualScreenOff || disconnectScreenOff || (dimStage >= 2);
  uint8_t targetBr = 0;
  if (!wantOff) {
    uint8_t base = ecoActive ? min(curBrightness, ecoBrightCap) : curBrightness;
    targetBr = (dimStage == 1) ? min((uint8_t)25, base) : base;
    if (targetBr < 12) targetBr = 12;
  }

  bool prevOff = screenOff;
  screenOff = wantOff;
  if (screenOff && !prevOff) {
    waitFlush();
    panel->setBrightness(0);
    appliedBrightness = 0;
    sendCtrlCmd(CMD_SCREEN_OFF);
  } else if (!screenOff && prevOff) {
    waitFlush();
    panel->setBrightness(targetBr);
    appliedBrightness = targetBr;
    applyCpuFreq();
    if (standaloneActive) {
      stNextSwitchMs = now + (uint32_t)stGetCarouselSec() * 1000UL;
    }
    renderActivePage();
    sendCtrlCmd(CMD_SCREEN_ON);
  } else if (force || targetBr != appliedBrightness) {
    waitFlush();
    panel->setBrightness(targetBr);
    appliedBrightness = targetBr;
  }
  if (enteredStandalone && !screenOff && !prevOff) {
    renderActivePage();
  }

  applyWifiPowerSave();
  applyCpuFreq();
}

static void pollPowerKey() {
  if (!pmuOk) return;
  uint32_t now = millis();
  if (now - lastPwrPollMs < 120) return;
  lastPwrPollMs = now;
  int st = pmu.readRegister(XPOWERS_AXP2101_INTSTS2);
  if (st < 0) return;
  bool shortPress = (st & 0x08) != 0;
  if (st != 0) pmu.clearIrqStatus();
  if (shortPress) {
    if (screenOff) {
      manualScreenOff = false;
      disconnectScreenOff = false;
      lastInteractMs = now;
    } else {
      manualScreenOff = true;
    }
    updatePowerState(true);
  }
}

static void refreshBattery(bool force = false) {
  if (!pmuOk) return;
  uint32_t now = millis();
  if (!force && (now - lastBatPollMs < 3000)) return;
  lastBatPollMs = now;

  int newPct = pmu.isBatteryConnect() ? constrain(pmu.getBatteryPercent(), 0, 100) : -1;
  bool newChg = pmu.isCharging();
  bool newUsb = pmu.isVbusIn();
  bool usbPluggedIn = (!force && !batUsb && newUsb);
  if (newPct != batPct || newChg != batChg || newUsb != batUsb) {
    batPct = newPct;
    batChg = newChg;
    batUsb = newUsb;
    if (usbPluggedIn && ecoMode == ECO_MODE_AUTO) {
      manualScreenOff = false;
      disconnectScreenOff = false;
      lastInteractMs = now;
    }
    if (!force) {
      updatePowerState(false);
      if (!screenOff) {
        if (activePage == PAGE_CLOCK) {
          clockScreen();
        } else if (activePage == PAGE_YOUTUBE) {
          ytChromeDirty = 2;
          if (!ytFullscreen) renderYoutubeFrame();
        } else if (activePage == PAGE_WEATHER) {
          weatherScreen();
        } else if (activePage == PAGE_STOCK) {
          stockScreen();
        } else if (activePage == PAGE_USAGE) {
          usageScreen();
        } else if (!musicPlaying || ecoActive || (!hasArt && !(displayMode == 1 && vidBuf && vidLoadedFrames > 0))) {
          renderMusicFrame();
        }
      }
    }
  }
}

static void startWifi(const String &ssid, const String &pass) {
  if (ssid.length() == 0) return;
  wifiConfigured = true;
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(WIFI_PS_NONE);
  appliedWifiPs = WIFI_PS_NONE;
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid.c_str(), pass.c_str());
  applyWifiPowerSave();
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
    wifiConnectedAtMs = millis();
    tcpServer.begin();
    tcpServer.setNoDelay(true);
    udp.begin(UDP_PORT);
    Serial.printf("NowPlaying: WiFi IP %s\n", WiFi.localIP().toString().c_str());
    if (!stNtpStarted) {
      stNtpStarted = true;
      configTime(stNtpOffset, 0, "pool.ntp.org", "time.google.com", "time.nist.gov");
    }
    applyWifiPowerSave();
    if (activePage == PAGE_USAGE && !screenOff) usageScreen();
  } else if (!conn && wifiWasConnected) {
    wifiWasConnected = false;
    wifiConnectedAtMs = 0;
    if (wifiClient) wifiClient.stop();
    pcTcpConnected = false;
    if (activePage == PAGE_USAGE && !screenOff) usageScreen();
  }
  if (!conn) {
    pcTcpConnected = false;
    return;
  }

  // Aceptar nueva conexion TCP del PC (reemplaza la anterior)
  if (tcpServer.hasClient()) {
    if (wifiClient) wifiClient.stop();
    wifiClient = tcpServer.available();
    wifiClient.setNoDelay(true);
    pcTcpConnected = wifiClient.connected();
    applyWifiPowerSave();
  } else {
    pcTcpConnected = (wifiClient && wifiClient.connected());
  }

  // Responder a descubrimiento UDP o emitir beacon si no hay cliente TCP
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
  uint32_t beaconGap = (ecoActive || screenOff) ? 8000UL : 2000UL;
  if (!pcTcpConnected && (millis() - lastBeaconMs >= beaconGap)) {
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

static void initTouch() {
  touchCst820.setPins(TP_RESET, TP_INT);
  touchCst9217.setPins(TP_RESET, TP_INT);
  for (int i = 0; i < 3 && !touch; i++) {
    if (touchCst820.begin(Wire, TOUCH_ADDR_CST820, IIC_SDA, IIC_SCL)) {
      touch = &touchCst820;
      gTouchAddr = TOUCH_ADDR_CST820;
      gTouchIsCst820 = true;
    } else if (touchCst9217.begin(Wire, TOUCH_ADDR_CST9217, IIC_SDA, IIC_SCL)) {
      touch = &touchCst9217;
      gTouchAddr = TOUCH_ADDR_CST9217;
      gTouchIsCst820 = false;
    } else {
      delay(150);
    }
  }
  if (!touch) return;
  if (gTouchIsCst820) {
    touchCst820.disableAutoSleep();
    touch->setMaxCoordinates(LCD_WIDTH, LCD_HEIGHT);
    touch->setMirrorXY(TOUCH_CST820_MIRROR_X, TOUCH_CST820_MIRROR_Y);
  } else {
    touch->reset();
    touch->setMaxCoordinates(LCD_WIDTH, LCD_HEIGHT);
    touch->setMirrorXY(TOUCH_CST9217_MIRROR_X, TOUCH_CST9217_MIRROR_Y);
  }
  pinMode(TP_INT, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(TP_INT), touchIsr, FALLING);
  Wire.setTimeOut(50);
}

static uint8_t stepPage(uint8_t cur, int dir) {
  static const uint8_t order[5] = {PAGE_MUSIC, PAGE_YOUTUBE, PAGE_USAGE, PAGE_WEATHER, PAGE_STOCK};
  int idx = 0;
  for (int i = 0; i < 5; i++) {
    if (order[i] == cur) { idx = i; break; }
  }
  return order[(idx + dir + 5) % 5];
}

static uint8_t swipeCmdForPage(uint8_t pg) {
  if (pg == PAGE_MUSIC) return CMD_SWIPE_MUSIC;
  if (pg == PAGE_YOUTUBE) return CMD_SWIPE_YOUTUBE;
  if (pg == PAGE_WEATHER) return CMD_SWIPE_WEATHER;
  if (pg == PAGE_STOCK) return CMD_SWIPE_STOCK;
  return CMD_SWIPE_USAGE;
}

static void pollTouch() {
  static uint32_t lastPoll = 0;
  static uint32_t lastTapMs = 0;
  static bool wasPressed = false;
  static bool swallowTouch = false;
  static uint8_t nackStreak = 0;
  static int16_t tX0 = 0, tY0 = 0, tXl = 0, tYl = 0;
  static uint32_t tStart = 0;
  if (!touch) return;
  uint32_t now = millis();
  if (now - lastPoll < 20) return;
  lastPoll = now;
  if (!gTouchIsCst820 && !gTouchIrq && !wasPressed) return;
  gTouchIrq = false;

  int16_t x = 0, y = 0;
  bool pressed = false;
  Wire.beginTransmission(gTouchAddr);
  if (Wire.endTransmission() != 0) {
    if (!wasPressed || ++nackStreak < 3) return;
    nackStreak = 0;
    pressed = false;
  } else {
    nackStreak = 0;
    pressed = touch->getPoint(&x, &y, 1) > 0;
  }

  if (pressed && !wasPressed) {
    if (screenOff || dimStage > 0) {
      swallowTouch = true;
      manualScreenOff = false;
      disconnectScreenOff = false;
      lastInteractMs = now;
      updatePowerState(true);
    } else {
      swallowTouch = false;
      lastInteractMs = now;
    }
    tX0 = tXl = constrain(x, 0, LCD_WIDTH - 1);
    tY0 = tYl = constrain(y, 0, LCD_HEIGHT - 1);
    tStart = now;
  } else if (pressed) {
    lastInteractMs = now;
    tXl = constrain(x, 0, LCD_WIDTH - 1);
    tYl = constrain(y, 0, LCD_HEIGHT - 1);
  } else if (wasPressed) {
    lastInteractMs = now;
    if (swallowTouch) {
      swallowTouch = false;
    } else {
      int dx = tXl - tX0;
      int dy = tYl - tY0;
      uint32_t dt = now - tStart;

      if (abs(dx) >= 70 && abs(dx) * 2 > abs(dy) * 3 && dt < 900) {
        int dir = (dx < 0) ? 1 : -1;  // deslizar izquierda = siguiente, derecha = anterior
        activeBtn = 0;
        if (standaloneActive) {
          stAdvanceCarousel(dir);
        } else {
          ytFullscreen = false;
          pageExplicit = true;
          if (activePage == PAGE_STOCK && stockSubTotal > 1) {
            if (dir > 0 && stockSubIdx + 1 < stockSubTotal) {
              stockSubIdx++;
              sendCtrlCmd(CMD_STOCK_NEXT);
            } else if (dir < 0 && stockSubIdx > 0) {
              stockSubIdx--;
              sendCtrlCmd(CMD_STOCK_PREV);
            } else {
              activePage = stepPage(activePage, dir);
              sendCtrlCmd(swipeCmdForPage(activePage));
              renderActivePage();
            }
          } else {
            activePage = stepPage(activePage, dir);
            if (activePage == PAGE_STOCK) {
              if (dir < 0 && stockSubTotal > 1) {
                stockSubIdx = stockSubTotal - 1;
                sendCtrlCmd(CMD_SWIPE_STOCK_LAST);
              } else {
                stockSubIdx = 0;
                sendCtrlCmd(CMD_SWIPE_STOCK);
              }
            } else {
              sendCtrlCmd(swipeCmdForPage(activePage));
            }
            renderActivePage();
          }
        }
      } else if (!standaloneActive && abs(dx) < 45 && abs(dy) < 45 && dt < 1000) {
        if (activePage == PAGE_YOUTUBE && ytFullscreen) {
          if (now - lastTapMs >= 200) {
            lastTapMs = now;
            ytFullscreen = false;
            ytChromeDirty = 2;
            renderYoutubeFrame();
          }
        } else if (activePage == PAGE_YOUTUBE && ytHasFrame && tY0 >= 80 && tY0 < 350) {
          if (now - lastTapMs >= 200) {
            lastTapMs = now;
            ytFullscreen = true;
            ytChromeDirty = 2;
            renderYoutubeFrame();
          }
        } else if (tY0 >= 356) {
          uint8_t btn;
          uint8_t cmd;
          uint32_t minGap;
          if (tX0 < 124) {
            btn = 4; cmd = CMD_VOLDN; minGap = 120;
          } else if (tX0 < 194) {
            btn = 1; cmd = CMD_PREV; minGap = 240;
          } else if (tX0 <= 272) {
            btn = 2; cmd = CMD_PLAY; minGap = 240;
          } else if (tX0 <= 342) {
            btn = 3; cmd = CMD_NEXT; minGap = 240;
          } else {
            btn = 5; cmd = CMD_VOLUP; minGap = 120;
          }
          if (now - lastTapMs >= minGap) {
            lastTapMs = now;
            activeBtn = btn;
            activeBtnUntil = now + 200;
            sendCtrlCmd(cmd);
            if (activePage == PAGE_YOUTUBE) { ytChromeDirty = 2; renderYoutubeFrame(); }
            else if (activePage == PAGE_WEATHER) weatherScreen();
            else if (activePage == PAGE_STOCK) stockScreen();
            else if (activePage == PAGE_USAGE) usageScreen();
            else renderMusicFrame();
          }
        }
      }
    }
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

  bool wasTimedOut = pcTimedOut;
  bool powerUpdated = false;
  bool exitedStandalone = false;
  pcEverConnected = true;
  lastPcRxMs = millis();
  pcTimedOut = false;
  if (standaloneActive) {
    standaloneActive = false;
    exitedStandalone = true;
    if (activePage == PAGE_CLOCK) {
      activePage = musicPlaying ? PAGE_MUSIC : PAGE_USAGE;
    }
  }
  if (wasTimedOut && disconnectScreenOff) {
    disconnectScreenOff = false;
    lastInteractMs = lastPcRxMs;
  }

  if (type == 1 && len < 1024) {
    static char txt[1025];
    if (!readN(link, (uint8_t *)txt, len)) return;
    txt[len] = 0;
    String s(txt);
    int nl = s.indexOf('\n');
    curTitle = nl < 0 ? s : s.substring(0, nl);
    curArtist = nl < 0 ? "" : s.substring(nl + 1);
    cacheMusicText();
    if (activePage == PAGE_MUSIC && !screenOff) renderMusicFrame();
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
        if (activePage == PAGE_MUSIC && !screenOff) {
          waitFlush();
          gfx0->fillScreen(RGB565_BLACK);
          gfx1->fillScreen(RGB565_BLACK);
          renderMusicFrame();
        }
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
    if (activePage == PAGE_MUSIC && !screenOff) {
      waitFlush();
      gfx0->fillScreen(RGB565_BLACK);
      gfx1->fillScreen(RGB565_BLACK);
      renderMusicFrame();
    }
    link->write(0x06);
  } else if (type == 13 && len == 1) {
    uint8_t pg;
    if (!readN(link, &pg, 1)) return;
    if (pg > PAGE_YOUTUBE || pg == PAGE_CLOCK) pg = PAGE_USAGE;
    if (pg != PAGE_YOUTUBE) ytFullscreen = false;
    pageExplicit = true;
    if (pg != activePage) {
      activePage = pg;
      if (!screenOff) renderActivePage();
    }
    link->write(0x06);
  } else if (type == 14 && len >= 4) {
    uint8_t sh[4];
    if (!readN(link, sh, 4)) return;
    uint16_t sy = sh[0] | (sh[1] << 8);
    uint16_t shh = sh[2] | (sh[3] << 8);
    if (weatherBuf && len == 4 + (uint32_t)LCD_WIDTH * shh * 2 && sy + shh <= LCD_HEIGHT) {
      if (!readN(link, (uint8_t *)(weatherBuf + (size_t)sy * LCD_WIDTH), (size_t)LCD_WIDTH * shh * 2)) return;
      if (sy + shh >= LCD_HEIGHT) {
        hasWeather = true;
        if (activePage == PAGE_WEATHER && !screenOff) weatherScreen();
      }
      link->write(0x06);
    } else {
      uint32_t rem = len - 4;
      uint8_t d;
      while (rem-- && readN(link, &d, 1)) {}
    }
  } else if (type == 15 && len == 1) {
    uint8_t br;
    if (!readN(link, &br, 1)) return;
    if (br < 12) br = 12;
    curBrightness = br;
    brightSaveAt = millis() + 800;
    updatePowerState(true);
    powerUpdated = true;
    link->write(0x06);
  } else if (type == 16 && len >= 4) {
    uint8_t sh[4];
    if (!readN(link, sh, 4)) return;
    uint16_t sy = sh[0] | (sh[1] << 8);
    uint16_t shh = sh[2] | (sh[3] << 8);
    if (stockBuf && len == 4 + (uint32_t)LCD_WIDTH * shh * 2 && sy + shh <= LCD_HEIGHT) {
      if (!readN(link, (uint8_t *)(stockBuf + (size_t)sy * LCD_WIDTH), (size_t)LCD_WIDTH * shh * 2)) return;
      if (sy + shh >= LCD_HEIGHT) {
        hasStock = true;
        if (activePage == PAGE_STOCK && !screenOff) stockScreen();
      }
      link->write(0x06);
    } else {
      uint32_t rem = len - 4;
      uint8_t d;
      while (rem-- && readN(link, &d, 1)) {}
    }
  } else if (type == 4 && len < 1024) {
    static char u[1025];
    if (!readN(link, (uint8_t *)u, len)) return;
    u[len] = 0;
    usageTxt = String(u);
    if (activePage == PAGE_USAGE && !screenOff) usageScreen();
    link->write(0x06);
  } else if (type == 5 && len == 1) {
    uint8_t st;
    if (!readN(link, &st, 1)) return;
    bool now = st != 0;
    if (now != musicPlaying) {
      musicPlaying = now;
      if (!pageExplicit) {
        activePage = musicPlaying ? PAGE_MUSIC : PAGE_USAGE;
        if (!screenOff) renderActivePage();
      } else if (!screenOff) {
        if (activePage == PAGE_MUSIC) {
          lastRotMs = millis();
          lastVidMs = millis();
          renderMusicFrame();
        } else if (activePage == PAGE_WEATHER) {
          weatherScreen();
        } else if (activePage == PAGE_STOCK) {
          stockScreen();
        } else {
          usageScreen();
        }
      }
    }
    link->write(0x06);
  } else if (type == 3 && len == 0) {
    hasArt = false;
    if (activePage == PAGE_MUSIC && !screenOff) renderMusicFrame();
    link->write(0x06);
  } else if (type == 7 && len == 0) {
    link->write(0x06);
  } else if (type == 9 && len == sizeof(textAlpha)) {
    if (!readN(link, textAlpha, sizeof(textAlpha))) return;
    hasTextImg = true;
    if (activePage == PAGE_MUSIC && !screenOff) renderMusicFrame();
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
    if (activePage == PAGE_USAGE && !screenOff) usageScreen();
  } else if (type == 17 && len < 256) {
    static char wbuf2[257];
    if (!readN(link, (uint8_t *)wbuf2, len)) return;
    wbuf2[len] = 0;
    link->write(0x06);
    if (!wifiConfigured) {
      String s(wbuf2);
      int nl = s.indexOf('\n');
      String ssid = (nl < 0) ? s : s.substring(0, nl);
      String pass = (nl < 0) ? "" : s.substring(nl + 1);
      if (ssid.length() > 0) {
        Preferences prefs;
        if (prefs.begin("npwifi", false)) {
          prefs.putString("ssid", ssid);
          prefs.putString("pass", pass);
          prefs.end();
        }
        startWifi(ssid, pass);
        if (activePage == PAGE_USAGE && !screenOff) usageScreen();
      }
    }
  } else if (type == 18 && len == 2) {
    uint8_t sp[2];
    if (!readN(link, sp, 2)) return;
    stockSubTotal = (sp[1] < 1) ? 1 : (sp[1] > 5 ? 5 : sp[1]);
    stockSubIdx = (sp[0] < stockSubTotal) ? sp[0] : (stockSubTotal - 1);
    link->write(0x06);
  } else if (type == 19 && len == 6) {
    uint8_t ec[6];
    if (!readN(link, ec, 6)) return;
    uint8_t newMode = (ec[0] <= ECO_MODE_ON) ? ec[0] : ECO_MODE_AUTO;
    uint8_t newCap = (ec[1] < 12) ? 12 : ec[1];
    uint16_t newDim = ec[2] | ((uint16_t)ec[3] << 8);
    uint16_t newOff = ec[4] | ((uint16_t)ec[5] << 8);
    if (newDim > 3600) newDim = 3600;
    if (newOff > 3600) newOff = 3600;
    if (newDim > 0 && newOff > 0 && newDim >= newOff) newDim = newOff - 1;
    bool changed = (newMode != ecoMode || newCap != ecoBrightCap || newDim != ecoDimSec || newOff != ecoOffSec);
    ecoMode = newMode;
    ecoBrightCap = newCap;
    ecoDimSec = newDim;
    ecoOffSec = newOff;
    if (changed) {
      Preferences prefs;
      if (prefs.begin("npcfg", false)) {
        prefs.putUChar("ecomode", ecoMode);
        prefs.putUChar("ecobrt", ecoBrightCap);
        prefs.putUShort("ecodim", ecoDimSec);
        prefs.putUShort("ecooff", ecoOffSec);
        prefs.end();
      }
    }
    link->write(0x06);
    updatePowerState(true);
    powerUpdated = true;
    if (screenOff) sendCtrlCmd(CMD_SCREEN_OFF);
  } else if (type == 20 && len == 36) {
    uint8_t ob[36];
    if (!readN(link, ob, 36)) return;
    uint32_t totalSize = ob[0] | ((uint32_t)ob[1] << 8) | ((uint32_t)ob[2] << 16) | ((uint32_t)ob[3] << 24);
    char md5Str[33];
    memcpy(md5Str, ob + 4, 32);
    md5Str[32] = 0;

    manualScreenOff = false;
    disconnectScreenOff = false;
    dimStage = 0;
    screenOff = false;
    lastInteractMs = millis();
    waitFlush();
    if (appliedCpuMhz != 240) {
      setCpuFrequencyMhz(240);
      appliedCpuMhz = 240;
    }
    if (wifiConfigured && WiFi.getMode() != WIFI_OFF && appliedWifiPs != WIFI_PS_NONE) {
      WiFi.setSleep(WIFI_PS_NONE);
      appliedWifiPs = WIFI_PS_NONE;
    }
    uint8_t br = max((uint8_t)120, curBrightness);
    panel->setBrightness(br);
    appliedBrightness = br;

    if (otaActive) {
      Update.abort();
      otaActive = false;
    }
    uint32_t waitStart = millis();
    while (standaloneFetching && (millis() - waitStart < 4500UL)) {
      delay(10);
    }
    bool ok = !standaloneFetching && (totalSize >= 65536UL && totalSize <= 3145728UL) && Update.begin(totalSize, U_FLASH);
    if (ok) {
      Update.setMD5(md5Str);
      otaActive = true;
      otaTotal = totalSize;
      otaWritten = 0;
      otaLastPct = 0;
      otaLastRxMs = millis();
      drawOtaScreen(0, "Updating... Keep power on");
      link->write(0x06);
    } else {
      otaActive = false;
      link->write(0x15);
      updatePowerState(true);
    }
    powerUpdated = true;
  } else if (type == 21 && len > 4 && len <= 4 + OTA_MAX_CHUNK) {
    uint8_t oh[4];
    if (!readN(link, oh, 4)) return;
    uint32_t offset = oh[0] | ((uint32_t)oh[1] << 8) | ((uint32_t)oh[2] << 16) | ((uint32_t)oh[3] << 24);
    uint32_t chunkLen = len - 4;
    if (!readN(link, otaBuf, chunkLen)) return;
    if (!otaActive || offset != otaWritten) {
      if (otaActive) {
        Update.abort();
        otaActive = false;
        renderActivePage();
        updatePowerState(true);
      }
      link->write(0x15);
    } else {
      waitFlush();
      size_t w = Update.write(otaBuf, chunkLen);
      if (w != chunkLen) {
        Update.abort();
        otaActive = false;
        renderActivePage();
        updatePowerState(true);
        link->write(0x15);
      } else {
        otaWritten += (uint32_t)w;
        otaLastRxMs = millis();
        int pct = (otaTotal > 0) ? (int)(((uint64_t)otaWritten * 100ULL) / otaTotal) : 0;
        if (pct != otaLastPct && (pct - otaLastPct >= 2 || pct >= 100)) {
          otaLastPct = pct;
          drawOtaScreen(pct, "Updating... Keep power on");
        }
        link->write(0x06);
      }
    }
    powerUpdated = true;
  } else if (type == 22 && len == 0) {
    if (otaActive && otaWritten == otaTotal && Update.end(true)) {
      otaActive = false;
      drawOtaScreen(100, "Done! Rebooting...");
      link->write(0x06);
      Serial.flush();
      if (wifiClient && wifiClient.connected()) wifiClient.flush();
      delay(350);
      ESP.restart();
    } else {
      if (otaActive) {
        Update.abort();
        otaActive = false;
        renderActivePage();
        updatePowerState(true);
      }
      link->write(0x15);
    }
    powerUpdated = true;
  } else if (type == 23 && len > 0 && len <= 2048) {
    static char stCfgBuf[2049];
    if (!readN(link, (uint8_t *)stCfgBuf, len)) return;
    stCfgBuf[len] = 0;
    StConfig parsed;
    if (stParseConfigPayload(stCfgBuf, len, parsed)) {
      bool changed = false;
      bool coordsChanged = false;
      bool stocksChanged = false;
      bool utcChanged = false;
      bool preservedCoords = false;
      if (stDataMutex && xSemaphoreTake(stDataMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (parsed.hasCoords != stCfg.hasCoords ||
            fabsf(parsed.lat - stCfg.lat) > 1e-4f ||
            fabsf(parsed.lon - stCfg.lon) > 1e-4f ||
            strcmp(parsed.city, stCfg.city) != 0) {
          coordsChanged = true;
          changed = true;
        }
        if (parsed.utcOffsetSec != stCfg.utcOffsetSec) {
          utcChanged = true;
          changed = true;
        }
        if (parsed.carouselEnabled != stCfg.carouselEnabled ||
            parsed.carouselSec != stCfg.carouselSec) {
          changed = true;
        }
        if (parsed.stockCount != stCfg.stockCount) {
          stocksChanged = true;
          changed = true;
        } else {
          for (uint8_t i = 0; i < parsed.stockCount; i++) {
            if (parsed.stocks[i].market != stCfg.stocks[i].market ||
                strcmp(parsed.stocks[i].disp, stCfg.stocks[i].disp) != 0 ||
                strcmp(parsed.stocks[i].yfSym, stCfg.stocks[i].yfSym) != 0 ||
                strcmp(parsed.stocks[i].name, stCfg.stocks[i].name) != 0) {
              stocksChanged = true;
              changed = true;
              break;
            }
          }
        }
        if (changed) {
          // Preserve auto-detected coords if PC payload did not include coordinates yet
          if (!parsed.hasCoords && stCfg.hasCoords) {
            parsed.hasCoords = stCfg.hasCoords;
            parsed.lat = stCfg.lat;
            parsed.lon = stCfg.lon;
            stCopyCStr(parsed.city, sizeof(parsed.city), stCfg.city);
            coordsChanged = false;
            preservedCoords = true;
          }
          stCfg = parsed;
          if (stocksChanged) memset(stQuotes, 0, sizeof(stQuotes));
        }
        xSemaphoreGive(stDataMutex);
      }
      if (changed) {
        String toSave;
        if (preservedCoords) {
          char hdr[128];
          snprintf(hdr, sizeof(hdr), "V1\nLOC|%.4f|%.4f|%ld|%s\nCAR|%d|%u\n",
                   parsed.lat, parsed.lon, (long)parsed.utcOffsetSec, parsed.city,
                   parsed.carouselEnabled ? 1 : 0, (unsigned)parsed.carouselSec);
          toSave = hdr;
          for (uint8_t i = 0; i < parsed.stockCount; i++) {
            const char *mStr = (parsed.stocks[i].market == ST_MKT_TW) ? "tw" :
                               ((parsed.stocks[i].market == ST_MKT_CRYPTO) ? "crypto" : "us");
            char stkLn[112];
            snprintf(stkLn, sizeof(stkLn), "STK|%s|%s|%s|%s\n",
                     parsed.stocks[i].disp, mStr, parsed.stocks[i].yfSym, parsed.stocks[i].name);
            toSave += stkLn;
          }
        } else {
          toSave = stCfgBuf;
        }
        Preferences prefs;
        if (prefs.begin("npcfg", false)) {
          String curSaved = prefs.getString("stcfg", "");
          if (curSaved != toSave) {
            prefs.putString("stcfg", toSave);
          }
          prefs.end();
        }
        if (utcChanged) {
          stNtpOffset = parsed.utcOffsetSec;
          if (WiFi.status() == WL_CONNECTED) {
            stNtpStarted = true;
            configTime(stNtpOffset, 0, "pool.ntp.org", "time.google.com", "time.nist.gov");
          }
        }
        if (coordsChanged || stocksChanged) {
          stForceNetRefresh = true;
        }
      }
      link->write(0x06);
    } else {
      link->write(0x15);
    }
  } else if (type == 24) {
    if (len >= 2 && len <= (uint32_t)(1 + YT_MAX_JPG) && ytJpeg && ytJpgBuf && ytFrameBuf) {
      uint8_t flags = 0;
      if (!readN(link, &flags, 1)) return;
      uint32_t jpgLen = len - 1;
      if (!readN(link, ytJpgBuf, jpgLen)) return;
      link->write(0x06);
      if (ytJpeg->openRAM(ytJpgBuf, (int)jpgLen, ytJpegDrawCb)) {
        ytJpeg->setPixelType(RGB565_LITTLE_ENDIAN);
        int decOk = ytJpeg->decode(0, 0, 0);
        ytJpeg->close();
        if (decOk) {
          bool newLive = (flags & 0x01) != 0;
          if (!ytHasFrame || newLive != ytIsLive) ytChromeDirty = 2;
          ytHasFrame = true;
          ytIsLive = newLive;
          ytLastRxMs = millis();
          if (activePage == PAGE_YOUTUBE && !screenOff) renderYoutubeFrame();
        }
      }
    } else {
      uint8_t d;
      while (len-- && readN(link, &d, 1)) {}
      link->write(0x15);
    }
  } else if (type == 25 && len == 1) {
    uint8_t st = 0;
    if (!readN(link, &st, 1)) return;
    bool nowYt = (st != 0);
    if (nowYt != ytPlaying) {
      ytPlaying = nowYt;
      ytChromeDirty = 2;
      if (activePage == PAGE_YOUTUBE && !ytFullscreen && !screenOff) renderYoutubeFrame();
    }
    link->write(0x06);
  } else if (type == 26 && len == (uint32_t)((YT_TEXT_W * YT_TEXT_H) / 2)) {
    if (ytTextAlpha) {
      if (!readN(link, ytTextAlpha, len)) return;
      ytHasTextImg = true;
      ytChromeDirty = 2;
      if (activePage == PAGE_YOUTUBE && !ytFullscreen && !screenOff) renderYoutubeFrame();
      link->write(0x06);
    } else {
      uint8_t d;
      while (len-- && readN(link, &d, 1)) {}
      link->write(0x15);
    }
  } else {
    uint8_t d;
    while (len-- && readN(link, &d, 1)) {}
  }

  if (wasTimedOut && !powerUpdated) {
    updatePowerState(false);
  }
  if (exitedStandalone && !screenOff && type != 20) {
    renderActivePage();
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
  Serial.setRxBufferSize(65536);
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);

  stInitDefaultConfig(stCfg);
  stDataMutex = xSemaphoreCreateMutex();
  stHttpBuf = (char *)ps_malloc(ST_HTTP_BUF_SIZE);

  ytJpeg = new JPEGDEC();
  ytFrameBuf = (uint16_t *)ps_malloc((size_t)YT_W * YT_H * sizeof(uint16_t));
  ytJpgBuf = (uint8_t *)ps_malloc((size_t)YT_MAX_JPG);
  ytTextAlpha = (uint8_t *)ps_malloc((size_t)(YT_TEXT_W * YT_TEXT_H) / 2);
  for (int y = 0; y < LCD_HEIGHT; y++) {
    ytFsY[y] = (uint16_t)((y * YT_H) / LCD_HEIGHT);
  }
  for (int x = 0; x < LCD_WIDTH; x++) {
    ytFsX[x] = (uint16_t)(((YT_W - YT_H) / 2) + (x * YT_H) / LCD_WIDTH);
  }
  for (int i = 0; i < YT_CORNER_R; i++) {
    int dy = YT_CORNER_R - i;
    int inset = YT_CORNER_R - (int)sqrtf((float)max(0, YT_CORNER_R * YT_CORNER_R - dy * dy));
    ytCornerInset[i] = (uint8_t)max(0, inset);
  }

  artBuf = (uint16_t *)heap_caps_malloc((size_t)ART * ART * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!artBuf) artBuf = (uint16_t *)ps_malloc((size_t)ART * ART * sizeof(uint16_t));
  weatherBuf = (uint16_t *)ps_malloc((size_t)LCD_WIDTH * LCD_HEIGHT * sizeof(uint16_t));
  stockBuf = (uint16_t *)ps_malloc((size_t)LCD_WIDTH * LCD_HEIGHT * sizeof(uint16_t));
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
  Wire.setTimeOut(50);
  if (pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) {
    pmuOk = true;
    pmu.setVbusCurrentLimit(XPOWERS_AXP2101_VBUS_CUR_LIM_900MA);
    pmu.setChargeTargetVoltage(XPOWERS_AXP2101_CHG_VOL_4V2);
    pmu.setChargerConstantCurr(XPOWERS_AXP2101_CHG_CUR_500MA);
    pmu.enableBattDetection();
    pmu.enableBattVoltageMeasure();
    pmu.enableVbusVoltageMeasure();
    pmu.setBLDO1Voltage(3300);
    pmu.enableBLDO1();
    pmu.setPowerKeyPressOffTime(XPOWERS_POWEROFF_6S);
    pmu.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    pmu.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ);
    pmu.clearIrqStatus();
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
  {
    Preferences prefs;
    if (prefs.begin("npcfg", true)) {
      curBrightness = prefs.getUChar("bright", 180);
      if (curBrightness < 12) curBrightness = 12;
      ecoMode = prefs.getUChar("ecomode", ECO_MODE_AUTO);
      if (ecoMode > ECO_MODE_ON) ecoMode = ECO_MODE_AUTO;
      ecoBrightCap = prefs.getUChar("ecobrt", 89);
      if (ecoBrightCap < 12) ecoBrightCap = 12;
      ecoDimSec = prefs.getUShort("ecodim", 60);
      if (ecoDimSec > 3600) ecoDimSec = 60;
      ecoOffSec = prefs.getUShort("ecooff", 180);
      if (ecoOffSec > 3600) ecoOffSec = 180;
      if (ecoDimSec > 0 && ecoOffSec > 0 && ecoDimSec >= ecoOffSec) ecoDimSec = ecoOffSec - 1;
      String sc = prefs.getString("stcfg", "");
      if (sc.length() > 0) {
        stParseConfigPayload(sc.c_str(), sc.length(), stCfg);
      }
      stNtpOffset = stCfg.utcOffsetSec;
      prefs.end();
    }
  }
  panel->setBrightness(curBrightness);
  initTouch();
  refreshBattery(true);
  initWifiFromNvs();
  bootPattern();
  usageScreen();
  lastInteractMs = lastPcRxMs = millis();
  updatePowerState(true);
  if (stHttpBuf && stDataMutex) {
    xTaskCreatePinnedToCore(standaloneNetTask, "stnet", 12288, nullptr, 1, nullptr, 0);
  }
  Serial.println("NowPlaying: ready");
}

void loop() {
  pollWifi();

  bool handled = false;
  if (Serial.available() >= 1) {
    handleStream(&Serial);
    handled = true;
  } else if (wifiClient && wifiClient.connected() && wifiClient.available() >= 1) {
    handleStream(&wifiClient);
    handled = true;
  }

  if (otaActive) {
    if (millis() - otaLastRxMs > 15000UL) {
      Update.abort();
      otaActive = false;
      renderActivePage();
      updatePowerState(true);
    }
    if (!handled) delay(1);
    return;
  }

  pollPowerKey();
  pollTouch();
  refreshBattery(false);
  updatePowerState(false);

  if (brightSaveAt && (int32_t)(millis() - brightSaveAt) >= 0) {
    brightSaveAt = 0;
    Preferences prefs;
    if (prefs.begin("npcfg", false)) {
      prefs.putUChar("bright", curBrightness);
      prefs.end();
    }
  }

  if (activeBtn && millis() >= activeBtnUntil) {
    activeBtn = 0;
    if (!screenOff) {
      if (activePage == PAGE_CLOCK) clockScreen();
      else if (activePage == PAGE_YOUTUBE) { ytChromeDirty = 2; if (!ytFullscreen) renderYoutubeFrame(); }
      else if (activePage == PAGE_WEATHER) weatherScreen();
      else if (activePage == PAGE_STOCK) stockScreen();
      else if (activePage == PAGE_USAGE) usageScreen();
      else renderMusicFrame();
    }
  }

  if (standaloneActive && !screenOff && !otaActive) {
    bool didDraw = false;
    if (stWeatherDirty) {
      stWeatherDirty = false;
      if (activePage == PAGE_WEATHER) { weatherScreen(); didDraw = true; }
      else if (activePage == PAGE_CLOCK) { clockScreen(); didDraw = true; }
    }
    if (stStockDirty) {
      stStockDirty = false;
      if (activePage == PAGE_STOCK) { stockScreen(); didDraw = true; }
      else if (activePage == PAGE_CLOCK && !didDraw) { clockScreen(); didDraw = true; }
    }
    if (activePage == PAGE_CLOCK) {
      struct tm tmNow;
      int key = -2;
      if (getLocalTime(&tmNow, 0) && (tmNow.tm_year + 1900 >= 2020)) {
        key = ecoActive
            ? (tmNow.tm_hour * 60 + tmNow.tm_min)
            : (tmNow.tm_hour * 3600 + tmNow.tm_min * 60 + tmNow.tm_sec);
      }
      if (key != stLastClockKey) {
        stLastClockKey = key;
        if (!didDraw) clockScreen();
      }
    }
    bool carOn = true;
    uint16_t carSec = 10;
    if (stDataMutex && xSemaphoreTake(stDataMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
      carOn = stCfg.carouselEnabled;
      carSec = stCfg.carouselSec;
      xSemaphoreGive(stDataMutex);
    } else {
      carOn = stCfg.carouselEnabled;
      carSec = stCfg.carouselSec;
    }
    if (carOn && (int32_t)(millis() - stNextSwitchMs) >= 0) {
      stAdvanceCarousel(1);
      stNextSwitchMs = millis() + (uint32_t)max((uint16_t)3, carSec) * 1000UL;
    }
  } else if (!screenOff && !ecoActive && activePage == PAGE_MUSIC && musicPlaying) {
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

  bool busy = gTouchIrq || Serial.available() > 0 || (wifiClient && wifiClient.connected() && wifiClient.available() > 0);
  if (!busy) {
    if (screenOff) {
      delay(30);
    } else if (isYtStreamingActive()) {
      delay(1);
    } else if (ecoActive) {
      delay(20);
    } else if (!standaloneActive && activePage == PAGE_MUSIC && musicPlaying && (hasArt || (displayMode == 1 && vidBuf && vidLoadedFrames > 0))) {
      delay(1);
    } else {
      delay(10);
    }
  }
}
