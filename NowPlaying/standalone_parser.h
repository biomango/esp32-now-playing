#pragma once
// Pure C/C++ data model, config parser, and HTTP JSON parsers for ESP32 standalone Wi-Fi mode.
// Uses only standard C headers so it compiles identically on ESP32 Arduino and host g++ tests.
#include <ctype.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ST_STOCKS 20
#define ST_STOCKS_PER_PAGE 4
#define ST_MAX_PTS 24

enum StMarket : uint8_t {
  ST_MKT_TW = 0,
  ST_MKT_US = 1,
  ST_MKT_CRYPTO = 2,
};

enum StWeatherIcon : uint8_t {
  ST_ICON_SUN = 0,
  ST_ICON_PARTLY,
  ST_ICON_CLOUD,
  ST_ICON_FOG,
  ST_ICON_DRIZZLE,
  ST_ICON_RAIN,
  ST_ICON_HEAVY_RAIN,
  ST_ICON_STORM,
  ST_ICON_SNOW,
};

struct StStockDef {
  char disp[16];
  uint8_t market;
  char yfSym[24];
  char name[32];
};

struct StConfig {
  bool hasCoords;
  float lat;
  float lon;
  int32_t utcOffsetSec;
  char city[40];
  bool carouselEnabled;
  uint16_t carouselSec;
  uint8_t stockCount;
  StStockDef stocks[MAX_ST_STOCKS];
};

struct StWeatherData {
  bool valid;
  int temp;
  int feels;
  int hum;
  int wind;
  int code;
  bool isDay;
  int hi;
  int lo;
  int pop;
  int32_t utcOffsetSec;
  uint8_t icon;
  char desc[24];
  uint32_t fetchedMs;
};

struct StQuoteData {
  bool valid;
  float price;
  float prev;
  float pct;
  bool isUsd;
  uint8_t ptsCount;
  float pts[ST_MAX_PTS];
};

static inline void stCopyStr(char *dst, size_t cap, const char *src, size_t srcLen) {
  if (!cap) return;
  size_t n = srcLen;
  if (n >= cap) n = cap - 1;
  // Avoid cutting a multi-byte UTF-8 sequence mid-character
  while (n > 0 && n < srcLen && (((uint8_t)src[n]) & 0xC0) == 0x80) {
    n--;
  }
  memcpy(dst, src, n);
  dst[n] = '\0';
}

static inline void stCopyCStr(char *dst, size_t cap, const char *src) {
  if (!src) {
    if (cap) dst[0] = '\0';
    return;
  }
  stCopyStr(dst, cap, src, strlen(src));
}

static inline uint32_t stUtf8Next(const char *s, size_t *pos) {
  size_t i = *pos;
  uint8_t c0 = (uint8_t)s[i];
  if (c0 == 0) return 0;
  if (c0 < 0x80) {
    *pos = i + 1;
    return c0;
  }
  if ((c0 & 0xE0) == 0xC0) {
    uint8_t c1 = (uint8_t)s[i + 1];
    if ((c1 & 0xC0) == 0x80) {
      *pos = i + 2;
      return ((uint32_t)(c0 & 0x1F) << 6) | (uint32_t)(c1 & 0x3F);
    }
  } else if ((c0 & 0xF0) == 0xE0) {
    uint8_t c1 = (uint8_t)s[i + 1];
    uint8_t c2 = c1 ? (uint8_t)s[i + 2] : 0;
    if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80) {
      *pos = i + 3;
      return ((uint32_t)(c0 & 0x0F) << 12) | ((uint32_t)(c1 & 0x3F) << 6) | (uint32_t)(c2 & 0x3F);
    }
  } else if ((c0 & 0xF8) == 0xF0) {
    uint8_t c1 = (uint8_t)s[i + 1];
    uint8_t c2 = c1 ? (uint8_t)s[i + 2] : 0;
    uint8_t c3 = c2 ? (uint8_t)s[i + 3] : 0;
    if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 && (c3 & 0xC0) == 0x80) {
      *pos = i + 4;
      return ((uint32_t)(c0 & 0x07) << 18) | ((uint32_t)(c1 & 0x3F) << 12) |
             ((uint32_t)(c2 & 0x3F) << 6) | (uint32_t)(c3 & 0x3F);
    }
  }
  *pos = i + 1;
  return '?';
}

