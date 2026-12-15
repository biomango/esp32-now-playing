// NowPlaying: muestra en la pantalla CO5300 (Waveshare ESP32-S3-AMOLED-1.75)
// la cancion que suena en el PC: portada 466x466 giratoria + titulo + artista
// + controles tactiles (anterior / pausa / siguiente). Cuando no suena musica,
// muestra la cuota de Antigravity / Gemini.
//
// Arduino IDE: Placa ESP32S3 Dev Module, USB Mode: Hardware CDC and JTAG,
// "USB CDC On Boot: Enabled", PSRAM: OPI.
// Librerias: "GFX Library for Arduino", U8g2, XPowersLib, SensorLib.
//
// Protocolo por USB serie (PC -> ESP32):
//   0xAA 0x55 | tipo (1 byte) | largo uint32 LE | payload
//   tipo 1: texto UTF-8 "titulo\nartista"
//   tipo 3: borrar portada (no hay caratula)
//   tipo 4: uso de cuota IA, UTF-8, una linea por limite: "etiqueta|porcentaje|reinicio"
//   tipo 5: estado de musica, 1 byte: 1 = suena, 0 = no suena (entonces se ve la cuota)
//   tipo 6: franja de portada: uint16 y, uint16 h, ART * h * 2 bytes RGB565 LE
//   tipo 7: ping (len 0)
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
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>
#include "TouchDrvCSTXXX.hpp"
#include "pin_config.h"

#define ART 466
#define CENTER 233
#define RADIUS 231
#define BAND_Y0 248
#define BAND_Y1 430

// Botones tactiles de control de reproduccion
#define BTN_PREV_X 136
#define BTN_PLAY_X 233
#define BTN_NEXT_X 330
#define BTN_MUSIC_Y 382
#define BTN_IDLE_Y  412

#define CMD_PREV 0x11
#define CMD_PLAY 0x12
#define CMD_NEXT 0x13

