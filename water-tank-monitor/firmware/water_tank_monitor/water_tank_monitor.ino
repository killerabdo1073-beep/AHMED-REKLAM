// =====================================================================
//  جهاز مراقبة خزان الماء — ESP32
//  يقيس مستوى الماء + عدّادات الدخول والخروج، ويكتشف:
//  وصول الماء وانقطاعه، امتلاء الخزان، الدوش/الاستهلاك، التسريب،
//  ويرسل كل شيء على تيليجرام + صفحة ويب محلية http://tank.local
//
//  المكتبات المطلوبة (Arduino IDE > Library Manager):
//    - ArduinoJson  (Benoit Blanchon) الإصدار 7
//  اللوحة: ESP32 Dev Module  (حزمة esp32 by Espressif 2.x أو 3.x)
//  كل الإعدادات في config.h
// =====================================================================
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoJson.h>
#include <time.h>
#include <math.h>
#include "config.h"

// ---------------- الأرجل (Pins) ----------------
const int PIN_TRIG     = 27;   // JSN-SR04T Trig  (عبر محوّل الجهد قناة 4)
const int PIN_ECHO     = 34;   // JSN-SR04T Echo  (عبر محوّل الجهد قناة 1)
const int PIN_A02_RX   = 16;   // A02YYUW TX  -> ESP32 RX2
const int PIN_A02_TX   = 17;   // غير موصول
const int PIN_FLOW_IN  = 32;   // عدّاد الدخول  (عبر محوّل الجهد قناة 2)
const int PIN_FLOW_OUT = 33;   // عدّاد الخروج  (عبر محوّل الجهد قناة 3)
const int PIN_LED      = 2;    // اللمبة الزرقاء على اللوحة

// ---------------- التوقيت ----------------
const uint32_t SAMPLE_MS   = 2000;    // قراءة الحساس كل ثانيتين
const uint32_t WINDOW_MS   = 30000;   // تحليل كل 30 ثانية
const uint32_t TG_POLL_MS  = 10000;   // فحص أوامر تيليجرام كل 10 ثواني
const int      HIST        = 10;      // آخر 10 نوافذ (5 دقائق)
const int      SLOPE_N     = 6;       // الميل يُحسب على آخر 3 دقائق
const float    METER_MIN_LPM = 0.3f;  // أقل تدفق يُحسب من العدّاد

constexpr bool HAS_IN  = USE_FLOW_IN;
constexpr bool HAS_OUT = USE_FLOW_OUT;

// ---------------- عدّ النبضات (Interrupts) ----------------
volatile uint32_t pulsesIn = 0, pulsesOut = 0;
volatile uint32_t lastInUs = 0, lastOutUs = 0;
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

void IRAM_ATTR isrIn() {
  uint32_t t = micros();
  if (t - lastInUs > 1000) { pulsesIn++; lastInUs = t; }
}
void IRAM_ATTR isrOut() {
  uint32_t t = micros();
  if (t - lastOutUs > 1000) { pulsesOut++; lastOutUs = t; }
}

// ---------------- الحالة ----------------
struct Win { uint32_t ms; float dtMin; float liters; float inL; float outL; bool valid; };
Win hist[HIST];
int histHead = 0, histCount = 0;

float winSum = 0; int winN = 0;
uint32_t lastSampleMs = 0, lastWindowMs = 0, lastTgPollMs = 0, lastValidMs = 0, lastWifiTryMs = 0, nextSendMs = 0;

float curPct = NAN, curLiters = NAN, inRate = 0, outRate = 0;
bool  sensorFailAlerted = false;

// مستويات
bool lowAlerted = false, critAlerted = false, fullAlerted = false;

// وصول الماء
bool  supplyOn = false, supplyQuiet = false; int supplyOnCnt = 0, supplyOffCnt = 0;
time_t supplyStart = 0; float supplyL = 0, supplyStartPct = 0;
String lastSupplyText = "لا يوجد بعد";

// جلسة استخدام
bool  useOn = false; int useOffCnt = 0;
time_t useStart = 0; float useL = 0, usePeak = 0, useActiveMin = 0;

// جريان متواصل
float contFlowMin = 0, contFlowL = 0; bool longFlowAlerted = false; int contZero = 0;