static inline void stUrlEncode(const char *src, char *dst, size_t cap) {
  static const char kHexDigits[] = "0123456789ABCDEF";
  size_t out = 0;
  for (size_t i = 0; src && src[i] != '\0'; i++) {
    uint8_t c = (uint8_t)src[i];
    bool unreserved =
        (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~';
    if (unreserved) {
      if (out + 1 >= cap) break;
      dst[out++] = (char)c;
    } else {
      if (out + 3 >= cap) break;
      dst[out++] = '%';
      dst[out++] = kHexDigits[(c >> 4) & 0x0F];
      dst[out++] = kHexDigits[c & 0x0F];
    }
  }
  if (cap) dst[out] = '\0';
}

static inline void stInitDefaultConfig(StConfig &cfg) {
  memset(&cfg, 0, sizeof(cfg));
  cfg.hasCoords = false;
  cfg.lat = 25.0330f;
  cfg.lon = 121.5654f;
  cfg.utcOffsetSec = 28800;
  stCopyCStr(cfg.city, sizeof(cfg.city), "台北市");
  cfg.carouselEnabled = true;
  cfg.carouselSec = 10;
  cfg.stockCount = 4;

  stCopyCStr(cfg.stocks[0].disp, sizeof(cfg.stocks[0].disp), "2330");
  cfg.stocks[0].market = ST_MKT_TW;
  stCopyCStr(cfg.stocks[0].yfSym, sizeof(cfg.stocks[0].yfSym), "2330.TW");
  stCopyCStr(cfg.stocks[0].name, sizeof(cfg.stocks[0].name), "台積電");

  stCopyCStr(cfg.stocks[1].disp, sizeof(cfg.stocks[1].disp), "NVDA");
  cfg.stocks[1].market = ST_MKT_US;
  stCopyCStr(cfg.stocks[1].yfSym, sizeof(cfg.stocks[1].yfSym), "NVDA");
  stCopyCStr(cfg.stocks[1].name, sizeof(cfg.stocks[1].name), "輝達");

  stCopyCStr(cfg.stocks[2].disp, sizeof(cfg.stocks[2].disp), "BTC");
  cfg.stocks[2].market = ST_MKT_CRYPTO;
  stCopyCStr(cfg.stocks[2].yfSym, sizeof(cfg.stocks[2].yfSym), "BTC-USD");
  stCopyCStr(cfg.stocks[2].name, sizeof(cfg.stocks[2].name), "比特幣");

  stCopyCStr(cfg.stocks[3].disp, sizeof(cfg.stocks[3].disp), "ETH");
  cfg.stocks[3].market = ST_MKT_CRYPTO;
  stCopyCStr(cfg.stocks[3].yfSym, sizeof(cfg.stocks[3].yfSym), "ETH-USD");
  stCopyCStr(cfg.stocks[3].name, sizeof(cfg.stocks[3].name), "以太幣");
}

static inline bool stParseFloatStrict(const char *s, size_t len, float &out) {
  if (len == 0 || len >= 32) return false;
  char buf[32];
  memcpy(buf, s, len);
  buf[len] = '\0';
  char *endp = nullptr;
  float v = strtof(buf, &endp);
  if (endp == buf || *endp != '\0' || !isfinite(v)) return false;
  out = v;
  return true;
}

static inline bool stParseIntStrict(const char *s, size_t len, long &out) {
  if (len == 0 || len >= 24) return false;
  char buf[24];
  memcpy(buf, s, len);
  buf[len] = '\0';
  char *endp = nullptr;
  long v = strtol(buf, &endp, 10);
  if (endp == buf || *endp != '\0') return false;
  out = v;
  return true;
}

static inline bool stSplitPipe(const char *line, size_t len, const char *parts[], size_t lens[], int maxParts, int &countOut) {
  int cnt = 0;
  size_t start = 0;
  for (size_t i = 0; i <= len; i++) {
    if (i == len || line[i] == '|') {
      if (cnt < maxParts) {
        parts[cnt] = line + start;
        lens[cnt] = i - start;
        cnt++;
      } else {
        break;
      }
      start = i + 1;
    }
  }
  countOut = cnt;
  return cnt > 0;
}

static inline bool stParseConfigPayload(const char *payload, size_t len, StConfig &out) {
  if (!payload || len < 2) return false;
  StConfig tmp;
  stInitDefaultConfig(tmp);
  uint8_t parsedStocks = 0;
  bool sawHeader = false;

  size_t pos = 0;
  while (pos < len) {
    size_t lineStart = pos;
    while (pos < len && payload[pos] != '\n') pos++;
    size_t lineEnd = pos;
    if (pos < len && payload[pos] == '\n') pos++;
    while (lineEnd > lineStart && (payload[lineEnd - 1] == '\r' || payload[lineEnd - 1] == ' ')) {
      lineEnd--;
    }
    size_t lineLen = lineEnd - lineStart;
    if (lineLen == 0) continue;
    const char *line = payload + lineStart;

    if (!sawHeader) {
      if (lineLen == 2 && line[0] == 'V' && line[1] == '1') {
        sawHeader = true;
        continue;
      }
      return false;
    }

    const char *parts[6];
    size_t lens[6];
    int cnt = 0;
    stSplitPipe(line, lineLen, parts, lens, 6, cnt);
    if (cnt >= 5 && lens[0] == 3 && memcmp(parts[0], "LOC", 3) == 0) {
      float lat = 0.0f, lon = 0.0f;
      if (stParseFloatStrict(parts[1], lens[1], lat) && stParseFloatStrict(parts[2], lens[2], lon)) {
        if (lat >= -90.0f && lat <= 90.0f && lon >= -180.0f && lon <= 180.0f) {
          tmp.hasCoords = true;
          tmp.lat = lat;
          tmp.lon = lon;
        }
      }
      long utcOff = 28800;
      if (stParseIntStrict(parts[3], lens[3], utcOff)) {
        if (utcOff < -43200) utcOff = -43200;
        if (utcOff > 50400) utcOff = 50400;
        tmp.utcOffsetSec = (int32_t)utcOff;
      }
      if (lens[4] > 0) {
        stCopyStr(tmp.city, sizeof(tmp.city), parts[4], lens[4]);
      }
    } else if (cnt >= 3 && lens[0] == 3 && memcmp(parts[0], "CAR", 3) == 0) {
      long en = 1, sec = 10;
      if (stParseIntStrict(parts[1], lens[1], en)) {
        tmp.carouselEnabled = (en != 0);
      }
      if (stParseIntStrict(parts[2], lens[2], sec)) {
        if (sec < 3) sec = 3;
        if (sec > 3600) sec = 3600;
        tmp.carouselSec = (uint16_t)sec;
      }
    } else if (cnt >= 5 && lens[0] == 3 && memcmp(parts[0], "STK", 3) == 0) {
      if (parsedStocks < MAX_ST_STOCKS && lens[1] > 0 && lens[3] > 0) {
        StStockDef &sd = tmp.stocks[parsedStocks];
        memset(&sd, 0, sizeof(sd));
        stCopyStr(sd.disp, sizeof(sd.disp), parts[1], lens[1]);
        if (lens[2] == 2 && memcmp(parts[2], "tw", 2) == 0) {
          sd.market = ST_MKT_TW;
        } else if (lens[2] == 6 && memcmp(parts[2], "crypto", 6) == 0) {
          sd.market = ST_MKT_CRYPTO;
        } else {
          sd.market = ST_MKT_US;
        }
        stCopyStr(sd.yfSym, sizeof(sd.yfSym), parts[3], lens[3]);
        if (lens[4] > 0) {
          stCopyStr(sd.name, sizeof(sd.name), parts[4], lens[4]);
        } else {
          stCopyStr(sd.name, sizeof(sd.name), parts[1], lens[1]);
        }
        parsedStocks++;
      }
    }
  }

  if (!sawHeader) return false;
  if (parsedStocks > 0) {
    tmp.stockCount = parsedStocks;
  }
  out = tmp;
  return true;
}

static inline void stWmoToInfo(int code, bool isDay, const char **descOut, uint8_t *iconOut) {
  const char *desc = "陰晴不定";
  uint8_t icon = ST_ICON_CLOUD;
  switch (code) {
    case 0:  desc = isDay ? "晴朗" : "晴朗夜晚"; icon = ST_ICON_SUN; break;
    case 1:  desc = isDay ? "大致晴朗" : "晴時多雲"; icon = ST_ICON_PARTLY; break;
    case 2:  desc = "多雲時晴"; icon = ST_ICON_PARTLY; break;
    case 3:  desc = "陰天"; icon = ST_ICON_CLOUD; break;
    case 45: desc = "有霧"; icon = ST_ICON_FOG; break;
    case 48: desc = "濃霧"; icon = ST_ICON_FOG; break;
    case 51: desc = "毛毛雨"; icon = ST_ICON_DRIZZLE; break;
    case 53: desc = "小雨"; icon = ST_ICON_DRIZZLE; break;
    case 55: desc = "細雨"; icon = ST_ICON_DRIZZLE; break;
    case 56: desc = "凍毛雨"; icon = ST_ICON_DRIZZLE; break;
    case 57: desc = "凍雨"; icon = ST_ICON_RAIN; break;
    case 61: desc = "小雨"; icon = ST_ICON_RAIN; break;
    case 63: desc = "中雨"; icon = ST_ICON_RAIN; break;
    case 65: desc = "大雨"; icon = ST_ICON_HEAVY_RAIN; break;
    case 66: desc = "凍小雨"; icon = ST_ICON_RAIN; break;
    case 67: desc = "凍大雨"; icon = ST_ICON_HEAVY_RAIN; break;
    case 71: desc = "小雪"; icon = ST_ICON_SNOW; break;
    case 73: desc = "中雪"; icon = ST_ICON_SNOW; break;
    case 75: desc = "大雪"; icon = ST_ICON_SNOW; break;
    case 77: desc = "霰雪"; icon = ST_ICON_SNOW; break;
    case 80: desc = "短暫陣雨"; icon = ST_ICON_RAIN; break;
    case 81: desc = "陣雨"; icon = ST_ICON_RAIN; break;
    case 82: desc = "強陣雨"; icon = ST_ICON_HEAVY_RAIN; break;
    case 85: desc = "陣雪"; icon = ST_ICON_SNOW; break;
    case 86: desc = "強陣雪"; icon = ST_ICON_SNOW; break;
    case 95: desc = "雷雨"; icon = ST_ICON_STORM; break;
    case 96: desc = "雷雨伴冰雹"; icon = ST_ICON_STORM; break;
    case 99: desc = "強雷暴冰雹"; icon = ST_ICON_STORM; break;
    default: break;
  }
  if (descOut) *descOut = desc;
  if (iconOut) *iconOut = icon;
}

// ---- Minimal strict JSON scanner helpers ----
static inline const char *stSkipWs(const char *p, const char *end) {
  if (!p || !end) return nullptr;
  while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
  return p;
}

static inline const char *stSkipString(const char *p, const char *end) {
  if (!p || !end || p >= end || *p != '"') return nullptr;
  p++;
  while (p < end) {
    char c = *p++;
    if (c == '\\') {
      if (p >= end) return nullptr;
      p++;
    } else if (c == '"') {
      return p;
    }
  }
  return nullptr;
}

static inline const char *stFindMatchingDelim(const char *p, const char *end, char openCh, char closeCh) {
  if (!p || !end || p >= end || *p != openCh) return nullptr;
  int depth = 0;
  while (p < end) {
    char c = *p;
    if (c == '"') {
      p = stSkipString(p, end);
      if (!p) return nullptr;
      continue;
    }
    if (c == openCh) {
      depth++;
    } else if (c == closeCh) {
      depth--;
      if (depth == 0) return p + 1;
    }
    p++;
  }
  return nullptr;
}

static inline const char *stSkipJsonValue(const char *p, const char *end) {
  p = stSkipWs(p, end);
  if (!p || p >= end) return nullptr;
  char c = *p;
  if (c == '"') return stSkipString(p, end);
  if (c == '{') return stFindMatchingDelim(p, end, '{', '}');
  if (c == '[') return stFindMatchingDelim(p, end, '[', ']');
  while (p < end && *p != ',' && *p != '}' && *p != ']' &&
         *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
    p++;
  }
  return p;
}

// Finds direct child key inside a JSON object [objStart, objEnd). Never matches prefix/suffix or nested keys.
static inline const char *stFindKeyInObject(const char *objStart, const char *objEnd, const char *keyName) {
  if (!objStart || !objEnd || objStart >= objEnd || *objStart != '{') return nullptr;
  size_t klen = strlen(keyName);
  const char *p = objStart + 1;
  while (p < objEnd) {
    p = stSkipWs(p, objEnd);
    if (!p || p >= objEnd || *p == '}') return nullptr;
    if (*p == ',') {
      p++;
      continue;
    }
    if (*p != '"') return nullptr;
    const char *kStart = p + 1;
    const char *kAfter = stSkipString(p, objEnd);
    if (!kAfter) return nullptr;
    size_t actualLen = (size_t)((kAfter - 1) - kStart);
    p = stSkipWs(kAfter, objEnd);
    if (!p || p >= objEnd || *p != ':') return nullptr;
    p = stSkipWs(p + 1, objEnd);
    if (!p) return nullptr;
    if (actualLen == klen && memcmp(kStart, keyName, klen) == 0) {
      return p;
    }
    p = stSkipJsonValue(p, objEnd);
    if (!p) return nullptr;
  }
  return nullptr;
}

static inline bool stReadJsonNumber(const char *p, const char *end, float &out) {
  p = stSkipWs(p, end);
  if (!p || p >= end) return false;
  if (!(*p == '-' || (*p >= '0' && *p <= '9'))) return false;
  char buf[40];
  size_t n = 0;
  while (p < end && n + 1 < sizeof(buf)) {
    char c = *p;
    if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E') {
      buf[n++] = c;
      p++;
    } else {
      break;
    }
  }
  buf[n] = '\0';
  char *endp = nullptr;
  float v = strtof(buf, &endp);
  if (endp == buf || !isfinite(v)) return false;
  out = v;
  return true;
}