Arduino_DataBus *bus = new Arduino_ESP32QSPI(
  LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_CO5300 *panel = new Arduino_CO5300(
  bus, LCD_RESET, LCD_ROTATION, LCD_WIDTH, LCD_HEIGHT, 6, 0, 0, 0);

Arduino_Canvas *gfx = new Arduino_Canvas(LCD_WIDTH, LCD_HEIGHT, panel);

// Tactil: H0175Y003AMT003 usa CST820 (0x15); panel original Waveshare usa CST9217 (0x5A).
TouchDrvCST816  touchCst820;
TouchDrvCST92xx touchCst9217;
TouchDrvInterface *touch = nullptr;
static uint8_t gTouchAddr = TOUCH_ADDR_CST820;
static bool gTouchIsCst820 = false;

static uint16_t *artBuf = nullptr;
static int16_t circleX0[ART], circleX1[ART];
static bool hasArt = false;
static bool playing = false;
static String curTitle;
static String curArtist;
static String usageTxt;  // ultimo informe de cuota recibido
static float angleDeg = 0.0f;
static uint32_t lastRotMs = 0;

// Feedback visual al tocar un boton (0=ninguno, 1=prev, 2=play, 3=next)
static uint8_t activeBtn = 0;
static uint32_t activeBtnUntil = 0;

// Worker en Core 0 para rotar la mitad superior en paralelo con Core 1
static SemaphoreHandle_t semStart = nullptr;
static SemaphoreHandle_t semDone = nullptr;
static uint16_t *volatile gFb = nullptr;
static volatile int32_t gCa = 65536, gSa = 0;

static void renderHalf(uint16_t *fb, int yStart, int yEnd, int32_t ca, int32_t sa) {
  const int32_t cFixed = (CENTER << 16) + 32768;
  // Bloques 16x16 para aprovechar la cache L1 al leer artBuf en PSRAM
  for (int ty = yStart; ty < yEnd; ty += 16) {
    int tyEnd = min(ty + 16, yEnd);
    for (int tx = 0; tx < ART; tx += 16) {
      int txEnd = min(tx + 16, ART);
      for (int y = ty; y < tyEnd; y++) {
        int x0 = max(tx, (int)circleX0[y]);
        int x1 = min(txEnd - 1, (int)circleX1[y]);
        if (x0 > x1) continue;
        uint16_t *row = fb + y * ART;
        int dy = y - CENTER;
        int dx0 = x0 - CENTER;
        int32_t u = cFixed + dx0 * ca - dy * sa;
        int32_t v = cFixed + dx0 * sa + dy * ca;
        if (y >= BAND_Y0 && y < BAND_Y1) {
          for (int x = x0; x <= x1; x++) {
            uint16_t px = artBuf[(v >> 16) * ART + (u >> 16)];
            row[x] = (px >> 2) & 0x39E7;
            u += ca;
            v += sa;
          }
        } else {
          for (int x = x0; x <= x1; x++) {
            row[x] = artBuf[(v >> 16) * ART + (u >> 16)];
            u += ca;
            v += sa;
          }
        }
      }
    }
  }
}

static void rotWorker(void *) {
  for (;;) {
    xSemaphoreTake(semStart, portMAX_DELAY);
    renderHalf(gFb, 0, CENTER, gCa, gSa);
    xSemaphoreGive(semDone);
  }
}

// Lee exactamente n bytes (con timeout); false si se corta.
static bool readN(uint8_t *dst, size_t n) {
  uint32_t t0 = millis();
  while (n) {
    int a = Serial.available();
    if (a <= 0) {
      if (millis() - t0 > 3000) return false;
      delay(1);
      continue;
    }
    size_t got = Serial.readBytes(dst, min((size_t)a, n));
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
    // retroceder un caracter UTF-8 completo
    len--;
    while (len > 0 && ((uint8_t)s[len] & 0xC0) == 0x80) len--;
    String cand = s.substring(0, len) + "...";
    gfx->getTextBounds(cand.c_str(), 0, 0, &x1, &y1, &w, &h);
    if ((int)w <= maxW) return cand;
  }
  return "";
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
}

static void drawTitleOverlay() {
  gfx->setFont(u8g2_font_wqy16_t_gb2312);  // latin + chino/japones (UTF-8)
  gfx->setTextSize(2);
  drawCentered(curTitle, 294, RGB565_WHITE, 390);
  gfx->setTextSize(1);
  drawCentered(curArtist, 330, 0xCE79, 360);
  drawControls(BTN_MUSIC_Y, true);
}

// Dibuja la portada 466x466 rotada en el framebuffer circular con franja oscura para el texto.
static void renderMusicFrame() {
  uint16_t *fb = gfx->getFramebuffer();
  if (!fb) return;

  if (!hasArt || !artBuf) {
    gfx->fillScreen(RGB565_BLACK);
    drawTitleOverlay();
    gfx->flush();
    return;
  }

  float rad = angleDeg * 0.0174532925f;
  int32_t ca = (int32_t)(cosf(rad) * 65536.0f);
  int32_t sa = (int32_t)(sinf(rad) * 65536.0f);

  if (semStart && semDone) {
    gFb = fb;
    gCa = ca;
    gSa = sa;
    xSemaphoreGive(semStart);
    renderHalf(fb, CENTER, ART, ca, sa);
    xSemaphoreTake(semDone, portMAX_DELAY);
  } else {
    renderHalf(fb, 0, ART, ca, sa);
  }

  drawTitleOverlay();
  gfx->flush();
}

// Pantalla de cuota IA (cuando no suena musica): hasta 4 filas con barra + controles abajo.
static void usageDraw() {
  gfx->fillScreen(RGB565_BLACK);
  gfx->setFont(u8g2_font_helvB18_tr);
  gfx->setTextSize(1);
  drawCentered("AI Usage", 72, 0x7BEF, 300);
  if (usageTxt.length() == 0) {
    gfx->setFont(u8g2_font_helvB14_tr);
    drawCentered("Waiting for data...", 225, 0x7BEF, 340);
    drawControls(BTN_IDLE_Y, false);
    return;
  }
  int y = 114, pos = 0, rows = 0;
  while (pos < (int)usageTxt.length() && rows < 4) {
    int nl = usageTxt.indexOf('\n', pos);
    if (nl < 0) nl = usageTxt.length();
    String ln = usageTxt.substring(pos, nl);
    pos = nl + 1;
    int a = ln.indexOf('|'), b = ln.indexOf('|', a + 1);
    if (a < 0) continue;
    String label = ln.substring(0, a);
    int pct = (b < 0 ? ln.substring(a + 1) : ln.substring(a + 1, b)).toInt();
    String reset = b < 0 ? "" : ln.substring(b + 1);
    pct = constrain(pct, 0, 100);
    uint16_t col = pct > 50 ? 0x07E0 : (pct > 20 ? 0xFFE0 : 0xF800);

    gfx->setFont(u8g2_font_helvB14_tr);
    gfx->setTextSize(1);
    gfx->setTextColor(RGB565_WHITE);
    gfx->setCursor(78, y);
    gfx->print(label.substring(0, 22));
    String ps = String(pct) + "%";
    int16_t x1, y1; uint16_t w, h;
    gfx->getTextBounds(ps.c_str(), 0, 0, &x1, &y1, &w, &h);
    gfx->setCursor(388 - (int)w, y);
    gfx->print(ps);

    gfx->drawRoundRect(78, y + 7, 310, 14, 5, 0x4208);
    int fillW = 310 * pct / 100;
    if (fillW > 2) gfx->fillRoundRect(78, y + 7, fillW, 14, 5, col);

    gfx->setFont(u8g2_font_helvR12_tr);
    gfx->setTextColor(0x9CF3);
    gfx->setCursor(78, y + 38);
    gfx->print(reset.substring(0, 28));
    y += 66;
    rows++;
  }
  drawControls(BTN_IDLE_Y, false);
}

static void usageScreen() { usageDraw(); gfx->flush(); }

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
      delay(80);
    }
  }
  if (!touch) {
    Serial.println("NowPlaying: touch not detected");
    return;
  }
  if (gTouchIsCst820) {
    touchCst820.disableAutoSleep();
    touch->setMaxCoordinates(LCD_WIDTH, LCD_HEIGHT);
    touch->setMirrorXY(TOUCH_CST820_MIRROR_X, TOUCH_CST820_MIRROR_Y);
  } else {
    pinMode(TP_RESET, OUTPUT);
    digitalWrite(TP_RESET, LOW);
    delay(10);
    digitalWrite(TP_RESET, HIGH);
    delay(50);
    touch->setMaxCoordinates(LCD_WIDTH, LCD_HEIGHT);
    touch->setMirrorXY(TOUCH_CST9217_MIRROR_X, TOUCH_CST9217_MIRROR_Y);
  }
  Serial.printf("NowPlaying: touch OK (0x%02X)\n", gTouchAddr);
}