// الليل
bool nightTracking = false, nightSupply = false; float nightStartL = 0, nightOutMeterL = 0;

// اليوم
int curDay = -1, lastReportDay = -1;
float todayIn = 0, todayOut = 0; int todayShowers = 0, todaySessions = 0, todaySupplies = 0;

// تيليجرام
int64_t tgOffset = 0; bool tgPrimed = false;
const int QMAX = 12; String tgQueue[QMAX]; int qHead = 0, qLen = 0;

// سجل الأحداث لصفحة الويب
const int LOGMAX = 15; String eventLog[LOGMAX]; int logHead = 0, logLen = 0;

WebServer server(80);

// =====================================================================
//  أدوات
// =====================================================================
bool timeValid() { return time(nullptr) > 1700000000; }

String hhmm(time_t t) {
  if (t < 1700000000) return "--:--";
  struct tm tmv; localtime_r(&t, &tmv);
  char b[8]; snprintf(b, sizeof b, "%02d:%02d", tmv.tm_hour, tmv.tm_min);
  return String(b);
}
String nowHHMM() { return hhmm(time(nullptr)); }
String n0(float v) { return isnan(v) ? String("—") : String((int)lroundf(v)); }
String n1(float v) { return isnan(v) ? String("—") : String(v, 1); }

String levelBar(float pct) {
  if (isnan(pct)) return "";
  int full = (int)lroundf(pct / 10.0f); String s;
  for (int i = 0; i < 10; i++) s += (i < full) ? "🟦" : "⬜";
  return s;
}

void addLog(const String& t) {
  eventLog[(logHead + logLen) % LOGMAX] = nowHHMM() + "  " + t;
  if (logLen < LOGMAX) logLen++; else logHead = (logHead + 1) % LOGMAX;
}

void notify(const String& text) {
  Serial.println("[MSG] " + text);
  addLog(text.substring(0, 120));
  if (qLen == QMAX) { qHead = (qHead + 1) % QMAX; qLen--; }   // الأقدم يُحذف
  tgQueue[(qHead + qLen) % QMAX] = text; qLen++;
}

// =====================================================================
//  حساس المستوى
// =====================================================================
float readDistanceOnce() {
#if LEVEL_SENSOR == SENSOR_JSN_SR04T
  digitalWrite(PIN_TRIG, LOW);  delayMicroseconds(4);
  digitalWrite(PIN_TRIG, HIGH); delayMicroseconds(20);
  digitalWrite(PIN_TRIG, LOW);
  unsigned long us = pulseIn(PIN_ECHO, HIGH, 30000UL);
  if (!us) return NAN;
  float cm = us * 0.0343f / 2.0f;
  return (cm < 20 || cm > 600) ? NAN : cm;
#else
  float cm = NAN;
  while (Serial2.available() >= 4) {
    if (Serial2.read() != 0xFF) continue;
    uint8_t h = Serial2.read(), l = Serial2.read(), s = Serial2.read();
    if (((0xFF + h + l) & 0xFF) == s) {
      int mm = h * 256 + l;
      if (mm > 30 && mm < 4500) cm = mm / 10.0f;
    }
  }
  return cm;
#endif
}

float readDistanceMedian() {
  float v[5]; int n = 0;
  for (int i = 0; i < 5; i++) {
    float d = readDistanceOnce();
    if (!isnan(d)) v[n++] = d;
    delay(LEVEL_SENSOR == SENSOR_JSN_SR04T ? 70 : 120);
  }
  if (n < 3) return NAN;
  for (int i = 1; i < n; i++) { float k = v[i]; int j = i - 1; while (j >= 0 && v[j] > k) { v[j + 1] = v[j]; j--; } v[j + 1] = k; }
  return v[n / 2];
}

float distToFraction(float d) {
  float f = (DIST_EMPTY_CM - d) / (DIST_EMPTY_CM - DIST_FULL_CM);
  return f < 0 ? 0 : (f > 1 ? 1 : f);
}

float fractionToLiters(float h) {
#if TANK_VERTICAL
  return h * TANK_CAPACITY_L;
#else
  float x = 1 - 2 * h;                       // أسطوانة نايمة: مساحة القطعة الدائرية
  return (acosf(x) - x * sqrtf(1 - x * x)) / PI * TANK_CAPACITY_L;
#endif
}