static inline bool stReadJsonBoolOrInt(const char *p, const char *end, bool &out) {
  p = stSkipWs(p, end);
  if (!p || p >= end) return false;
  if ((size_t)(end - p) >= 4 && memcmp(p, "true", 4) == 0) { out = true; return true; }
  if ((size_t)(end - p) >= 5 && memcmp(p, "false", 5) == 0) { out = false; return true; }
  float fv = 0.0f;
  if (stReadJsonNumber(p, end, fv)) { out = (fv != 0.0f); return true; }
  return false;
}

static inline bool stReadJsonString(const char *p, const char *end, char *out, size_t cap) {
  p = stSkipWs(p, end);
  if (!p || p >= end || *p != '"') return false;
  const char *after = stSkipString(p, end);
  if (!after) return false;
  const char *s = p + 1;
  const char *sEnd = after - 1;
  size_t oi = 0;
  while (s < sEnd && oi + 1 < cap) {
    if (*s == '\\' && s + 1 < sEnd) {
      s++;
      char e = *s++;
      if (e == '"' || e == '\\' || e == '/') out[oi++] = e;
      else if (e == 'n') out[oi++] = '\n';
      else if (e == 't') out[oi++] = '\t';
      else if (e == 'r') out[oi++] = '\r';
      else out[oi++] = e;
    } else {
      out[oi++] = *s++;
    }
  }
  if (cap) out[oi] = '\0';
  return true;
}