static void pollTouch() {
  static uint32_t lastPoll = 0;
  static uint32_t lastTapMs = 0;
  static bool wasPressed = false;
  static uint8_t nackStreak = 0;
  if (!touch) return;
  uint32_t now = millis();
  if (now - lastPoll < 25) return;
  lastPoll = now;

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

  if (pressed && !wasPressed && (now - lastTapMs >= 300)) {
    int minY = playing ? 330 : 365;
    if (y >= minY) {
      lastTapMs = now;
      if (x < 185) {
        activeBtn = 1;
        Serial.write(CMD_PREV);
      } else if (x <= 281) {
        activeBtn = 2;
        Serial.write(CMD_PLAY);
      } else {
        activeBtn = 3;
        Serial.write(CMD_NEXT);
      }
      activeBtnUntil = now + 180;
      if (!playing) usageScreen();
    }
  }
  wasPressed = pressed;
}

// Patron de prueba al arrancar: confirma que el panel y la orientacion estan bien.
static void bootPattern() {
  const uint16_t cols[] = {RGB565_RED, RGB565_GREEN, RGB565_BLUE, RGB565_WHITE};
  for (uint16_t c : cols) {
    gfx->fillScreen(c);
    gfx->flush();
    delay(200);
  }
  gfx->fillScreen(RGB565_BLACK);
  gfx->flush();
}

void setup() {
  // En ESP32-S3 HWCDC, setRxBufferSize DEBE llamarse ANTES de Serial.begin(),
  // si no el bufer RX queda en 256 bytes y se pierden datos al recibir la portada.
  Serial.setRxBufferSize(32768);
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);

  artBuf = (uint16_t *)ps_malloc((size_t)ART * ART * sizeof(uint16_t));
  for (int y = 0; y < ART; y++) {
    int dy = y - CENTER;
    int r2 = RADIUS * RADIUS - dy * dy;
    if (r2 <= 0) {
      circleX0[y] = ART;
      circleX1[y] = -1;
    } else {
      int hw = (int)sqrtf((float)r2);
      circleX0[y] = max(0, CENTER - hw);
      circleX1[y] = min(ART - 1, CENTER + hw);
    }
  }
  semStart = xSemaphoreCreateBinary();
  semDone = xSemaphoreCreateBinary();
  if (semStart && semDone) {
    xTaskCreatePinnedToCore(rotWorker, "rot", 2048, nullptr, 1, nullptr, 0);
  }

  // El OLED cuelga del rail BLDO1 (3,3 V) del PMU AXP2101: si no se enciende
  // ANTES de iniciar el panel, la pantalla se queda negra (igual que TamaPoke).
  Wire.begin(IIC_SDA, IIC_SCL);
  Wire.setTimeOut(50);
  XPowersPMU pmu;
  if (pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) {
    pmu.setBLDO1Voltage(3300);
    pmu.enableBLDO1();
    delay(50);
  }
  Serial.println("NowPlaying: init display");
  if (!gfx->begin(80000000)) {
    Serial.println("gfx->begin(80MHz) failed, retry 40MHz");
    gfx->begin(40000000);
  }
  gfx->setUTF8Print(true);
  panel->setBrightness(255);
  initTouch();
  bootPattern();
  usageScreen();
  Serial.println("NowPlaying: ready");
}