// =====================================================================
//  التحليل كل 30 ثانية
// =====================================================================
Win& histAt(int back) { return hist[(histHead - 1 - back + HIST * 2) % HIST]; }

// ميل خط المستوى (لتر/دقيقة) بالانحدار الخطي على آخر n نوافذ
float levelSlope(int n, float* sumIn, float* sumOut, float* spanMin) {
  float xs[HIST], ys[HIST]; int k = 0; *sumIn = 0; *sumOut = 0; *spanMin = 0;
  uint32_t t0 = histAt(0).ms;
  for (int i = 0; i < n && i < histCount; i++) {
    Win& w = histAt(i);
    *sumIn += w.inL; *sumOut += w.outL; *spanMin += w.dtMin;
    if (!w.valid) continue;
    xs[k] = -((float)(t0 - w.ms)) / 60000.0f; ys[k] = w.liters; k++;
  }
  if (k < 3) return 0;
  float mx = 0, my = 0; for (int i = 0; i < k; i++) { mx += xs[i]; my += ys[i]; } mx /= k; my /= k;
  float sxx = 0, sxy = 0; for (int i = 0; i < k; i++) { sxx += (xs[i] - mx) * (xs[i] - mx); sxy += (xs[i] - mx) * (ys[i] - my); }
  return sxx > 0 ? sxy / sxx : 0;
}

void endUseSession(time_t now) {
  useOn = false;
  float durMin = useActiveMin < 0.5f ? 0.5f : useActiveMin;
  float avg = useL / durMin;
  todaySessions++;
  String kind;
  if (durMin >= 4 && durMin <= 45 && avg >= 4 && avg <= 16 && useL >= 25) { kind = "🚿 دوش / حمّام"; todayShowers++; }
  else if (useL >= 150 && durMin >= 20)                   kind = "🚰 استهلاك كبير (غسيل / سقي؟)";
  else if (durMin <= 2 && useL <= 15)                     kind = "🚽 سيفون / استخدام قصير";
  else                                                     kind = "💧 استخدام ماء";
  if (useL >= SESSION_NOTIFY_L) {
    notify(kind + "\n" + n0(useL) + " لتر خلال " + n0(durMin) + " دقيقة (" + hhmm(useStart) + " ← " + hhmm(now) +
           ")\nالمعدل " + n1(avg) + " لتر/دقيقة\nالخزان الآن " + n0(curPct) + "%");
  }
}