static inline bool stReadFirstArrayNumber(const char *p, const char *end, float &out) {
  p = stSkipWs(p, end);
  if (!p || p >= end || *p != '[') return false;
  const char *arrEnd = stFindMatchingDelim(p, end, '[', ']');
  if (!arrEnd) return false;
  p = stSkipWs(p + 1, arrEnd - 1);
  return stReadJsonNumber(p, arrEnd - 1, out);
}

static inline bool stParseOpenMeteoJson(const char *json, StWeatherData &out) {
  if (!json) return false;
  size_t totalLen = strlen(json);
  const char *root = stSkipWs(json, json + totalLen);
  const char *rootEnd = stFindMatchingDelim(root, json + totalLen, '{', '}');
  if (!rootEnd) return false;

  const char *curStart = stFindKeyInObject(root, rootEnd, "current");
  if (!curStart || *curStart != '{') return false;
  const char *curEnd = stFindMatchingDelim(curStart, rootEnd, '{', '}');
  if (!curEnd) return false;

  float tempF = 0.0f;
  if (!stReadJsonNumber(stFindKeyInObject(curStart, curEnd, "temperature_2m"), curEnd, tempF)) {
    return false;
  }

  float feelsF = tempF;
  float humF = 0.0f;
  float windF = 0.0f;
  float codeF = 0.0f;
  bool isDay = true;
  float utcF = 28800.0f;
  float hiF = tempF;
  float loF = tempF;
  float popF = 0.0f;

  stReadJsonNumber(stFindKeyInObject(curStart, curEnd, "apparent_temperature"), curEnd, feelsF);
  stReadJsonNumber(stFindKeyInObject(curStart, curEnd, "relative_humidity_2m"), curEnd, humF);
  stReadJsonNumber(stFindKeyInObject(curStart, curEnd, "wind_speed_10m"), curEnd, windF);
  stReadJsonNumber(stFindKeyInObject(curStart, curEnd, "weather_code"), curEnd, codeF);
  stReadJsonBoolOrInt(stFindKeyInObject(curStart, curEnd, "is_day"), curEnd, isDay);
  if (!stReadJsonNumber(stFindKeyInObject(root, rootEnd, "utc_offset_seconds"), rootEnd, utcF)) {
    utcF = 28800.0f;
  }

  const char *dailyStart = stFindKeyInObject(root, rootEnd, "daily");
  if (dailyStart && *dailyStart == '{') {
    const char *dailyEnd = stFindMatchingDelim(dailyStart, rootEnd, '{', '}');
    if (dailyEnd) {
      stReadFirstArrayNumber(stFindKeyInObject(dailyStart, dailyEnd, "temperature_2m_max"), dailyEnd, hiF);
      stReadFirstArrayNumber(stFindKeyInObject(dailyStart, dailyEnd, "temperature_2m_min"), dailyEnd, loF);
      stReadFirstArrayNumber(stFindKeyInObject(dailyStart, dailyEnd, "precipitation_probability_max"), dailyEnd, popF);
    }
  }

  int32_t utcSec = (int32_t)lroundf(utcF);
  if (utcSec < -43200) utcSec = -43200;
  if (utcSec > 50400) utcSec = 50400;

  StWeatherData tmp;
  memset(&tmp, 0, sizeof(tmp));
  tmp.valid = true;
  tmp.temp = (int)lroundf(tempF);
  tmp.feels = (int)lroundf(feelsF);
  tmp.hum = (int)lroundf(humF);
  if (tmp.hum < 0) tmp.hum = 0;
  if (tmp.hum > 100) tmp.hum = 100;
  tmp.wind = (int)lroundf(windF);
  if (tmp.wind < 0) tmp.wind = 0;
  tmp.code = (int)lroundf(codeF);
  tmp.isDay = isDay;
  tmp.hi = (int)lroundf(hiF);
  tmp.lo = (int)lroundf(loF);
  tmp.pop = (int)lroundf(popF);
  if (tmp.pop < 0) tmp.pop = 0;
  if (tmp.pop > 100) tmp.pop = 100;
  tmp.utcOffsetSec = utcSec;

  const char *desc = nullptr;
  uint8_t icon = ST_ICON_CLOUD;
  stWmoToInfo(tmp.code, tmp.isDay, &desc, &icon);
  tmp.icon = icon;
  stCopyCStr(tmp.desc, sizeof(tmp.desc), desc);

  out = tmp;
  return true;
}