void loop() {
  // Procesar paquetes entrantes con prioridad
  if (Serial.available() >= 1) {
    if (Serial.read() != 0xAA) return;
    uint8_t b;
    if (!readN(&b, 1) || b != 0x55) return;
    uint8_t hdr[5];
    if (!readN(hdr, 5)) return;
    uint8_t type = hdr[0];
    uint32_t len = hdr[1] | (hdr[2] << 8) | (hdr[3] << 16) | ((uint32_t)hdr[4] << 24);

    if (type == 1 && len < 1024) {
      static char txt[1025];
      if (!readN((uint8_t *)txt, len)) return;
      txt[len] = 0;
      String s(txt);
      int nl = s.indexOf('\n');
      curTitle = nl < 0 ? s : s.substring(0, nl);
      curArtist = nl < 0 ? "" : s.substring(nl + 1);
      if (playing) renderMusicFrame();
      Serial.write(0x06);
    } else if (type == 6 && len >= 4) {
      // Franja de portada: uint16 y, uint16 h, seguido de ART * h * 2 bytes RGB565
      uint8_t sh[4];
      if (!readN(sh, 4)) return;
      uint16_t sy = sh[0] | (sh[1] << 8);
      uint16_t shh = sh[2] | (sh[3] << 8);
      if (artBuf && len == 4 + (uint32_t)ART * shh * 2 && sy + shh <= ART) {
        if (sy == 0) hasArt = false;
        if (!readN((uint8_t *)(artBuf + (size_t)sy * ART), (size_t)ART * shh * 2)) return;
        if (sy + shh >= ART) {
          hasArt = true;
          angleDeg = 0.0f;
          lastRotMs = millis();
          gfx->fillScreen(RGB565_BLACK);
          if (playing) renderMusicFrame();
        }
        Serial.write(0x06);
      } else {
        uint32_t rem = len - 4;
        uint8_t d;
        while (rem-- && readN(&d, 1)) {}
      }
    } else if (type == 4 && len < 1024) {
      static char u[1025];
      if (!readN((uint8_t *)u, len)) return;
      u[len] = 0;
      usageTxt = String(u);
      if (!playing) usageScreen();
      Serial.write(0x06);
    } else if (type == 5 && len == 1) {
      uint8_t st;
      if (!readN(&st, 1)) return;
      bool now = st != 0;
      if (now != playing) {
        playing = now;
        if (!playing) {
          usageScreen();
        } else {
          gfx->fillScreen(RGB565_BLACK);
          lastRotMs = millis();
          renderMusicFrame();
        }
      }
      Serial.write(0x06);
    } else if (type == 3 && len == 0) {
      hasArt = false;
      if (playing) renderMusicFrame();
      Serial.write(0x06);
    } else if (type == 7 && len == 0) {
      Serial.write(0x06);
    } else {
      uint8_t d;
      while (len-- && readN(&d, 1)) {}
    }
    return;
  }

  pollTouch();

  // Quitar highlight del boton tactil en pantalla idle
  if (!playing && activeBtn && millis() >= activeBtnUntil) {
    activeBtn = 0;
    usageScreen();
  }

  // Rotacion fluida a velocidad angular constante (~18 deg/s) sin pausa artificial
  if (playing && hasArt) {
    uint32_t now = millis();
    uint32_t dt = now - lastRotMs;
    if (dt >= 16) {
      if (dt > 200) dt = 200;
      lastRotMs = now;
      angleDeg += dt * 0.018f;
      if (angleDeg >= 360.0f) angleDeg -= 360.0f;
      renderMusicFrame();
    }
  }
}