void analyzeWindow() {
  uint32_t ms = millis();
  float dtMin = (ms - lastWindowMs) / 60000.0f; if (dtMin <= 0) dtMin = 0.5f;
  lastWindowMs = ms;
  time_t now = time(nullptr);

  // ---- المستوى ----
  bool valid = winN > 0;
  if (valid) {
    float d = winSum / winN;
    float f = distToFraction(d);
    curPct = f * 100.0f; curLiters = fractionToLiters(f); lastValidMs = ms;
  }
  winSum = 0; winN = 0;

  // ---- العدّادات ----
  uint32_t pi, po;
  portENTER_CRITICAL(&mux); pi = pulsesIn; pulsesIn = 0; po = pulsesOut; pulsesOut = 0; portEXIT_CRITICAL(&mux);
  float inL  = HAS_IN  ? pi / (float)FLOW_IN_PULSES_PER_L  : 0;
  float outL = HAS_OUT ? po / (float)FLOW_OUT_PULSES_PER_L : 0;

  hist[histHead] = { ms, dtMin, valid ? curLiters : 0, inL, outL, valid };
  histHead = (histHead + 1) % HIST; if (histCount < HIST) histCount++;

  // ---- عطل الحساس ----
  if (ms - lastValidMs > 5UL * 60000 && !sensorFailAlerted) {
    sensorFailAlerted = true;
    notify("⚠️ حساس المستوى لا يعطي قراءات منذ 5 دقائق.\nتأكد من السلك، أو أن الحساس ليس مغطى بالبخار أو الأوساخ.");
  } else if (valid && sensorFailAlerted) {
    sensorFailAlerted = false; notify("✅ حساس المستوى رجع يشتغل. الخزان " + n0(curPct) + "%");
  }

  // ---- حساب معدلات الدخول والخروج ----
  float sIn, sOut, span;
  float net = levelSlope(SLOPE_N, &sIn, &sOut, &span);          // + يرتفع  / - ينزل
  if (span <= 0) span = dtMin;
  float inAvg = sIn / span, outAvg = sOut / span;

  if (HAS_IN)  inRate  = inL / dtMin;  else inRate  = net + (HAS_OUT ? outAvg : 0);
  if (HAS_OUT) outRate = outL / dtMin; else outRate = (HAS_IN ? inAvg : 0) - net;
  if (inRate  < (HAS_IN  ? METER_MIN_LPM : LEVEL_RATE_MIN)) inRate  = 0;
  if (outRate < (HAS_OUT ? METER_MIN_LPM : LEVEL_RATE_MIN)) outRate = 0;

  float inVol  = HAS_IN  ? inL  : inRate  * dtMin;
  float outVol = HAS_OUT ? outL : outRate * dtMin;
  todayIn += inVol; todayOut += outVol;

  // ---- وصول / انقطاع الماء ----
  if (!supplyOn) {
    if (inRate > 0) {
      if (++supplyOnCnt >= 2) {
        supplyOn = true; supplyOffCnt = 0; supplyStart = now - 60; supplyL = inVol * 2; supplyStartPct = curPct;
        todaySupplies++;
        // إذا الخزان شبه مليان فهذه مجرد تعبئة من الطوافة بعد استخدام: لا داعي لرسالة
        supplyQuiet = curPct >= FULL_PCT - 7;
        if (!supplyQuiet)
          notify("💧 الماء وصل الساعة " + hhmm(supplyStart) + "\nالخزان " + n0(curPct) + "% — معدل الدخول " + n1(inRate) + " لتر/دقيقة");
      }
    } else supplyOnCnt = 0;
  } else {
    supplyL += inVol;
    if (inRate > 0) supplyOffCnt = 0;
    else if (++supplyOffCnt >= 4) {                              // دقيقتان بدون دخول
      supplyOn = false; supplyOnCnt = 0;
      time_t end = now - 120;
      int durMin = (int)((end - supplyStart) / 60);
      bool full = curPct >= FULL_PCT - 3;
      if (!supplyQuiet) {
        lastSupplyText = hhmm(supplyStart) + " ← " + hhmm(end) + " (+" + n0(supplyL) + " لتر)";
        notify(String(full ? "✅ توقف الدخول لأن الخزان امتلأ" : "⛔ الماء انقطع") + " الساعة " + hhmm(end) +
               "\nدخل " + n0(supplyL) + " لتر خلال " + String(durMin) + " دقيقة\nالخزان " + n0(supplyStartPct) + "% ← " + n0(curPct) + "%");
      }
    }
  }

  // ---- جلسات الاستخدام (دوش، غسالة...) ----
  if (outRate > 0) {
    if (!useOn) { useOn = true; useStart = now - 30; useL = 0; usePeak = 0; useActiveMin = 0; }
    useOffCnt = 0; useL += outVol; useActiveMin += dtMin; if (outRate > usePeak) usePeak = outRate;
  } else if (useOn && ++useOffCnt >= 2) {
    endUseSession(now - 60);
  }

  // ---- جريان متواصل = حنفية مفتوحة أو تسريب ----
  bool anyOut = HAS_OUT ? (outL > 0.02f) : (outRate > 0);
  if (anyOut) {
    contFlowMin += dtMin; contFlowL += outVol;
    if (contFlowMin >= LONG_FLOW_MIN && !longFlowAlerted) {
      longFlowAlerted = true;
      notify("⚠️ الماء يجري بدون توقف منذ " + n0(contFlowMin) + " دقيقة (" + n0(contFlowL) +
             " لتر)\nاحتمال حنفية مفتوحة، سيفون يسرّب، أو تسريب في الأنابيب.\nالمعدل الآن " + n1(outRate) + " لتر/دقيقة");
    }
    contZero = 0;
  } else if (++contZero >= (HAS_OUT ? 1 : 3)) {                 // من المستوى فقط نتسامح مع فجوة قصيرة
    contFlowMin = 0; contFlowL = 0; longFlowAlerted = false;
  }

  // ---- تنبيهات المستوى ----
  if (valid) {
    if (curPct <= CRITICAL_PCT && !critAlerted) { critAlerted = lowAlerted = true;
      notify("🚨 الماء على وشك أن يخلص! الخزان " + n0(curPct) + "% (" + n0(curLiters) + " لتر)\n" + levelBar(curPct)); }
    else if (curPct <= LOW_PCT && !lowAlerted) { lowAlerted = true;
      notify("⚠️ الماء قليل: الخزان " + n0(curPct) + "% (" + n0(curLiters) + " لتر)\n" + levelBar(curPct)); }
    if (curPct > CRITICAL_PCT + 10) critAlerted = false;
    if (curPct > LOW_PCT + 10)      lowAlerted  = false;
    if (curPct >= FULL_PCT && !fullAlerted) { fullAlerted = true;          // أثناء التعبئة تكفي رسالة "توقف الدخول"
      if (!supplyOn) notify("✅ الخزان امتلأ " + n0(curPct) + "% (" + n0(curLiters) + " لتر)"); }
    if (curPct < FULL_PCT - 10) fullAlerted = false;
  }

  // ---- مهام مرتبطة بالساعة ----
  if (!timeValid()) return;
  struct tm tmv; localtime_r(&now, &tmv);

  if (curDay != tmv.tm_yday) {                       // يوم جديد
    if (curDay != -1) { todayIn = todayOut = 0; todayShowers = todaySessions = todaySupplies = 0; }
    curDay = tmv.tm_yday;
  }

  // فحص التسريب الليلي
  if (tmv.tm_hour == NIGHT_START_H && !nightTracking && valid) {
    nightTracking = true; nightSupply = false; nightStartL = curLiters; nightOutMeterL = 0;
  }
  if (nightTracking) {
    nightOutMeterL += outL; if (supplyOn) nightSupply = true;
    if (tmv.tm_hour == NIGHT_END_H && valid) {
      nightTracking = false;
      float drop = nightStartL - curLiters;
      if (!nightSupply) {
        if (HAS_OUT) {
          float unexplained = drop - nightOutMeterL;
          if (unexplained > NIGHT_LEAK_L)
            notify("⚠️ احتمال تسريب في الخزان نفسه أو قبل العدّاد:\nالمستوى نزل " + n0(drop) + " لتر ليلاً، والعدّاد سجّل " + n0(nightOutMeterL) + " لتر فقط.");
          else if (nightOutMeterL > NIGHT_LEAK_L)
            notify("ℹ️ ليلاً (" + String(NIGHT_START_H) + "–" + String(NIGHT_END_H) + ") خرج " + n0(nightOutMeterL) + " لتر من الخزان. إذا ما أحد استخدم الماء فافحص السيفونات والحنفيات.");
        } else if (drop > NIGHT_LEAK_L) {
          notify("⚠️ احتمال تسريب: الخزان نزل " + n0(drop) + " لتر بين الساعة " + String(NIGHT_START_H) + " و " + String(NIGHT_END_H) + " فجراً.");
        }
      }
    }
  }

  // التقرير اليومي
  if (DAILY_REPORT_H >= 0 && tmv.tm_hour == DAILY_REPORT_H && lastReportDay != tmv.tm_yday) {
    lastReportDay = tmv.tm_yday;
    notify("📊 تقرير اليوم\n" + String("الخزان الآن ") + n0(curPct) + "% (" + n0(curLiters) + " لتر)\n" + levelBar(curPct) +
           "\nدخل: " + n0(todayIn) + " لتر (" + String(todaySupplies) + " مرة)\nاستُهلك: " + n0(todayOut) +
           " لتر\nدوش: " + String(todayShowers) + " — استخدامات: " + String(todaySessions) + "\nآخر وصول للماء: " + lastSupplyText);
  }
}