static inline bool stParseYahooChartJson(const char *json, StQuoteData &out) {
  if (!json) return false;
  size_t totalLen = strlen(json);
  const char *root = stSkipWs(json, json + totalLen);
  const char *rootEnd = stFindMatchingDelim(root, json + totalLen, '{', '}');
  if (!rootEnd) return false;

  const char *chartStart = stFindKeyInObject(root, rootEnd, "chart");
  if (!chartStart || *chartStart != '{') return false;
  const char *chartEnd = stFindMatchingDelim(chartStart, rootEnd, '{', '}');
  if (!chartEnd) return false;

  const char *resArr = stFindKeyInObject(chartStart, chartEnd, "result");
  if (!resArr || *resArr != '[') return false;
  const char *resArrEnd = stFindMatchingDelim(resArr, chartEnd, '[', ']');
  if (!resArrEnd) return false;

  const char *r0 = stSkipWs(resArr + 1, resArrEnd - 1);
  if (r0 >= resArrEnd - 1 || *r0 != '{') return false;
  const char *r0End = stFindMatchingDelim(r0, resArrEnd - 1, '{', '}');
  if (!r0End) return false;

  const char *metaStart = stFindKeyInObject(r0, r0End, "meta");
  const char *metaEnd = (metaStart && *metaStart == '{') ? stFindMatchingDelim(metaStart, r0End, '{', '}') : nullptr;

  bool hasPrice = false;
  float price = 0.0f;
  bool hasPrev = false;
  float prev = 0.0f;
  char curBuf[12] = "";

  if (metaStart && metaEnd) {
    hasPrice = stReadJsonNumber(stFindKeyInObject(metaStart, metaEnd, "regularMarketPrice"), metaEnd, price);
    hasPrev = stReadJsonNumber(stFindKeyInObject(metaStart, metaEnd, "previousClose"), metaEnd, prev);
    if (!hasPrev || prev <= 0.0f) {
      hasPrev = stReadJsonNumber(stFindKeyInObject(metaStart, metaEnd, "chartPreviousClose"), metaEnd, prev);
    }
    stReadJsonString(stFindKeyInObject(metaStart, metaEnd, "currency"), metaEnd, curBuf, sizeof(curBuf));
  }

  float rawPts[256];
  int rawCnt = 0;

  const char *indStart = stFindKeyInObject(r0, r0End, "indicators");
  if (indStart && *indStart == '{') {
    const char *indEnd = stFindMatchingDelim(indStart, r0End, '{', '}');
    if (indEnd) {
      const char *qArr = stFindKeyInObject(indStart, indEnd, "quote");
      if (qArr && *qArr == '[') {
        const char *qArrEnd = stFindMatchingDelim(qArr, indEnd, '[', ']');
        if (qArrEnd) {
          const char *q0 = stSkipWs(qArr + 1, qArrEnd - 1);
          if (q0 < qArrEnd - 1 && *q0 == '{') {
            const char *q0End = stFindMatchingDelim(q0, qArrEnd - 1, '{', '}');
            if (q0End) {
              const char *cArr = stFindKeyInObject(q0, q0End, "close");
              if (cArr && *cArr == '[') {
                const char *cArrEnd = stFindMatchingDelim(cArr, q0End, '[', ']');
                if (cArrEnd) {
                  const char *p = cArr + 1;
                  while (p < cArrEnd - 1) {
                    p = stSkipWs(p, cArrEnd - 1);
                    if (p >= cArrEnd - 1) break;
                    if (*p == ',') { p++; continue; }
                    float v = 0.0f;
                    if (stReadJsonNumber(p, cArrEnd - 1, v) && rawCnt < 256) {
                      rawPts[rawCnt++] = v;
                    }
                    p = stSkipJsonValue(p, cArrEnd - 1);
                    if (!p) break;
                  }
                }
              }
            }
          }
        }
      }
    }
  }

  if (!hasPrice && rawCnt > 0) {
    price = rawPts[rawCnt - 1];
    hasPrice = true;
  }
  if (!hasPrice) return false;
  if (!hasPrev || prev <= 0.0f) {
    prev = (rawCnt > 0 && rawPts[0] > 0.0f) ? rawPts[0] : price;
  }

  StQuoteData tmp;
  memset(&tmp, 0, sizeof(tmp));
  tmp.valid = true;
  tmp.price = price;
  tmp.prev = prev;
  tmp.pct = (prev > 0.0f) ? ((price - prev) / prev * 100.0f) : 0.0f;
  tmp.isUsd = (strcmp(curBuf, "USD") == 0);

  if (rawCnt >= 2) {
    if (rawCnt <= ST_MAX_PTS) {
      for (int i = 0; i < rawCnt; i++) tmp.pts[i] = rawPts[i];
      tmp.ptsCount = (uint8_t)rawCnt;
    } else {
      for (int i = 0; i < ST_MAX_PTS; i++) {
        int idx = (i * (rawCnt - 1)) / (ST_MAX_PTS - 1);
        tmp.pts[i] = rawPts[idx];
      }
      tmp.ptsCount = ST_MAX_PTS;
    }
  } else {
    tmp.pts[0] = prev;
    tmp.pts[1] = price;
    tmp.ptsCount = 2;
  }

  out = tmp;
  return true;
}

