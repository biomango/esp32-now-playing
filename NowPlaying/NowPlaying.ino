// NowPlaying: muestra en la pantalla CO5300 (Waveshare ESP32-S3-AMOLED-1.75)
// la cancion que suena en el PC: portada + titulo + artista.
// Usa los mismos pines y driver que TamaPoke (../pin_config.h).
//
// Arduino IDE: Placa ESP32S3 Dev Module, "USB CDC On Boot: Enabled", PSRAM: OPI.
// Libreria: "GFX Library for Arduino" (moononournation).
//
// Protocolo por USB serie (115200 da igual, es USB CDC):
//   0xAA 0x55 | tipo (1 byte) | largo uint32 LE | payload
//   tipo 1: texto UTF-8 "titulo\nartista"
//   tipo 2: portada ART x ART pixeles RGB565 little-endian (sin comprimir)
//   tipo 3: borrar portada (no hay caratula)
//   tipo 4: uso de cuota IA, UTF-8, una linea por limite: "etiqueta|porcentaje_restante|reinicio"
//   tipo 5: estado de musica, 1 byte: 1 = suena, 0 = no suena (entonces se ve la cuota)
#include <Arduino_GFX_Library.h>
#include <U8g2lib.h>  // solo se usan las fuentes u8g2_font_*
#include <Wire.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>
#include "pin_config.h"

#define ART 260
#define ART_X (((LCD_WIDTH - ART) / 2) & ~1)
#define ART_Y 40

Arduino_DataBus *bus = new Arduino_ESP32QSPI(
  LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_CO5300 *panel = new Arduino_CO5300(
  bus, LCD_RESET, LCD_ROTATION, LCD_WIDTH, LCD_HEIGHT, 6, 0, 0, 0);

Arduino_Canvas *gfx = new Arduino_Canvas(LCD_WIDTH, LCD_HEIGHT, panel);

static uint16_t rowBuf[ART];
static bool playing = false;
static String usageTxt;  // ultimo informe de cuota recibido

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

static void drawCentered(const String &s, int y, uint16_t color) {
  int16_t x1, y1; uint16_t w, h;
  gfx->setTextColor(color);
  gfx->getTextBounds(s.c_str(), 0, 0, &x1, &y1, &w, &h);
  int x = (LCD_WIDTH - (int)w) / 2;
  if (x < 40) x = 40;  // pantalla redonda: no pegar al borde
  gfx->setCursor(x, y);
  gfx->print(s);
}

static void drawText(const String &title, const String &artist) {
  gfx->fillRect(0, ART_Y + ART + 10, LCD_WIDTH, LCD_HEIGHT - (ART_Y + ART + 10), RGB565_BLACK);
  gfx->setFont(u8g2_font_wqy16_t_gb2312);  // latin + chino (UTF-8)
  gfx->setTextSize(1);
  drawCentered(title.substring(0, 60), ART_Y + ART + 45, RGB565_WHITE);
  drawCentered(artist.substring(0, 60), ART_Y + ART + 80, 0xAD55);
}

// Pantalla de cuota IA (cuando no suena musica): hasta 5 filas con barra.
static void usageDraw() {
  gfx->fillScreen(RGB565_BLACK);
  gfx->setFont(u8g2_font_wqy16_t_gb2312);
  gfx->setTextSize(1);
  drawCentered("AI Usage", 80, 0x7BEF);
  if (usageTxt.length() == 0) {
    drawCentered("Waiting for data...", LCD_HEIGHT / 2, 0x7BEF);
    return;
  }
  int y = 125, pos = 0, rows = 0;
  while (pos < (int)usageTxt.length() && rows < 5) {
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
    gfx->setTextColor(RGB565_WHITE);
    gfx->setCursor(90, y);
    gfx->print(label.substring(0, 22));
    String ps = String(pct) + "%";
    gfx->setCursor(376 - 8 * ps.length(), y);
    gfx->print(ps);
    gfx->drawRoundRect(90, y + 8, 286, 12, 5, 0x4208);
    gfx->fillRoundRect(90, y + 8, 286 * pct / 100, 12, 5, col);
    gfx->setTextColor(0x7BEF);
    gfx->setCursor(90, y + 40);
    gfx->print(reset.substring(0, 28));
    y += 62;
    rows++;
  }
}

static void usageScreen() { usageDraw(); gfx->flush(); }

// Patron de prueba al arrancar: confirma que el panel y la orientacion estan bien.
static void bootPattern() {
  const uint16_t cols[] = {RGB565_RED, RGB565_GREEN, RGB565_BLUE, RGB565_WHITE};
  for (uint16_t c : cols) {
    gfx->fillScreen(c);
    gfx->flush();
    delay(350);
  }
  gfx->fillScreen(RGB565_BLACK);
  gfx->fillRect(90, 90, 24, 24, RGB565_RED);      // arriba-izq
  gfx->fillRect(352, 90, 24, 24, RGB565_GREEN);   // arriba-der
  gfx->fillRect(90, 352, 24, 24, RGB565_BLUE);    // abajo-izq
  gfx->fillRect(352, 352, 24, 24, RGB565_YELLOW); // abajo-der
  gfx->flush();
  delay(800);
}

void setup() {
  // En ESP32-S3 HWCDC, setRxBufferSize DEBE llamarse ANTES de Serial.begin(),
  // si no el bufer RX queda en 256 bytes y se pierden datos al recibir la portada.
  Serial.setRxBufferSize(32768);
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);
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
  bootPattern();
  usageScreen();
  Serial.println("NowPlaying: ready");
}