// =====================================================================
//  تيليجرام
// =====================================================================
String statusText() {
  String s = "🛢 الخزان: " + n0(curPct) + "% (" + n0(curLiters) + " من " + String(TANK_CAPACITY_L) + " لتر)\n" + levelBar(curPct);
  s += "\n⬇️ دخول: " + n1(inRate) + " لتر/دقيقة" + (supplyOn ? " (الماء واصل الآن)" : "");
  s += "\n⬆️ خروج: " + n1(outRate) + " لتر/دقيقة" + (useOn ? " (يُستخدم الآن)" : "");
  s += "\nاليوم: دخل " + n0(todayIn) + " لتر، استُهلك " + n0(todayOut) + " لتر، دوش " + String(todayShowers);
  s += "\nآخر وصول للماء: " + lastSupplyText;
  s += "\n🕒 " + nowHHMM() + "  |  http://" DEVICE_NAME ".local";
  return s;
}

bool tgSend(const String& text) {
  WiFiClientSecure client; client.setInsecure();   // للبساطة؛ يمكن إضافة شهادة api.telegram.org
  HTTPClient http; http.setTimeout(8000);
  if (!http.begin(client, "https://api.telegram.org/bot" TG_BOT_TOKEN "/sendMessage")) return false;
  http.addHeader("Content-Type", "application/json");
  JsonDocument d; d["chat_id"] = TG_CHAT_ID; d["text"] = text;
  String body; serializeJson(d, body);
  int code = http.POST(body);
  http.end();
  return code == 200;
}