static inline void stLocalizeTwCity(const char *raw, char *out, size_t cap) {
  static const struct { const char *en; const char *zh; } kCityMap[] = {
    {"taipei", "台北市"},
    {"new taipei", "新北市"},
    {"xinbei", "新北市"},
    {"taoyuan", "桃園市"},
    {"taichung", "台中市"},
    {"tainan", "台南市"},
    {"kaohsiung", "高雄市"},
    {"keelung", "基隆市"},
    {"hsinchu", "新竹市"},
    {"miaoli", "苗栗縣"},
    {"changhua", "彰化縣"},
    {"nantou", "南投縣"},
    {"yunlin", "雲林縣"},
    {"chiayi", "嘉義市"},
    {"pingtung", "屏東縣"},
    {"yilan", "宜蘭縣"},
    {"hualien", "花蓮縣"},
    {"taitung", "台東縣"},
    {"penghu", "澎湖縣"},
    {"kinmen", "金門縣"},
  };
  char low[48];
  size_t n = 0;
  for (size_t i = 0; raw && raw[i] != '\0' && n + 1 < sizeof(low); i++) {
    low[n++] = (char)tolower((unsigned char)raw[i]);
  }
  while (n > 0 && low[n - 1] == ' ') n--;
  low[n] = '\0';
  if (n > 5 && strcmp(low + n - 5, " city") == 0) {
    low[n - 5] = '\0';
    n -= 5;
  } else if (n > 7 && strcmp(low + n - 7, " county") == 0) {
    low[n - 7] = '\0';
    n -= 7;
  }
  for (size_t i = 0; i < sizeof(kCityMap) / sizeof(kCityMap[0]); i++) {
    if (strcmp(low, kCityMap[i].en) == 0) {
      stCopyCStr(out, cap, kCityMap[i].zh);
      return;
    }
  }
  if (raw && raw[0] != '\0') {
    stCopyCStr(out, cap, raw);
  } else {
    stCopyCStr(out, cap, "目前地區");
  }
}