void loop() {
  // sincronizar con la cabecera 0xAA 0x55
  if (Serial.available() < 1) return;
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
    String title = nl < 0 ? s : s.substring(0, nl);
    String artist = nl < 0 ? "" : s.substring(nl + 1);
    drawText(title, artist);
    gfx->flush();
    Serial.write(0x06);
  } else if (type == 2 && len == (uint32_t)ART * ART * 2) {
    for (int y = 0; y < ART; y++) {
      if (!readN((uint8_t *)rowBuf, ART * 2)) return;
      gfx->draw16bitRGBBitmap(ART_X, ART_Y + y, rowBuf, ART, 1);
    }
    gfx->flush();
    Serial.write(0x06);
  } else if (type == 6 && len >= 4) {
    // Franja de portada: uint16 y, uint16 h, seguido de ART * h * 2 bytes RGB565
    uint8_t sh[4];
    if (!readN(sh, 4)) return;
    uint16_t sy = sh[0] | (sh[1] << 8);
    uint16_t shh = sh[2] | (sh[3] << 8);
    if (len == 4 + (uint32_t)ART * shh * 2 && sy + shh <= ART) {
      for (uint16_t i = 0; i < shh; i++) {
        if (!readN((uint8_t *)rowBuf, ART * 2)) return;
        gfx->draw16bitRGBBitmap(ART_X, ART_Y + sy + i, rowBuf, ART, 1);
      }
      if (sy + shh >= ART) gfx->flush();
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
    if (!playing) { usageScreen(); }
    Serial.write(0x06);
  } else if (type == 5 && len == 1) {
    uint8_t st;
    if (!readN(&st, 1)) return;
    bool now = st != 0;
    if (now != playing) {
      playing = now;
      gfx->fillScreen(RGB565_BLACK);
      if (!playing) { usageScreen(); }
      else { gfx->flush(); }
    }
    Serial.write(0x06);
  } else if (type == 3 && len == 0) {
    gfx->fillRect(ART_X, ART_Y, ART, ART, 0x2104);
    gfx->flush();
    Serial.write(0x06);
  } else if (type == 7 && len == 0) {
    Serial.write(0x06);
  } else {
    // desconocido: descartar
    uint8_t d;
    while (len-- && readN(&d, 1)) {}
  }
}