void tgPoll() {
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http; http.setTimeout(8000);
  char url[200];
  snprintf(url, sizeof url, "https://api.telegram.org/bot%s/getUpdates?timeout=0&limit=5&offset=%lld", TG_BOT_TOKEN, (long long)tgOffset);
  if (!http.begin(client, url)) return;
  int code = http.GET();
  if (code != 200) { http.end(); return; }
  String payload = http.getString(); http.end();

  JsonDocument filter;
  filter["result"][0]["update_id"] = true;
  filter["result"][0]["message"]["chat"]["id"] = true;
  filter["result"][0]["message"]["text"] = true;
  JsonDocument doc;
  if (deserializeJson(doc, payload, DeserializationOption::Filter(filter))) return;

  int64_t allowed = atoll(TG_CHAT_ID);
  for (JsonObject u : doc["result"].as<JsonArray>()) {
    tgOffset = u["update_id"].as<int64_t>() + 1;
    if (!tgPrimed) continue;                                   // تجاهل الرسائل القديمة عند التشغيل
    if (u["message"]["chat"]["id"].as<int64_t>() != allowed) continue;
    String cmd = u["message"]["text"] | "";
    if (cmd.startsWith("/status") || cmd == "حالة" || cmd == "الخزان") notify(statusText());
    else if (cmd.startsWith("/today") || cmd == "اليوم")
      notify("📊 اليوم حتى الآن\nدخل: " + n0(todayIn) + " لتر (" + String(todaySupplies) + " مرة)\nاستُهلك: " + n0(todayOut) +
             " لتر\nدوش: " + String(todayShowers) + " — استخدامات: " + String(todaySessions) + "\nآخر وصول للماء: " + lastSupplyText);
    else notify("الأوامر:\n/status — حالة الخزان الآن\n/today — ملخص اليوم\n\nأو اكتب: حالة / اليوم");
  }
  tgPrimed = true;
}