static inline bool stParseIpApiJson(const char *json, float &lat, float &lon, int32_t &utcOff, char *cityOut, size_t cityCap) {
  if (!json) return false;
  size_t totalLen = strlen(json);
  const char *root = stSkipWs(json, json + totalLen);
  const char *rootEnd = stFindMatchingDelim(root, json + totalLen, '{', '}');
  if (!rootEnd) return false;

  char statusBuf[16] = "";
  if (!stReadJsonString(stFindKeyInObject(root, rootEnd, "status"), rootEnd, statusBuf, sizeof(statusBuf))) {
    return false;
  }
  if (strcmp(statusBuf, "success") != 0) return false;

  float la = 0.0f, lo = 0.0f;
  if (!stReadJsonNumber(stFindKeyInObject(root, rootEnd, "lat"), rootEnd, la) ||
      !stReadJsonNumber(stFindKeyInObject(root, rootEnd, "lon"), rootEnd, lo)) {
    return false;
  }
  float offF = 28800.0f;
  stReadJsonNumber(stFindKeyInObject(root, rootEnd, "offset"), rootEnd, offF);
  int32_t off = (int32_t)lroundf(offF);
  if (off < -43200) off = -43200;
  if (off > 50400) off = 50400;

  char rawCity[48] = "";
  stReadJsonString(stFindKeyInObject(root, rootEnd, "city"), rootEnd, rawCity, sizeof(rawCity));

  lat = la;
  lon = lo;
  utcOff = off;
  if (cityOut && cityCap > 0) {
    stLocalizeTwCity(rawCity, cityOut, cityCap);
  }
  return true;
}

static inline void stAddCommas(const char *src, char *dst, size_t cap) {
  const char *dot = strchr(src, '.');
  size_t intLen = dot ? (size_t)(dot - src) : strlen(src);
  size_t start = (src[0] == '-') ? 1 : 0;
  size_t digits = intLen - start;
  size_t out = 0;
  if (start && out + 1 < cap) dst[out++] = '-';
  for (size_t i = 0; i < digits; i++) {
    if (i > 0 && ((digits - i) % 3) == 0 && out + 1 < cap) {
      dst[out++] = ',';
    }
    if (out + 1 < cap) dst[out++] = src[start + i];
  }
  if (dot) {
    for (size_t i = 0; dot[i] != '\0' && out + 1 < cap; i++) {
      dst[out++] = dot[i];
    }
  }
  if (cap) dst[out] = '\0';
}

static inline void stFormatPrice(float val, uint8_t market, bool valid, char *buf, size_t cap) {
  if (!cap) return;
  if (!valid || !isfinite(val)) {
    stCopyCStr(buf, cap, "--");
    return;
  }
  char raw[32];
  if (val >= 10000.0f) {
    snprintf(raw, sizeof(raw), "%.0f", val);
    stAddCommas(raw, buf, cap);
  } else if (val >= 1000.0f) {
    if (market == ST_MKT_TW || fabsf(val - roundf(val)) < 0.05f) {
      snprintf(raw, sizeof(raw), "%.0f", val);
    } else {
      snprintf(raw, sizeof(raw), "%.1f", val);
    }
    stAddCommas(raw, buf, cap);
  } else if (val >= 100.0f) {
    snprintf(buf, cap, "%.1f", val);
  } else if (val >= 1.0f) {
    snprintf(buf, cap, "%.2f", val);
  } else if (val >= 0.01f) {
    snprintf(buf, cap, "%.4f", val);
  } else {
    snprintf(buf, cap, "%.6f", val);
  }
}