// =====================================================================
//  صفحة الويب المحلية
// =====================================================================
const char PAGE[] PROGMEM = R"HTML(<!DOCTYPE html><html lang="ar" dir="rtl"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>الخزان</title><style>
body{font-family:system-ui,sans-serif;margin:0;background:#f3f7fb;color:#0d1b2a;display:grid;place-items:center;min-height:100vh}
.c{width:min(92vw,380px);text-align:center}.t{position:relative;height:300px;border:4px solid #0d1b2a;border-radius:28px 28px 16px 16px;overflow:hidden;background:#fff}
.w{position:absolute;bottom:0;left:0;right:0;background:linear-gradient(#3aa0ff,#0a5bd8);transition:height 1s}
.p{position:absolute;inset:0;display:grid;place-items:center;font-size:56px;font-weight:800}
.r{display:flex;justify-content:space-between;margin:14px 4px;font-size:17px}ul{text-align:right;padding:0;list-style:none;font-size:14px;color:#445}
li{padding:6px 0;border-bottom:1px solid #dde}</style></head><body><div class="c"><h2>خزان الماء</h2>
<div class="t"><div class="w" id="w"></div><div class="p" id="p">--%</div></div>
<div class="r"><span id="l"></span><span id="f"></span></div><ul id="e"></ul></div><script>
const $=i=>document.getElementById(i),w=$('w'),p=$('p'),l=$('l'),f=$('f'),e=$('e');
async function u(){try{const d=await(await fetch('/api')).json();w.style.height=d.pct+'%';p.textContent=Math.round(d.pct)+'%';
l.textContent=Math.round(d.liters)+' لتر';f.textContent='⬇ '+d.in.toFixed(1)+'  ⬆ '+d.out.toFixed(1)+' ل/د';
e.innerHTML='';d.events.reverse().forEach(x=>{const i=document.createElement('li');i.textContent=x;e.appendChild(i)})}catch(_){}}
u();setInterval(u,5000)</script></body></html>)HTML";

void handleApi() {
  JsonDocument d;
  d["pct"] = isnan(curPct) ? 0 : curPct; d["liters"] = isnan(curLiters) ? 0 : curLiters;
  d["in"] = inRate; d["out"] = outRate; d["supply"] = supplyOn; d["using"] = useOn;
  d["todayIn"] = todayIn; d["todayOut"] = todayOut; d["showers"] = todayShowers;
  JsonArray ev = d["events"].to<JsonArray>();
  for (int i = 0; i < logLen; i++) ev.add(eventLog[(logHead + i) % LOGMAX]);
  String out; serializeJson(d, out);
  server.send(200, "application/json; charset=utf-8", out);
}

// =====================================================================
void setup() {
  Serial.begin(115200);
  pinMode(PIN_LED, OUTPUT);
#if LEVEL_SENSOR == SENSOR_JSN_SR04T
  pinMode(PIN_TRIG, OUTPUT); pinMode(PIN_ECHO, INPUT);
#else
  Serial2.begin(9600, SERIAL_8N1, PIN_A02_RX, PIN_A02_TX);
#endif
  if (HAS_IN)  { pinMode(PIN_FLOW_IN, INPUT);  attachInterrupt(digitalPinToInterrupt(PIN_FLOW_IN),  isrIn,  FALLING); }
  if (HAS_OUT) { pinMode(PIN_FLOW_OUT, INPUT); attachInterrupt(digitalPinToInterrupt(PIN_FLOW_OUT), isrOut, FALLING); }

  WiFi.setHostname(DEVICE_NAME); WiFi.mode(WIFI_STA); WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) { delay(250); digitalWrite(PIN_LED, i & 1); }
  configTzTime(TZ_INFO, "pool.ntp.org", "time.google.com");

  if (MDNS.begin(DEVICE_NAME)) MDNS.addService("http", "tcp", 80);
  server.on("/", [] { server.send(200, "text/html; charset=utf-8", PAGE); });
  server.on("/api", handleApi);
  server.begin();

  lastWindowMs = lastValidMs = lastSampleMs = millis();
  notify("🔌 جهاز الخزان اشتغل. IP: " + WiFi.localIP().toString() + "\nبعد دقيقة أرسل /status لترى الحالة.");
}

void loop() {
  uint32_t ms = millis();
  server.handleClient();

  if (ms - lastSampleMs >= SAMPLE_MS) {
    lastSampleMs = ms;
    float d = readDistanceMedian();
    if (!isnan(d)) { winSum += d; winN++; }
    digitalWrite(PIN_LED, HIGH); delay(15); digitalWrite(PIN_LED, LOW);
  }

  if (millis() - lastWindowMs >= WINDOW_MS) analyzeWindow();

  if (WiFi.status() == WL_CONNECTED) {
    if (qLen > 0 && (int32_t)(millis() - nextSendMs) >= 0) {
      if (tgSend(tgQueue[qHead])) { qHead = (qHead + 1) % QMAX; qLen--; nextSendMs = millis() + 1000; }
      else nextSendMs = millis() + 15000;                        // فشل: أعد المحاولة بعد 15 ثانية
    }
    if (millis() - lastTgPollMs >= TG_POLL_MS) { lastTgPollMs = millis(); tgPoll(); }
  } else if (ms - lastWifiTryMs > 30000) {
    lastWifiTryMs = ms; WiFi.disconnect(); WiFi.begin(WIFI_SSID, WIFI_PASS);
  }
}
